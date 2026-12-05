mod catalog;
mod identity;
mod model;
mod platform;

use std::sync::Arc;
use std::sync::Condvar;
use std::sync::Mutex;
use std::sync::mpsc::SyncSender;
use std::time::Duration;
use std::time::Instant;

use catalog::ModuleCatalog;
use model::CaptureError;

use super::AllocationSampler;
use super::ProcessObserverConfig;
use super::status::StatusCell;
use crate::EventHeader;
use crate::EventPriority;
use crate::EventRecord;
use crate::ProcessResourceSample;
use crate::ProcessSamplerError;
use crate::ProviderSession;
use crate::RecordOutcome;
use crate::RecorderRuntimeSnapshot;
use crate::process_error_stage;
use crate::process_event_kind;
use crate::process_sample_flag;
use crate::schema::encode_process_error;
use crate::schema::encode_process_resource;
use crate::schema::provider;

pub(super) struct StopSignal {
    requested: Mutex<bool>,
    changed: Condvar,
}

impl StopSignal {
    pub(super) fn new() -> Self {
        Self {
            requested: Mutex::new(false),
            changed: Condvar::new(),
        }
    }

    pub(super) fn request(&self) {
        *self
            .requested
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner) = true;
        self.changed.notify_all();
    }

    pub(super) fn wait(&self, interval: Duration) -> bool {
        let requested = self
            .requested
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner);
        if *requested {
            return true;
        }
        let (requested, _) = self
            .changed
            .wait_timeout(requested, interval)
            .unwrap_or_else(std::sync::PoisonError::into_inner);
        *requested
    }
}

#[derive(Debug)]
pub(super) enum WorkerExit {
    Stopped,
    Failed(String),
}

pub(super) fn run_worker(
    session: ProviderSession,
    config: ProcessObserverConfig,
    allocations: AllocationSampler,
    status: Arc<StatusCell>,
    stop: Arc<StopSignal>,
    ready: SyncSender<()>,
) -> WorkerExit {
    let mut sampler = Sampler::new(session, config, allocations, status);
    sampler.scan_modules();
    sampler.capture_resource(true, false);
    let _ = ready.send(());
    loop {
        if stop.wait(sampler.config.sample_interval()) {
            sampler.scan_modules();
            sampler.capture_resource(false, true);
            return WorkerExit::Stopped;
        }
        sampler.tick();
    }
}

struct Sampler {
    session: ProviderSession,
    config: ProcessObserverConfig,
    allocations: AllocationSampler,
    status: Arc<StatusCell>,
    modules: ModuleCatalog,
    next_module_scan: Instant,
    last_emitted: Option<(ProcessResourceSample, Instant)>,
    sample_index: u64,
    module_enumeration_truncated: bool,
}

impl Sampler {
    fn new(
        session: ProviderSession,
        config: ProcessObserverConfig,
        allocations: AllocationSampler,
        status: Arc<StatusCell>,
    ) -> Self {
        Self {
            session,
            next_module_scan: Instant::now(),
            modules: ModuleCatalog::new(),
            last_emitted: None,
            sample_index: 0,
            module_enumeration_truncated: false,
            config,
            allocations,
            status,
        }
    }

    fn tick(&mut self) {
        crate::runtime::check_budget_probes();
        if Instant::now() >= self.next_module_scan {
            self.scan_modules();
        }
        self.capture_resource(false, false);
    }

    fn scan_modules(&mut self) {
        let enumeration = platform::capture_modules();
        self.module_enumeration_truncated = enumeration.truncated;
        for error in enumeration.errors {
            self.record_error(process_error_stage::MODULE_ENUMERATION, error, true);
        }
        let result = self.modules.reconcile(&self.session, enumeration.modules);
        for _ in 0..result.loaded {
            self.status.module_loaded();
        }
        for _ in 0..result.unloaded {
            self.status.module_unloaded();
        }
        for error in result.errors {
            self.record_error(
                process_error_stage::MODULE_IDENTITY,
                CaptureError::new(0, error),
                true,
            );
        }
        self.status.set_active_modules(self.modules.active_count());
        self.next_module_scan = Instant::now() + self.config.module_interval();
    }

    fn capture_resource(&mut self, initial: bool, final_sample: bool) {
        let started = crate::runtime::current_monotonic_ticks();
        let mut captured = platform::capture_resources();
        for error in captured.errors.drain(..) {
            self.record_error(process_error_stage::RESOURCE_QUERY, error, false);
        }
        self.sample_index = self.sample_index.saturating_add(1);
        captured.sample.sample_index = self.sample_index;
        captured.sample.flags |= process_sample_flag::EVENT_STACKS_ONLY;
        if initial {
            captured.sample.flags |= process_sample_flag::INITIAL;
        }
        if final_sample {
            captured.sample.flags |= process_sample_flag::FINAL;
        }
        if self.module_enumeration_truncated {
            captured.sample.flags |= process_sample_flag::MODULE_ENUMERATION_TRUNCATED;
        }
        apply_allocation_sample(&mut captured.sample, self.allocations.snapshot());
        let recorder = self.session.recorder_runtime();
        apply_recorder_sample(&mut captured.sample, &recorder);

        let now = Instant::now();
        let heartbeat = self.last_emitted.as_ref().is_some_and(|(_, emitted)| {
            now.duration_since(*emitted) >= self.config.unchanged_heartbeat()
        });
        if heartbeat {
            captured.sample.flags |= process_sample_flag::HEARTBEAT;
        }
        let emit = initial
            || final_sample
            || heartbeat
            || self
                .last_emitted
                .as_ref()
                .is_none_or(|(previous, _)| significant_change(previous, &captured.sample));
        self.status.collected(emit);
        if !emit {
            return;
        }

        let finished = crate::runtime::current_monotonic_ticks();
        let mut header = EventHeader::new(provider::PROCESS, process_event_kind::RESOURCE_SAMPLE);
        header.monotonic_ticks = finished;
        header.duration_ticks = finished.saturating_sub(started);
        let event = EventRecord::new(header, encode_process_resource(captured.sample))
            .expect("bounded process resource payload");
        let outcome = if final_sample {
            self.session
                .record_final_event(EventPriority::Critical, event)
        } else {
            self.session.record_event(EventPriority::Normal, event)
        };
        if matches!(outcome, RecordOutcome::Queued { .. }) {
            self.last_emitted = Some((captured.sample, now));
        } else {
            let error =
                CaptureError::new(0, format!("process resource event rejected: {outcome:?}"));
            self.record_error(process_error_stage::RECORDER_ADMISSION, error, false);
        }
    }

    fn record_error(&self, stage: u16, error: CaptureError, module: bool) {
        let occurrence = if module {
            self.status
                .module_failure(error.system_error, error.message.clone())
        } else {
            self.status
                .sample_failure(error.system_error, error.message.clone())
        };
        let mut header = EventHeader::new(provider::PROCESS, process_event_kind::SAMPLER_ERROR);
        header.result_code = i64::from(error.system_error);
        let event = EventRecord::new(
            header,
            encode_process_error(ProcessSamplerError {
                stage,
                flags: 0,
                system_error: error.system_error,
                occurrence,
            }),
        )
        .expect("bounded process error payload");
        let _ = self.session.record_event(EventPriority::Normal, event);
    }
}

fn apply_allocation_sample(
    sample: &mut ProcessResourceSample,
    allocation: super::AllocationSample,
) {
    sample.sampled_allocations = allocation.allocations;
    sample.sampled_frees = allocation.frees;
    sample.sampled_allocation_bytes = allocation.allocated_bytes;
    sample.sampled_free_bytes = allocation.freed_bytes;
    sample.sampled_live_bytes = allocation.live_bytes;
}

fn apply_recorder_sample(sample: &mut ProcessResourceSample, recorder: &RecorderRuntimeSnapshot) {
    sample.recorder_normal_depth = recorder.normal_depth;
    sample.recorder_critical_depth = recorder.critical_depth;
    sample.recorder_batch_bytes = recorder.collector_batch_bytes;
    sample.recorder_event_bytes = recorder.event_bytes_written;
    sample.recorder_dictionary_bytes = recorder.dictionary_bytes_written;
    sample.recorder_event_files = recorder.event_file_count;
    let statistics = &recorder.statistics;
    sample.recorder_dropped_events = statistics
        .normal_dropped_full
        .saturating_add(statistics.critical_dropped_full)
        .saturating_add(statistics.incident_dropped_full)
        .saturating_add(statistics.incident_dropped_capacity)
        .saturating_add(statistics.dropped_closed)
        .saturating_add(statistics.dropped_stale_generation)
        .saturating_add(statistics.dropped_capacity)
        .saturating_add(statistics.dropped_collector_failed)
        .saturating_add(statistics.dropped_invalid_schema)
        .saturating_add(statistics.dictionary_dropped_capacity);
    if recorder.event_capacity_reached {
        sample.flags |= process_sample_flag::EVENT_CAPACITY_REACHED;
    }
    if recorder.collector_failed {
        sample.flags |= process_sample_flag::COLLECTOR_FAILED;
    }
}

fn significant_change(previous: &ProcessResourceSample, current: &ProcessResourceSample) -> bool {
    const PAGE: u64 = 4 * 1024;
    const LARGE: u64 = 64 * 1024;
    const OPERATIONS: u64 = 32;
    const PAGE_FAULTS: u64 = 128;
    const QUEUE: u64 = 16;

    let persistent_flags = !(process_sample_flag::INITIAL
        | process_sample_flag::FINAL
        | process_sample_flag::HEARTBEAT);
    if previous.flags & persistent_flags != current.flags & persistent_flags {
        return true;
    }
    [
        (previous.working_set_bytes, current.working_set_bytes, PAGE),
        (previous.private_bytes, current.private_bytes, PAGE),
        (previous.commit_bytes, current.commit_bytes, PAGE),
        (
            previous.virtual_reserved_bytes,
            current.virtual_reserved_bytes,
            LARGE,
        ),
        (
            previous.virtual_committed_bytes,
            current.virtual_committed_bytes,
            LARGE,
        ),
        (
            previous.virtual_private_bytes,
            current.virtual_private_bytes,
            LARGE,
        ),
        (
            previous.virtual_mapped_bytes,
            current.virtual_mapped_bytes,
            LARGE,
        ),
        (
            previous.virtual_image_bytes,
            current.virtual_image_bytes,
            LARGE,
        ),
        (
            previous.page_fault_count,
            current.page_fault_count,
            PAGE_FAULTS,
        ),
        (
            previous.read_operations,
            current.read_operations,
            OPERATIONS,
        ),
        (
            previous.write_operations,
            current.write_operations,
            OPERATIONS,
        ),
        (
            previous.other_operations,
            current.other_operations,
            OPERATIONS,
        ),
        (previous.read_bytes, current.read_bytes, LARGE),
        (previous.write_bytes, current.write_bytes, LARGE),
        (previous.other_bytes, current.other_bytes, LARGE),
        (
            previous.sampled_live_bytes,
            current.sampled_live_bytes,
            PAGE,
        ),
        (
            previous.recorder_normal_depth,
            current.recorder_normal_depth,
            QUEUE,
        ),
        (
            previous.recorder_critical_depth,
            current.recorder_critical_depth,
            QUEUE,
        ),
        (
            previous.recorder_batch_bytes,
            current.recorder_batch_bytes,
            LARGE,
        ),
        (
            previous.recorder_event_bytes,
            current.recorder_event_bytes,
            LARGE,
        ),
        (
            previous.recorder_dictionary_bytes,
            current.recorder_dictionary_bytes,
            LARGE,
        ),
    ]
    .into_iter()
    .any(|(left, right, threshold)| left.abs_diff(right) >= threshold)
        || previous.handle_count != current.handle_count
        || previous.thread_count != current.thread_count
        || previous.heap_count != current.heap_count
        || previous.sampled_allocations != current.sampled_allocations
        || previous.sampled_frees != current.sampled_frees
        || previous.sampled_allocation_bytes != current.sampled_allocation_bytes
        || previous.sampled_free_bytes != current.sampled_free_bytes
        || previous.recorder_dropped_events != current.recorder_dropped_events
        || previous.recorder_event_files != current.recorder_event_files
}

#[cfg(test)]
mod tests {
    use super::significant_change;
    use crate::ProcessResourceSample;

    #[test]
    fn unchanged_samples_are_suppressed_but_real_memory_and_drop_changes_emit() {
        let previous = ProcessResourceSample {
            working_set_bytes: 100 * 1024,
            ..ProcessResourceSample::default()
        };
        let mut current = previous;
        current.sample_index = 2;
        current.working_set_bytes += 1024;
        assert!(!significant_change(&previous, &current));
        current.working_set_bytes += 4 * 1024;
        assert!(significant_change(&previous, &current));
        current = previous;
        current.recorder_dropped_events = 1;
        assert!(significant_change(&previous, &current));
    }
}

use std::collections::HashSet;
use std::fs;
use std::fs::File;
use std::fs::OpenOptions;
use std::io::BufReader;
use std::io::BufWriter;
use std::io::Read;
use std::io::Write;
use std::path::Path;
use std::path::PathBuf;
use std::str::FromStr;
use std::sync::Arc;
use std::sync::atomic::AtomicU64;
use std::sync::atomic::AtomicUsize;
use std::sync::atomic::Ordering;
use std::thread;
use std::thread::JoinHandle;
use std::time::Duration;
use std::time::UNIX_EPOCH;

use crossbeam_channel::Receiver;
use crossbeam_channel::Sender;
use crossbeam_channel::TrySendError;
use thiserror::Error;

use super::ClockCalibration;
use super::ManifestProviderStatus;
use super::ManifestSessionState;
use super::RecorderStatistics;
use super::SessionManifest;
use super::SessionStatistics;
use super::SessionStoreLimits;
use super::SnapshotFile;
use super::SnapshotManifest;
use super::render_summary;
use super::window::ClosedShard;
use super::window::SlidingWindow;
use crate::schema::DictionaryCodecError;
use crate::schema::DictionaryFileHeader;
use crate::schema::DictionaryFileReadback;
use crate::schema::DictionaryFileWriter;
use crate::schema::DictionaryRecord;
use crate::schema::EVENT_FILE_HEADER_BYTES;
use crate::schema::EVENT_SCHEMA_MAJOR;
use crate::schema::EVENT_SCHEMA_MINOR;
use crate::schema::EventFileError;
use crate::schema::EventFileHeader;
use crate::schema::EventFileReadback;
use crate::schema::EventFileWriter;
use crate::schema::EventRecord;
use crate::schema::SessionId;
use crate::schema::encoded_chunk_bytes;
use crate::schema::read_dictionary_file;
use crate::schema::read_event_file;

const MANIFEST_FILE_NAME: &str = "manifest.json";
const MANIFEST_TEMP_FILE_NAME: &str = "manifest.json.next";
const DICTIONARY_FILE_NAME: &str = "dictionary.bin";
const SUMMARY_FILE_NAME: &str = "summary.txt";
const COMPLETE_MARKER_FILE_NAME: &str = "complete.marker";
const COMPLETE_MARKER: &[u8] = b"YDDR-COMPLETE 1\n";
const MAX_DIRECTORY_NAME_BYTES: usize = 128;
const SNAPSHOT_DIRECTORY_PREFIX: &str = "incident-";
const SNAPSHOT_QUEUE_DEPTH: usize = 16;

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct SessionConfig {
    pub directory_name: String,
    pub component: String,
    pub session_id: SessionId,
    pub session_generation: u64,
    pub started_utc_unix_ns: i64,
    pub clock: ClockCalibration,
    pub window_duration: Duration,
    pub limits: SessionStoreLimits,
}

impl SessionConfig {
    pub fn new(
        directory_name: impl Into<String>,
        component: impl Into<String>,
        session_id: SessionId,
        session_generation: u64,
        started_utc_unix_ns: i64,
        clock: ClockCalibration,
    ) -> Self {
        Self {
            directory_name: directory_name.into(),
            component: component.into(),
            session_id,
            session_generation,
            started_utc_unix_ns,
            clock,
            window_duration: Duration::from_secs(60),
            limits: SessionStoreLimits::default(),
        }
    }

    pub fn with_limits(mut self, limits: SessionStoreLimits) -> Self {
        self.limits = limits;
        self
    }

    pub fn with_window_duration(mut self, duration: Duration) -> Self {
        self.window_duration = duration;
        self
    }
}

pub struct SessionStore {
    directory: PathBuf,
    manifest: SessionManifest,
    limits: SessionStoreLimits,
    current_event_index: u32,
    event_writer: EventFileWriter<BufWriter<File>>,
    window: SlidingWindow,
    current_events_written: u64,
    current_first_ticks: u64,
    current_last_ticks: u64,
    current_protected: bool,
    shard_duration_ticks: u64,
    observed_events: u64,
    observed_event_bytes: u64,
    provider_event_counts: std::collections::BTreeMap<u16, u64>,
    provider_event_bytes: std::collections::BTreeMap<u16, u64>,
    dictionary_writer: DictionaryFileWriter<BufWriter<File>>,
    event_bytes_written: u64,
    event_chunks_written: u64,
    events_written: u64,
    event_capacity_reached: bool,
    incident_capacity_reached: bool,
    dictionary_capacity_reached: bool,
    snapshot: SnapshotWorker,
}

impl SessionStore {
    pub fn create(root: &Path, config: SessionConfig) -> Result<Self, StoreError> {
        validate_directory_name(&config.directory_name)?;
        validate_component(&config.component)?;
        config
            .limits
            .validate()
            .map_err(StoreError::InvalidLimits)?;
        if config.session_id.as_u128() == 0 {
            return Err(StoreError::InvalidSessionId);
        }
        if config.session_generation == 0 {
            return Err(StoreError::InvalidSessionGeneration);
        }
        if config.clock.frequency_hz == 0 {
            return Err(StoreError::InvalidClockFrequency);
        }
        if config.window_duration.is_zero() {
            return Err(StoreError::InvalidWindowDuration);
        }
        let window_duration_millis = u64::try_from(config.window_duration.as_millis())
            .map_err(|_| StoreError::InvalidWindowDuration)?;
        let window_duration_ticks = config
            .clock
            .frequency_hz
            .saturating_mul(window_duration_millis)
            / 1_000;
        if window_duration_ticks == 0 {
            return Err(StoreError::InvalidWindowDuration);
        }
        let shard_duration_ticks = (window_duration_ticks / 6).max(config.clock.frequency_hz);

        fs::create_dir_all(root)?;
        let directory = root.join(&config.directory_name);
        fs::create_dir(&directory)?;

        let manifest = SessionManifest::new(
            config.component,
            config.session_id,
            config.session_generation,
            config.started_utc_unix_ns,
            config.clock,
            window_duration_millis,
            config.limits,
        );
        write_new_json(&directory.join(MANIFEST_FILE_NAME), &manifest)?;

        let event_writer = open_event_writer(
            &directory,
            1,
            config.session_id,
            config.session_generation,
            config.clock.frequency_hz,
        )?;
        let dictionary_file = OpenOptions::new()
            .write(true)
            .create_new(true)
            .open(directory.join(DICTIONARY_FILE_NAME))?;
        let mut dictionary_writer = DictionaryFileWriter::new(
            BufWriter::new(dictionary_file),
            DictionaryFileHeader::new(config.session_id, config.session_generation),
        )?;
        dictionary_writer.flush()?;
        dictionary_writer.get_ref().get_ref().sync_all()?;

        let snapshot = SnapshotWorker::spawn(directory.join("snapshots"), config.limits)?;

        Ok(Self {
            directory,
            manifest,
            limits: config.limits,
            current_event_index: 1,
            event_writer,
            window: SlidingWindow::new(window_duration_ticks),
            current_events_written: 0,
            current_first_ticks: 0,
            current_last_ticks: 0,
            current_protected: false,
            shard_duration_ticks,
            observed_events: 0,
            observed_event_bytes: 0,
            provider_event_counts: std::collections::BTreeMap::new(),
            provider_event_bytes: std::collections::BTreeMap::new(),
            dictionary_writer,
            event_bytes_written: EVENT_FILE_HEADER_BYTES as u64,
            event_chunks_written: 0,
            events_written: 0,
            event_capacity_reached: false,
            incident_capacity_reached: false,
            dictionary_capacity_reached: false,
            snapshot,
        })
    }

    pub fn directory(&self) -> &Path {
        &self.directory
    }

    /// Submits a snapshot of the retained window to the snapshot worker.
    ///
    /// The flush and sync happen here so the captured file lengths are stable, but the copies
    /// run on the independent snapshot thread. Returns `Ok(true)` when the job was queued and
    /// `Ok(false)` when the bounded queue was full (the submission is recorded as skipped).
    pub(crate) fn snapshot_window(
        &mut self,
        incident_id: u64,
        phase: &str,
    ) -> Result<bool, StoreError> {
        if incident_id == 0 {
            return Err(StoreError::InvalidSnapshot(
                "incident id must be non-zero".to_string(),
            ));
        }
        if !matches!(phase, "pre" | "post" | "final") {
            return Err(StoreError::InvalidSnapshot(
                "unknown snapshot phase".to_string(),
            ));
        }
        self.flush()?;
        self.event_writer.get_ref().get_ref().sync_all()?;
        self.dictionary_writer.get_ref().get_ref().sync_all()?;

        let mut event_files = Vec::with_capacity(self.manifest.event_files.len());
        for file_name in &self.manifest.event_files {
            event_files.push(SnapshotSourceFile {
                name: file_name.clone(),
                bytes: fs::metadata(self.directory.join(file_name))?.len(),
            });
        }
        let dictionary_file = self.manifest.dictionary_file.clone();
        let dictionary_bytes = fs::metadata(self.directory.join(&dictionary_file))?.len();
        let (coverage_start_ticks, coverage_end_ticks) = self.retained_coverage();
        let job = SnapshotJob {
            incident_id,
            phase: phase.to_string(),
            source_directory: self.directory.clone(),
            event_files,
            dictionary: SnapshotSourceFile {
                name: dictionary_file.clone(),
                bytes: dictionary_bytes,
            },
            dictionary_file,
            summary: render_summary(&self.manifest, false),
            source_session_id: self.manifest.session_id.clone(),
            source_session_generation: self.manifest.session_generation,
            captured_monotonic_ticks: crate::runtime::current_monotonic_ticks(),
            coverage_start_ticks,
            coverage_end_ticks,
            retained_event_count: self.events_written,
            retained_event_bytes: self.event_bytes_written,
            event_rate_per_second: self.observed_rate(false),
            byte_rate_per_second: self.observed_rate(true),
        };
        Ok(self.snapshot.submit(job))
    }

    pub fn snapshot_skipped(&self) -> u64 {
        self.snapshot.skipped()
    }

    pub fn snapshot_failed(&self) -> u64 {
        self.snapshot.failed()
    }

    pub fn snapshot_completed(&self) -> u64 {
        self.snapshot.completed()
    }

    fn observed_rate(&self, bytes: bool) -> u64 {
        let now = crate::runtime::current_monotonic_ticks();
        let elapsed = now.saturating_sub(self.manifest.clock.origin_monotonic_ticks);
        if elapsed == 0 {
            return 0;
        }
        let value = if bytes {
            self.observed_event_bytes
        } else {
            self.observed_events
        };
        value.saturating_mul(self.manifest.clock.frequency_hz) / elapsed
    }

    fn retained_coverage(&self) -> (u64, u64) {
        let start = self
            .window
            .coverage()
            .0
            .min(if self.current_first_ticks == 0 {
                u64::MAX
            } else {
                self.current_first_ticks
            });
        let end = self.window.coverage().1.max(self.current_last_ticks);
        let start = if start == u64::MAX { 0 } else { start };
        (start, end)
    }

    pub(crate) fn release_incident_protection(&mut self) {
        self.window.release_protection();
        self.current_protected = false;
    }

    pub(crate) fn runtime_progress(&self) -> (u64, u64, u64) {
        (
            self.event_bytes_written,
            self.dictionary_writer.bytes_written(),
            self.manifest.event_files.len() as u64,
        )
    }

    pub fn write_events(
        &mut self,
        events: &[EventRecord],
        mode: StoreWriteMode,
    ) -> Result<StoreWriteOutcome, StoreError> {
        let chunk_bytes = encoded_chunk_bytes(events)?;
        let newest_ticks = events
            .iter()
            .map(|event| event.header.monotonic_ticks)
            .max()
            .unwrap_or(0);
        let rotate_for_size = self
            .event_writer
            .bytes_written()
            .saturating_add(chunk_bytes)
            > self.limits.event_file_max_bytes;
        let rotate_for_time = newest_ticks != 0
            && self.current_first_ticks != 0
            && newest_ticks.saturating_sub(self.current_first_ticks) >= self.shard_duration_ticks;
        let rotate = self.event_writer.chunks_written() > 0 && (rotate_for_size || rotate_for_time);
        if rotate {
            self.rotate_event_file()?;
        }
        let snapshot_pending = self.snapshot.pending() != 0;
        if (mode == StoreWriteMode::Normal) && !snapshot_pending {
            let expired = self.window.evict_expired(newest_ticks);
            self.evict_shards(expired)?;
        }
        let limit = match mode {
            StoreWriteMode::Normal => {
                let base = self
                    .limits
                    .session_event_max_bytes
                    .saturating_sub(self.limits.incident_event_reserve_bytes)
                    .saturating_sub(self.limits.final_event_reserve_bytes);
                if snapshot_pending {
                    /* Pin the retained source shards until the snapshot worker
                       has copied them. This deliberately allows the retained
                       window to exceed its normal budget by one snapshot's
                       worth of bytes; data completeness wins over the soft
                       retention cap while the copy is in flight. */
                    base.saturating_add(self.limits.snapshot_max_bytes)
                } else {
                    base
                }
            }
            StoreWriteMode::IncidentReserve | StoreWriteMode::ProtectedIncidentReserve => self
                .limits
                .session_event_max_bytes
                .saturating_sub(self.limits.final_event_reserve_bytes),
            StoreWriteMode::FinalReserve => self.limits.session_event_max_bytes,
        };
        if (mode == StoreWriteMode::Normal) && !snapshot_pending {
            let capacity_evictions =
                self.window
                    .evict_for_capacity(self.event_bytes_written, chunk_bytes, limit);
            self.evict_shards(capacity_evictions)?;
        }
        if self.event_bytes_written.saturating_add(chunk_bytes) > limit {
            match mode {
                StoreWriteMode::Normal => self.event_capacity_reached = true,
                StoreWriteMode::IncidentReserve | StoreWriteMode::ProtectedIncidentReserve => {
                    self.incident_capacity_reached = true;
                }
                StoreWriteMode::FinalReserve => {}
            }
            return Ok(StoreWriteOutcome::CapacityReached);
        }

        let written = self.event_writer.write_chunk(events)?;
        self.event_bytes_written = self.event_bytes_written.saturating_add(written);
        self.event_chunks_written = self.event_chunks_written.saturating_add(1);
        self.events_written = self.events_written.saturating_add(events.len() as u64);
        self.observed_events = self.observed_events.saturating_add(events.len() as u64);
        self.observed_event_bytes = self.observed_event_bytes.saturating_add(written);
        for event in events {
            *self
                .provider_event_counts
                .entry(event.header.provider_id)
                .or_default() += 1;
            *self
                .provider_event_bytes
                .entry(event.header.provider_id)
                .or_default() += event.encoded_len() as u64;
        }
        self.current_events_written = self
            .current_events_written
            .saturating_add(events.len() as u64);
        for event in events {
            if event.header.monotonic_ticks != 0 {
                if self.current_first_ticks == 0 {
                    self.current_first_ticks = event.header.monotonic_ticks;
                }
                self.current_last_ticks = self.current_last_ticks.max(event.header.monotonic_ticks);
            }
        }
        if matches!(
            mode,
            StoreWriteMode::ProtectedIncidentReserve | StoreWriteMode::FinalReserve
        ) {
            self.current_protected = true;
        }
        Ok(StoreWriteOutcome::Written)
    }

    pub fn write_dictionary(
        &mut self,
        record: &DictionaryRecord,
    ) -> Result<StoreWriteOutcome, StoreError> {
        let next_records = self.dictionary_writer.records_written().saturating_add(1);
        let next_bytes = self
            .dictionary_writer
            .bytes_written()
            .saturating_add(record.encoded_len() as u64);
        if next_records > self.limits.dictionary_max_entries
            || next_bytes > self.limits.dictionary_max_bytes
        {
            self.dictionary_capacity_reached = true;
            return Ok(StoreWriteOutcome::CapacityReached);
        }
        self.dictionary_writer.write_record(record)?;
        Ok(StoreWriteOutcome::Written)
    }

    pub fn flush(&mut self) -> Result<(), StoreError> {
        self.event_writer.flush()?;
        self.dictionary_writer.flush()?;
        Ok(())
    }

    pub(crate) fn mark_dictionary_capacity_reached(&mut self) {
        self.dictionary_capacity_reached = true;
    }

    pub(crate) fn mark_incident_capacity_reached(&mut self) {
        self.incident_capacity_reached = true;
    }

    pub fn finish(mut self, finalization: SessionFinalization) -> Result<PathBuf, StoreError> {
        self.flush()?;
        self.event_writer.get_ref().get_ref().sync_all()?;
        self.dictionary_writer.get_ref().get_ref().sync_all()?;

        self.manifest.state = ManifestSessionState::Complete;
        self.manifest.providers = finalization.providers;
        self.manifest.statistics = Some(SessionStatistics {
            recorder: finalization.recorder,
            events_written: self.events_written,
            event_chunks_written: self.event_chunks_written,
            event_bytes_written: self.event_bytes_written,
            dictionary_records_written: self.dictionary_writer.records_written(),
            dictionary_bytes_written: self.dictionary_writer.bytes_written(),
            event_capacity_reached: self.event_capacity_reached,
            incident_capacity_reached: self.incident_capacity_reached,
            dictionary_capacity_reached: self.dictionary_capacity_reached,
            observed_events: self.observed_events,
            observed_event_bytes: self.observed_event_bytes,
            event_rate_per_second: self.observed_rate(false),
            byte_rate_per_second: self.observed_rate(true),
            retained_window_ticks: {
                let (start, end) = self.retained_coverage();
                end.saturating_sub(start)
            },
            snapshot_skipped: self.snapshot.skipped(),
            snapshot_completed: self.snapshot.completed(),
            snapshot_failed: self.snapshot.failed(),
            provider_event_counts: self.provider_event_counts.clone(),
            provider_event_bytes: self.provider_event_bytes.clone(),
        });

        let summary = render_summary(&self.manifest, true);
        write_new_bytes(&self.directory.join(SUMMARY_FILE_NAME), summary.as_bytes())?;
        replace_manifest(&self.directory, &self.manifest)?;
        write_new_bytes(
            &self.directory.join(COMPLETE_MARKER_FILE_NAME),
            COMPLETE_MARKER,
        )?;
        sync_directory(&self.directory)?;
        Ok(self.directory.clone())
    }

    fn rotate_event_file(&mut self) -> Result<(), StoreError> {
        self.event_writer.flush()?;
        self.event_writer.get_ref().get_ref().sync_all()?;
        self.window.close_shard(ClosedShard {
            index: self.current_event_index,
            bytes: self.event_writer.bytes_written(),
            chunks: self.event_writer.chunks_written(),
            events: self.current_events_written,
            first_ticks: self.current_first_ticks,
            last_ticks: self.current_last_ticks,
            protected: self.current_protected,
        });
        let next_index = self
            .current_event_index
            .checked_add(1)
            .ok_or(StoreError::TooManyEventFiles)?;
        let next_writer = open_event_writer(
            &self.directory,
            next_index,
            SessionId::from_str(&self.manifest.session_id)
                .map_err(|error| StoreError::InvalidManifest(error.to_string()))?,
            self.manifest.session_generation,
            self.manifest.clock.frequency_hz,
        )?;
        self.current_event_index = next_index;
        self.event_bytes_written = self
            .event_bytes_written
            .saturating_add(EVENT_FILE_HEADER_BYTES as u64);
        self.manifest.event_files.push(event_file_name(next_index));
        replace_manifest(&self.directory, &self.manifest)?;
        self.event_writer = next_writer;
        self.current_events_written = 0;
        self.current_first_ticks = 0;
        self.current_last_ticks = 0;
        self.current_protected = false;
        Ok(())
    }

    fn evict_shards(&mut self, shards: Vec<ClosedShard>) -> Result<(), StoreError> {
        if shards.is_empty() {
            return Ok(());
        }
        for shard in shards {
            let file_name = event_file_name(shard.index);
            fs::remove_file(self.directory.join(&file_name))?;
            self.manifest.event_files.retain(|name| name != &file_name);
            self.event_bytes_written = self.event_bytes_written.saturating_sub(shard.bytes);
            self.event_chunks_written = self.event_chunks_written.saturating_sub(shard.chunks);
            self.events_written = self.events_written.saturating_sub(shard.events);
        }
        replace_manifest(&self.directory, &self.manifest)?;
        Ok(())
    }
}

impl Drop for SessionStore {
    fn drop(&mut self) {
        self.snapshot.shutdown();
    }
}

struct SnapshotJob {
    incident_id: u64,
    phase: String,
    source_directory: PathBuf,
    event_files: Vec<SnapshotSourceFile>,
    dictionary: SnapshotSourceFile,
    dictionary_file: String,
    summary: String,
    source_session_id: String,
    source_session_generation: u64,
    captured_monotonic_ticks: u64,
    coverage_start_ticks: u64,
    coverage_end_ticks: u64,
    retained_event_count: u64,
    retained_event_bytes: u64,
    event_rate_per_second: u64,
    byte_rate_per_second: u64,
}

struct SnapshotSourceFile {
    name: String,
    bytes: u64,
}

#[derive(Default)]
struct SnapshotWorkerState {
    skipped: AtomicU64,
    completed: AtomicU64,
    failed: AtomicU64,
    pending: AtomicUsize,
}

struct SnapshotWorker {
    sender: Option<Sender<SnapshotJob>>,
    join: Option<JoinHandle<()>>,
    state: Arc<SnapshotWorkerState>,
}

impl SnapshotWorker {
    fn spawn(snapshot_root: PathBuf, limits: SessionStoreLimits) -> Result<Self, StoreError> {
        let (sender, receiver) = crossbeam_channel::bounded(SNAPSHOT_QUEUE_DEPTH);
        let state = Arc::new(SnapshotWorkerState::default());
        let worker_state = Arc::clone(&state);
        let join = thread::Builder::new()
            .name("yumedisk-diagnostic-snapshot".to_string())
            .spawn(move || run_snapshot_worker(receiver, &snapshot_root, limits, &worker_state))
            .map_err(StoreError::Io)?;
        Ok(Self {
            sender: Some(sender),
            join: Some(join),
            state,
        })
    }

    fn submit(&self, job: SnapshotJob) -> bool {
        let Some(sender) = self.sender.as_ref() else {
            self.state.skipped.fetch_add(1, Ordering::Relaxed);
            return false;
        };
        self.state.pending.fetch_add(1, Ordering::AcqRel);
        match sender.try_send(job) {
            Ok(()) => true,
            Err(TrySendError::Full(_)) => {
                self.state.pending.fetch_sub(1, Ordering::AcqRel);
                self.state.skipped.fetch_add(1, Ordering::Relaxed);
                false
            }
            Err(TrySendError::Disconnected(_)) => {
                self.state.pending.fetch_sub(1, Ordering::AcqRel);
                self.state.failed.fetch_add(1, Ordering::Relaxed);
                false
            }
        }
    }

    fn pending(&self) -> usize {
        self.state.pending.load(Ordering::Acquire)
    }

    fn skipped(&self) -> u64 {
        self.state.skipped.load(Ordering::Relaxed)
    }

    fn failed(&self) -> u64 {
        self.state.failed.load(Ordering::Relaxed)
    }

    fn completed(&self) -> u64 {
        self.state.completed.load(Ordering::Relaxed)
    }

    fn shutdown(&mut self) {
        // Closing the sender lets the worker drain the bounded queue and exit. The queue depth is
        // small, so this joins within a bounded number of file copies; jobs that fail are counted
        // as failed snapshots instead of blocking the session close indefinitely.
        drop(self.sender.take());
        if let Some(join) = self.join.take() {
            let _ = join.join();
        }
    }
}

fn run_snapshot_worker(
    receiver: Receiver<SnapshotJob>,
    snapshot_root: &Path,
    limits: SessionStoreLimits,
    state: &SnapshotWorkerState,
) {
    while let Ok(job) = receiver.recv() {
        let _pending = PendingSnapshot(state);
        let destination = snapshot_directory(snapshot_root, job.incident_id, &job.phase);
        if destination.exists() {
            // Never overwrite or delete an earlier snapshot for the same incident and phase.
            state.failed.fetch_add(1, Ordering::Relaxed);
            continue;
        }
        let outcome = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
            write_snapshot(&destination, &job, limits.snapshot_max_bytes)
        }));
        match outcome {
            Ok(Ok(())) => {
                state.completed.fetch_add(1, Ordering::Relaxed);
                prune_snapshots(snapshot_root, &destination, limits);
            }
            Ok(Err(_)) | Err(_) => {
                let _ = fs::remove_dir_all(&destination);
                state.failed.fetch_add(1, Ordering::Relaxed);
            }
        }
    }
}

struct PendingSnapshot<'a>(&'a SnapshotWorkerState);

impl Drop for PendingSnapshot<'_> {
    fn drop(&mut self) {
        self.0.pending.fetch_sub(1, Ordering::AcqRel);
    }
}

fn snapshot_directory(root: &Path, incident_id: u64, phase: &str) -> PathBuf {
    root.join(format!(
        "{SNAPSHOT_DIRECTORY_PREFIX}{incident_id:016x}-{phase}"
    ))
}

fn write_snapshot(destination: &Path, job: &SnapshotJob, max_bytes: u64) -> Result<(), StoreError> {
    let Some(snapshot_root) = destination.parent() else {
        return Err(StoreError::InvalidSnapshot(
            "snapshot directory has no parent".to_string(),
        ));
    };
    fs::create_dir_all(snapshot_root)?;
    fs::create_dir(destination)?;

    let mut copied_bytes = 0u64;
    let mut truncated = false;
    let mut dictionary_copied = false;

    // The dictionary is small and required to decode every event file, so it is copied first.
    if copied_bytes.saturating_add(job.dictionary.bytes) > max_bytes {
        truncated = true;
    } else {
        copy_captured_file(
            &job.source_directory.join(&job.dictionary.name),
            &destination.join(&job.dictionary.name),
            job.dictionary.bytes,
        )?;
        copied_bytes = copied_bytes.saturating_add(job.dictionary.bytes);
        dictionary_copied = true;
    }

    // Newest shards carry the incident under investigation, so fill the byte budget from the
    // newest end of the retained window. Files that do not fit are skipped and the snapshot is
    // marked truncated instead of silently dropping the current shard.
    let mut copied_events = HashSet::new();
    for source in job.event_files.iter().rev() {
        if copied_bytes.saturating_add(source.bytes) > max_bytes {
            truncated = true;
            continue;
        }
        copy_captured_file(
            &job.source_directory.join(&source.name),
            &destination.join(&source.name),
            source.bytes,
        )?;
        copied_bytes = copied_bytes.saturating_add(source.bytes);
        copied_events.insert(source.name.clone());
    }

    let mut files = Vec::with_capacity(copied_events.len() + 1);
    for source in &job.event_files {
        if copied_events.contains(&source.name) {
            files.push(SnapshotFile {
                name: source.name.clone(),
                bytes: source.bytes,
            });
        }
    }
    if dictionary_copied {
        files.push(SnapshotFile {
            name: job.dictionary.name.clone(),
            bytes: job.dictionary.bytes,
        });
    }

    let snapshot_manifest = SnapshotManifest {
        recorder: "yddr".to_string(),
        source_session_id: job.source_session_id.clone(),
        source_session_generation: job.source_session_generation,
        incident_id: job.incident_id,
        phase: job.phase.clone(),
        captured_monotonic_ticks: job.captured_monotonic_ticks,
        coverage_start_ticks: job.coverage_start_ticks,
        coverage_end_ticks: job.coverage_end_ticks,
        retained_event_count: job.retained_event_count,
        retained_event_bytes: job.retained_event_bytes,
        event_rate_per_second: job.event_rate_per_second,
        byte_rate_per_second: job.byte_rate_per_second,
        files,
        dictionary_file: if dictionary_copied {
            job.dictionary_file.clone()
        } else {
            String::new()
        },
        complete: true,
    };
    let mut manifest_value = serde_json::to_value(&snapshot_manifest)?;
    manifest_value["truncated"] = serde_json::Value::Bool(truncated);
    let manifest_bytes = serde_json::to_vec_pretty(&manifest_value)?;
    write_new_bytes(&destination.join("snapshot-manifest.json"), &manifest_bytes)?;
    write_new_bytes(&destination.join("summary.txt"), job.summary.as_bytes())?;
    write_new_bytes(
        &destination.join(COMPLETE_MARKER_FILE_NAME),
        COMPLETE_MARKER,
    )?;
    sync_directory(destination)?;
    Ok(())
}

fn copy_captured_file(source: &Path, destination: &Path, bytes: u64) -> Result<(), StoreError> {
    let reader = File::open(source)?;
    let mut limited = reader.take(bytes);
    let mut writer = OpenOptions::new()
        .write(true)
        .create_new(true)
        .open(destination)?;
    let copied = std::io::copy(&mut limited, &mut writer)?;
    if copied != bytes {
        return Err(StoreError::InvalidSnapshot(format!(
            "{} contained {copied} of {bytes} captured bytes",
            source.display()
        )));
    }
    writer.flush()?;
    writer.sync_all()?;
    Ok(())
}

fn prune_snapshots(snapshot_root: &Path, keep: &Path, limits: SessionStoreLimits) {
    let Ok(entries) = fs::read_dir(snapshot_root) else {
        return;
    };
    let mut directories = Vec::new();
    for entry in entries.flatten() {
        let Ok(file_type) = entry.file_type() else {
            continue;
        };
        if !file_type.is_dir() {
            continue;
        }
        let name = entry.file_name().to_string_lossy().into_owned();
        if !name.starts_with(SNAPSHOT_DIRECTORY_PREFIX) {
            continue;
        }
        let modified = entry
            .metadata()
            .ok()
            .and_then(|metadata| metadata.modified().ok())
            .unwrap_or(UNIX_EPOCH);
        let bytes = directory_bytes(&entry.path()).unwrap_or(0);
        directories.push(SnapshotDirectory {
            path: entry.path(),
            modified,
            name,
            bytes,
        });
    }
    directories.sort_by(|left, right| {
        left.modified
            .cmp(&right.modified)
            .then_with(|| left.name.cmp(&right.name))
    });
    let mut count = directories.len() as u64;
    let mut total_bytes: u64 = directories.iter().map(|directory| directory.bytes).sum();
    for directory in &directories {
        if count <= limits.snapshot_max_count && total_bytes <= limits.snapshot_total_max_bytes {
            break;
        }
        if directory.path == keep {
            continue;
        }
        if fs::remove_dir_all(&directory.path).is_ok() {
            count = count.saturating_sub(1);
            total_bytes = total_bytes.saturating_sub(directory.bytes);
        }
    }
}

struct SnapshotDirectory {
    path: PathBuf,
    modified: std::time::SystemTime,
    name: String,
    bytes: u64,
}

fn directory_bytes(directory: &Path) -> std::io::Result<u64> {
    let mut total = 0u64;
    for entry in fs::read_dir(directory)? {
        let entry = entry?;
        let metadata = entry.metadata()?;
        let bytes = if metadata.is_dir() {
            directory_bytes(&entry.path())?
        } else {
            metadata.len()
        };
        total = total.saturating_add(bytes);
    }
    Ok(total)
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum StoreWriteMode {
    Normal,
    IncidentReserve,
    ProtectedIncidentReserve,
    FinalReserve,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum StoreWriteOutcome {
    Written,
    CapacityReached,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct SessionFinalization {
    pub providers: Vec<ManifestProviderStatus>,
    pub recorder: RecorderStatistics,
}

#[derive(Debug, PartialEq, Eq)]
pub struct SessionReadback {
    pub manifest: SessionManifest,
    pub event_files: Vec<EventFileReadback>,
    pub dictionary: DictionaryFileReadback,
    pub actual_statistics: SessionStatistics,
    pub summary: Option<String>,
    pub complete: bool,
}

pub fn read_session(directory: &Path) -> Result<SessionReadback, StoreError> {
    let manifest_file = File::open(directory.join(MANIFEST_FILE_NAME))?;
    let manifest: SessionManifest = serde_json::from_reader(BufReader::new(manifest_file))?;
    validate_manifest(&manifest)?;
    let manifest_session_id = SessionId::from_str(&manifest.session_id)
        .map_err(|error| StoreError::InvalidManifest(error.to_string()))?;
    if manifest_session_id.as_u128() == 0 {
        return Err(StoreError::InvalidSessionId);
    }

    let mut event_files = Vec::with_capacity(manifest.event_files.len());
    let mut event_bytes_written = 0u64;
    let mut event_file_names = HashSet::with_capacity(manifest.event_files.len());
    for file_name in &manifest.event_files {
        if !valid_event_file_name(file_name) || !event_file_names.insert(file_name) {
            return Err(StoreError::InvalidManifest(format!(
                "invalid or duplicate event file name: {file_name}"
            )));
        }
        let event_path = directory.join(file_name);
        event_bytes_written = event_bytes_written.saturating_add(fs::metadata(&event_path)?.len());
        let event_file = File::open(event_path)?;
        let event_file = read_event_file(BufReader::new(event_file))?;
        validate_event_header(&manifest, manifest_session_id, &event_file)?;
        event_files.push(event_file);
    }

    if manifest.dictionary_file != DICTIONARY_FILE_NAME {
        return Err(StoreError::InvalidManifest(
            "dictionary_file must be dictionary.bin".to_string(),
        ));
    }
    let dictionary_file = File::open(directory.join(DICTIONARY_FILE_NAME))?;
    let dictionary = read_dictionary_file(BufReader::new(dictionary_file))?;
    if dictionary.header.session_id != manifest_session_id
        || dictionary.header.session_generation != manifest.session_generation
    {
        return Err(StoreError::InvalidManifest(
            "dictionary file session identity does not match manifest".to_string(),
        ));
    }

    let complete = read_complete_marker(directory)?;
    if complete
        && (manifest.state != ManifestSessionState::Complete || manifest.statistics.is_none())
    {
        return Err(StoreError::InvalidManifest(
            "complete session must have complete manifest state and statistics".to_string(),
        ));
    }
    let summary = match fs::read_to_string(directory.join(SUMMARY_FILE_NAME)) {
        Ok(summary) => Some(summary),
        Err(error) if error.kind() == std::io::ErrorKind::NotFound => None,
        Err(error) => return Err(StoreError::Io(error)),
    };
    let manifest_statistics = manifest.statistics.clone();
    let actual_statistics = SessionStatistics {
        recorder: manifest_statistics
            .as_ref()
            .map(|statistics| statistics.recorder.clone())
            .unwrap_or_default(),
        events_written: event_files
            .iter()
            .map(|file| file.events.len() as u64)
            .sum(),
        event_chunks_written: event_files.iter().map(|file| file.chunks_read).sum(),
        event_bytes_written,
        dictionary_records_written: dictionary.records.len() as u64,
        dictionary_bytes_written: fs::metadata(directory.join(DICTIONARY_FILE_NAME))?.len(),
        event_capacity_reached: manifest_statistics
            .as_ref()
            .is_some_and(|statistics| statistics.event_capacity_reached),
        incident_capacity_reached: manifest_statistics
            .as_ref()
            .is_some_and(|statistics| statistics.incident_capacity_reached),
        dictionary_capacity_reached: manifest_statistics
            .as_ref()
            .is_some_and(|statistics| statistics.dictionary_capacity_reached),
        observed_events: manifest_statistics
            .as_ref()
            .map_or(0, |statistics| statistics.observed_events),
        observed_event_bytes: manifest_statistics
            .as_ref()
            .map_or(0, |statistics| statistics.observed_event_bytes),
        event_rate_per_second: manifest_statistics
            .as_ref()
            .map_or(0, |statistics| statistics.event_rate_per_second),
        byte_rate_per_second: manifest_statistics
            .as_ref()
            .map_or(0, |statistics| statistics.byte_rate_per_second),
        retained_window_ticks: manifest_statistics
            .as_ref()
            .map_or(0, |statistics| statistics.retained_window_ticks),
        snapshot_skipped: manifest_statistics
            .as_ref()
            .map_or(0, |statistics| statistics.snapshot_skipped),
        snapshot_completed: manifest_statistics
            .as_ref()
            .map_or(0, |statistics| statistics.snapshot_completed),
        snapshot_failed: manifest_statistics
            .as_ref()
            .map_or(0, |statistics| statistics.snapshot_failed),
        provider_event_counts: manifest_statistics
            .as_ref()
            .map_or_else(Default::default, |statistics| {
                statistics.provider_event_counts.clone()
            }),
        provider_event_bytes: manifest_statistics
            .as_ref()
            .map_or_else(Default::default, |statistics| {
                statistics.provider_event_bytes.clone()
            }),
    };
    if complete {
        let expected = manifest_statistics
            .as_ref()
            .expect("validated final statistics");
        if expected != &actual_statistics
            || event_files.iter().any(|file| file.truncated_tail)
            || dictionary.truncated_tail
        {
            return Err(StoreError::InvalidManifest(
                "complete session statistics do not match recovered files".to_string(),
            ));
        }
        let expected_summary = render_summary(&manifest, true);
        if summary.as_deref() != Some(expected_summary.as_str()) {
            return Err(StoreError::InvalidManifest(
                "complete session summary is missing or does not match its manifest".to_string(),
            ));
        }
    }

    Ok(SessionReadback {
        manifest,
        event_files,
        dictionary,
        actual_statistics,
        summary,
        complete,
    })
}

pub fn generate_session_summary(directory: &Path) -> Result<String, StoreError> {
    let readback = read_session(directory)?;
    let mut manifest = readback.manifest;
    if manifest.statistics.is_none() {
        manifest.statistics = Some(readback.actual_statistics);
    }
    Ok(render_summary(&manifest, readback.complete))
}

#[derive(Debug, Error)]
pub enum StoreError {
    #[error("YDDR session store I/O failed: {0}")]
    Io(#[from] std::io::Error),
    #[error("YDDR event file failed: {0}")]
    EventFile(#[from] EventFileError),
    #[error("YDDR dictionary file failed: {0}")]
    Dictionary(#[from] DictionaryCodecError),
    #[error("YDDR manifest JSON failed: {0}")]
    Json(#[from] serde_json::Error),
    #[error("invalid YDDR session directory name")]
    InvalidDirectoryName,
    #[error("invalid YDDR component name")]
    InvalidComponent,
    #[error("YDDR session generation must be non-zero")]
    InvalidSessionGeneration,
    #[error("YDDR session id must be non-zero")]
    InvalidSessionId,
    #[error("YDDR clock frequency must be non-zero")]
    InvalidClockFrequency,
    #[error("YDDR window duration must be non-zero and fit u64 milliseconds")]
    InvalidWindowDuration,
    #[error("YDDR snapshot is invalid: {0}")]
    InvalidSnapshot(String),
    #[error("invalid YDDR store limits: {0}")]
    InvalidLimits(String),
    #[error("YDDR event file index space is exhausted")]
    TooManyEventFiles,
    #[error("invalid YDDR manifest: {0}")]
    InvalidManifest(String),
}

fn open_event_writer(
    directory: &Path,
    index: u32,
    session_id: SessionId,
    session_generation: u64,
    clock_frequency_hz: u64,
) -> Result<EventFileWriter<BufWriter<File>>, StoreError> {
    let file = OpenOptions::new()
        .write(true)
        .create_new(true)
        .open(directory.join(event_file_name(index)))?;
    let header = EventFileHeader::new(session_id, session_generation, clock_frequency_hz);
    let mut writer = EventFileWriter::new(BufWriter::new(file), header)?;
    writer.flush()?;
    writer.get_ref().get_ref().sync_all()?;
    Ok(writer)
}

fn validate_event_header(
    manifest: &SessionManifest,
    session_id: SessionId,
    event_file: &EventFileReadback,
) -> Result<(), StoreError> {
    if event_file.header.session_id != session_id {
        return Err(StoreError::InvalidManifest(
            "event file session id does not match manifest".to_string(),
        ));
    }
    if event_file.header.session_generation != manifest.session_generation {
        return Err(StoreError::InvalidManifest(
            "event file generation does not match manifest".to_string(),
        ));
    }
    if event_file.header.clock_frequency_hz != manifest.clock.frequency_hz {
        return Err(StoreError::InvalidManifest(
            "event file clock frequency does not match manifest".to_string(),
        ));
    }
    Ok(())
}

fn validate_manifest(manifest: &SessionManifest) -> Result<(), StoreError> {
    if manifest.recorder != "yddr" {
        return Err(StoreError::InvalidManifest(
            "recorder must be yddr".to_string(),
        ));
    }
    if manifest.event_schema_major != EVENT_SCHEMA_MAJOR
        || manifest.event_schema_minor > EVENT_SCHEMA_MINOR
    {
        return Err(StoreError::InvalidManifest(format!(
            "unsupported event schema {}.{}",
            manifest.event_schema_major, manifest.event_schema_minor
        )));
    }
    validate_component(&manifest.component)?;
    manifest
        .limits
        .validate()
        .map_err(StoreError::InvalidLimits)?;
    if manifest.session_generation == 0 {
        return Err(StoreError::InvalidSessionGeneration);
    }
    if manifest.clock.frequency_hz == 0 {
        return Err(StoreError::InvalidClockFrequency);
    }
    if manifest.event_files.is_empty() {
        return Err(StoreError::InvalidManifest(
            "event_files must not be empty".to_string(),
        ));
    }
    Ok(())
}

fn write_new_json(path: &Path, manifest: &SessionManifest) -> Result<(), StoreError> {
    let file = OpenOptions::new().write(true).create_new(true).open(path)?;
    let mut writer = BufWriter::new(file);
    serde_json::to_writer_pretty(&mut writer, manifest)?;
    writer.write_all(b"\n")?;
    writer.flush()?;
    writer.get_ref().sync_all()?;
    Ok(())
}

fn replace_manifest(directory: &Path, manifest: &SessionManifest) -> Result<(), StoreError> {
    let temporary = directory.join(MANIFEST_TEMP_FILE_NAME);
    write_new_json(&temporary, manifest)?;
    replace_file(&temporary, &directory.join(MANIFEST_FILE_NAME))?;
    Ok(())
}

fn write_new_bytes(path: &Path, bytes: &[u8]) -> Result<(), StoreError> {
    let mut file = OpenOptions::new().write(true).create_new(true).open(path)?;
    file.write_all(bytes)?;
    file.flush()?;
    file.sync_all()?;
    Ok(())
}

fn read_complete_marker(directory: &Path) -> Result<bool, StoreError> {
    match fs::read(directory.join(COMPLETE_MARKER_FILE_NAME)) {
        Ok(bytes) if bytes == COMPLETE_MARKER => Ok(true),
        Ok(_) => Err(StoreError::InvalidManifest(
            "invalid complete.marker contents".to_string(),
        )),
        Err(error) if error.kind() == std::io::ErrorKind::NotFound => Ok(false),
        Err(error) => Err(StoreError::Io(error)),
    }
}

fn event_file_name(index: u32) -> String {
    format!("events-{index:04}.bin")
}

fn valid_event_file_name(value: &str) -> bool {
    value
        .strip_prefix("events-")
        .and_then(|value| value.strip_suffix(".bin"))
        .is_some_and(|index| !index.is_empty() && index.bytes().all(|byte| byte.is_ascii_digit()))
}

fn validate_directory_name(value: &str) -> Result<(), StoreError> {
    if value.is_empty()
        || value.len() > MAX_DIRECTORY_NAME_BYTES
        || !value
            .bytes()
            .all(|byte| byte.is_ascii_alphanumeric() || matches!(byte, b'-' | b'_'))
    {
        return Err(StoreError::InvalidDirectoryName);
    }
    Ok(())
}

fn validate_component(value: &str) -> Result<(), StoreError> {
    if value.is_empty()
        || value.len() > 64
        || !value
            .bytes()
            .all(|byte| byte.is_ascii_alphanumeric() || matches!(byte, b'-' | b'_'))
    {
        return Err(StoreError::InvalidComponent);
    }
    Ok(())
}

#[cfg(windows)]
fn replace_file(source: &Path, destination: &Path) -> Result<(), StoreError> {
    use std::os::windows::ffi::OsStrExt;

    const MOVEFILE_REPLACE_EXISTING: u32 = 0x1;
    const MOVEFILE_WRITE_THROUGH: u32 = 0x8;
    let source: Vec<u16> = source
        .as_os_str()
        .encode_wide()
        .chain(std::iter::once(0))
        .collect();
    let destination: Vec<u16> = destination
        .as_os_str()
        .encode_wide()
        .chain(std::iter::once(0))
        .collect();
    // SAFETY: both UTF-16 paths are NUL-terminated and remain alive for the duration of the call.
    let replaced = unsafe {
        MoveFileExW(
            source.as_ptr(),
            destination.as_ptr(),
            MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH,
        )
    };
    if replaced == 0 {
        return Err(StoreError::Io(std::io::Error::last_os_error()));
    }
    Ok(())
}

#[cfg(not(windows))]
fn replace_file(source: &Path, destination: &Path) -> Result<(), StoreError> {
    fs::rename(source, destination)?;
    Ok(())
}

#[cfg(windows)]
fn sync_directory(_directory: &Path) -> Result<(), StoreError> {
    Ok(())
}

#[cfg(not(windows))]
fn sync_directory(directory: &Path) -> Result<(), StoreError> {
    File::open(directory)?.sync_all()?;
    Ok(())
}

#[cfg(windows)]
#[link(name = "Kernel32")]
unsafe extern "system" {
    fn MoveFileExW(existing_file_name: *const u16, new_file_name: *const u16, flags: u32) -> i32;
}

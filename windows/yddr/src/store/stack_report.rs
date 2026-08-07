use std::collections::HashMap;

use thiserror::Error;

use super::SessionReadback;
use crate::DictionaryRecord;
use crate::EventRecord;
use crate::ModuleDictionaryValue;
use crate::ProcessEvent;
use crate::ProcessEventCodecError;
use crate::ProcessModuleEvent;
use crate::WinApiEventCodecError;
use crate::decode_process_event;
use crate::decode_winapi_event;
use crate::dictionary_kind;
use crate::winapi_event_kind;

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct StackReport {
    pub modules: Vec<StackModuleIdentity>,
    pub module_intervals: Vec<StackModuleInterval>,
    pub event_stacks: Vec<ResolvedEventStack>,
    pub issues: Vec<StackReportIssue>,
}

impl StackReport {
    pub fn from_session(readback: &SessionReadback) -> Result<Self, StackReportError> {
        Self::from_session_with_resolver(readback, &NoSymbolResolver)
    }

    pub fn from_session_with_resolver(
        readback: &SessionReadback,
        resolver: &dyn OfflineSymbolResolver,
    ) -> Result<Self, StackReportError> {
        build_report(
            readback
                .event_files
                .iter()
                .flat_map(|file| file.events.iter()),
            &readback.dictionary.records,
            resolver,
        )
    }

    pub fn module(&self, module_id: u64) -> Option<&StackModuleIdentity> {
        self.modules
            .iter()
            .find(|module| module.module_id == module_id)
    }
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct StackModuleIdentity {
    pub module_id: u64,
    pub flags: u32,
    pub image_base: u64,
    pub image_size: u64,
    pub image_name: Option<String>,
    pub pdb_name: Option<String>,
    pub path_hash: [u8; 32],
    pub build_id: [u8; 32],
    pub pdb_guid: [u8; 16],
    pub pdb_age: u32,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct StackModuleInterval {
    pub module_id: Option<u64>,
    pub base_address: u64,
    pub image_size: u64,
    pub flags: u32,
    pub observed_by_winapi: bool,
    pub identity_observed_at_ticks: Option<u64>,
    pub identity_observed_sequence: Option<u64>,
    pub loaded_at_ticks: u64,
    pub loaded_sequence: u64,
    pub unloaded_at_ticks: Option<u64>,
    pub unloaded_sequence: Option<u64>,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct ResolvedEventStack {
    pub event_sequence: u64,
    pub monotonic_ticks: u64,
    pub provider_id: u16,
    pub event_kind: u16,
    pub stack_id: u64,
    pub frames: Vec<ResolvedStackFrame>,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct ResolvedStackFrame {
    pub raw_address: u64,
    pub module_id: Option<u64>,
    pub module_base_address: Option<u64>,
    pub relative_virtual_address: Option<u64>,
    pub symbol: Option<ResolvedSymbol>,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct ResolvedSymbol {
    pub function: String,
    pub displacement: u64,
    pub source_file: Option<String>,
    pub source_line: Option<u32>,
}

pub struct SymbolRequest<'a> {
    pub module: &'a StackModuleIdentity,
    pub loaded_base_address: u64,
    pub raw_address: u64,
    pub relative_virtual_address: u64,
}

pub trait OfflineSymbolResolver: Send + Sync {
    fn resolve(&self, request: &SymbolRequest<'_>) -> Option<ResolvedSymbol>;
}

#[derive(Debug, Default, Clone, Copy)]
pub struct NoSymbolResolver;

impl OfflineSymbolResolver for NoSymbolResolver {
    fn resolve(&self, _request: &SymbolRequest<'_>) -> Option<ResolvedSymbol> {
        None
    }
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum StackReportIssue {
    MissingPublicString {
        module_id: u64,
        string_id: u64,
        field: &'static str,
    },
    MissingModuleDictionary {
        event_sequence: u64,
        module_id: u64,
    },
    ModuleMetadataMismatch {
        event_sequence: u64,
        module_id: u64,
    },
    ImplicitModuleReplacement {
        event_sequence: u64,
        previous_module_id: Option<u64>,
        replacement_module_id: u64,
        base_address: u64,
    },
    UnexpectedModuleUnload {
        event_sequence: u64,
        module_id: u64,
        active_module_id: Option<u64>,
        base_address: u64,
    },
    MissingStackDictionary {
        event_sequence: u64,
        stack_id: u64,
    },
    InvalidNativeModuleEvent {
        event_sequence: u64,
        event_kind: u16,
    },
}

#[derive(Debug, Error)]
pub enum StackReportError {
    #[error("YDDR dictionary id {id} is reused by kinds {first_kind} and {second_kind}")]
    DuplicateDictionaryId {
        id: u64,
        first_kind: u16,
        second_kind: u16,
    },
    #[error("cannot decode YDDR process event at sequence {sequence}: {source}")]
    ProcessEvent {
        sequence: u64,
        #[source]
        source: ProcessEventCodecError,
    },
    #[error("cannot decode YDDR WinAPI module event at sequence {sequence}: {source}")]
    WinApiEvent {
        sequence: u64,
        #[source]
        source: WinApiEventCodecError,
    },
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, PartialOrd, Ord)]
struct EventKey {
    ticks: u64,
    sequence: u64,
}

fn build_report<'a>(
    events: impl Iterator<Item = &'a EventRecord>,
    dictionaries: &[DictionaryRecord],
    resolver: &dyn OfflineSymbolResolver,
) -> Result<StackReport, StackReportError> {
    let mut dictionary_kinds = HashMap::new();
    let mut public_strings = HashMap::new();
    let mut stacks = HashMap::new();
    let mut module_values = HashMap::new();
    for dictionary in dictionaries {
        if let Some(first_kind) = dictionary_kinds.insert(dictionary.id(), dictionary.kind()) {
            return Err(StackReportError::DuplicateDictionaryId {
                id: dictionary.id(),
                first_kind,
                second_kind: dictionary.kind(),
            });
        }
        match dictionary.kind() {
            dictionary_kind::PUBLIC_STRING => {
                if let Some(value) = dictionary.public_string_value() {
                    public_strings.insert(dictionary.id(), value.to_string());
                }
            }
            dictionary_kind::STACK => {
                if let Some(frames) = dictionary.stack_frames() {
                    stacks.insert(dictionary.id(), frames);
                }
            }
            dictionary_kind::MODULE => {
                if let Some(value) = dictionary.module_value() {
                    module_values.insert(dictionary.id(), value);
                }
            }
            _ => {}
        }
    }

    let mut issues = Vec::new();
    let mut modules: Vec<_> = module_values
        .iter()
        .map(|(module_id, value)| module_identity(*module_id, *value, &public_strings, &mut issues))
        .collect();
    modules.sort_by_key(|module| module.module_id);
    let modules_by_id: HashMap<_, _> = modules
        .iter()
        .map(|module| (module.module_id, module))
        .collect();

    let mut ordered_events: Vec<_> = events.collect();
    ordered_events.sort_by_key(|event| event_key(event));
    let mut module_intervals = Vec::new();
    let mut active_by_base: HashMap<u64, usize> = HashMap::new();
    for event in &ordered_events {
        let decoded =
            decode_process_event(event).map_err(|source| StackReportError::ProcessEvent {
                sequence: event.header.sequence,
                source,
            })?;
        match decoded {
            Some(ProcessEvent::ModuleLoad(module)) => record_module_load(
                event,
                module,
                &module_values,
                &mut active_by_base,
                &mut module_intervals,
                &mut issues,
            ),
            Some(ProcessEvent::ModuleUnload(module)) => record_module_unload(
                event,
                module,
                &mut active_by_base,
                &mut module_intervals,
                &mut issues,
            ),
            _ => {}
        }
        if matches!(
            event.header.event_kind,
            winapi_event_kind::MODULE_LOAD | winapi_event_kind::MODULE_UNLOAD
        ) {
            let decoded =
                decode_winapi_event(event).map_err(|source| StackReportError::WinApiEvent {
                    sequence: event.header.sequence,
                    source,
                })?;
            if let Some(native) = decoded {
                match event.header.event_kind {
                    winapi_event_kind::MODULE_LOAD => record_native_module_load(
                        event,
                        native.object,
                        native.auxiliary,
                        &mut active_by_base,
                        &mut module_intervals,
                        &mut issues,
                    ),
                    winapi_event_kind::MODULE_UNLOAD => record_native_module_unload(
                        event,
                        native.object,
                        &mut active_by_base,
                        &mut module_intervals,
                        &mut issues,
                    ),
                    _ => unreachable!("filtered WinAPI module event kind"),
                }
            }
        }
    }

    let mut event_stacks = Vec::new();
    for event in ordered_events {
        let stack_id = event.header.stack_id;
        if stack_id == 0 {
            continue;
        }
        let Some(raw_frames) = stacks.get(&stack_id) else {
            issues.push(StackReportIssue::MissingStackDictionary {
                event_sequence: event.header.sequence,
                stack_id,
            });
            event_stacks.push(ResolvedEventStack {
                event_sequence: event.header.sequence,
                monotonic_ticks: event.header.monotonic_ticks,
                provider_id: event.header.provider_id,
                event_kind: event.header.event_kind,
                stack_id,
                frames: Vec::new(),
            });
            continue;
        };
        let key = event_key(event);
        let frames = raw_frames
            .iter()
            .map(|raw_address| {
                resolve_frame(
                    *raw_address,
                    key,
                    &module_intervals,
                    &modules_by_id,
                    resolver,
                )
            })
            .collect();
        event_stacks.push(ResolvedEventStack {
            event_sequence: event.header.sequence,
            monotonic_ticks: event.header.monotonic_ticks,
            provider_id: event.header.provider_id,
            event_kind: event.header.event_kind,
            stack_id,
            frames,
        });
    }

    Ok(StackReport {
        modules,
        module_intervals,
        event_stacks,
        issues,
    })
}

fn module_identity(
    module_id: u64,
    value: ModuleDictionaryValue,
    strings: &HashMap<u64, String>,
    issues: &mut Vec<StackReportIssue>,
) -> StackModuleIdentity {
    StackModuleIdentity {
        module_id,
        flags: value.flags,
        image_base: value.base_address,
        image_size: value.image_size,
        image_name: resolve_public_string(
            module_id,
            value.image_name_id,
            "image_name",
            strings,
            issues,
        ),
        pdb_name: resolve_public_string(module_id, value.pdb_name_id, "pdb_name", strings, issues),
        path_hash: value.path_hash,
        build_id: value.build_id,
        pdb_guid: value.pdb_guid,
        pdb_age: value.pdb_age,
    }
}

fn resolve_public_string(
    module_id: u64,
    string_id: u64,
    field: &'static str,
    strings: &HashMap<u64, String>,
    issues: &mut Vec<StackReportIssue>,
) -> Option<String> {
    if string_id == 0 {
        return None;
    }
    let value = strings.get(&string_id).cloned();
    if value.is_none() {
        issues.push(StackReportIssue::MissingPublicString {
            module_id,
            string_id,
            field,
        });
    }
    value
}

fn record_module_load(
    event: &EventRecord,
    module: ProcessModuleEvent,
    module_values: &HashMap<u64, ModuleDictionaryValue>,
    active_by_base: &mut HashMap<u64, usize>,
    intervals: &mut Vec<StackModuleInterval>,
    issues: &mut Vec<StackReportIssue>,
) {
    let key = event_key(event);
    if let Some(active_index) = active_by_base.get(&module.base_address).copied() {
        let active = &mut intervals[active_index];
        if active.module_id == Some(module.module_id) || active.module_id.is_none() {
            active.module_id = Some(module.module_id);
            active.image_size = module.image_size;
            active.flags = module.flags;
            active.identity_observed_at_ticks = Some(key.ticks);
            active.identity_observed_sequence = Some(key.sequence);
            validate_module_dictionary(event, module, module_values, issues);
            return;
        }
    }
    if let Some(previous_index) = active_by_base.remove(&module.base_address) {
        let previous = &mut intervals[previous_index];
        previous.unloaded_at_ticks = Some(key.ticks);
        previous.unloaded_sequence = Some(key.sequence);
        issues.push(StackReportIssue::ImplicitModuleReplacement {
            event_sequence: key.sequence,
            previous_module_id: previous.module_id,
            replacement_module_id: module.module_id,
            base_address: module.base_address,
        });
    }
    validate_module_dictionary(event, module, module_values, issues);
    let index = intervals.len();
    intervals.push(StackModuleInterval {
        module_id: Some(module.module_id),
        base_address: module.base_address,
        image_size: module.image_size,
        flags: module.flags,
        observed_by_winapi: false,
        identity_observed_at_ticks: Some(key.ticks),
        identity_observed_sequence: Some(key.sequence),
        loaded_at_ticks: key.ticks,
        loaded_sequence: key.sequence,
        unloaded_at_ticks: None,
        unloaded_sequence: None,
    });
    active_by_base.insert(module.base_address, index);
}

fn validate_module_dictionary(
    event: &EventRecord,
    module: ProcessModuleEvent,
    module_values: &HashMap<u64, ModuleDictionaryValue>,
    issues: &mut Vec<StackReportIssue>,
) {
    match module_values.get(&module.module_id) {
        None => issues.push(StackReportIssue::MissingModuleDictionary {
            event_sequence: event.header.sequence,
            module_id: module.module_id,
        }),
        Some(value)
            if value.base_address != module.base_address
                || value.image_size != module.image_size =>
        {
            issues.push(StackReportIssue::ModuleMetadataMismatch {
                event_sequence: event.header.sequence,
                module_id: module.module_id,
            });
        }
        Some(_) => {}
    }
}

fn record_module_unload(
    event: &EventRecord,
    module: ProcessModuleEvent,
    active_by_base: &mut HashMap<u64, usize>,
    intervals: &mut [StackModuleInterval],
    issues: &mut Vec<StackReportIssue>,
) {
    let key = event_key(event);
    let Some(index) = active_by_base.remove(&module.base_address) else {
        if let Some(previous) = intervals.iter_mut().rev().find(|interval| {
            interval.base_address == module.base_address
                && interval.unloaded_at_ticks.is_some()
                && (interval.module_id.is_none() || interval.module_id == Some(module.module_id))
        }) {
            previous.module_id = Some(module.module_id);
            previous.flags = module.flags;
            previous.identity_observed_at_ticks = Some(key.ticks);
            previous.identity_observed_sequence = Some(key.sequence);
            return;
        }
        issues.push(StackReportIssue::UnexpectedModuleUnload {
            event_sequence: key.sequence,
            module_id: module.module_id,
            active_module_id: None,
            base_address: module.base_address,
        });
        return;
    };
    let active = &mut intervals[index];
    if active.module_id.is_some() && active.module_id != Some(module.module_id) {
        issues.push(StackReportIssue::UnexpectedModuleUnload {
            event_sequence: key.sequence,
            module_id: module.module_id,
            active_module_id: active.module_id,
            base_address: module.base_address,
        });
    }
    active.module_id = Some(module.module_id);
    active.flags = module.flags;
    active.identity_observed_at_ticks = Some(key.ticks);
    active.identity_observed_sequence = Some(key.sequence);
    active.unloaded_at_ticks = Some(key.ticks);
    active.unloaded_sequence = Some(key.sequence);
}

fn record_native_module_load(
    event: &EventRecord,
    base_address: u64,
    image_size: u64,
    active_by_base: &mut HashMap<u64, usize>,
    intervals: &mut Vec<StackModuleInterval>,
    issues: &mut Vec<StackReportIssue>,
) {
    if base_address == 0 {
        issues.push(StackReportIssue::InvalidNativeModuleEvent {
            event_sequence: event.header.sequence,
            event_kind: event.header.event_kind,
        });
        return;
    }
    if let Some(index) = active_by_base.get(&base_address).copied() {
        let active = &mut intervals[index];
        active.observed_by_winapi = true;
        if image_size != 0 {
            active.image_size = image_size;
        }
        return;
    }
    let key = event_key(event);
    let index = intervals.len();
    intervals.push(StackModuleInterval {
        module_id: None,
        base_address,
        image_size,
        flags: 0,
        observed_by_winapi: true,
        identity_observed_at_ticks: None,
        identity_observed_sequence: None,
        loaded_at_ticks: key.ticks,
        loaded_sequence: key.sequence,
        unloaded_at_ticks: None,
        unloaded_sequence: None,
    });
    active_by_base.insert(base_address, index);
}

fn record_native_module_unload(
    event: &EventRecord,
    base_address: u64,
    active_by_base: &mut HashMap<u64, usize>,
    intervals: &mut [StackModuleInterval],
    issues: &mut Vec<StackReportIssue>,
) {
    let key = event_key(event);
    let Some(index) = active_by_base.remove(&base_address) else {
        issues.push(StackReportIssue::InvalidNativeModuleEvent {
            event_sequence: key.sequence,
            event_kind: event.header.event_kind,
        });
        return;
    };
    let active = &mut intervals[index];
    active.observed_by_winapi = true;
    active.unloaded_at_ticks = Some(key.ticks);
    active.unloaded_sequence = Some(key.sequence);
}

fn resolve_frame(
    raw_address: u64,
    key: EventKey,
    intervals: &[StackModuleInterval],
    modules: &HashMap<u64, &StackModuleIdentity>,
    resolver: &dyn OfflineSymbolResolver,
) -> ResolvedStackFrame {
    let interval = intervals
        .iter()
        .filter(|interval| interval_contains(interval, raw_address, key))
        .max_by_key(|interval| (interval.loaded_at_ticks, interval.loaded_sequence));
    let Some(interval) = interval else {
        return ResolvedStackFrame {
            raw_address,
            module_id: None,
            module_base_address: None,
            relative_virtual_address: None,
            symbol: None,
        };
    };
    let relative_virtual_address = raw_address - interval.base_address;
    let symbol = interval.module_id.and_then(|module_id| {
        modules.get(&module_id).and_then(|module| {
            resolver.resolve(&SymbolRequest {
                module,
                loaded_base_address: interval.base_address,
                raw_address,
                relative_virtual_address,
            })
        })
    });
    ResolvedStackFrame {
        raw_address,
        module_id: interval.module_id,
        module_base_address: Some(interval.base_address),
        relative_virtual_address: Some(relative_virtual_address),
        symbol,
    }
}

fn interval_contains(interval: &StackModuleInterval, address: u64, key: EventKey) -> bool {
    let loaded = EventKey {
        ticks: interval.loaded_at_ticks,
        sequence: interval.loaded_sequence,
    };
    let unloaded = interval
        .unloaded_at_ticks
        .zip(interval.unloaded_sequence)
        .map(|(ticks, sequence)| EventKey { ticks, sequence });
    loaded <= key
        && unloaded.is_none_or(|unloaded| key < unloaded)
        && address
            .checked_sub(interval.base_address)
            .is_some_and(|offset| offset < interval.image_size)
}

fn event_key(event: &EventRecord) -> EventKey {
    EventKey {
        ticks: event.header.monotonic_ticks,
        sequence: event.header.sequence,
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::DictionaryRecord;
    use crate::EventHeader;
    use crate::EventRecord;
    use crate::ModuleDictionaryValue;
    use crate::WinApiDomain;
    use crate::WinApiEvent;
    use crate::WinApiId;
    use crate::module_flag;
    use crate::process_event_kind;
    use crate::schema::encode_process_module;
    use crate::schema::encode_winapi_event;
    use crate::schema::provider;
    use crate::winapi_event_kind;

    #[test]
    fn stack_mapping_respects_module_unload_and_base_reuse() {
        let dictionaries = fixture_dictionaries();
        let events = fixture_events();
        let report = build_report(events.iter(), &dictionaries, &TestResolver).expect("report");

        assert!(report.issues.is_empty(), "{:?}", report.issues);
        assert_eq!(report.module_intervals.len(), 2);
        assert_eq!(report.event_stacks.len(), 2);
        assert_eq!(report.event_stacks[0].frames[0].module_id, Some(4));
        assert_eq!(
            report.event_stacks[0].frames[0].relative_virtual_address,
            Some(0x10)
        );
        assert_eq!(report.event_stacks[0].frames[0].symbol, None);
        assert_eq!(report.event_stacks[1].frames[0].module_id, Some(5));
        assert_eq!(
            report.event_stacks[1].frames[0]
                .symbol
                .as_ref()
                .map(|symbol| symbol.function.as_str()),
            Some("replacement!probe")
        );
    }

    #[test]
    fn absent_symbol_provider_preserves_raw_module_and_rva() {
        let dictionaries = fixture_dictionaries();
        let events = fixture_events();
        let report = build_report(events.iter(), &dictionaries, &NoSymbolResolver).expect("report");
        let frame = &report.event_stacks[1].frames[0];
        assert_eq!(frame.raw_address, 0x1010);
        assert_eq!(frame.module_id, Some(5));
        assert_eq!(frame.relative_virtual_address, Some(0x10));
        assert_eq!(frame.symbol, None);
    }

    #[test]
    fn native_module_observation_maps_stacks_before_periodic_identity_scan() {
        let dictionaries = fixture_dictionaries();
        let events = [
            native_module_event(winapi_event_kind::MODULE_LOAD, 1, 10, 0x1000, 0x100),
            stack_event(2, 20),
            module_event(process_event_kind::MODULE_LOAD, 3, 30, 4),
        ];
        let report = build_report(events.iter(), &dictionaries, &NoSymbolResolver).expect("report");

        assert!(report.issues.is_empty(), "{:?}", report.issues);
        assert_eq!(report.module_intervals.len(), 1);
        let interval = &report.module_intervals[0];
        assert_eq!(interval.module_id, Some(4));
        assert!(interval.observed_by_winapi);
        assert_eq!(interval.loaded_sequence, 1);
        assert_eq!(interval.identity_observed_sequence, Some(3));
        let frame = &report.event_stacks[0].frames[0];
        assert_eq!(frame.module_id, Some(4));
        assert_eq!(frame.module_base_address, Some(0x1000));
        assert_eq!(frame.relative_virtual_address, Some(0x10));
    }

    struct TestResolver;

    impl OfflineSymbolResolver for TestResolver {
        fn resolve(&self, request: &SymbolRequest<'_>) -> Option<ResolvedSymbol> {
            (request.module.build_id == [5; 32]).then(|| ResolvedSymbol {
                function: "replacement!probe".to_string(),
                displacement: request.relative_virtual_address,
                source_file: None,
                source_line: None,
            })
        }
    }

    fn fixture_dictionaries() -> Vec<DictionaryRecord> {
        vec![
            DictionaryRecord::public_string(1, "first.dll").expect("first name"),
            DictionaryRecord::public_string(2, "replacement.dll").expect("replacement name"),
            DictionaryRecord::stack(3, &[0x1010]).expect("stack"),
            DictionaryRecord::module(4, module_value(1, [4; 32])).expect("first module"),
            DictionaryRecord::module(5, module_value(2, [5; 32])).expect("replacement module"),
        ]
    }

    fn module_value(image_name_id: u64, build_id: [u8; 32]) -> ModuleDictionaryValue {
        ModuleDictionaryValue {
            flags: module_flag::IMAGE_NAME | module_flag::BUILD_ID,
            base_address: 0x1000,
            image_size: 0x100,
            image_name_id,
            pdb_name_id: 0,
            path_hash: [0; 32],
            build_id,
            pdb_guid: [0; 16],
            pdb_age: 0,
        }
    }

    fn fixture_events() -> Vec<EventRecord> {
        vec![
            module_event(process_event_kind::MODULE_LOAD, 1, 10, 4),
            stack_event(2, 20),
            module_event(process_event_kind::MODULE_UNLOAD, 3, 30, 4),
            module_event(process_event_kind::MODULE_LOAD, 4, 40, 5),
            stack_event(5, 50),
        ]
    }

    fn module_event(kind: u16, sequence: u64, ticks: u64, module_id: u64) -> EventRecord {
        let mut header = EventHeader::new(provider::PROCESS, kind);
        header.sequence = sequence;
        header.monotonic_ticks = ticks;
        EventRecord::new(
            header,
            encode_process_module(ProcessModuleEvent {
                flags: 0,
                module_id,
                base_address: 0x1000,
                image_size: 0x100,
            }),
        )
        .expect("module event")
    }

    fn stack_event(sequence: u64, ticks: u64) -> EventRecord {
        let mut header = EventHeader::new(provider::PRODUCT, 1);
        header.sequence = sequence;
        header.monotonic_ticks = ticks;
        header.stack_id = 3;
        EventRecord::new(header, Vec::new()).expect("stack event")
    }

    fn native_module_event(
        kind: u16,
        sequence: u64,
        ticks: u64,
        base_address: u64,
        image_size: u64,
    ) -> EventRecord {
        let mut header = EventHeader::new(provider::WINAPI, kind);
        header.sequence = sequence;
        header.monotonic_ticks = ticks;
        EventRecord::new(
            header,
            encode_winapi_event(WinApiEvent {
                api: WinApiId::from_raw(0),
                related_api: WinApiId::from_raw(0),
                domain: WinApiDomain::MODULE_EXCEPTION,
                flags: 0,
                native_sequence: sequence,
                correlation_id: 0,
                qpc_begin: ticks,
                qpc_end: ticks,
                submitted_qpc: 0,
                object: base_address,
                overlapped: 0,
                auxiliary: image_size,
                raw_error: 0,
                last_error: 0,
                wsa_error: 0,
                requested_bytes: 0,
                completed_bytes: 0,
                control_code: 0,
                device_command: 0,
            }),
        )
        .expect("native module event")
    }
}

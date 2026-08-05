use std::collections::BTreeMap;
use std::collections::HashMap;
use std::collections::HashSet;
use std::path::Path;

use super::identity::inspect_module;
use super::identity::normalize_path;
use super::model::ObservedModule;
use crate::DictionaryRecord;
use crate::EventHeader;
use crate::EventPriority;
use crate::EventRecord;
use crate::ProcessModuleEvent;
use crate::ProviderSession;
use crate::RecordOutcome;
use crate::process_event_kind;
use crate::process_module_flag;
use crate::schema::ModuleDictionaryValue;
use crate::schema::encode_process_module;
use crate::schema::provider;

pub(super) struct ModuleCatalog {
    product_directory_key: Option<String>,
    active: BTreeMap<u64, ActiveModule>,
    strings: HashMap<String, u64>,
}

struct ActiveModule {
    module_id: u64,
    image_size: u64,
    path_key: String,
    event_flags: u32,
}

pub(super) struct ReconcileResult {
    pub loaded: usize,
    pub unloaded: usize,
    pub errors: Vec<String>,
}

impl ModuleCatalog {
    pub(super) fn new() -> Self {
        let product_directory_key = std::env::current_exe()
            .ok()
            .and_then(|path| path.parent().map(Path::to_path_buf))
            .and_then(|path| path.canonicalize().ok().or(Some(path)))
            .as_deref()
            .map(normalize_path);
        Self {
            product_directory_key,
            active: BTreeMap::new(),
            strings: HashMap::new(),
        }
    }

    pub(super) fn active_count(&self) -> usize {
        self.active.len()
    }

    pub(super) fn reconcile(
        &mut self,
        session: &ProviderSession,
        observed: Vec<ObservedModule>,
    ) -> ReconcileResult {
        let observed_bases: HashSet<u64> =
            observed.iter().map(|module| module.base_address).collect();
        let missing: Vec<u64> = self
            .active
            .keys()
            .filter(|base| !observed_bases.contains(base))
            .copied()
            .collect();
        let mut result = ReconcileResult {
            loaded: 0,
            unloaded: 0,
            errors: Vec::new(),
        };
        for base in missing {
            if let Some(active) = self.active.remove(&base) {
                match self.record_module_event(
                    session,
                    process_event_kind::MODULE_UNLOAD,
                    active.module_id,
                    base,
                    active.image_size,
                    active.event_flags,
                ) {
                    Ok(()) => result.unloaded += 1,
                    Err(error) => {
                        self.active.insert(base, active);
                        result.errors.push(error);
                    }
                }
            }
        }

        for module in observed {
            let path_key = module
                .path
                .as_deref()
                .map(normalize_path)
                .unwrap_or_default();
            let unchanged = self.active.get(&module.base_address).is_some_and(|active| {
                active.image_size == module.image_size && active.path_key == path_key
            });
            if unchanged {
                continue;
            }
            if let Some(active) = self.active.remove(&module.base_address) {
                if let Err(error) = self.record_module_event(
                    session,
                    process_event_kind::MODULE_UNLOAD,
                    active.module_id,
                    module.base_address,
                    active.image_size,
                    active.event_flags,
                ) {
                    self.active.insert(module.base_address, active);
                    result.errors.push(error);
                    continue;
                }
                result.unloaded += 1;
            }
            match self.record_module_load(session, module, path_key) {
                Ok((base, active, warning)) => {
                    self.active.insert(base, active);
                    result.loaded += 1;
                    if let Some(warning) = warning {
                        result.errors.push(warning);
                    }
                }
                Err(error) => result.errors.push(error),
            }
        }
        result
    }

    fn record_module_load(
        &mut self,
        session: &ProviderSession,
        module: ObservedModule,
        path_key: String,
    ) -> Result<(u64, ActiveModule, Option<String>), String> {
        let mut event_flags = 0u32;
        if module.main_image {
            event_flags |= process_module_flag::MAIN_IMAGE;
        }
        if module.path.as_deref().is_some_and(|path| {
            path.parent().is_some_and(|parent| {
                self.product_directory_key
                    .as_deref()
                    .is_some_and(|directory| normalize_path(parent) == directory)
            })
        }) {
            event_flags |= process_module_flag::PRODUCT_DIRECTORY;
        }
        let Some(path) = module.path.as_deref() else {
            event_flags |=
                process_module_flag::PATH_UNAVAILABLE | process_module_flag::IDENTITY_DEGRADED;
            return self.record_minimal_module(session, module, path_key, event_flags);
        };
        let mut identity = inspect_module(path, module.base_address, module.image_size);
        if identity.degraded {
            event_flags |= process_module_flag::IDENTITY_DEGRADED;
        }
        identity.value.image_name_id = self.record_string(session, identity.image_name)?;
        identity.value.pdb_name_id = self.record_string(session, identity.pdb_name)?;
        let module_id = session.next_dictionary_id();
        let dictionary = DictionaryRecord::module(module_id, identity.value)
            .map_err(|error| format!("cannot encode module dictionary: {error}"))?;
        ensure_queued(
            session.record_dictionary(EventPriority::Critical, dictionary),
            "module dictionary",
        )?;
        self.record_module_event(
            session,
            process_event_kind::MODULE_LOAD,
            module_id,
            module.base_address,
            module.image_size,
            event_flags,
        )?;
        Ok((
            module.base_address,
            ActiveModule {
                module_id,
                image_size: module.image_size,
                path_key,
                event_flags,
            },
            identity.error,
        ))
    }

    fn record_minimal_module(
        &mut self,
        session: &ProviderSession,
        module: ObservedModule,
        path_key: String,
        event_flags: u32,
    ) -> Result<(u64, ActiveModule, Option<String>), String> {
        let module_id = session.next_dictionary_id();
        let dictionary = DictionaryRecord::module(
            module_id,
            ModuleDictionaryValue {
                flags: 0,
                base_address: module.base_address,
                image_size: module.image_size,
                image_name_id: 0,
                pdb_name_id: 0,
                path_hash: [0; 32],
                build_id: [0; 32],
                pdb_guid: [0; 16],
                pdb_age: 0,
            },
        )
        .map_err(|error| format!("cannot encode minimal module dictionary: {error}"))?;
        ensure_queued(
            session.record_dictionary(EventPriority::Critical, dictionary),
            "minimal module dictionary",
        )?;
        self.record_module_event(
            session,
            process_event_kind::MODULE_LOAD,
            module_id,
            module.base_address,
            module.image_size,
            event_flags,
        )?;
        Ok((
            module.base_address,
            ActiveModule {
                module_id,
                image_size: module.image_size,
                path_key,
                event_flags,
            },
            None,
        ))
    }

    fn record_string(
        &mut self,
        session: &ProviderSession,
        value: Option<String>,
    ) -> Result<u64, String> {
        let Some(value) = value.filter(|value| !value.is_empty()) else {
            return Ok(0);
        };
        if let Some(id) = self.strings.get(&value) {
            return Ok(*id);
        }
        let id = session.next_dictionary_id();
        let dictionary = DictionaryRecord::public_string(id, value.clone())
            .map_err(|error| format!("cannot encode module public string: {error}"))?;
        ensure_queued(
            session.record_dictionary(EventPriority::Critical, dictionary),
            "module public string",
        )?;
        self.strings.insert(value, id);
        Ok(id)
    }

    fn record_module_event(
        &self,
        session: &ProviderSession,
        event_kind: u16,
        module_id: u64,
        base_address: u64,
        image_size: u64,
        flags: u32,
    ) -> Result<(), String> {
        let event = EventRecord::new(
            EventHeader::new(provider::PROCESS, event_kind),
            encode_process_module(ProcessModuleEvent {
                flags,
                module_id,
                base_address,
                image_size,
            }),
        )
        .expect("bounded process module payload");
        ensure_queued(
            session.record_event(EventPriority::Critical, event),
            "module timeline event",
        )
    }
}

fn ensure_queued(outcome: RecordOutcome, label: &str) -> Result<(), String> {
    match outcome {
        RecordOutcome::Queued { .. } => Ok(()),
        other => Err(format!("{label} was rejected: {other:?}")),
    }
}

#[cfg(test)]
mod tests {
    use super::ModuleCatalog;
    use super::normalize_path;

    #[test]
    fn module_path_keys_are_case_and_separator_stable() {
        assert_eq!(
            normalize_path(std::path::Path::new("C:/Windows/System32/KERNEL32.DLL")),
            "c:\\windows\\system32\\kernel32.dll"
        );
        let catalog = ModuleCatalog::new();
        assert_eq!(catalog.active_count(), 0);
    }
}

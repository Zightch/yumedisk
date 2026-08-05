use std::collections::HashMap;

use thiserror::Error;

use super::SessionReadback;
use crate::WinApiCoverage;
use crate::WinApiCoverageCodecError;
use crate::decode_winapi_coverage;
use crate::schema::dictionary_kind;

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct WinApiCoverageEntry {
    pub coverage: WinApiCoverage,
    pub product_module: String,
    pub imported_module: String,
    pub function: String,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct WinApiCoverageReport {
    pub entries: Vec<WinApiCoverageEntry>,
    pub hooked: usize,
    pub excluded: usize,
    pub unknown: usize,
    pub failed: usize,
    pub dynamic: usize,
}

impl WinApiCoverageReport {
    pub fn from_session(readback: &SessionReadback) -> Result<Self, WinApiCoverageReportError> {
        let strings = public_strings(readback)?;
        let mut entries = Vec::new();
        for event in readback.event_files.iter().flat_map(|file| &file.events) {
            let Some(coverage) = decode_winapi_coverage(event)? else {
                continue;
            };
            entries.push(WinApiCoverageEntry {
                product_module: resolve_string(&strings, coverage.product_module_name_id)?,
                imported_module: resolve_string(&strings, coverage.imported_module_name_id)?,
                function: resolve_string(&strings, coverage.function_name_id)?,
                coverage,
            });
        }
        entries.sort_by(|left, right| {
            left.product_module
                .to_ascii_lowercase()
                .cmp(&right.product_module.to_ascii_lowercase())
                .then_with(|| left.coverage.source.cmp(&right.coverage.source))
                .then_with(|| {
                    left.imported_module
                        .to_ascii_lowercase()
                        .cmp(&right.imported_module.to_ascii_lowercase())
                })
                .then_with(|| {
                    left.function
                        .to_ascii_lowercase()
                        .cmp(&right.function.to_ascii_lowercase())
                })
        });
        let hooked = entries
            .iter()
            .filter(|entry| entry.coverage.classification == 1)
            .count();
        let excluded = entries
            .iter()
            .filter(|entry| entry.coverage.classification == 2)
            .count();
        let unknown = entries
            .iter()
            .filter(|entry| entry.coverage.classification == 3)
            .count();
        let failed = entries
            .iter()
            .filter(|entry| entry.coverage.classification == 4)
            .count();
        let dynamic = entries
            .iter()
            .filter(|entry| entry.coverage.source != 1)
            .count();
        Ok(Self {
            entries,
            hooked,
            excluded,
            unknown,
            failed,
            dynamic,
        })
    }

    pub fn render(&self) -> String {
        let mut output = String::new();
        output.push_str("YumeDisk WinAPI coverage report\n");
        output.push_str(&format!(
            "total={} hooked={} excluded={} unknown={} failed={} dynamic={}\n",
            self.entries.len(),
            self.hooked,
            self.excluded,
            self.unknown,
            self.failed,
            self.dynamic
        ));
        for entry in &self.entries {
            output.push_str(&format!(
                "classification={} source={} domain={} reason={} product={} import={} function={} api={} module_base=0x{:016x} resolved=0x{:016x} replacement=0x{:016x} flags=0x{:04x}\n",
                classification_name(entry.coverage.classification),
                source_name(entry.coverage.source),
                domain_name(entry.coverage.domain.raw()),
                reason_name(entry.coverage.reason),
                quote(&entry.product_module),
                quote(&entry.imported_module),
                quote(&entry.function),
                entry.coverage.api.raw(),
                entry.coverage.product_module_base,
                entry.coverage.resolved_address,
                entry.coverage.replacement_address,
                entry.coverage.flags,
            ));
        }
        output
    }
}

pub fn generate_winapi_coverage_report(
    readback: &SessionReadback,
) -> Result<String, WinApiCoverageReportError> {
    Ok(WinApiCoverageReport::from_session(readback)?.render())
}

fn public_strings(
    readback: &SessionReadback,
) -> Result<HashMap<u64, String>, WinApiCoverageReportError> {
    let mut strings = HashMap::new();
    for record in &readback.dictionary.records {
        if record.kind() != dictionary_kind::PUBLIC_STRING {
            continue;
        }
        let value = std::str::from_utf8(record.payload())
            .map_err(|_| WinApiCoverageReportError::InvalidPublicString { id: record.id() })?;
        strings.insert(record.id(), value.to_string());
    }
    Ok(strings)
}

fn resolve_string(
    strings: &HashMap<u64, String>,
    id: u64,
) -> Result<String, WinApiCoverageReportError> {
    if id == 0 {
        return Ok("<unavailable>".to_string());
    }
    strings
        .get(&id)
        .cloned()
        .ok_or(WinApiCoverageReportError::MissingPublicString { id })
}

fn classification_name(value: u16) -> &'static str {
    match value {
        1 => "hooked",
        2 => "excluded",
        3 => "unknown",
        4 => "failed",
        _ => "invalid",
    }
}

fn source_name(value: u16) -> &'static str {
    match value {
        1 => "import",
        2 => "get_proc_address",
        3 => "ldr_get_procedure_address",
        _ => "unknown",
    }
}

fn domain_name(value: u16) -> &'static str {
    match value {
        1 => "network",
        2 => "file_device",
        3 => "wait_sync",
        4 => "thread_process",
        5 => "module_exception",
        6 => "memory_time",
        7 => "error",
        8 => "other",
        _ => "unknown",
    }
}

fn reason_name(value: u16) -> &'static str {
    match value {
        1 => "hook_installed",
        2 => "dynamic_substitution",
        3 => "outside_diagnostic_scope",
        4 => "high_frequency_deferred",
        5 => "callback_trampoline_deferred",
        6 => "crt_runtime",
        7 => "diagnostic_internal",
        8 => "unknown_signature",
        9 => "unknown_ordinal",
        10 => "api_unavailable",
        11 => "third_party_hook",
        12 => "patch_failed",
        13 => "time_calibrated_by_runtime",
        14 => "setup_or_metadata_only",
        _ => "unknown",
    }
}

fn quote(value: &str) -> String {
    format!("{:?}", value)
}

#[derive(Debug, Error)]
pub enum WinApiCoverageReportError {
    #[error(transparent)]
    Codec(#[from] WinApiCoverageCodecError),
    #[error("YDDR public string dictionary entry {id} is not valid UTF-8")]
    InvalidPublicString { id: u64 },
    #[error("YDDR WinAPI coverage references missing public string dictionary entry {id}")]
    MissingPublicString { id: u64 },
}

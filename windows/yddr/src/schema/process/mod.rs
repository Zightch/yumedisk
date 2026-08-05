mod module;
mod resource;

use thiserror::Error;

use super::EventRecord;
use super::provider;

pub use module::ProcessModuleEvent;
pub use resource::ProcessResourceSample;

pub const PROCESS_PAYLOAD_VERSION: u16 = 1;

pub mod process_event_kind {
    pub const RESOURCE_SAMPLE: u16 = 1;
    pub const MODULE_LOAD: u16 = 2;
    pub const MODULE_UNLOAD: u16 = 3;
    pub const SAMPLER_ERROR: u16 = 4;
}

pub mod process_sample_flag {
    pub const INITIAL: u32 = 1 << 0;
    pub const FINAL: u32 = 1 << 1;
    pub const HEARTBEAT: u32 = 1 << 2;
    pub const RESOURCE_QUERY_DEGRADED: u32 = 1 << 3;
    pub const VIRTUAL_QUERY_DEGRADED: u32 = 1 << 4;
    pub const THREAD_QUERY_DEGRADED: u32 = 1 << 5;
    pub const HEAP_QUERY_DEGRADED: u32 = 1 << 6;
    pub const MODULE_ENUMERATION_TRUNCATED: u32 = 1 << 7;
    pub const EVENT_STACKS_ONLY: u32 = 1 << 8;
    pub const EVENT_CAPACITY_REACHED: u32 = 1 << 9;
    pub const COLLECTOR_FAILED: u32 = 1 << 10;
}

pub mod process_module_flag {
    pub const MAIN_IMAGE: u32 = 1 << 0;
    pub const PRODUCT_DIRECTORY: u32 = 1 << 1;
    pub const IDENTITY_DEGRADED: u32 = 1 << 2;
    pub const PATH_UNAVAILABLE: u32 = 1 << 3;
}

pub mod process_error_stage {
    pub const RESOURCE_QUERY: u16 = 1;
    pub const MODULE_ENUMERATION: u16 = 2;
    pub const MODULE_IDENTITY: u16 = 3;
    pub const RECORDER_ADMISSION: u16 = 4;
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct ProcessSamplerError {
    pub stage: u16,
    pub flags: u16,
    pub system_error: u32,
    pub occurrence: u64,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum ProcessEvent {
    ResourceSample(Box<ProcessResourceSample>),
    ModuleLoad(ProcessModuleEvent),
    ModuleUnload(ProcessModuleEvent),
    SamplerError(ProcessSamplerError),
}

pub fn decode_process_event(
    event: &EventRecord,
) -> Result<Option<ProcessEvent>, ProcessEventCodecError> {
    if event.header.provider_id != provider::PROCESS {
        return Ok(None);
    }
    let decoded = match event.header.event_kind {
        process_event_kind::RESOURCE_SAMPLE => {
            ProcessEvent::ResourceSample(Box::new(resource::decode(&event.payload)?))
        }
        process_event_kind::MODULE_LOAD => {
            ProcessEvent::ModuleLoad(module::decode(&event.payload)?)
        }
        process_event_kind::MODULE_UNLOAD => {
            ProcessEvent::ModuleUnload(module::decode(&event.payload)?)
        }
        process_event_kind::SAMPLER_ERROR => {
            ProcessEvent::SamplerError(decode_error(&event.payload)?)
        }
        _ => return Ok(None),
    };
    Ok(Some(decoded))
}

pub(crate) fn encode_process_resource(sample: ProcessResourceSample) -> Vec<u8> {
    resource::encode(sample)
}

pub(crate) fn encode_process_module(event: ProcessModuleEvent) -> Vec<u8> {
    module::encode(event)
}

pub(crate) fn encode_process_error(error: ProcessSamplerError) -> Vec<u8> {
    let mut payload = vec![0; 24];
    put_u16(&mut payload, 0, PROCESS_PAYLOAD_VERSION);
    put_u16(&mut payload, 2, 24);
    put_u16(&mut payload, 4, error.stage);
    put_u16(&mut payload, 6, error.flags);
    put_u32(&mut payload, 8, error.system_error);
    put_u64(&mut payload, 12, error.occurrence);
    payload
}

fn decode_error(payload: &[u8]) -> Result<ProcessSamplerError, ProcessEventCodecError> {
    validate_payload(payload, 24)?;
    if read_u32(payload, 20) != 0 {
        return Err(ProcessEventCodecError::ReservedFieldNotZero);
    }
    Ok(ProcessSamplerError {
        stage: read_u16(payload, 4),
        flags: read_u16(payload, 6),
        system_error: read_u32(payload, 8),
        occurrence: read_u64(payload, 12),
    })
}

fn validate_payload(payload: &[u8], required: usize) -> Result<(), ProcessEventCodecError> {
    if payload.len() < 4 {
        return Err(ProcessEventCodecError::Truncated {
            available: payload.len(),
            required,
        });
    }
    let version = read_u16(payload, 0);
    if version != PROCESS_PAYLOAD_VERSION {
        return Err(ProcessEventCodecError::UnsupportedVersion(version));
    }
    let declared = read_u16(payload, 2) as usize;
    if declared != required || payload.len() < required {
        return Err(ProcessEventCodecError::InvalidLength {
            declared,
            available: payload.len(),
            required,
        });
    }
    Ok(())
}

#[derive(Debug, Error, PartialEq, Eq)]
pub enum ProcessEventCodecError {
    #[error("YDDR process payload is truncated: available={available}, required={required}")]
    Truncated { available: usize, required: usize },
    #[error("unsupported YDDR process payload version: {0}")]
    UnsupportedVersion(u16),
    #[error(
        "invalid YDDR process payload length: declared={declared}, available={available}, required={required}"
    )]
    InvalidLength {
        declared: usize,
        available: usize,
        required: usize,
    },
    #[error("YDDR process payload reserved field is not zero")]
    ReservedFieldNotZero,
}

fn read_u16(bytes: &[u8], offset: usize) -> u16 {
    u16::from_le_bytes(bytes[offset..offset + 2].try_into().expect("u16 field"))
}

fn read_u32(bytes: &[u8], offset: usize) -> u32 {
    u32::from_le_bytes(bytes[offset..offset + 4].try_into().expect("u32 field"))
}

fn read_u64(bytes: &[u8], offset: usize) -> u64 {
    u64::from_le_bytes(bytes[offset..offset + 8].try_into().expect("u64 field"))
}

fn put_u16(bytes: &mut [u8], offset: usize, value: u16) {
    bytes[offset..offset + 2].copy_from_slice(&value.to_le_bytes());
}

fn put_u32(bytes: &mut [u8], offset: usize, value: u32) {
    bytes[offset..offset + 4].copy_from_slice(&value.to_le_bytes());
}

fn put_u64(bytes: &mut [u8], offset: usize, value: u64) {
    bytes[offset..offset + 8].copy_from_slice(&value.to_le_bytes());
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::EventHeader;

    #[test]
    fn process_error_round_trips_and_unknown_event_is_skipped() {
        let expected = ProcessSamplerError {
            stage: process_error_stage::MODULE_ENUMERATION,
            flags: 3,
            system_error: 5,
            occurrence: 8,
        };
        let event = EventRecord::new(
            EventHeader::new(provider::PROCESS, process_event_kind::SAMPLER_ERROR),
            encode_process_error(expected),
        )
        .expect("process error event");
        assert_eq!(
            decode_process_event(&event).expect("decode"),
            Some(ProcessEvent::SamplerError(expected))
        );

        let unknown = EventRecord::new(EventHeader::new(provider::PROCESS, 999), Vec::new())
            .expect("unknown event");
        assert_eq!(decode_process_event(&unknown).expect("skip"), None);
    }
}

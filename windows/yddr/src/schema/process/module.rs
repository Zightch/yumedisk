use super::PROCESS_PAYLOAD_VERSION;
use super::ProcessEventCodecError;
use super::put_u16;
use super::put_u32;
use super::put_u64;
use super::read_u32;
use super::read_u64;
use super::validate_payload;

const MODULE_PAYLOAD_BYTES: usize = 32;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct ProcessModuleEvent {
    pub flags: u32,
    pub module_id: u64,
    pub base_address: u64,
    pub image_size: u64,
}

pub(super) fn encode(event: ProcessModuleEvent) -> Vec<u8> {
    let mut payload = vec![0; MODULE_PAYLOAD_BYTES];
    put_u16(&mut payload, 0, PROCESS_PAYLOAD_VERSION);
    put_u16(&mut payload, 2, MODULE_PAYLOAD_BYTES as u16);
    put_u32(&mut payload, 4, event.flags);
    put_u64(&mut payload, 8, event.module_id);
    put_u64(&mut payload, 16, event.base_address);
    put_u64(&mut payload, 24, event.image_size);
    payload
}

pub(super) fn decode(payload: &[u8]) -> Result<ProcessModuleEvent, ProcessEventCodecError> {
    validate_payload(payload, MODULE_PAYLOAD_BYTES)?;
    Ok(ProcessModuleEvent {
        flags: read_u32(payload, 4),
        module_id: read_u64(payload, 8),
        base_address: read_u64(payload, 16),
        image_size: read_u64(payload, 24),
    })
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn module_event_round_trips_identity_and_mapping() {
        let expected = ProcessModuleEvent {
            flags: 3,
            module_id: 5,
            base_address: 0x140000000,
            image_size: 0x2000,
        };
        assert_eq!(decode(&encode(expected)).expect("decode module"), expected);
    }
}

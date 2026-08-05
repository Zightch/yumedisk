use super::PROCESS_PAYLOAD_VERSION;
use super::ProcessEventCodecError;
use super::put_u16;
use super::put_u32;
use super::put_u64;
use super::read_u32;
use super::read_u64;
use super::validate_payload;

const RESOURCE_PAYLOAD_BYTES: usize = 256;

#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]
pub struct ProcessResourceSample {
    pub flags: u32,
    pub sample_index: u64,
    pub working_set_bytes: u64,
    pub private_bytes: u64,
    pub commit_bytes: u64,
    pub virtual_reserved_bytes: u64,
    pub virtual_committed_bytes: u64,
    pub virtual_private_bytes: u64,
    pub virtual_mapped_bytes: u64,
    pub virtual_image_bytes: u64,
    pub page_fault_count: u64,
    pub handle_count: u64,
    pub thread_count: u64,
    pub heap_count: u64,
    pub read_operations: u64,
    pub write_operations: u64,
    pub other_operations: u64,
    pub read_bytes: u64,
    pub write_bytes: u64,
    pub other_bytes: u64,
    pub sampled_allocations: u64,
    pub sampled_frees: u64,
    pub sampled_allocation_bytes: u64,
    pub sampled_free_bytes: u64,
    pub sampled_live_bytes: u64,
    pub recorder_normal_depth: u64,
    pub recorder_critical_depth: u64,
    pub recorder_batch_bytes: u64,
    pub recorder_event_bytes: u64,
    pub recorder_dictionary_bytes: u64,
    pub recorder_dropped_events: u64,
    pub recorder_event_files: u64,
}

pub(super) fn encode(sample: ProcessResourceSample) -> Vec<u8> {
    let mut payload = vec![0; RESOURCE_PAYLOAD_BYTES];
    put_u16(&mut payload, 0, PROCESS_PAYLOAD_VERSION);
    put_u16(&mut payload, 2, RESOURCE_PAYLOAD_BYTES as u16);
    put_u32(&mut payload, 4, sample.flags);
    let values = [
        sample.sample_index,
        sample.working_set_bytes,
        sample.private_bytes,
        sample.commit_bytes,
        sample.virtual_reserved_bytes,
        sample.virtual_committed_bytes,
        sample.virtual_private_bytes,
        sample.virtual_mapped_bytes,
        sample.virtual_image_bytes,
        sample.page_fault_count,
        sample.handle_count,
        sample.thread_count,
        sample.heap_count,
        sample.read_operations,
        sample.write_operations,
        sample.other_operations,
        sample.read_bytes,
        sample.write_bytes,
        sample.other_bytes,
        sample.sampled_allocations,
        sample.sampled_frees,
        sample.sampled_allocation_bytes,
        sample.sampled_free_bytes,
        sample.sampled_live_bytes,
        sample.recorder_normal_depth,
        sample.recorder_critical_depth,
        sample.recorder_batch_bytes,
        sample.recorder_event_bytes,
        sample.recorder_dictionary_bytes,
        sample.recorder_dropped_events,
        sample.recorder_event_files,
    ];
    for (index, value) in values.into_iter().enumerate() {
        put_u64(&mut payload, 8 + index * 8, value);
    }
    payload
}

pub(super) fn decode(payload: &[u8]) -> Result<ProcessResourceSample, ProcessEventCodecError> {
    validate_payload(payload, RESOURCE_PAYLOAD_BYTES)?;
    let mut values = [0u64; 31];
    for (index, value) in values.iter_mut().enumerate() {
        *value = read_u64(payload, 8 + index * 8);
    }
    Ok(ProcessResourceSample {
        flags: read_u32(payload, 4),
        sample_index: values[0],
        working_set_bytes: values[1],
        private_bytes: values[2],
        commit_bytes: values[3],
        virtual_reserved_bytes: values[4],
        virtual_committed_bytes: values[5],
        virtual_private_bytes: values[6],
        virtual_mapped_bytes: values[7],
        virtual_image_bytes: values[8],
        page_fault_count: values[9],
        handle_count: values[10],
        thread_count: values[11],
        heap_count: values[12],
        read_operations: values[13],
        write_operations: values[14],
        other_operations: values[15],
        read_bytes: values[16],
        write_bytes: values[17],
        other_bytes: values[18],
        sampled_allocations: values[19],
        sampled_frees: values[20],
        sampled_allocation_bytes: values[21],
        sampled_free_bytes: values[22],
        sampled_live_bytes: values[23],
        recorder_normal_depth: values[24],
        recorder_critical_depth: values[25],
        recorder_batch_bytes: values[26],
        recorder_event_bytes: values[27],
        recorder_dictionary_bytes: values[28],
        recorder_dropped_events: values[29],
        recorder_event_files: values[30],
    })
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn resource_sample_round_trips_every_metric() {
        let expected = ProcessResourceSample {
            flags: 3,
            sample_index: 5,
            working_set_bytes: 7,
            private_bytes: 11,
            virtual_committed_bytes: 13,
            thread_count: 17,
            read_bytes: 19,
            sampled_live_bytes: 23,
            recorder_event_bytes: 29,
            recorder_event_files: 31,
            ..ProcessResourceSample::default()
        };
        assert_eq!(decode(&encode(expected)).expect("decode sample"), expected);
    }
}

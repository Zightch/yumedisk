use std::io::Cursor;

use compact::VERSION_V1;

use crate::config::NetworkRuntimeConfig;

use super::{
    AUTH_ALGO_VERSION_V1, AUTH_PROOF_BYTES, AUTH_SALT_BYTES, AuthFinishRequest, AuthStartRequest,
    AuthStartResponse, BACKEND_ID_BYTES, ClientOperationCode, CompactRenegotiateRequest,
    CompactRenegotiateResponse, ConnHeartbeatRequest, ConnHeartbeatResponse, FLAG_NOTICE,
    FLAG_RESPONSE, HEADER_LEN, HEADER_SIZE, IO_COMPRESS_RAW, IO_COMPRESS_SOLID_BYTE,
    IO_COMPRESS_ZSTD_1, IO_COMPRESS_ZSTD_3, MAX_DATA_PLANE_RAW_BYTES, PROTOCOL_VERSION,
    ProtocolClientError, ProtocolHeader, ProtocolStatusCode, READ_AT_REQUEST_BODY_BYTES,
    ReadAtRequest, ReadAtResponse, SESSION_CLOSE_NOTICE_BYTES, SESSION_CLOSE_REASON_NORMAL_CLOSE,
    SessionCloseNotice, SessionDescribeRequest, SessionDescribeResponse, SessionOpenRequest,
    SessionOpenResponse, SessionPauseRequest, SessionPauseResponse, SessionResumeRequest,
    SessionResumeResponse, WRITE_AT_REQUEST_HEADER_BYTES, WriteAtRequest,
};

#[test]
fn auth_start_request_matches_documented_layout() {
    let payload = AuthStartRequest {
        disk_id: "A1b2C3d4E5f6G7h8".to_string(),
    }
    .encode_request(9)
    .expect("encode should succeed");

    assert_eq!(payload.len(), HEADER_SIZE + 16);
    assert_eq!(payload[0], PROTOCOL_VERSION);
    assert_eq!(payload[1], HEADER_LEN);
    assert_eq!(payload[2], ClientOperationCode::AuthStart as u8);
    assert_eq!(&payload[HEADER_SIZE..], b"A1b2C3d4E5f6G7h8");
}

#[test]
fn auth_start_response_decodes_server_shape() {
    let mut body = Vec::new();
    body.push(AUTH_ALGO_VERSION_V1);
    body.extend_from_slice(&123u16.to_be_bytes());
    body.extend_from_slice(&[7u8; AUTH_SALT_BYTES]);
    body.extend_from_slice(&3u16.to_be_bytes());
    body.extend_from_slice(b"tok");
    let payload = ProtocolHeader {
        protocol_version: PROTOCOL_VERSION,
        header_len: HEADER_LEN,
        op_code: ClientOperationCode::AuthStart,
        flags: FLAG_RESPONSE,
        status_code: ProtocolStatusCode::Ok,
        reserved: 0,
        request_id: 11,
        session_id: 0,
    }
    .encode(&body);

    let decoded = AuthStartResponse::decode_response(&payload, 11).expect("decode should succeed");
    assert_eq!(decoded.ttl_seconds, 123);
    assert_eq!(decoded.salt, [7u8; AUTH_SALT_BYTES]);
    assert_eq!(decoded.challenge_token, b"tok");
}

#[test]
fn auth_finish_request_and_response_match_documented_layout() {
    let mut proof = [0u8; AUTH_PROOF_BYTES];
    proof[0] = 0xAA;
    proof[63] = 0xBB;

    let payload = AuthFinishRequest {
        challenge_token: b"token".to_vec(),
        proof,
    }
    .encode_request(77)
    .expect("encode should succeed");

    assert_eq!(payload[2], ClientOperationCode::AuthFinish as u8);
    assert_eq!(&payload[HEADER_SIZE..HEADER_SIZE + 2], &5u16.to_be_bytes());
    assert_eq!(&payload[HEADER_SIZE + 2..HEADER_SIZE + 7], b"token");
    assert_eq!(payload[HEADER_SIZE + 7], 0xAA);
    assert_eq!(payload.last().copied(), Some(0xBB));

    let response_payload = ProtocolHeader {
        protocol_version: PROTOCOL_VERSION,
        header_len: HEADER_LEN,
        op_code: ClientOperationCode::AuthFinish,
        flags: FLAG_RESPONSE,
        status_code: ProtocolStatusCode::Ok,
        reserved: 0,
        request_id: 77,
        session_id: 0,
    }
    .encode(&42u64.to_be_bytes());
    let response =
        AuthFinishRequest::decode_response(&response_payload, 77).expect("decode should succeed");
    assert_eq!(response.auth_id, 42);
}

#[test]
fn session_open_request_and_response_follow_new_wire() {
    let payload = SessionOpenRequest { auth_id: 88 }
        .encode_request(12)
        .expect("encode should succeed");
    assert_eq!(payload[2], ClientOperationCode::SessionOpen as u8);
    assert_eq!(payload.len(), HEADER_SIZE + 8);
    assert_eq!(&payload[HEADER_SIZE..], &88u64.to_be_bytes());

    let response_payload = ProtocolHeader {
        protocol_version: PROTOCOL_VERSION,
        header_len: HEADER_LEN,
        op_code: ClientOperationCode::SessionOpen,
        flags: FLAG_RESPONSE,
        status_code: ProtocolStatusCode::Ok,
        reserved: 0,
        request_id: 12,
        session_id: 99,
    }
    .encode(&[]);
    let response =
        SessionOpenResponse::decode_response(&response_payload, 12).expect("decode should succeed");
    assert_eq!(response.session_id, 99);
}

#[test]
fn session_pause_and_resume_use_empty_bodies() {
    let pause = SessionPauseRequest { session_id: 99 }
        .encode_request(13)
        .expect("encode pause");
    assert_eq!(pause[2], ClientOperationCode::SessionPause as u8);
    assert_eq!(&pause[16..24], &99u64.to_be_bytes());
    assert_eq!(pause.len(), HEADER_SIZE);

    let pause_response = ProtocolHeader {
        protocol_version: PROTOCOL_VERSION,
        header_len: HEADER_LEN,
        op_code: ClientOperationCode::SessionPause,
        flags: FLAG_RESPONSE,
        status_code: ProtocolStatusCode::Ok,
        reserved: 0,
        request_id: 13,
        session_id: 99,
    }
    .encode(&[]);
    SessionPauseResponse::decode_response(&pause_response, 13, 99).expect("decode pause");

    let resume = SessionResumeRequest { session_id: 99 }
        .encode_request(14)
        .expect("encode resume");
    assert_eq!(resume[2], ClientOperationCode::SessionResume as u8);
    assert_eq!(resume.len(), HEADER_SIZE);
    let resume_response = ProtocolHeader {
        protocol_version: PROTOCOL_VERSION,
        header_len: HEADER_LEN,
        op_code: ClientOperationCode::SessionResume,
        flags: FLAG_RESPONSE,
        status_code: ProtocolStatusCode::Ok,
        reserved: 0,
        request_id: 14,
        session_id: 99,
    }
    .encode(&[]);
    SessionResumeResponse::decode_response(&resume_response, 14, 99).expect("decode resume");
}

#[test]
fn compact_renegotiate_request_and_response_follow_new_wire() {
    let payload = CompactRenegotiateRequest {
        session_id: 99,
        compact_versions: vec![0, 1],
    }
    .encode_request(15)
    .expect("encode should succeed");
    assert_eq!(payload[2], ClientOperationCode::CompactRenegotiate as u8);
    let body = &payload[HEADER_SIZE..];
    assert_eq!(body[0], 2);
    assert_eq!(&body[1..3], &0u16.to_be_bytes());
    assert_eq!(&body[3..5], &1u16.to_be_bytes());

    let mut body = Vec::new();
    body.extend_from_slice(&1u16.to_be_bytes());
    body.push(2);
    body.push(0);
    body.extend_from_slice(&0u16.to_be_bytes());
    body.extend_from_slice(&1u16.to_be_bytes());
    let response_payload = ProtocolHeader {
        protocol_version: PROTOCOL_VERSION,
        header_len: HEADER_LEN,
        op_code: ClientOperationCode::CompactRenegotiate,
        flags: FLAG_RESPONSE,
        status_code: ProtocolStatusCode::Ok,
        reserved: 0,
        request_id: 15,
        session_id: 99,
    }
    .encode(&body);
    let response = CompactRenegotiateResponse::decode_response(&response_payload, 15, 99)
        .expect("decode should succeed");
    assert_eq!(response.selected_compact_version, 1);
    assert_eq!(response.server_compact_versions, vec![0, 1]);
    assert_eq!(response.warning, 0);
}

#[test]
fn session_describe_request_and_response_follow_new_wire() {
    let payload = SessionDescribeRequest { session_id: 9 }
        .encode_request(21)
        .expect("encode should succeed");
    assert_eq!(payload[2], ClientOperationCode::SessionDescribe as u8);
    assert_eq!(payload.len(), HEADER_SIZE);
    assert_eq!(&payload[16..24], &9u64.to_be_bytes());

    let mut body = Vec::new();
    body.extend_from_slice(&4096u64.to_be_bytes());
    body.extend_from_slice(&1u16.to_be_bytes());
    body.extend_from_slice(&0u16.to_be_bytes());
    body.extend_from_slice(&[7u8; BACKEND_ID_BYTES]);
    let response_payload = ProtocolHeader {
        protocol_version: PROTOCOL_VERSION,
        header_len: HEADER_LEN,
        op_code: ClientOperationCode::SessionDescribe,
        flags: FLAG_RESPONSE,
        status_code: ProtocolStatusCode::Ok,
        reserved: 0,
        request_id: 21,
        session_id: 9,
    }
    .encode(&body);
    let response = SessionDescribeResponse::decode_response(&response_payload, 21, 9)
        .expect("decode should succeed");
    assert_eq!(response.session_id, 9);
    assert_eq!(response.disk_size_bytes, 4096);
    assert!(response.read_only);
    assert_eq!(response.backend_id, [7u8; BACKEND_ID_BYTES]);
}

#[test]
fn session_describe_rejects_reserved_bits() {
    let mut body = Vec::new();
    body.extend_from_slice(&4096u64.to_be_bytes());
    body.extend_from_slice(&0u16.to_be_bytes());
    body.extend_from_slice(&1u16.to_be_bytes());
    body.extend_from_slice(&[7u8; BACKEND_ID_BYTES]);
    let response_payload = ProtocolHeader {
        protocol_version: PROTOCOL_VERSION,
        header_len: HEADER_LEN,
        op_code: ClientOperationCode::SessionDescribe,
        flags: FLAG_RESPONSE,
        status_code: ProtocolStatusCode::Ok,
        reserved: 0,
        request_id: 21,
        session_id: 9,
    }
    .encode(&body);

    let error = SessionDescribeResponse::decode_response(&response_payload, 21, 9)
        .expect_err("decode should fail");
    assert_eq!(
        error,
        ProtocolClientError::InvalidBody("session_describe_reserved")
    );
}

#[test]
fn read_and_write_requests_match_server_body_layout() {
    let read = ReadAtRequest {
        session_id: 5,
        offset: 8,
        length: 4,
    }
    .encode_request(31)
    .expect("read encode should succeed");
    assert_eq!(&read[HEADER_SIZE..HEADER_SIZE + 8], &8u64.to_be_bytes());
    assert_eq!(
        &read[HEADER_SIZE + 8..HEADER_SIZE + 12],
        &4u32.to_be_bytes()
    );

    let write = WriteAtRequest {
        session_id: 5,
        offset: 8,
        data: b"ABCD".to_vec(),
    }
    .encode_request_with_version(
        32,
        NetworkRuntimeConfig {
            compression_enabled: true,
        },
        VERSION_V1,
    )
    .expect("write encode should succeed");
    assert_eq!(&write[HEADER_SIZE..HEADER_SIZE + 8], &8u64.to_be_bytes());
    assert_eq!(
        &write[HEADER_SIZE + 8..HEADER_SIZE + 12],
        &4u32.to_be_bytes()
    );
    assert_eq!(write[HEADER_SIZE + 12], IO_COMPRESS_RAW);
    assert_eq!(&write[HEADER_SIZE + 13..], b"ABCD");
}

#[test]
fn data_plane_raw_length_limit_matches_60kib_semantics() {
    let read = ReadAtRequest {
        session_id: 5,
        offset: 8,
        length: MAX_DATA_PLANE_RAW_BYTES,
    }
    .encode_request(31)
    .expect("read encode should succeed");
    assert_eq!(read.len(), HEADER_SIZE + READ_AT_REQUEST_BODY_BYTES);

    let write = WriteAtRequest {
        session_id: 5,
        offset: 8,
        data: incompressible_test_data(MAX_DATA_PLANE_RAW_BYTES as usize),
    }
    .encode_request_with_version(
        32,
        NetworkRuntimeConfig {
            compression_enabled: true,
        },
        VERSION_V1,
    )
    .expect("write encode should succeed");
    assert_eq!(
        write.len(),
        HEADER_SIZE + WRITE_AT_REQUEST_HEADER_BYTES + MAX_DATA_PLANE_RAW_BYTES as usize
    );

    let read_error = ReadAtRequest {
        session_id: 5,
        offset: 8,
        length: MAX_DATA_PLANE_RAW_BYTES + 1,
    }
    .encode_request(31)
    .expect_err("read encode should fail");
    assert_eq!(read_error, ProtocolClientError::InvalidBody("io_length"));

    let write_error = WriteAtRequest {
        session_id: 5,
        offset: 8,
        data: vec![0u8; MAX_DATA_PLANE_RAW_BYTES as usize + 1],
    }
    .encode_request_with_version(
        32,
        NetworkRuntimeConfig {
            compression_enabled: true,
        },
        VERSION_V1,
    )
    .expect_err("write encode should fail");
    assert_eq!(write_error, ProtocolClientError::InvalidBody("io_length"));
}

#[test]
fn read_response_rejects_unknown_compress_code() {
    let payload = ProtocolHeader {
        protocol_version: PROTOCOL_VERSION,
        header_len: HEADER_LEN,
        op_code: ClientOperationCode::ReadAt,
        flags: FLAG_RESPONSE,
        status_code: ProtocolStatusCode::Ok,
        reserved: 0,
        request_id: 41,
        session_id: 9,
    }
    .encode(&[9, b'D', b'A', b'T', b'A']);

    let error = ReadAtResponse::decode_response_for_version(&payload, 41, 9, 4, VERSION_V1)
        .expect_err("decode should fail");
    assert_eq!(
        error,
        ProtocolClientError::InvalidBody("read_response_compress")
    );
}

#[test]
fn write_request_uses_solid_byte_block_for_repeated_payload() {
    let write = WriteAtRequest {
        session_id: 5,
        offset: 8,
        data: vec![0xCC; 2048],
    }
    .encode_request_with_version(
        32,
        NetworkRuntimeConfig {
            compression_enabled: true,
        },
        VERSION_V1,
    )
    .expect("write encode should succeed");

    assert_eq!(write[HEADER_SIZE + 12], IO_COMPRESS_SOLID_BYTE);
    assert_eq!(&write[HEADER_SIZE + 13..], &[0xCC]);
}

#[test]
fn write_request_uses_zstd_level_one_for_mid_sized_compressible_payload() {
    let data = b"ABCD".repeat(600);
    let write = WriteAtRequest {
        session_id: 5,
        offset: 8,
        data: data.clone(),
    }
    .encode_request_with_version(
        32,
        NetworkRuntimeConfig {
            compression_enabled: true,
        },
        VERSION_V1,
    )
    .expect("write encode should succeed");

    assert_eq!(write[HEADER_SIZE + 12], IO_COMPRESS_ZSTD_1);
    let decoded = zstd::stream::decode_all(Cursor::new(&write[HEADER_SIZE + 13..]))
        .expect("zstd decode should succeed");
    assert_eq!(decoded, data);
}

#[test]
fn write_request_uses_zstd_level_three_for_large_compressible_payload() {
    let data = b"ABCDEFGH".repeat(1024);
    let write = WriteAtRequest {
        session_id: 5,
        offset: 8,
        data: data.clone(),
    }
    .encode_request_with_version(
        32,
        NetworkRuntimeConfig {
            compression_enabled: true,
        },
        VERSION_V1,
    )
    .expect("write encode should succeed");

    assert_eq!(write[HEADER_SIZE + 12], IO_COMPRESS_ZSTD_3);
    let decoded = zstd::stream::decode_all(Cursor::new(&write[HEADER_SIZE + 13..]))
        .expect("zstd decode should succeed");
    assert_eq!(decoded, data);
}

#[test]
fn write_request_falls_back_to_raw_when_compression_is_not_beneficial() {
    let data = incompressible_test_data(2048);
    let write = WriteAtRequest {
        session_id: 5,
        offset: 8,
        data: data.clone(),
    }
    .encode_request_with_version(
        32,
        NetworkRuntimeConfig {
            compression_enabled: true,
        },
        VERSION_V1,
    )
    .expect("write encode should succeed");

    assert_eq!(write[HEADER_SIZE + 12], IO_COMPRESS_RAW);
    assert_eq!(&write[HEADER_SIZE + 13..], data.as_slice());
}

#[test]
fn write_request_disables_zstd_when_runtime_compression_is_off() {
    let data = b"ABCDEFGH".repeat(1024);
    let write = WriteAtRequest {
        session_id: 5,
        offset: 8,
        data: data.clone(),
    }
    .encode_request_with_version(
        32,
        NetworkRuntimeConfig {
            compression_enabled: false,
        },
        VERSION_V1,
    )
    .expect("write encode should succeed");

    assert_eq!(write[HEADER_SIZE + 12], IO_COMPRESS_RAW);
    assert_eq!(&write[HEADER_SIZE + 13..], data.as_slice());
}

#[test]
fn write_request_keeps_solid_byte_when_runtime_compression_is_off() {
    let write = WriteAtRequest {
        session_id: 5,
        offset: 8,
        data: vec![0xCC; 2048],
    }
    .encode_request_with_version(
        32,
        NetworkRuntimeConfig {
            compression_enabled: false,
        },
        VERSION_V1,
    )
    .expect("write encode should succeed");

    assert_eq!(write[HEADER_SIZE + 12], IO_COMPRESS_SOLID_BYTE);
    assert_eq!(&write[HEADER_SIZE + 13..], &[0xCC]);
}

#[test]
fn read_response_decodes_solid_byte_block() {
    let payload = ProtocolHeader {
        protocol_version: PROTOCOL_VERSION,
        header_len: HEADER_LEN,
        op_code: ClientOperationCode::ReadAt,
        flags: FLAG_RESPONSE,
        status_code: ProtocolStatusCode::Ok,
        reserved: 0,
        request_id: 41,
        session_id: 9,
    }
    .encode(&[IO_COMPRESS_SOLID_BYTE, b'Q']);

    let response = ReadAtResponse::decode_response_for_version(&payload, 41, 9, 4096, VERSION_V1)
        .expect("decode should work");
    assert_eq!(response.data, vec![b'Q'; 4096]);
}

#[test]
fn read_response_decodes_zstd_payloads() {
    let raw = b"ABCDEFGH".repeat(1024);
    // 一次性编码会把内容长度写进帧头，窗口即内容长度；流式编码器不预知长度，
    // 帧头按压缩级别声明窗口（远大于 64 KiB），会被解码器的窗口上限拒绝。
    let compressed = zstd::bulk::compress(&raw, 3).expect("zstd encode should succeed");
    let mut body = Vec::with_capacity(1 + compressed.len());
    body.push(IO_COMPRESS_ZSTD_3);
    body.extend_from_slice(&compressed);
    let payload = ProtocolHeader {
        protocol_version: PROTOCOL_VERSION,
        header_len: HEADER_LEN,
        op_code: ClientOperationCode::ReadAt,
        flags: FLAG_RESPONSE,
        status_code: ProtocolStatusCode::Ok,
        reserved: 0,
        request_id: 41,
        session_id: 9,
    }
    .encode(&body);

    let response =
        ReadAtResponse::decode_response_for_version(&payload, 41, 9, raw.len() as u32, VERSION_V1)
            .expect("decode should work");
    assert_eq!(response.data, raw);
}

#[test]
fn read_response_rejects_bad_solid_byte_length() {
    let payload = ProtocolHeader {
        protocol_version: PROTOCOL_VERSION,
        header_len: HEADER_LEN,
        op_code: ClientOperationCode::ReadAt,
        flags: FLAG_RESPONSE,
        status_code: ProtocolStatusCode::Ok,
        reserved: 0,
        request_id: 41,
        session_id: 9,
    }
    .encode(&[IO_COMPRESS_SOLID_BYTE, b'A', b'B']);

    let error = ReadAtResponse::decode_response_for_version(&payload, 41, 9, 4, VERSION_V1)
        .expect_err("decode should fail");
    assert_eq!(
        error,
        ProtocolClientError::InvalidBody("read_response_length")
    );
}

#[test]
fn read_response_rejects_bad_zstd_payload() {
    let payload = ProtocolHeader {
        protocol_version: PROTOCOL_VERSION,
        header_len: HEADER_LEN,
        op_code: ClientOperationCode::ReadAt,
        flags: FLAG_RESPONSE,
        status_code: ProtocolStatusCode::Ok,
        reserved: 0,
        request_id: 41,
        session_id: 9,
    }
    .encode(&[IO_COMPRESS_ZSTD_1, 1, 2, 3, 4]);

    let error = ReadAtResponse::decode_response_for_version(&payload, 41, 9, 4, VERSION_V1)
        .expect_err("decode should fail");
    assert_eq!(
        error,
        ProtocolClientError::InvalidBody("read_response_decompress")
    );
}

#[test]
fn read_response_rejects_zstd_frame_with_window_over_limit() {
    // 流式编码器不预知内容长度，帧头按压缩级别声明窗口（level 1 为 512 KiB），
    // 越过解码器与 Go 侧对齐的 64 KiB 窗口上限。帧本身合法，裸解码器能解，
    // 协议解码路径必须拒绝，避免按声明窗口分配大块解码缓冲。
    let compressed =
        zstd::stream::encode_all(Cursor::new(b"DATA"), 1).expect("zstd encode should succeed");
    assert_eq!(
        zstd::stream::decode_all(Cursor::new(&compressed)).expect("frame should be valid zstd"),
        b"DATA".to_vec()
    );
    let mut body = Vec::with_capacity(1 + compressed.len());
    body.push(IO_COMPRESS_ZSTD_1);
    body.extend_from_slice(&compressed);
    let payload = ProtocolHeader {
        protocol_version: PROTOCOL_VERSION,
        header_len: HEADER_LEN,
        op_code: ClientOperationCode::ReadAt,
        flags: FLAG_RESPONSE,
        status_code: ProtocolStatusCode::Ok,
        reserved: 0,
        request_id: 41,
        session_id: 9,
    }
    .encode(&body);

    let error = ReadAtResponse::decode_response_for_version(&payload, 41, 9, 4, VERSION_V1)
        .expect_err("decode should fail");
    assert_eq!(
        error,
        ProtocolClientError::InvalidBody("read_response_decompress")
    );
}

#[test]
fn read_response_rejects_decompressed_length_mismatch() {
    // 同 read_response_decodes_zstd_payloads：一次性编码声明的内容长度让窗口保持在
    // 上限内，长度不符才是这里唯一要触发的错误。
    let compressed = zstd::bulk::compress(b"DATA", 1).expect("zstd encode should succeed");
    let mut body = Vec::with_capacity(1 + compressed.len());
    body.push(IO_COMPRESS_ZSTD_1);
    body.extend_from_slice(&compressed);
    let payload = ProtocolHeader {
        protocol_version: PROTOCOL_VERSION,
        header_len: HEADER_LEN,
        op_code: ClientOperationCode::ReadAt,
        flags: FLAG_RESPONSE,
        status_code: ProtocolStatusCode::Ok,
        reserved: 0,
        request_id: 41,
        session_id: 9,
    }
    .encode(&body);

    let error = ReadAtResponse::decode_response_for_version(&payload, 41, 9, 8, VERSION_V1)
        .expect_err("decode should fail");
    assert_eq!(
        error,
        ProtocolClientError::InvalidBody("read_response_length")
    );
}

#[test]
fn conn_heartbeat_and_session_close_notice_follow_documented_shapes() {
    let heartbeat_payload = ConnHeartbeatRequest
        .encode_request(21)
        .expect("heartbeat encode should succeed");
    assert_eq!(heartbeat_payload.len(), HEADER_SIZE);
    assert_eq!(
        heartbeat_payload[2],
        ClientOperationCode::ConnHeartbeat as u8
    );
    assert_eq!(&heartbeat_payload[16..24], &0u64.to_be_bytes());

    let response_payload = ProtocolHeader {
        protocol_version: PROTOCOL_VERSION,
        header_len: HEADER_LEN,
        op_code: ClientOperationCode::ConnHeartbeat,
        flags: FLAG_RESPONSE,
        status_code: ProtocolStatusCode::Ok,
        reserved: 0,
        request_id: 21,
        session_id: 0,
    }
    .encode(&[]);
    ConnHeartbeatResponse::decode_response(&response_payload, 21)
        .expect("heartbeat decode should succeed");

    let close_notice = SessionCloseNotice {
        session_id: 7,
        reason_code: SESSION_CLOSE_REASON_NORMAL_CLOSE,
    }
    .encode_notice()
    .expect("notice encode should succeed");
    assert_eq!(close_notice.len(), HEADER_SIZE + SESSION_CLOSE_NOTICE_BYTES);
    assert_eq!(
        close_notice[2],
        ClientOperationCode::SessionCloseNotice as u8
    );
    assert_eq!(close_notice[3], FLAG_NOTICE);
    assert_eq!(&close_notice[8..16], &0u64.to_be_bytes());
    assert_eq!(&close_notice[16..24], &7u64.to_be_bytes());
    assert_eq!(
        &close_notice[HEADER_SIZE..],
        &SESSION_CLOSE_REASON_NORMAL_CLOSE.to_be_bytes()
    );
}

#[test]
fn session_close_notice_requires_notice_flag_and_zero_request_id() {
    let payload = ProtocolHeader {
        protocol_version: PROTOCOL_VERSION,
        header_len: HEADER_LEN,
        op_code: ClientOperationCode::SessionCloseNotice,
        flags: FLAG_NOTICE,
        status_code: ProtocolStatusCode::Ok,
        reserved: 0,
        request_id: 0,
        session_id: 77,
    }
    .encode(&1u16.to_be_bytes());

    let decoded = SessionCloseNotice::decode_notice(&payload).expect("decode should succeed");
    assert_eq!(decoded.session_id, 77);
    assert_eq!(decoded.reason_code, 1);
}

#[test]
fn gateway_error_status_is_mapped_without_body_guessing() {
    let payload = ProtocolHeader {
        protocol_version: PROTOCOL_VERSION,
        header_len: HEADER_LEN,
        op_code: ClientOperationCode::ReadAt,
        flags: FLAG_RESPONSE,
        status_code: ProtocolStatusCode::ErrIoOutOfRange,
        reserved: 0,
        request_id: 41,
        session_id: 9,
    }
    .encode(&[]);

    let error = ReadAtResponse::decode_response_for_version(&payload, 41, 9, 16, VERSION_V1)
        .expect_err("decode should fail");
    assert_eq!(
        error,
        ProtocolClientError::GatewayStatus(ProtocolStatusCode::ErrIoOutOfRange)
    );
}

fn incompressible_test_data(length: usize) -> Vec<u8> {
    let mut state = 0x9E3779B97F4A7C15u64;
    let mut output = Vec::with_capacity(length);
    for _ in 0..length {
        state ^= state << 7;
        state ^= state >> 9;
        state = state.wrapping_mul(0xA24BAED4963EE407);
        output.push((state & 0xFF) as u8);
    }
    output
}

#[test]
fn version_zero_write_is_native_raw_or_solid() {
    let data = b"ABCD".repeat(512);
    let payload = WriteAtRequest {
        session_id: 5,
        offset: 8,
        data: data.clone(),
    }
    .encode_request_with_version(
        32,
        NetworkRuntimeConfig {
            compression_enabled: true,
        },
        0,
    )
    .expect("encode should succeed");
    assert_eq!(payload[HEADER_SIZE + 12], IO_COMPRESS_RAW);
    assert_eq!(&payload[HEADER_SIZE + 13..], data.as_slice());

    let solid = vec![0xCCu8; 2048];
    let payload = WriteAtRequest {
        session_id: 5,
        offset: 8,
        data: solid,
    }
    .encode_request_with_version(
        33,
        NetworkRuntimeConfig {
            compression_enabled: true,
        },
        0,
    )
    .expect("encode should succeed");
    assert_eq!(payload[HEADER_SIZE + 12], IO_COMPRESS_SOLID_BYTE);
    assert_eq!(&payload[HEADER_SIZE + 13..], &[0xCC]);
}

#[test]
fn version_zero_read_rejects_compressed_codes() {
    let payload = ProtocolHeader {
        protocol_version: PROTOCOL_VERSION,
        header_len: HEADER_LEN,
        op_code: ClientOperationCode::ReadAt,
        flags: FLAG_RESPONSE,
        status_code: ProtocolStatusCode::Ok,
        reserved: 0,
        request_id: 41,
        session_id: 9,
    }
    .encode(&[IO_COMPRESS_ZSTD_1, 1, 2, 3, 4]);

    let error = ReadAtResponse::decode_response_for_version(&payload, 41, 9, 4, 0)
        .expect_err("v0 must reject zstd-1");
    assert_eq!(
        error,
        ProtocolClientError::InvalidBody("read_response_compress")
    );
}

#[test]
fn queued_compressed_write_request_rewrites_to_raw() {
    let data = (0..4096)
        .map(|index| b'a' + (index % 26) as u8)
        .collect::<Vec<_>>();
    let mut context =
        compact::CompactContext::for_version(compact::VERSION_V1).expect("context should build");
    let encoded = context.encode(&data).expect("encode should succeed");
    assert_ne!(encoded.code, IO_COMPRESS_RAW);

    let mut body = Vec::new();
    body.extend_from_slice(&0u64.to_be_bytes());
    body.extend_from_slice(&(data.len() as u32).to_be_bytes());
    body.push(encoded.code);
    body.extend_from_slice(&encoded.body);
    let payload = ProtocolHeader::new_request(ClientOperationCode::WriteAt, 5, 9)
        .expect("header should build")
        .encode(&body);

    let rewritten = super::rewrite_write_request_to_raw(
        &payload,
        data.len() as u32,
        compact::VERSION_V1,
    )
    .expect("compressed frame should be rewritten");
    assert_eq!(rewritten[HEADER_SIZE + 12], IO_COMPRESS_RAW);
    assert_eq!(&rewritten[HEADER_SIZE + WRITE_AT_REQUEST_HEADER_BYTES..], &data[..]);
}

#[test]
fn raw_and_solid_queued_requests_stay_unchanged() {
    let data = vec![b'B'; 4096];
    let request = WriteAtRequest {
        session_id: 9,
        offset: 0,
        data: data.clone(),
    };
    let raw_payload = request
        .encode_request_with_version(
            6,
            crate::config::NetworkRuntimeConfig {
                compression_enabled: false,
            },
            compact::VERSION_RAW,
        )
        .expect("encode should succeed");
    assert!(super::rewrite_write_request_to_raw(
        &raw_payload,
        data.len() as u32,
        compact::VERSION_RAW
    )
    .is_none());

    let mut context =
        compact::CompactContext::for_version(compact::VERSION_V1).expect("context should build");
    let solid = vec![7u8; 4096];
    let encoded = context.encode(&solid).expect("encode should succeed");
    assert_eq!(encoded.code, IO_COMPRESS_SOLID_BYTE);
    let mut body = Vec::new();
    body.extend_from_slice(&0u64.to_be_bytes());
    body.extend_from_slice(&(solid.len() as u32).to_be_bytes());
    body.push(encoded.code);
    body.extend_from_slice(&encoded.body);
    let payload = ProtocolHeader::new_request(ClientOperationCode::WriteAt, 7, 9)
        .expect("header should build")
        .encode(&body);
    assert!(super::rewrite_write_request_to_raw(
        &payload,
        solid.len() as u32,
        compact::VERSION_V1
    )
    .is_none());
}

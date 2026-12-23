use super::*;

#[test]
fn header_validation_rejects_malformed_frames() {
    let request = build_request(OP_AUTH_START, 0, 7, &[1, 2, 3]);
    let header = parse_header(&request).unwrap();
    assert_eq!(classify_header(header).unwrap(), HeaderKind::Request);
    assert_eq!(header.request_id, 7);

    let mut bad = request.clone();
    bad[0] = 4;
    assert!(parse_header(&bad).is_err());
    let mut bad = request.clone();
    bad[1] = 25;
    assert!(parse_header(&bad).is_err());
    let mut bad = request.clone();
    bad[6] = 1;
    assert!(parse_header(&bad).is_err());
    let mut bad = request.clone();
    bad[3] = FLAG_RESPONSE | FLAG_NOTICE;
    assert!(classify_header(parse_header(&bad).unwrap()).is_err());
    let mut bad = request.clone();
    bad[8..16].copy_from_slice(&0u64.to_be_bytes());
    assert!(classify_header(parse_header(&bad).unwrap()).is_err());
    let notice = build_notice(OP_SESSION_DATA_CHANGED_NOTICE, 9, &[]);
    assert_eq!(
        classify_header(parse_header(&notice).unwrap()).unwrap(),
        HeaderKind::Notice
    );
    let no_target = build_notice(OP_SESSION_CLOSE_NOTICE, 0, &[0, 5]);
    assert!(classify_header(parse_header(&no_target).unwrap()).is_err());
    let mut bad_notice = notice.clone();
    bad_notice[4] = 1;
    assert!(classify_header(parse_header(&bad_notice).unwrap()).is_err());
    assert!(parse_header(&[0u8; 23]).is_err());
}

#[test]
fn compact_version_validation_and_response_parsing() {
    assert!(validate_versions(&[0]).is_ok());
    assert!(validate_versions(&[0, 1, 2, 3]).is_ok());
    assert!(validate_versions(&[]).is_err());
    assert!(validate_versions(&[1, 2]).is_err());
    assert!(validate_versions(&[0, 2, 1]).is_err());
    assert!(validate_versions(&[0, 1, 1]).is_err());
    let mut too_many = vec![0u16];
    too_many.extend(1..=64u16);
    assert!(validate_versions(&too_many).is_err());

    let body = build_compact_versions_body(&[0, 1, 2]).unwrap();
    assert_eq!(body, vec![3, 0, 0, 0, 1, 0, 2]);
    let mut response = Vec::new();
    response.extend_from_slice(&1u16.to_be_bytes());
    response.push(2);
    response.push(0);
    response.extend_from_slice(&0u16.to_be_bytes());
    response.extend_from_slice(&1u16.to_be_bytes());
    let parsed = parse_compact_renegotiate_response(&response, &[0, 1]).unwrap();
    assert_eq!(parsed.selected_version, 1);
    assert_eq!(parsed.server_versions, vec![0, 1]);
    assert_eq!(parsed.warning, 0);

    let mut bad = response.clone();
    bad[0..2].copy_from_slice(&2u16.to_be_bytes());
    assert!(parse_compact_renegotiate_response(&bad, &[0, 1]).is_err());
    let mut bad = response.clone();
    bad[3] = 1;
    assert!(parse_compact_renegotiate_response(&bad, &[0, 1]).is_err());
    let mut bad = response.clone();
    bad[2] = 1;
    bad.truncate(6);
    assert!(parse_compact_renegotiate_response(&bad, &[0, 1]).is_err());
}

#[test]
fn negotiation_requires_highest_common_version_and_exact_warning() {
    let mut body = [0, 1, 3, 0, 0, 0, 0, 1, 0, 3];
    let parse = parse_compact_renegotiate_response;
    assert_eq!(
        parse(&body, &[0, 1, 3]),
        Err(NetworkClientError::CompressionVersionMismatch)
    );
    assert!(parse(&body, &[0, 1, 2]).is_ok());
    body[1] = 0;
    assert!(parse(&body, &[0, 3]).is_err());
    assert!(parse(&body, &[0, 2]).is_err());
    assert!(parse(&body, &[0]).is_ok());
    body[3] = 1;
    assert!(parse(&body, &[0, 2]).is_ok());
    assert!(parse(&body, &[0]).is_err());
    assert!(parse(&[0, 0, 1, 1, 0, 0], &[0, 2]).is_err());

    // A server that only supports raw has no compressed side to warn about,
    // even when the client advertised compressed versions.
    assert!(parse(&[0, 0, 1, 0, 0, 0], &[0, 1]).is_ok());
    assert!(parse(&[0, 0, 1, 1, 0, 0], &[0, 1]).is_err());
    // The advertised set is a protocol input too; do not use binary_search on
    // an unsorted set and silently select the wrong common version.
    assert!(parse(&body, &[0, 2, 1]).is_err());
}

#[test]
fn auth_and_describe_bodies_validate_lengths_and_fields() {
    let start = parse_auth_start_response(&{
        let mut body = vec![1];
        body.extend_from_slice(&60u16.to_be_bytes());
        body.extend_from_slice(&[7u8; 16]);
        body.extend_from_slice(&3u16.to_be_bytes());
        body.extend_from_slice(&[9, 8, 7]);
        body
    })
    .unwrap();
    assert_eq!(start.algo_version, 1);
    assert_eq!(start.ttl_seconds, 60);
    assert_eq!(start.salt, [7u8; 16]);
    assert_eq!(start.challenge_token, vec![9, 8, 7]);
    assert!(parse_auth_start_response(&[0u8; 21]).is_err());
    let mut invalid = [0u8; 22];
    invalid[20] = 1;
    invalid[0] = 1;
    assert!(parse_auth_start_response(&invalid).is_err());
    invalid[2] = 1;
    invalid[0] = 2;
    assert!(parse_auth_start_response(&invalid).is_err());
    assert_eq!(parse_auth_finish_response(&5u64.to_be_bytes()).unwrap(), 5);
    assert!(parse_auth_finish_response(&0u64.to_be_bytes()).is_err());
    assert_eq!(parse_session_close_notice_body(&[0, 6]).unwrap(), 6);
    assert!(parse_session_close_notice_body(&[0]).is_err());

    let mut describe = Vec::new();
    describe.extend_from_slice(&1024u64.to_be_bytes());
    describe.extend_from_slice(&1u16.to_be_bytes());
    describe.extend_from_slice(&0u16.to_be_bytes());
    describe.extend_from_slice(&[3u8; 16]);
    let metadata = parse_session_describe_response(&describe).unwrap();
    assert_eq!(metadata.disk_size_bytes, 1024);
    assert!(metadata.read_only);
    assert_eq!(metadata.backend_id, [3u8; 16]);
    let mut bad = describe.clone();
    bad[10] = 1;
    assert!(parse_session_describe_response(&bad).is_err());
    let mut bad = describe.clone();
    bad[8] = 2;
    assert!(parse_session_describe_response(&bad).is_err());
    let mut zero = describe;
    zero[0..8].copy_from_slice(&0u64.to_be_bytes());
    assert!(matches!(
        parse_session_describe_response(&zero),
        Err(NetworkClientError::Protocol(_))
    ));
}

#[test]
fn data_plane_headers_and_status_mapping() {
    assert_eq!(build_read_body(5, 64).unwrap().len(), 12);
    assert!(build_read_body(5, 0).is_err());
    assert!(build_read_body(5, MAX_DATA_PLANE_RAW_BYTES + 1).is_err());
    let write = build_write_body(5, 3, 0, &[1, 2, 3]).unwrap();
    assert_eq!(write.len(), 16);
    assert_eq!(&write[13..], &[1, 2, 3]);
    assert!(build_write_body(5, 3, 0, &[1, 2]).is_err());
    assert!(build_write_body(5, 3, 1, &[]).is_err());

    assert_eq!(
        map_auth_status(STATUS_AUTH_FAILED, "ABCDEFGHIJKLMNOP", "auth_start"),
        NetworkClientError::UnauthorizedDisk {
            disk_id: "ABCDEFGHIJKLMNOP".to_owned()
        }
    );
    assert_eq!(
        map_auth_status(STATUS_INVALID_REQUEST, "ABCDEFGHIJKLMNOP", "auth_start"),
        NetworkClientError::InvalidState("auth_start")
    );
    assert_eq!(
        map_auth_status(STATUS_INVALID_REQUEST, "ABCDEFGHIJKLMNOP", "auth_finish"),
        NetworkClientError::InvalidState("auth_finish")
    );
    for status in [
        STATUS_AUTH_EXPIRED,
        STATUS_AUTH_CHALLENGE_INVALID,
        STATUS_AUTH_ID_INVALID,
        STATUS_AUTH_ID_EXPIRED,
    ] {
        assert!(matches!(
            map_auth_status(status, "ABCDEFGHIJKLMNOP", "auth_start"),
            NetworkClientError::Protocol(_)
        ));
    }
    assert_eq!(
        map_auth_status(STATUS_SESSION_UNAVAILABLE, "ABCDEFGHIJKLMNOP", "auth_start"),
        NetworkClientError::SessionUnavailable
    );
    assert_eq!(
        status_error(STATUS_SESSION_UNAVAILABLE, "read_at"),
        NetworkClientError::SessionUnavailable
    );
    assert_eq!(
        status_error(STATUS_COMPRESSION_VERSION_MISMATCH, "x"),
        NetworkClientError::CompressionVersionMismatch
    );
    assert_eq!(
        status_error(STATUS_IO_READ_ONLY, "write_at"),
        NetworkClientError::InvalidIo("read_only")
    );
    assert_eq!(
        status_error(STATUS_IO_FAILED, "read_at"),
        NetworkClientError::IoFailed
    );
    assert!(matches!(
        status_error(STATUS_BAD_BODY, "x"),
        NetworkClientError::Protocol(_)
    ));
}

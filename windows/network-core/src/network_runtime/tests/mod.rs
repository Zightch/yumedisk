//! Shared harness for the network runtime tests.

use super::*;
use crate::hello_client::expect_client_hello;
use crate::protocol_client::ClientOperationCode;
use crate::protocol_client::FLAG_RESPONSE;
use crate::protocol_client::HEADER_SIZE;
use crate::protocol_client::PROTOCOL_VERSION;
use crate::protocol_client::ProtocolHeader;
use crate::protocol_client::ProtocolStatusCode;
use crate::protocol_client::parse_request_header;
use crate::transport_client::MAX_FRAME_PAYLOAD_BYTES;
use crate::transport_client::read_frame_into;
use crate::transport_client::write_frame;
use std::thread;

const CLAIM_CODE: &str =
    "A1b2C3d4E5f6G7h8abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789ab";

fn response(
    operation: ClientOperationCode,
    request_id: u64,
    session_id: u64,
    body: &[u8],
) -> Vec<u8> {
    ProtocolHeader {
        protocol_version: PROTOCOL_VERSION,
        header_len: HEADER_SIZE as u8,
        op_code: operation,
        flags: FLAG_RESPONSE,
        status_code: ProtocolStatusCode::Ok,
        reserved: 0,
        request_id,
        session_id,
    }
    .encode(body)
}

fn serve_initial_attach(mut stream: std::net::TcpStream) {
    expect_client_hello(&mut stream);
    let mut buffer = vec![0u8; MAX_FRAME_PAYLOAD_BYTES];
    serve_attach(&mut stream, &mut buffer, 77);
    thread::sleep(Duration::from_millis(100));
}

fn serve_attach(stream: &mut std::net::TcpStream, buffer: &mut [u8], session_id: u64) {
    let auth_start = read_next_auth_start(stream, buffer);
    let auth_start_header = parse_request_header(&auth_start).expect("auth start should parse");
    assert_eq!(auth_start_header.op_code, ClientOperationCode::AuthStart);
    let mut auth_start_body = Vec::new();
    auth_start_body.push(1);
    auth_start_body.extend_from_slice(&16u16.to_be_bytes());
    auth_start_body.extend_from_slice(&[7u8; 16]);
    auth_start_body.extend_from_slice(&3u16.to_be_bytes());
    auth_start_body.extend_from_slice(b"tok");
    write_frame(
        &mut *stream,
        &response(
            ClientOperationCode::AuthStart,
            auth_start_header.request_id,
            0,
            &auth_start_body,
        ),
    )
    .expect("auth start response should arrive");

    let auth_finish = read_frame_into(&mut *stream, buffer)
        .expect("auth finish should arrive")
        .to_vec();
    let auth_finish_header = parse_request_header(&auth_finish).expect("auth finish should parse");
    assert_eq!(auth_finish_header.op_code, ClientOperationCode::AuthFinish);
    write_frame(
        &mut *stream,
        &response(
            ClientOperationCode::AuthFinish,
            auth_finish_header.request_id,
            0,
            &1u64.to_be_bytes(),
        ),
    )
    .expect("auth finish response should arrive");

    let session_open = read_frame_into(&mut *stream, buffer)
        .expect("session open should arrive")
        .to_vec();
    let session_open_header =
        parse_request_header(&session_open).expect("session open should parse");
    assert_eq!(
        session_open_header.op_code,
        ClientOperationCode::SessionOpen
    );
    write_frame(
        &mut *stream,
        &response(
            ClientOperationCode::SessionOpen,
            session_open_header.request_id,
            session_id,
            &[],
        ),
    )
    .expect("session open response should arrive");

    let renegotiate = read_frame_into(&mut *stream, buffer)
        .expect("renegotiate should arrive")
        .to_vec();
    let renegotiate_header = parse_request_header(&renegotiate).expect("renegotiate should parse");
    assert_eq!(
        renegotiate_header.op_code,
        ClientOperationCode::CompactRenegotiate
    );
    let mut renegotiate_body = Vec::new();
    renegotiate_body.extend_from_slice(&1u16.to_be_bytes());
    renegotiate_body.push(2);
    renegotiate_body.push(0);
    renegotiate_body.extend_from_slice(&0u16.to_be_bytes());
    renegotiate_body.extend_from_slice(&1u16.to_be_bytes());
    write_frame(
        &mut *stream,
        &response(
            ClientOperationCode::CompactRenegotiate,
            renegotiate_header.request_id,
            session_id,
            &renegotiate_body,
        ),
    )
    .expect("renegotiate response should arrive");

    let resume = read_frame_into(&mut *stream, buffer)
        .expect("resume should arrive")
        .to_vec();
    let resume_header = parse_request_header(&resume).expect("resume should parse");
    assert_eq!(resume_header.op_code, ClientOperationCode::SessionResume);
    write_frame(
        &mut *stream,
        &response(
            ClientOperationCode::SessionResume,
            resume_header.request_id,
            session_id,
            &[],
        ),
    )
    .expect("resume response should arrive");

    let describe = read_frame_into(&mut *stream, buffer)
        .expect("session describe should arrive")
        .to_vec();
    let describe_header = parse_request_header(&describe).expect("describe should parse");
    assert_eq!(
        describe_header.op_code,
        ClientOperationCode::SessionDescribe
    );
    let mut describe_body = Vec::new();
    describe_body.extend_from_slice(&4096u64.to_be_bytes());
    describe_body.extend_from_slice(&0u16.to_be_bytes());
    describe_body.extend_from_slice(&0u16.to_be_bytes());
    describe_body.extend_from_slice(&[9u8; 16]);
    write_frame(
        &mut *stream,
        &response(
            ClientOperationCode::SessionDescribe,
            describe_header.request_id,
            session_id,
            &describe_body,
        ),
    )
    .expect("describe response should arrive");
}

fn read_next_auth_start(stream: &mut std::net::TcpStream, buffer: &mut [u8]) -> Vec<u8> {
    loop {
        let request = read_frame_into(&mut *stream, buffer)
            .expect("control request should arrive")
            .to_vec();
        let header = parse_request_header(&request).expect("control request should parse");
        if header.op_code == ClientOperationCode::ConnHeartbeat {
            write_frame(
                &mut *stream,
                &response(
                    ClientOperationCode::ConnHeartbeat,
                    header.request_id,
                    0,
                    &[],
                ),
            )
            .expect("heartbeat response should send");
            continue;
        }
        return request;
    }
}

mod endpoint;
mod one_shot;
mod recovery;
mod session;

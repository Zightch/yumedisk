#!/usr/bin/env python3
"""Interactive TCP fault proxy for YumeDisk protocol testing.

In the default protocol-aware mode the proxy never splits or rebuilds a frame
incorrectly: it reads the complete two-byte length-prefixed frame, optionally
changes protocol bytes, and writes a complete frame to the other side. With
`--raw` it relays raw TCP bytes for TLS/bootstrap fault tests; only chunk-level
drop and delay apply in that mode. This is a test tool only and is not used by
production clients.

Examples:
  python tools/yumedisk_fault_proxy.py --listen 127.0.0.1:10715 \
      --upstream 127.0.0.1:10711 --log-file proxy.jsonl
  python tools/yumedisk_fault_proxy.py --listen 127.0.0.1:10716 \
      --upstream 127.0.0.1:10712 --raw --fault drop --direction c2s
  fault set session-describe-reserved --occurrence 1
  fault set session-describe-size --disk-id A1Disk0000000001
  fault set open-rejected --occurrence 2
  fault clear
  stats
  connections
  disconnect all
  quit
"""

from __future__ import annotations

import argparse
import json
import shlex
import socket
import socketserver
import sys
import threading
import time
from dataclasses import dataclass, replace
from datetime import datetime, timezone
from pathlib import Path
from typing import Optional


FRAME_PREFIX_BYTES = 4
MAX_PAYLOAD_BYTES = 65_536 + 1_024
HELLO_MAGIC = b"YDHL"
HELLO_HEADER_BYTES = 12
MAX_HELLO_BODY_BYTES = 64 * 1024
PROTOCOL_VERSION = 5
HEADER_BYTES = 24
FLAG_RESPONSE = 1
FLAG_NOTICE = 2

OPCODES = {
    "auth-start": 0x01,
    "auth-finish": 0x02,
    "session-open": 0x03,
    "session-describe": 0x04,
    "session-close-notice": 0x05,
    "session-data-changed-notice": 0x06,
    "session-pause": 0x07,
    "session-resume": 0x08,
    "compact-renegotiate": 0x09,
    "read-at": 0x10,
    "write-at": 0x11,
    "conn-heartbeat": 0x12,
}
OPCODE_NAMES = {value: key for key, value in OPCODES.items()}

FAULTS = {
    "none",
    "drop",
    "delay",
    "header-reserved",
    "session-describe-reserved",
    "session-describe-size",
    "response-status",
    "auth-failed",
    "open-rejected",
    "session-close",
}

DEFAULT_STATUS = {
    "auth-failed": 0x1101,
    "open-rejected": 0x1202,
}


def utc_now() -> str:
    return datetime.now(timezone.utc).isoformat(timespec="milliseconds")


def parse_endpoint(value: str) -> tuple[str, int]:
    value = value.strip()
    if value.startswith("["):
        closing = value.find("]")
        if closing < 0 or closing + 2 > len(value) or value[closing + 1] != ":":
            raise ValueError(f"invalid endpoint: {value}")
        host = value[1:closing]
        port_text = value[closing + 2 :]
    else:
        try:
            host, port_text = value.rsplit(":", 1)
        except ValueError as error:
            raise ValueError(f"invalid endpoint: {value}") from error
    port = int(port_text)
    if not host or not 1 <= port <= 65_535:
        raise ValueError(f"invalid endpoint: {value}")
    return host, port


def recv_exact(sock: socket.socket, size: int) -> Optional[bytes]:
    data = bytearray()
    while len(data) < size:
        chunk = sock.recv(size - len(data))
        if not chunk:
            if not data:
                return None
            raise ConnectionError("peer closed in the middle of a frame")
        data.extend(chunk)
    return bytes(data)


def recv_frame(sock: socket.socket) -> Optional[bytes]:
    prefix = recv_exact(sock, FRAME_PREFIX_BYTES)
    if prefix is None:
        return None
    payload_size = int.from_bytes(prefix, "big") + 1
    if not 1 <= payload_size <= MAX_PAYLOAD_BYTES:
        raise ValueError(f"invalid payload size: {payload_size}")
    payload = recv_exact(sock, payload_size)
    if payload is None:
        raise ConnectionError("peer closed before the frame payload")
    return payload


def recv_hello(sock: socket.socket) -> Optional[bytes]:
    header = recv_exact(sock, HELLO_HEADER_BYTES)
    if header is None:
        return None
    if header[:4] != HELLO_MAGIC:
        raise ValueError("invalid YumeDisk hello magic")
    body_size = int.from_bytes(header[8:12], "big")
    if body_size > MAX_HELLO_BODY_BYTES:
        raise ValueError(f"hello body is too large: {body_size}")
    body = recv_exact(sock, body_size)
    if body is None:
        raise ConnectionError("peer closed before the hello body")
    return header + body


def encode_frame(payload: bytes) -> bytes:
    if not 1 <= len(payload) <= MAX_PAYLOAD_BYTES:
        raise ValueError(f"invalid payload size: {len(payload)}")
    return (len(payload) - 1).to_bytes(4, "big") + payload


def read_u64(payload: bytes, start: int) -> int:
    if len(payload) < start + 8:
        return 0
    return int.from_bytes(payload[start : start + 8], "big")


def opcode_name(opcode: Optional[int]) -> str:
    if opcode is None:
        return "short-payload"
    return OPCODE_NAMES.get(opcode, f"0x{opcode:02x}")


@dataclass(frozen=True)
class FaultConfig:
    name: str = "none"
    direction: str = "s2c"
    opcodes: tuple[int, ...] = ()
    occurrence: int = 1
    session_id: Optional[int] = None
    disk_id: Optional[str] = None
    delay_ms: int = 0
    status: Optional[int] = None
    size: Optional[int] = None
    size_delta: int = 1
    close_reason: int = 6


@dataclass
class ProxyStats:
    accepted: int = 0
    active: int = 0
    max_active: int = 0
    closed: int = 0
    frames_c2s: int = 0
    frames_s2c: int = 0
    bytes_c2s: int = 0
    bytes_s2c: int = 0


class JsonLogger:
    def __init__(self, path: Optional[str]) -> None:
        self._lock = threading.Lock()
        self._file = None
        if path:
            log_path = Path(path)
            log_path.parent.mkdir(parents=True, exist_ok=True)
            self._file = log_path.open("a", encoding="utf-8", buffering=1)

    def write(self, event: str, **fields: object) -> None:
        record = {"ts": utc_now(), "event": event, **fields}
        line = json.dumps(record, ensure_ascii=True, sort_keys=True)
        with self._lock:
            if self._file is not None:
                self._file.write(line + "\n")
            print(line, flush=True)

    def write_file_only(self, event: str, **fields: object) -> None:
        if self._file is None:
            return
        record = {"ts": utc_now(), "event": event, **fields}
        line = json.dumps(record, ensure_ascii=True, sort_keys=True)
        with self._lock:
            if self._file is not None:
                self._file.write(line + "\n")

    def close(self) -> None:
        with self._lock:
            if self._file is not None:
                self._file.close()
                self._file = None


class FaultController:
    def __init__(self, logger: JsonLogger, initial: FaultConfig) -> None:
        self._lock = threading.Lock()
        self._logger = logger
        self._config = initial
        self._matched_count = 0
        self._injected_count = 0

    def get(self) -> tuple[FaultConfig, int, int]:
        with self._lock:
            return self._config, self._matched_count, self._injected_count

    def set(self, config: FaultConfig) -> None:
        if config.name not in FAULTS:
            raise ValueError(f"unknown fault: {config.name}")
        if config.direction not in {"c2s", "s2c", "both"}:
            raise ValueError(f"invalid direction: {config.direction}")
        if config.occurrence < 0:
            raise ValueError("occurrence must be zero or positive")
        if config.delay_ms < 0:
            raise ValueError("delay-ms must be non-negative")
        if config.disk_id is not None and (
            len(config.disk_id) != 16
            or not config.disk_id.isascii()
            or not config.disk_id.isalnum()
        ):
            raise ValueError("disk-id must be exactly 16 ASCII alphanumeric characters")
        if config.name == "response-status" and config.status is None:
            raise ValueError("response-status requires --status")
        if config.name == "session-close" and config.direction == "c2s":
            raise ValueError("session-close must be injected toward the client")
        with self._lock:
            self._config = config
            self._matched_count = 0
            self._injected_count = 0
        self._logger.write("fault_configured", config=vars(config))

    def clear(self) -> None:
        self.set(FaultConfig())

    def match_raw(self, direction: str, connection_id: int) -> Optional[FaultConfig]:
        with self._lock:
            config = self._config
            if config.name not in {"drop", "delay"}:
                return None
            if config.direction not in {"both", direction}:
                return None
            self._matched_count += 1
            match_number = self._matched_count
            if config.occurrence != 0 and match_number != config.occurrence:
                return None
            self._injected_count += 1
            self._logger.write(
                "fault_matched_raw",
                connection_id=connection_id,
                direction=direction,
                occurrence=match_number,
                fault=config.name,
            )
            return config

    def apply(
        self,
        payload: bytes,
        direction: str,
        connection_id: int,
        info: Optional[dict[str, object]] = None,
    ) -> tuple[list[bytes], bool]:
        if info is None:
            info = frame_info(payload)
        with self._lock:
            config = self._config
            if not self._matches(config, info, direction):
                return [payload], False
            self._matched_count += 1
            match_number = self._matched_count
            selected = config.occurrence == 0 or match_number == config.occurrence
            if not selected:
                return [payload], False
            self._injected_count += 1
            self._logger.write(
                "fault_matched",
                connection_id=connection_id,
                direction=direction,
                occurrence=match_number,
                fault=config.name,
                **info,
            )

        if config.name == "none":
            return [payload], False
        if config.name == "drop":
            self._logger.write("fault_drop", connection_id=connection_id, direction=direction)
            return [], True
        if config.name == "delay":
            if config.delay_ms:
                time.sleep(config.delay_ms / 1000)
            self._logger.write(
                "fault_delay",
                connection_id=connection_id,
                direction=direction,
                delay_ms=config.delay_ms,
            )
            return [payload], False

        mutated = bytearray(payload)
        if config.name == "header-reserved":
            require_header(mutated)
            mutated[6:8] = (1).to_bytes(2, "big")
        elif config.name == "session-describe-reserved":
            require_session_describe(mutated)
            mutated[HEADER_BYTES + 10 : HEADER_BYTES + 12] = (1).to_bytes(2, "big")
        elif config.name == "session-describe-size":
            require_session_describe(mutated)
            old_size = int.from_bytes(mutated[HEADER_BYTES : HEADER_BYTES + 8], "big")
            new_size = config.size if config.size is not None else old_size + config.size_delta
            if new_size < 0 or new_size > 0xFFFFFFFFFFFFFFFF:
                raise ValueError("session describe size is out of range")
            mutated[HEADER_BYTES : HEADER_BYTES + 8] = new_size.to_bytes(8, "big")
        elif config.name in {"response-status", "auth-failed", "open-rejected"}:
            require_response(mutated)
            status = config.status or DEFAULT_STATUS.get(config.name)
            if status is None or not 0 <= status <= 0xFFFF:
                raise ValueError("response status is required and must fit u16")
            mutated[4:6] = status.to_bytes(2, "big")
        elif config.name == "session-close":
            require_response(mutated)
            session_id = read_u64(mutated, 16)
            if session_id == 0:
                raise ValueError("cannot synthesize a close notice without a session id")
            notice = build_close_notice(session_id, config.close_reason)
            self._logger.write(
                "fault_session_close_notice",
                connection_id=connection_id,
                session_id=session_id,
                reason=config.close_reason,
            )
            return [payload, notice], False

        changed = bytes(mutated)
        changed_info = frame_info(changed)
        if info.get("disk_id") is not None:
            changed_info["disk_id"] = info["disk_id"]
        self._logger.write(
            "fault_mutated",
            connection_id=connection_id,
            direction=direction,
            fault=config.name,
            **changed_info,
        )
        return [changed], False

    @staticmethod
    def _matches(config: FaultConfig, info: dict[str, object], direction: str) -> bool:
        if config.name == "none":
            return False
        if config.direction not in {"both", direction}:
            return False
        if config.opcodes and info.get("opcode_value") not in config.opcodes:
            return False
        if config.session_id is not None and info.get("session_id") != config.session_id:
            return False
        if config.disk_id is not None and info.get("disk_id") != config.disk_id:
            return False
        return True


def frame_info(payload: bytes) -> dict[str, object]:
    opcode = payload[2] if len(payload) > 2 else None
    flags = payload[3] if len(payload) > 3 else None
    return {
        "payload_bytes": len(payload),
        "opcode": opcode_name(opcode),
        "opcode_value": opcode,
        "flags": flags,
        "status_code": int.from_bytes(payload[4:6], "big") if len(payload) >= 6 else None,
        "response": bool(flags is not None and flags & FLAG_RESPONSE),
        "notice": bool(flags is not None and flags & FLAG_NOTICE),
        "request_id": read_u64(payload, 8),
        "session_id": read_u64(payload, 16),
    }


def require_header(payload: bytearray) -> None:
    if len(payload) < HEADER_BYTES:
        raise ValueError("payload is shorter than protocol header")


def require_response(payload: bytearray) -> None:
    require_header(payload)
    if not payload[3] & FLAG_RESPONSE:
        raise ValueError("matched frame is not a response")


def require_session_describe(payload: bytearray) -> None:
    require_response(payload)
    if payload[2] != OPCODES["session-describe"] or len(payload) < HEADER_BYTES + 28:
        raise ValueError("matched frame is not a SessionDescribe response")


def build_close_notice(session_id: int, reason: int) -> bytes:
    if session_id == 0 or not 0 <= reason <= 0xFFFF:
        raise ValueError("invalid close notice fields")
    payload = bytearray(HEADER_BYTES + 2)
    payload[0] = PROTOCOL_VERSION
    payload[1] = HEADER_BYTES
    payload[2] = OPCODES["session-close-notice"]
    payload[3] = FLAG_NOTICE
    payload[16:24] = session_id.to_bytes(8, "big")
    payload[HEADER_BYTES:] = reason.to_bytes(2, "big")
    return bytes(payload)


class ProtocolTracker:
    def __init__(self) -> None:
        self._lock = threading.Lock()
        self._request_disks: dict[tuple[int, int, int], str] = {}
        self._auth_disks: dict[tuple[int, int], str] = {}
        self._session_disks: dict[tuple[int, int], str] = {}

    def observe(
        self,
        connection_id: int,
        direction: str,
        payload: bytes,
    ) -> dict[str, object]:
        info = frame_info(payload)
        opcode = info["opcode_value"]
        request_id = int(info["request_id"])
        session_id = int(info["session_id"])
        status = int.from_bytes(payload[4:6], "big") if len(payload) >= HEADER_BYTES else 0
        disk_id: Optional[str] = None

        with self._lock:
            if session_id:
                disk_id = self._session_disks.get((connection_id, session_id))

            if direction == "c2s" and opcode == OPCODES["auth-start"]:
                disk_id = parse_ascii_disk_id(payload[HEADER_BYTES : HEADER_BYTES + 16])
                if disk_id is not None and request_id:
                    self._request_disks[(connection_id, opcode, request_id)] = disk_id
            elif direction == "c2s" and opcode == OPCODES["auth-finish"]:
                disk_id = parse_auth_finish_disk_id(payload)
                if disk_id is not None and request_id:
                    self._request_disks[(connection_id, opcode, request_id)] = disk_id
            elif direction == "c2s" and opcode == OPCODES["session-open"]:
                auth_id = read_u64(payload, HEADER_BYTES)
                disk_id = self._auth_disks.pop((connection_id, auth_id), None)
                if disk_id is not None and request_id:
                    self._request_disks[(connection_id, opcode, request_id)] = disk_id
            elif direction == "s2c" and request_id and isinstance(opcode, int):
                disk_id = self._request_disks.pop(
                    (connection_id, opcode, request_id),
                    disk_id,
                )
                if status == 0 and disk_id is not None:
                    if opcode == OPCODES["auth-finish"]:
                        auth_id = read_u64(payload, HEADER_BYTES)
                        if auth_id:
                            self._auth_disks[(connection_id, auth_id)] = disk_id
                    elif opcode == OPCODES["session-open"] and session_id:
                        self._session_disks[(connection_id, session_id)] = disk_id

            if disk_id is None and session_id:
                disk_id = self._session_disks.get((connection_id, session_id))
            if (
                opcode == OPCODES["session-close-notice"]
                and session_id
            ):
                self._session_disks.pop((connection_id, session_id), None)

        if disk_id is not None:
            info["disk_id"] = disk_id
        return info

    def remove_connection(self, connection_id: int) -> None:
        with self._lock:
            self._request_disks = {
                key: value
                for key, value in self._request_disks.items()
                if key[0] != connection_id
            }
            self._auth_disks = {
                key: value
                for key, value in self._auth_disks.items()
                if key[0] != connection_id
            }
            self._session_disks = {
                key: value
                for key, value in self._session_disks.items()
                if key[0] != connection_id
            }

    def snapshot(self) -> list[dict[str, object]]:
        with self._lock:
            return [
                {
                    "connection_id": connection_id,
                    "session_id": session_id,
                    "disk_id": disk_id,
                }
                for (connection_id, session_id), disk_id in sorted(self._session_disks.items())
            ]


def parse_ascii_disk_id(value: bytes) -> Optional[str]:
    if len(value) != 16 or not all(byte < 128 and chr(byte).isalnum() for byte in value):
        return None
    return value.decode("ascii")


def parse_auth_finish_disk_id(payload: bytes) -> Optional[str]:
    if len(payload) < HEADER_BYTES + 2:
        return None
    token_size = int.from_bytes(payload[HEADER_BYTES : HEADER_BYTES + 2], "big")
    token_start = HEADER_BYTES + 2
    token_end = token_start + token_size
    disk_start = token_start + 17
    disk_end = disk_start + 16
    if token_end > len(payload) or disk_end > token_end:
        return None
    return parse_ascii_disk_id(payload[disk_start:disk_end])


class ProxyState:
    def __init__(
        self,
        logger: JsonLogger,
        controller: FaultController,
        raw_mode: bool = False,
    ) -> None:
        self.logger = logger
        self.controller = controller
        self.raw_mode = raw_mode
        self.tracker = ProtocolTracker()
        self.stats = ProxyStats()
        self._lock = threading.Lock()
        self._next_connection_id = 1
        self._connections: dict[int, tuple[socket.socket, socket.socket]] = {}

    def new_connection_id(self) -> int:
        with self._lock:
            connection_id = self._next_connection_id
            self._next_connection_id += 1
            self.stats.accepted += 1
            self.stats.active += 1
            self.stats.max_active = max(self.stats.max_active, self.stats.active)
            return connection_id

    def close_connection(self) -> None:
        with self._lock:
            self.stats.active -= 1
            self.stats.closed += 1

    def register_connection(
        self,
        connection_id: int,
        client: socket.socket,
        upstream: socket.socket,
    ) -> None:
        with self._lock:
            self._connections[connection_id] = (client, upstream)

    def unregister_connection(self, connection_id: int) -> None:
        with self._lock:
            self._connections.pop(connection_id, None)
        self.tracker.remove_connection(connection_id)

    def connection_ids(self) -> list[int]:
        with self._lock:
            return sorted(self._connections)

    def disconnect(self, connection_id: Optional[int]) -> list[int]:
        with self._lock:
            if connection_id is None:
                selected = list(self._connections.items())
            else:
                sockets = self._connections.get(connection_id)
                selected = [] if sockets is None else [(connection_id, sockets)]
        for _, sockets in selected:
            for sock in sockets:
                close_socket(sock)
        disconnected = [current_id for current_id, _ in selected]
        if disconnected:
            self.logger.write("connections_disconnected", connection_ids=disconnected)
        return disconnected

    def record_frame(self, direction: str, payload_size: int) -> None:
        with self._lock:
            if direction == "c2s":
                self.stats.frames_c2s += 1
                self.stats.bytes_c2s += payload_size
            else:
                self.stats.frames_s2c += 1
                self.stats.bytes_s2c += payload_size

    def snapshot(self) -> dict[str, object]:
        with self._lock:
            stats = vars(replace(self.stats)).copy()
        config, matched, injected = self.controller.get()
        stats.update(
            {
                "fault": vars(config),
                "fault_matched": matched,
                "fault_injected": injected,
            }
        )
        return stats

    def reset_stats(self) -> None:
        with self._lock:
            active = self.stats.active
            self.stats = ProxyStats(active=active, max_active=active)


class ProxyHandler(socketserver.BaseRequestHandler):
    def handle(self) -> None:
        state: ProxyState = self.server.proxy_state  # type: ignore[attr-defined]
        upstream_host, upstream_port = self.server.upstream  # type: ignore[attr-defined]
        connection_id = state.new_connection_id()
        client = self.request
        upstream: Optional[socket.socket] = None
        stop = threading.Event()
        try:
            upstream = socket.create_connection((upstream_host, upstream_port), timeout=10)
            upstream.settimeout(None)
            state.register_connection(connection_id, client, upstream)
            state.logger.write(
                "connection_open",
                connection_id=connection_id,
                client=self.client_address,
                upstream=f"{upstream_host}:{upstream_port}",
            )
            relay_fn = relay_raw if state.raw_mode else relay
            threads = [
                threading.Thread(
                    target=relay_fn,
                    args=(client, upstream, "c2s", connection_id, state, stop),
                    daemon=True,
                ),
                threading.Thread(
                    target=relay_fn,
                    args=(upstream, client, "s2c", connection_id, state, stop),
                    daemon=True,
                ),
            ]
            for thread in threads:
                thread.start()
            for thread in threads:
                thread.join()
        except Exception as error:
            state.logger.write(
                "connection_error",
                connection_id=connection_id,
                error=f"{type(error).__name__}: {error}",
            )
        finally:
            stop.set()
            close_socket(client)
            if upstream is not None:
                close_socket(upstream)
            state.unregister_connection(connection_id)
            state.close_connection()
            state.logger.write("connection_close", connection_id=connection_id)


def relay_raw(
    source: socket.socket,
    destination: socket.socket,
    direction: str,
    connection_id: int,
    state: ProxyState,
    stop: threading.Event,
) -> None:
    """Raw TCP passthrough for TLS/bootstrap fault tests.

    Only drop and delay are meaningful here: drop discards matching chunks
    without closing the connection, while delay holds them briefly. Frame-level
    faults need the protocol-aware relay.
    """
    try:
        while not stop.is_set():
            data = source.recv(65_536)
            if not data:
                break
            config = state.controller.match_raw(direction, connection_id)
            if config is not None:
                if config.name == "drop":
                    state.logger.write(
                        "fault_drop_raw",
                        connection_id=connection_id,
                        direction=direction,
                        bytes=len(data),
                    )
                    continue
                if config.delay_ms:
                    time.sleep(config.delay_ms / 1000)
                state.logger.write(
                    "fault_delay_raw",
                    connection_id=connection_id,
                    direction=direction,
                    delay_ms=config.delay_ms,
                    bytes=len(data),
                )
            destination.sendall(data)
    except OSError as error:
        if not stop.is_set():
            state.logger.write(
                "relay_raw_error",
                connection_id=connection_id,
                direction=direction,
                error=f"{type(error).__name__}: {error}",
            )
    finally:
        stop.set()
        close_socket(source)
        close_socket(destination)


def relay(
    source: socket.socket,
    destination: socket.socket,
    direction: str,
    connection_id: int,
    state: ProxyState,
    stop: threading.Event,
) -> None:
    try:
        hello = recv_hello(source)
        if hello is None:
            return
        destination.sendall(hello)
        state.logger.write(
            "hello",
            connection_id=connection_id,
            direction=direction,
            version=hello[4],
            message_type=hello[5],
            status=int.from_bytes(hello[6:8], "big"),
            body_bytes=len(hello) - HELLO_HEADER_BYTES,
        )
        while not stop.is_set():
            payload = recv_frame(source)
            if payload is None:
                break
            state.record_frame(direction, len(payload))
            info = state.tracker.observe(connection_id, direction, payload)
            state.logger.write_file_only(
                "frame",
                connection_id=connection_id,
                direction=direction,
                **info,
            )
            outputs, close_after = state.controller.apply(
                payload,
                direction,
                connection_id,
                info,
            )
            for output in outputs:
                destination.sendall(encode_frame(output))
            if close_after:
                break
    except (ConnectionError, OSError, ValueError) as error:
        if not stop.is_set():
            state.logger.write(
                "relay_error",
                connection_id=connection_id,
                direction=direction,
                error=f"{type(error).__name__}: {error}",
            )
    finally:
        stop.set()
        close_socket(source)
        close_socket(destination)


def close_socket(sock: socket.socket) -> None:
    try:
        sock.shutdown(socket.SHUT_RDWR)
    except OSError:
        pass
    try:
        sock.close()
    except OSError:
        pass


class ThreadingProxyServer(socketserver.ThreadingTCPServer):
    allow_reuse_address = True
    daemon_threads = True

    def __init__(self, address: tuple[str, int], handler_class, upstream, proxy_state):
        if ":" in address[0]:
            self.address_family = socket.AF_INET6
        self.upstream = upstream
        self.proxy_state = proxy_state
        super().__init__(address, handler_class)


def parse_opcodes(value: Optional[str]) -> tuple[int, ...]:
    if value is None:
        return ()
    opcodes = []
    for item in value.split(","):
        normalized = item.strip().lower()
        if not normalized:
            raise ValueError(f"invalid opcode list: {value}")
        opcodes.append(OPCODES[normalized] if normalized in OPCODES else int(normalized, 0))
    return tuple(opcodes)


def build_fault_from_args(args: argparse.Namespace) -> FaultConfig:
    name = args.fault
    opcodes = parse_opcodes(args.op)
    if not opcodes:
        if name in {"session-describe-reserved", "session-describe-size"}:
            opcodes = (OPCODES["session-describe"],)
        elif name == "auth-failed":
            opcodes = (OPCODES["auth-finish"],)
        elif name == "open-rejected":
            opcodes = (OPCODES["session-open"],)
        elif name == "session-close":
            opcodes = (OPCODES["read-at"],)
    status = args.status
    if status is not None:
        status = int(status, 0)
    session_id = int(args.session_id, 0) if args.session_id is not None else None
    size = int(args.size, 0) if args.size is not None else None
    return FaultConfig(
        name=name,
        direction=args.direction,
        opcodes=opcodes,
        occurrence=args.occurrence,
        session_id=session_id,
        disk_id=args.disk_id,
        delay_ms=args.delay_ms,
        status=status,
        size=size,
        size_delta=args.size_delta,
        close_reason=args.close_reason,
    )


def add_fault_arguments(parser: argparse.ArgumentParser, *, include_name: bool) -> None:
    if include_name:
        parser.add_argument("fault", choices=sorted(FAULTS))
    parser.add_argument("--direction", choices=("c2s", "s2c", "both"), default="s2c")
    parser.add_argument("--op", help="comma separated opcode names such as read-at,write-at, or integers")
    parser.add_argument("--occurrence", type=int, default=1, help="1-based match; 0 means every match")
    parser.add_argument("--session-id", help="only match this protocol session id")
    parser.add_argument("--disk-id", help="only match this tracked 16-character disk id")
    parser.add_argument("--delay-ms", type=int, default=0)
    parser.add_argument("--status", help="response status as decimal or 0x-prefixed integer")
    parser.add_argument("--size", help="SessionDescribe disk size as decimal or 0x-prefixed integer")
    parser.add_argument("--size-delta", type=int, default=1)
    parser.add_argument("--close-reason", type=lambda value: int(value, 0), default=6)


def make_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--listen", required=True, help="listen endpoint, e.g. 127.0.0.1:10715")
    parser.add_argument("--upstream", required=True, help="upstream endpoint")
    parser.add_argument("--log-file", help="JSONL frame log path")
    parser.add_argument("--raw", action="store_true", help="raw TCP passthrough mode for TLS/bootstrap")
    parser.add_argument("--fault", choices=sorted(FAULTS), default="none")
    add_fault_arguments(parser, include_name=False)
    return parser


def print_help() -> None:
    print(
        "Commands:\n"
        "  fault show\n"
        "  fault clear\n"
        "  fault set <name> [--direction c2s|s2c|both] [--op OPCODE]\n"
        "             [--occurrence N] [--session-id ID] [--delay-ms N]\n"
        "             [--disk-id DISK_ID]\n"
        "             [--status CODE] [--size BYTES] [--size-delta N]\n"
        "             [--close-reason CODE]\n"
        "  stats\n"
        "  stats reset\n"
        "  connections\n"
        "  routes\n"
        "  disconnect all|<connection-id>\n"
        "  help\n"
        "  quit\n\n"
        "Faults: " + ", ".join(sorted(FAULTS))
    )


def command_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(add_help=False)
    add_fault_arguments(parser, include_name=True)
    return parser


def run_shell(state: ProxyState, server: ThreadingProxyServer) -> None:
    print_help()
    parser = command_parser()
    while True:
        try:
            line = input("proxy> ")
        except EOFError:
            break
        try:
            tokens = shlex.split(line)
        except ValueError as error:
            print(f"command error: {error}")
            continue
        if not tokens:
            continue
        command = tokens[0].lower()
        if command in {"quit", "exit", "shutdown"}:
            break
        if command == "help":
            print_help()
            continue
        if command == "stats":
            if len(tokens) == 2 and tokens[1].lower() == "reset":
                state.reset_stats()
                print("stats reset")
                continue
            if len(tokens) != 1:
                print("command error: stats [reset]")
                continue
            print(json.dumps(state.snapshot(), ensure_ascii=True, sort_keys=True, indent=2))
            continue
        if command == "connections":
            print(json.dumps({"connection_ids": state.connection_ids()}, indent=2))
            continue
        if command == "routes":
            print(json.dumps({"sessions": state.tracker.snapshot()}, indent=2))
            continue
        if command == "disconnect":
            if len(tokens) != 2:
                print("command error: disconnect all|<connection-id>")
                continue
            try:
                connection_id = None if tokens[1].lower() == "all" else int(tokens[1], 0)
            except ValueError as error:
                print(f"command error: {error}")
                continue
            disconnected = state.disconnect(connection_id)
            print(json.dumps({"disconnected": disconnected}))
            continue
        if command != "fault":
            print("command error: use fault, stats, connections, routes, disconnect, help, or quit")
            continue
        if len(tokens) < 2:
            print("command error: fault show|clear|set ...")
            continue
        action = tokens[1].lower()
        if action == "show":
            config, matched, injected = state.controller.get()
            print(json.dumps({"config": vars(config), "matched": matched, "injected": injected}, indent=2))
            continue
        if action == "clear":
            state.controller.clear()
            print("fault cleared")
            continue
        if action != "set":
            print("command error: fault show|clear|set ...")
            continue
        try:
            args = parser.parse_args(tokens[2:])
            state.controller.set(build_fault_from_args(args))
            print("fault configured")
        except (SystemExit, ValueError) as error:
            if isinstance(error, SystemExit):
                print("command error: invalid fault options")
            else:
                print(f"command error: {error}")
    server.shutdown()


def main() -> int:
    parser = make_parser()
    args = parser.parse_args()
    try:
        listen = parse_endpoint(args.listen)
        upstream = parse_endpoint(args.upstream)
        initial_fault = build_fault_from_args(args)
        logger = JsonLogger(args.log_file)
        controller = FaultController(logger, initial_fault)
        state = ProxyState(logger, controller, raw_mode=args.raw)
        server = ThreadingProxyServer(listen, ProxyHandler, upstream, state)
    except (OSError, ValueError) as error:
        print(f"startup error: {error}", file=sys.stderr)
        return 2

    logger.write(
        "proxy_start",
        listen=f"{listen[0]}:{listen[1]}",
        upstream=f"{upstream[0]}:{upstream[1]}",
        fault=vars(initial_fault),
    )
    serve_thread = threading.Thread(target=server.serve_forever, name="yumedisk-proxy", daemon=True)
    serve_thread.start()
    try:
        run_shell(state, server)
    except KeyboardInterrupt:
        print()
    finally:
        server.server_close()
        logger.write("proxy_stop", stats=state.snapshot())
        logger.close()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

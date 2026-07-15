import json
import os
import secrets
import shlex
import sys
import threading
import time
import urllib.parse
import webbrowser
from dataclasses import dataclass
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer


TOKEN_TTL_SECONDS = 30
DEFAULT_BASE_URL = "http://127.0.0.1:39081"


@dataclass
class DiskRecord:
    disk_id: int
    display_name: str
    server_addr: str
    claim_code: str
    require_tls: bool


@dataclass
class TokenRecord:
    token: str
    disk_id: int
    expires_at: float


class SimulatorState:
    def __init__(self) -> None:
        self._lock = threading.Lock()
        self.base_url = DEFAULT_BASE_URL
        self._next_disk_id = 1
        self.disks: dict[int, DiskRecord] = {}
        self.tokens: dict[str, TokenRecord] = {}

    def set_base_url(self, base_url: str) -> None:
        with self._lock:
            self.base_url = base_url.rstrip("/")

    def get_base_url(self) -> str:
        with self._lock:
            return self.base_url

    def add_disk(
        self,
        display_name: str,
        server_addr: str,
        claim_code: str,
        require_tls: bool,
    ) -> DiskRecord:
        with self._lock:
            disk = DiskRecord(
                disk_id=self._next_disk_id,
                display_name=display_name,
                server_addr=server_addr,
                claim_code=claim_code,
                require_tls=require_tls,
            )
            self._next_disk_id += 1
            self.disks[disk.disk_id] = disk
            return disk

    def remove_disk(self, disk_id: int) -> bool:
        with self._lock:
            removed = self.disks.pop(disk_id, None)
            if removed is None:
                return False
            self.tokens = {
                token: record
                for token, record in self.tokens.items()
                if record.disk_id != disk_id
            }
            return True

    def list_disks(self, disk_id: int | None = None) -> list[DiskRecord]:
        with self._lock:
            if disk_id is None:
                return list(self.disks.values())
            disk = self.disks.get(disk_id)
            return [] if disk is None else [disk]

    def issue_token(self, disk_id: int) -> tuple[TokenRecord, DiskRecord]:
        with self._lock:
            self._prune_expired_locked()
            disk = self.disks.get(disk_id)
            if disk is None:
                raise KeyError("disk-not-found")
            token = secrets.token_urlsafe(18)
            record = TokenRecord(
                token=token,
                disk_id=disk_id,
                expires_at=time.time() + TOKEN_TTL_SECONDS,
            )
            self.tokens[token] = record
            return record, disk

    def remove_token(self, token: str) -> bool:
        with self._lock:
            self._prune_expired_locked()
            return self.tokens.pop(token, None) is not None

    def list_tokens(
        self, *, disk_id: int | None = None, token: str | None = None
    ) -> list[TokenRecord]:
        with self._lock:
            self._prune_expired_locked()
            records = list(self.tokens.values())
            if disk_id is not None:
                records = [record for record in records if record.disk_id == disk_id]
            if token is not None:
                records = [record for record in records if record.token == token]
            return records

    def get_entry_payload(self, token: str) -> dict[str, str | bool] | None:
        with self._lock:
            self._prune_expired_locked()
            record = self.tokens.get(token)
            if record is None:
                return None
            disk = self.disks.get(record.disk_id)
            if disk is None:
                self.tokens.pop(token, None)
                return None
            base_url = self.base_url
            return {
                "display_name": disk.display_name,
                "server_addr": disk.server_addr,
                "claim_code": disk.claim_code,
                "require_tls": disk.require_tls,
                "consume_url": f"{base_url}/api/browser-import/consume?token={urllib.parse.quote(token)}",
            }

    def consume_token(self, token: str) -> bool:
        with self._lock:
            self._prune_expired_locked()
            return self.tokens.pop(token, None) is not None

    def build_entry_url(self, token: str) -> str:
        return (
            f"{self.get_base_url()}/api/browser-import/entry"
            f"?token={urllib.parse.quote(token)}"
        )

    def build_protocol_url(self, token: str) -> str:
        entry_url = self.build_entry_url(token)
        encoded = urllib.parse.quote(entry_url, safe="")
        return f"yumedisk://import-network-disk?entry={encoded}"

    def _prune_expired_locked(self) -> None:
        now = time.time()
        expired = [
            token for token, record in self.tokens.items() if record.expires_at <= now
        ]
        for token in expired:
            self.tokens.pop(token, None)


class SimulatorHandler(BaseHTTPRequestHandler):
    state: SimulatorState

    def do_GET(self) -> None:
        parsed = urllib.parse.urlparse(self.path)
        if parsed.path != "/api/browser-import/entry":
            self._send_not_found()
            return

        query = urllib.parse.parse_qs(parsed.query)
        token = query.get("token", [None])[0]
        if not token:
            self._send_not_found()
            return

        payload = self.state.get_entry_payload(token)
        if payload is None:
            self._send_not_found()
            return

        body = json.dumps(payload).encode("utf-8")
        self.send_response(200)
        self.send_header("Content-Type", "application/json; charset=utf-8")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_POST(self) -> None:
        parsed = urllib.parse.urlparse(self.path)
        if parsed.path != "/api/browser-import/consume":
            self._send_not_found()
            return

        query = urllib.parse.parse_qs(parsed.query)
        token = query.get("token", [None])[0]
        if not token or not self.state.consume_token(token):
            self._send_not_found()
            return

        self.send_response(204)
        self.end_headers()

    def log_message(self, format: str, *args) -> None:
        return

    def _send_not_found(self) -> None:
        body = b'{"error":"not_found"}'
        self.send_response(404)
        self.send_header("Content-Type", "application/json; charset=utf-8")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)


def print_disk_rows(rows: list[DiskRecord]) -> None:
    print("disk_id\tdisplay_name\tserver_addr\tclaim_code\trequire_tls")
    for row in rows:
        print(
            f"{row.disk_id}\t{row.display_name}\t{row.server_addr}\t{row.claim_code}\t{str(row.require_tls).lower()}"
        )


def print_token_rows(rows: list[TokenRecord]) -> None:
    print("token\tdisk_id")
    for row in rows:
        print(f"{row.token}\t{row.disk_id}")


def open_protocol_url(url: str) -> None:
    if hasattr(os, "startfile"):
        os.startfile(url)  # type: ignore[attr-defined]
        return
    webbrowser.open(url)


def parse_bool_arg(raw: str, field_name: str) -> bool:
    lowered = raw.strip().lower()
    if lowered == "true":
        return True
    if lowered == "false":
        return False
    raise ValueError(f"{field_name} must be true or false")


def run_shell(state: SimulatorState) -> int:
    while True:
        try:
            line = input("> ")
        except EOFError:
            print("state=eof")
            return 0

        try:
            tokens = shlex.split(line)
        except ValueError as error:
            print(f"error: invalid-command-line {error}")
            continue
        if not tokens:
            continue

        command = tokens[0].lower()
        try:
            if command == "ad":
                if len(tokens) not in {4, 5}:
                    raise ValueError(
                        "usage: ad <display_name> <server_addr> <claim_code> [require_tls=true|false]"
                    )
                require_tls = (
                    parse_bool_arg(tokens[4], "require_tls")
                    if len(tokens) == 5
                    else True
                )
                disk = state.add_disk(tokens[1], tokens[2], tokens[3], require_tls)
                print(f"added disk_id={disk.disk_id}")
            elif command == "rd":
                if len(tokens) != 2:
                    raise ValueError("usage: rd <disk_id>")
                removed = state.remove_disk(int(tokens[1]))
                if not removed:
                    print("error: disk-not-found")
                else:
                    print(f"removed disk_id={tokens[1]}")
            elif command == "ld":
                if len(tokens) == 1:
                    print_disk_rows(state.list_disks())
                elif len(tokens) == 2:
                    print_disk_rows(state.list_disks(int(tokens[1])))
                else:
                    raise ValueError("usage: ld [disk_id]")
            elif command == "issue":
                if len(tokens) != 2:
                    raise ValueError("usage: issue <disk_id>")
                record, disk = state.issue_token(int(tokens[1]))
                print(
                    "issued "
                    f"token={record.token} disk_id={disk.disk_id} ttl_s={TOKEN_TTL_SECONDS} "
                    f"entry_url={state.build_entry_url(record.token)} "
                    f"yumedisk_url={state.build_protocol_url(record.token)}"
                )
            elif command == "open":
                if len(tokens) != 3 or tokens[1].lower() not in {"disk", "token"}:
                    raise ValueError("usage: open disk <disk_id> | open token <token>")
                if tokens[1].lower() == "disk":
                    record, _ = state.issue_token(int(tokens[2]))
                    token = record.token
                else:
                    token = tokens[2]
                    if not state.list_tokens(token=token):
                        print("error: token-not-found")
                        continue
                url = state.build_protocol_url(token)
                open_protocol_url(url)
                print(f"opened token={token} yumedisk_url={url}")
            elif command == "lt":
                if len(tokens) == 1:
                    rows = state.list_tokens()
                elif len(tokens) == 3 and tokens[1].lower() == "disk":
                    rows = state.list_tokens(disk_id=int(tokens[2]))
                elif len(tokens) == 3 and tokens[1].lower() == "token":
                    rows = state.list_tokens(token=tokens[2])
                else:
                    raise ValueError("usage: lt | lt disk <disk_id> | lt token <token>")
                print_token_rows(rows)
            elif command == "rt":
                if len(tokens) != 2:
                    raise ValueError("usage: rt <token>")
                if state.remove_token(tokens[1]):
                    print(f"removed token={tokens[1]}")
                else:
                    print("error: token-not-found")
            elif command == "baseurl":
                if len(tokens) == 1:
                    print(f"baseurl {state.get_base_url()}")
                elif len(tokens) == 2:
                    state.set_base_url(tokens[1])
                    print(f"baseurl {state.get_base_url()}")
                else:
                    raise ValueError("usage: baseurl [url]")
            elif command in {"exit", "quit"}:
                return 0
            else:
                print(f"error: unknown-command {command}")
        except KeyError:
            print("error: disk-not-found")
        except ValueError as error:
            print(f"error: {error}")


def main() -> int:
    state = SimulatorState()
    SimulatorHandler.state = state
    server = ThreadingHTTPServer(("127.0.0.1", 39081), SimulatorHandler)
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()

    print("state=ready(yumedisk-protocol-simulator)")
    print("listen=http://127.0.0.1:39081")
    print(f"baseurl={state.get_base_url()}")

    try:
        return run_shell(state)
    finally:
        server.shutdown()
        server.server_close()


if __name__ == "__main__":
    sys.exit(main())

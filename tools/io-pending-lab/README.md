# io-pending-lab

This is an independent network I/O behavior probe. It does not use YumeDisk,
the driver, a disk image, or `network-core`.

The probe compares synchronous `std::net::TcpStream` behavior with Tokio's
readiness-based TCP behavior on Windows and Linux. The peer is created in the
same process, so each run only needs a local TCP loopback connection.

## Run

From this directory:

```text
cargo run --release -- --mode sync-timeout --direction read --scenario delayed
cargo run --release -- --mode sync-nonblocking --direction read --scenario fragmented
cargo run --release -- --mode sync-timeout --direction write --scenario delayed
cargo run --release -- --mode tokio --direction read --scenario delayed
cargo run --release -- --mode tokio --direction write --scenario delayed

# Windows only: native Winsock overlapped read/write
cargo run --release -- --mode windows-overlapped --direction read --scenario delayed --delay-ms 500
cargo run --release -- --mode windows-overlapped --direction write --scenario delayed --delay-ms 500 --payload-bytes 67108864 --peer-recv-buffer-bytes 4096
```

Useful options:

```text
--mode sync-blocking|sync-timeout|sync-nonblocking|tokio|windows-overlapped
--direction read|write
--scenario idle|delayed|fragmented|burst
--delay-ms <milliseconds>
--timeout-ms <milliseconds>
--payload-bytes <bytes>
--frames <count>
--peer-recv-buffer-bytes <bytes>
--local-send-buffer-bytes <bytes>
--peer-accept-delay-ms <milliseconds>
```

Windows overlapped options:

```text
--mode windows-overlapped
--pending-policy complete|fatal
```

`complete` is the correct completion contract: a `WSARecv` or `WSASend`
return of `SOCKET_ERROR` with raw error `997` means that the operation was
accepted and will complete later. The lab then waits with
`WSAGetOverlappedResult` before releasing the `OVERLAPPED` and buffer.

`fatal` is an intentional negative control for the suspected production bug.
When 997 is returned, the lab records the event, shuts down the TCP socket,
waits for the overlapped operation to finish or abort, and only then releases
the buffer. It demonstrates the consequence of treating a valid pending
operation as a fatal transport error without corrupting the buffer lifetime.

The native mode uses `socket2::Socket`. On Windows, socket2 creates the TCP
socket through `WSASocketW` with `WSA_FLAG_OVERLAPPED`; the lab then calls the
native `WSARecv`/`WSASend` APIs on that socket. This keeps socket creation
consistent with the Rust TCP path while making the completion contract
explicit.

The output is line-oriented `key=value` data. Every I/O error includes both
Rust's `ErrorKind` and `raw_os_error` when one exists. In particular, the
probe does not assume that Windows error 997 is equivalent to `WouldBlock`.

For write-side backpressure, set `--peer-recv-buffer-bytes` to a small value
and delay the peer's first read. A large payload with the default loopback
window may complete without a pending write because the operating system can
buffer it before the peer application reads.

Use `--local-send-buffer-bytes` together with the peer receive buffer option
when a deterministic send-side backpressure condition is required.

## Evidence rules

The probe separates these cases:

- a blocking `std::net::TcpStream` call that waits for the socket timeout;
- a nonblocking `std::net::TcpStream` call that returns readiness-related
  errors immediately;
- a Tokio readiness-driven call whose future is cancelled by the harness
  timeout and then retried; and
- a completed write that was only accepted by the local TCP stack.

An application-level delay before the peer reads is not, by itself, proof that
the sender was blocked. Loopback TCP can buffer a large write very quickly.
Write-side conclusions require the result, elapsed time, byte offset, and
peer-observed byte count together.

The probe intentionally prints both `ErrorKind` and the platform error code.
It must not generalize Windows error 997 (`ERROR_IO_PENDING`) to every
`TcpStream` read or write: synchronous Winsock calls and overlapped I/O have
different completion contracts.

## Reference baseline

The platform behavior is checked against the implementation and documentation
for the versions under test. References are evidence sources, not substitutes
for a local reproduction.

Rust standard library:

- [`TcpStream`](https://doc.rust-lang.org/std/net/struct.TcpStream.html)
- [`Read`](https://doc.rust-lang.org/std/io/trait.Read.html),
  [`Write`](https://doc.rust-lang.org/std/io/trait.Write.html)
- [`ErrorKind`](https://doc.rust-lang.org/std/io/enum.ErrorKind.html)
- Rust `std` networking implementation:
  [library/std/src/sys/net](https://github.com/rust-lang/rust/tree/master/library/std/src/sys/net)

Windows official documentation:

- [`recv`](https://learn.microsoft.com/en-us/windows/win32/api/winsock2/nf-winsock2-recv)
  and [`send`](https://learn.microsoft.com/en-us/windows/win32/api/winsock2/nf-winsock2-send)
- [`WSARecv`](https://learn.microsoft.com/en-us/windows/win32/api/winsock2/nf-winsock2-wsarecv)
- [`WSASend`](https://learn.microsoft.com/en-us/windows/win32/api/winsock2/nf-winsock2-wsasend)
- [`WSAGetOverlappedResult`](https://learn.microsoft.com/en-us/windows/win32/api/winsock2/nf-winsock2-wsagetoverlappedresult)
- [Windows Sockets error codes](https://learn.microsoft.com/en-us/windows/win32/winsock/windows-sockets-error-codes-2)
- [`WSAGetLastError`](https://learn.microsoft.com/en-us/windows/win32/api/winsock/nf-wsagetlasterror)
- [Overlapped I/O](https://learn.microsoft.com/en-us/windows/win32/fileio/overlapped-i-o-2)

Microsoft defines `WSA_IO_PENDING` as `997` in the Windows Sockets error
codes reference: "Overlapped operations will complete later." The `WSARecv`
and `WSASend` references further specify that `SOCKET_ERROR` plus
`WSA_IO_PENDING` means the overlapped operation was successfully initiated,
not rejected. The completion bytes must be obtained from the completion
indication or `WSAGetOverlappedResult`; the immediate bytes/flags arguments
are not completion results in this case.

Linux and readiness implementations:

- [`recv(2)`](https://man7.org/linux/man-pages/man2/recv.2.html),
  [`send(2)`](https://man7.org/linux/man-pages/man2/send.2.html),
  [`socket(7)`](https://man7.org/linux/man-pages/man7/socket.7.html),
  [`epoll(7)`](https://man7.org/linux/man-pages/man7/epoll.7.html)
- Tokio [`TcpStream`](https://docs.rs/tokio/latest/tokio/net/struct.TcpStream.html)
  and Mio [`TcpStream`](https://docs.rs/mio/latest/mio/net/struct.TcpStream.html)
- Community cross-checks: the [Tokio issue tracker](https://github.com/tokio-rs/tokio/issues)
  and [Rust Users forum](https://users.rust-lang.org/). Community reports are
  treated as hypotheses and must agree with the platform source or a probe
  result before influencing production code.

## Current Windows observations

With a 20 ms read timeout and a 100 ms peer delay, synchronous reads returned
`TimedOut` with raw error `10060` four times before receiving the complete
payload. Nonblocking reads returned `WouldBlock` with raw error `10035` until
the fragmented payload arrived. Tokio's initial `try_read` returned
`WouldBlock` without a raw code; timed async reads expired several times and
then received the complete payload.

On this Windows loopback, a 16 MiB write completed in about 3-5 ms even when the
peer delayed `accept` by 1 second and both socket buffers were configured as
4 KiB. This is a loopback-stack observation only; it is deliberately not used
to infer WAN write backpressure behavior.

## Native Windows overlapped observations

The native read mode uses a delayed loopback peer, so the first `WSARecv`
normally prints `return=SOCKET_ERROR raw=997 pending=true`. With
`--pending-policy complete`, the next event is
`overlapped_completion result=complete`, followed by the transferred byte
count. This is the direct `submit -> pending -> completion` lifecycle that a
997 handler must implement.

The native write mode may complete immediately on Windows loopback because
the kernel can absorb data before the peer application reads it. Use a large
payload, a small peer receive buffer, and a delayed peer (`--delay-ms` or
`--peer-accept-delay-ms`) to increase the chance of `WSASend` returning 997.
An immediate completion is still valid evidence: it means this particular
send did not enter the pending state. It is not evidence that overlapped
writes cannot pend on a real network.

The `fatal` policy is only a controlled comparison. It is not a recommended
mapping for 997: a real overlapped transport must retain each pending buffer
and its `OVERLAPPED` object until completion or explicit cancellation has
been observed.

## Current Linux observations

The same read scenarios on the Linux server produced `WouldBlock/raw=11` for
both a timed synchronous read and a nonblocking read. The Tokio readiness probe
reported `WouldBlock` without a raw code, then received the complete payload
after the harness timeout windows expired. This is the Linux `EAGAIN /
EWOULDBLOCK` path, not a protocol-level timeout.

With both socket buffers set to 4 KiB, a 16 MiB write and a 1 second delayed
peer accept produced real backpressure on Linux. The timed synchronous probe
reached its 3 second deadline after sending 224,549 bytes and 45 retryable
`WouldBlock/raw=11` results. The Tokio probe reached its 3 second harness
deadline after sending 221,413 bytes. These are intentional harness limits,
not data-loss claims: the peer observed exactly the number of bytes reported
by each probe.

# Trace Schema

所有测试进程都会在 `YUMEDISK_TRACE_PATH` 指向的文件里追加 `ndjson` 事件。

字段：

- `ts_unix_ns`: 事件写入时的 Unix 纳秒时间戳。
- `process`: 进程名，由 `YUMEDISK_TRACE_PROCESS` 指定。
- `source`: 事件来源组件，例如 `transport_writer`、`gateway_connection`、`gateway storer link`。
- `event`: 事件名。
- `conn_id`: 连接标识。服务端沿用真实 connection id；客户端使用本进程内稳定 trace id。
- `queue`: `urgent` / `normal` / `""`。
- `direction`: `outbound` / `inbound` / `""`。
- `payload_bytes`: 当前 frame payload 长度。
- `op_code`, `flags`, `status_code`, `request_id`, `session_id`: 从 frame header 解析出的协议字段。
- `route_connection_id`, `upstream_session_id`, `gateway_session_id`: 仅在 gateway 转发表事件里使用。
- `note`: 额外说明；当前主要用于 `parse_header_failed`。

核心事件：

- `frame_generated`
- `queue_entered`
- `frame_selected`
- `send_started`
- `send_finished`
- `frame_received`
- `handle_started`
- `handle_finished`
- `response_generated`
- `response_received_by_client`
- `notice_received_by_client`
- `forward_mapped`

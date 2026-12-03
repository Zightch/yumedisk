# 传输层 4 字节帧长度 TODO

> 状态：已完成并验证（2026-11-30）。下文“当前现状”保留改造前记录。

## 目标要求

把 framed transport 的 2 字节长度头改成 4 字节长度头，长度字段继续使用
`payload_size - 1`，本地先读成 `u64` 再 `+1`，避免溢出。改造后：

- 帧长度头固定 4 字节，大端序。
- `payload_size = u32be + 1`，最小 payload 1 字节，不存在空帧。
- 应用层最大 payload 固定 `66,560` 字节（65 KiB）。
- 单个 `ReadAt` / `WriteAt` 的 raw 数据最大 `65,536` 字节（64 KiB）。
- 64 KiB 读写只发 1 个 frame，不再拆成 `60 KiB + 4 KiB`。
- 不做旧客户端 / 旧服务端兼容；直接提升协议版本并删除 2 字节帧格式。
- 64 KiB 业务负载之外预留约 1 KiB 给协议头、固定 body 头和后续扩展。

## 当前现状

- `server/internal/frame/frame.go` 使用 `u16be`，`MaxPayloadSize = 65,536`，
  写方向 `uint16(len(payload)-1)`。
- `windows/network-core/src/transport_client.rs`：
  - `FRAME_HEADER_BYTES = 2`
  - `MAX_FRAME_PAYLOAD_BYTES = 65,536`
- `windows/network-core/src/transport_client/frames.rs`：
  - `read_frame_into`、`encode_frame`、`FrameDecoder` 全部按 u16 解析。
- `windows/network-core/src/protocol_client/wire.rs`：
  - `MAX_DATA_PLANE_RAW_BYTES = 60 * 1024 = 61,440`。
- `compact/go/wire.go`、`compact/rust/src/wire.rs`：
  - `MaxRawBytes = 60 * 1024`。
- `compact/go/static_table_lookup.go`：
  - 最大长度档是 `61,440`。
- 诊断工具仍按 2 字节帧头解析：
  - `tools/yumedisk_fault_proxy.py` 的 `FRAME_PREFIX_BYTES = 2`
  - `tools/clean_pcap_heartbeats.py` 的 `FRAME_HEADER_BYTES = 2`
  - `tools/analyze_yumedisk_io.py` 的帧解析
  - `tools/yumedisk_protocol_simulator.py` 如有帧编解码
- 文档仍描述 2 字节长度头、60 KiB 上限。
- `PROTOCOL_VERSION = 4`，`HelloVersion = 1`。

当前 64 KiB 读会被拆成 `60 KiB + 4 KiB`，64 KiB 写同样拆成两笔。慢链路上多一次
请求和一次往返，cache 的 readahead 也无法发 64 KiB 单帧。

## 工作内容

1. 改 Go frame 层：4 字节大端长度头、u32 长度字段、`MaxPayloadSize = 66,560`。
2. 改 Rust frame 层：`FRAME_HEADER_BYTES = 4`、u32 解析、同样的最大长度。
3. 把 `MAX_DATA_PLANE_RAW_BYTES` 提到 `65,536`，删除所有 `60 KiB` 业务上限。
4. 提升 compact 上限到 64 KiB：
   - Go/Rust `MaxRawBytes = 64 * 1024`
   - 静态表长度档扩到 65,536
   - vectors、codec 测试和 wire 文档同步
5. 更新诊断工具：fault proxy、pcap 清理、IO 分析、simulator 全部改 4 字节帧头。
6. 提升版本并删除旧格式：
   - `HelloVersion = 2`
   - `PROTOCOL_VERSION = 5`
   - 删除 2 字节长度头代码、测试、常量、文档描述；不保留兼容分支。
7. 更新协议文档：
   - `docs/protocols/network/transport.md`
   - `docs/protocols/network/data-plane.md`
   - `compact/docs/wire-format.md`
8. 补 Go/Rust 单元测试、跨语言帧向量和 64 KiB 端到端测试。

## 实现细节

### 1. 帧格式

```text
frame = u32be payload_size_minus_1 + payload[payload_size_minus_1 + 1]
```

常量：

```text
FRAME_HEADER_BYTES = 4
MIN_FRAME_PAYLOAD_BYTES = 1
MAX_FRAME_PAYLOAD_BYTES = 66_560
MAX_DATA_PLANE_RAW_BYTES = 65_536
```

64 KiB 负载边界：

```text
ReadAt response : 24 + 1 + 65,536 = 65,561
WriteAt request : 24 + 13 + 65,536 = 65,573
```

两者都小于 66,560，剩余 987 字节给后续业务头。

### 2. 读取长度

Go：

```go
payloadSize := uint64(binary.BigEndian.Uint32(header[:])) + 1
if payloadSize > MaxPayloadSize {
    return ErrPayloadOutOfRange
}
if uint64(len(buffer)) < payloadSize {
    return ErrBufferTooSmall
}
```

Rust：

```rust
let payload_size = u64::from(u32::from_be_bytes(header)) + 1;
if payload_size > MAX_FRAME_PAYLOAD_BYTES as u64 {
    return Err(TransportError::PayloadOutOfRange { size: payload_size as usize });
}
if buffer.len() < payload_size as usize {
    return Err(TransportError::BufferTooSmall { ... });
}
```

先校验，再转 `usize`、再分配/读取。不要用 `u32 + 1` 直接算，避免溢出。

### 3. 写入长度

Go：

```go
if len(payload) < MinPayloadSize || len(payload) > MaxPayloadSize {
    return ErrPayloadOutOfRange
}
binary.BigEndian.PutUint32(header[:], uint32(len(payload)-1))
```

Rust：

```rust
validate_payload_size(payload.len())?;
let header = u32::try_from(payload.len() - 1)
    .expect("payload length already validated")
    .to_be_bytes();
```

### 4. FrameDecoder

`FrameDecoder::push` 先读 4 字节头，得到 `u64` payload 长度，校验最大长度后，
只有缓冲足够时才切帧。不能先按 4 GiB 分配。

### 5. compact 上限

- `compact/go/wire.go`：`MaxRawBytes = 64 * 1024`
- `compact/rust/src/wire.rs`：`MAX_RAW_BYTES = 64 * 1024`
- `compact/go/static_table_lookup.go`：最大长度档从 `61440` 改为 `65536`。
- `compact/go/static_table.go`：用 `cmd/table-freeze` 重新生成，不手改生成文件。
- `compact/docs/wire-format.md`：
  - `raw_len <= 65536`
  - `payload <= 65536`
  - 压缩后 body 上限同步。
- vectors 增加 65,536 边界，保留 61,440 作为普通长度用例。

### 6. 版本切换

- `HelloVersion = 2`：新服务端只接受 v2，旧客户端在 bootstrap 阶段返回版本错误。
- `PROTOCOL_VERSION = 5`：旧协议版本直接拒绝。
- 不实现双格式探测，不保留 2 字节解析分支。
- 旧客户端在新服务端上失败时，错误必须落在 Hello 或协议版本检查，而不是进入
  错误帧解析后随机断连。

### 7. 工具

- `tools/yumedisk_fault_proxy.py`：帧头 4 字节，`recv_frame` / `encode_frame` 改 u32。
- `tools/clean_pcap_heartbeats.py`：帧头 4 字节，重组和清洗同步。
- `tools/analyze_yumedisk_io.py`：帧解析 4 字节。
- `tools/yumedisk_protocol_simulator.py`：帧编解码 4 字节。
- 所有工具的注释和 CLI 说明从“two-byte length”改成“4-byte length”。

## 测试工作

1. Go frame 单元测试：
   - payload 1 字节，长度字段 `0`
   - payload 65,536
   - payload 66,560
   - payload 66,561 拒绝
   - 截断头、截断 payload、buffer 不够
   - 旧 2 字节头输入按 framing error 拒绝
2. Rust transport 单元测试覆盖同一组边界。
3. Go/Rust 共享帧向量：同一段 payload 编码出的 4 字节头逐字节一致。
4. 64 KiB 端到端：
   - 一次 `ReadAt` 响应只出现 1 个 frame；
   - 一次 `WriteAt` 请求只出现 1 个 frame；
   - 服务端统计不再出现 `60 KiB + 4 KiB` 拆分。
5. compact：
   - 65,536 raw、zstd、solid-byte 编解码；
   - 静态表 64K 档位命中；
   - 原有 61,440 用例仍通过。
6. 工具：
   - fault proxy 转发 64 KiB 帧；
   - pcap 清洗和 IO 分析能解析 4 字节帧头。
7. 回归：
   - 文件系统识别
   - 图片预览
   - 4 KiB stride 32 KiB 合成负载
   - 公网链路简单验证

命令入口：

```bash
cd server && go test ./...
cd windows/network-core && cargo test
cd compact/go && go test ./...
cd compact/rust && cargo test
```

## 开发原则

1. **极简核心原则**：只保留 4 字节帧这一种实现，不增加可切换帧格式、兼容探测或
   双解析路径；先做通 64 KiB 单帧和边界校验。UI 部分本轮不涉及。
2. **激进更新原则**：直接替换 2 字节帧格式；`HelloVersion` 和 `PROTOCOL_VERSION`
   同步提升；不兼容旧客户端/旧服务端，不保留旧帧解析分支。
3. **单一来源原则**：每个实现内帧头长度、最大 payload、业务 raw 上限各只有一个
   常量；`MAX_DATA_PLANE_RAW_BYTES` 只在 protocol 层持有，compact 使用同一数值，
   不在多处复制判断。
4. **边界检查原则**：帧读取入口统一校验 `payload_size <= 66,560`；业务解码入口
   统一校验 `length <= 65,536`；核心层不再重复判断帧长度和 raw 上限。
5. **结构重构与层次依赖原则**：frame 只做定界，不引入业务头、压缩或版本判断；
   protocol 管 raw 上限，compact 管压缩长度；依赖方向保持 transport → protocol
   → compact 单向，不反向引用。
6. **删除优先原则**：删除 2 字节长度头、`uint16(len-1)`、`60 KiB` 上限、旧帧测试、
   旧工具解析和旧文档说明；不保留“以后可能用到”的 2 字节路径。
7. **测试覆盖原则**：覆盖 1 字节、64 KiB、65 KiB、超限、截断、短 buffer、旧格式
   输入、Go/Rust 交叉、64 KiB 单帧端到端和 compact 64K 边界；删除已经失效的
   2 字节帧测试。
8. **文档跟随实现原则**：同步 transport、data-plane、compact wire、tools 说明和
   所有 `2 字节` / `60 KiB` / `61,440` 描述；文档只保留 4 字节帧这一种说法。
9. **语言风格原则**：统一使用 `frame`、`payload`、`payload_size_minus_1`、
   `raw 数据` 等项目术语；写清“谁在哪个入口校验什么、超限后返回什么”，不用
   比喻或泛化描述。

轮次级约束：本轮只做传输层和 compact 上限，不修改 cache 页层行为；cache 的
4 KiB 页、readahead 和范围写回在另一份 TODO 中执行。

# todo: rust-cli yumedisk 协议回调验证

## 0. 目标

本文件承接当前这轮最小闭环验证方案：

- 使用 `rust-cli` 本体承接 `yumedisk://` 协议回调
- 使用 Python 交互模拟器提供一次性 `entry` HTTP 接口并触发协议
- 先验证 `rust-cli` 是否能正确收到协议、请求 `entry`、并把导入材料打印到标准输出

本轮明确不做：

- 自动确认
- 自动 `consume`
- 自动挂载
- `tauri-client` 接入

本轮目标只是先把“协议 -> entry -> stdout”这条链跑通，随后再手工执行现有 `auth` 指令验证真实网络认证链。

## 1. 联调环境

当前只使用两台机器：

- 本机 `localhost`
- Win11 虚拟机 `vm_win11`

本轮不使用 `vm_win10`。

角色分工：

- 本机：
  - 起一个 whole 服务
  - 提供真实可用的 `server_addr + claim_code`
  - 构建产物并分发到 `vm_win11`
- `vm_win11`：
  - 注册 `yumedisk://` 协议
  - 常驻运行 Python 模拟器
  - 热启动场景下常驻运行一个 `rust-cli`

## 2. 验证目标

协议入口固定为：

```text
yumedisk://import-network-disk?entry=http%3A%2F%2F127.0.0.1%3A39081%2Fapi%2Fbrowser-import%2Fentry%3Ftoken%3D...
```

本轮要求 `rust-cli` 收到协议后：

1. 解析 `entry`
2. 请求 `entry`
3. 拿到：
   - `display_name`
   - `server_addr`
   - `claim_code`
   - `consume_url`
4. 直接打印到 stdout

打印后不自动做任何后续动作。

用户随后可在同一个 `rust-cli` shell 中，手工执行：

```text
auth <server_addr> <claim_code>
```

验证真实网络认证链。

## 3. rust-cli 路线

本轮明确要求：

- 直接使用 `rust-cli` 本体
- 不新增新的交互指令
- 只扩展启动路径、单实例逻辑、协议接收逻辑和 `entry` 请求逻辑

### 3.1 单实例与冷热启动

`rust-cli` 启动流程固定为：

1. 程序启动
2. 检查是否已有实例存在
3. 如果已有实例：
   - 无参数启动：直接退出
   - 带 `yumedisk://...` 参数启动：先投递 URI，再退出
4. 如果没有实例：
   - 自身成为唯一实例
   - 启动后台 URI 监听通道
   - 如果本次启动带 `yumedisk://...` 参数，先本进程自己处理该 URI
   - 然后进入现有交互 shell

这样可以保证：

- 系统中永远只保留一个常驻 `rust-cli`
- 热启动靠“第二进程投递 URI 后退出”
- 冷启动靠“首个进程直接处理 URI，再进入 shell”

### 3.2 建议实现

Windows 下建议：

- 单实例占用：命名 mutex
- URI 投递：命名管道

这里要明确约束：

- 重复进程检查必须使用 Windows 命名 mutex
- 不允许通过扫描任务名、进程名或可执行文件名来判断“是否已有实例”

原因：

- 任务名扫描容易误判
- 同名可执行文件不等于同一逻辑实例
- 命名 mutex 才能稳定表达“当前是否已有本程序持有唯一实例权”

常驻实例需要：

- 持有单实例 mutex
- 后台开一个线程监听命名管道
- 收到 URI 后直接处理并打印结果

### 3.3 协议处理范围

本轮协议处理只做下面这些事：

1. 解析 `yumedisk://import-network-disk?entry=...`
2. 校验 `entry`
3. 对 `entry` 发起 HTTP `GET`
4. 解析返回 JSON
5. 打印导入材料

本轮不做：

- 自动 `auth`
- 自动 `consume`
- 自动挂载
- 任何本地持久化

### 3.4 建议日志格式

建议成功时固定输出：

```text
protocol_entry_ok display_name="..." server_addr="..." claim_code="..." consume_url="..."
```

建议失败时固定输出：

```text
protocol_entry_error reason="..." status=404 entry="..."
```

这样热启动和冷启动都容易统一观察。

## 4. Python 模拟器

Python 模拟器也是常驻交互 shell。

启动时不自带任何盘信息，所有测试材料都由用户启动后手工录入。

它同时承担两件事：

- 提供最小 `entry` HTTP 服务
- 触发 `yumedisk://` 协议

### 4.1 HTTP 服务

建议默认监听：

```text
127.0.0.1:39081
```

建议最小接口：

- `GET /api/browser-import/entry?token=...`
- `POST /api/browser-import/consume?token=...`

其中：

- `entry` 是本轮真正会被 `rust-cli` 调用的接口
- `consume` 本轮只是占位，不要求 `rust-cli` 真正调用

建议 `entry` 返回：

```json
{
  "display_name": "...",
  "server_addr": "...",
  "claim_code": "...",
  "consume_url": "http://127.0.0.1:39081/api/browser-import/consume?token=..."
}
```

### 4.2 token 规则

token 规则统一收成：

- TTL 固定 `30s`
- 所有 token 映射只保存在内存里
- `issue` 生成 token
- `rt` 删除 token 时，直接删映射
- `rd` 删除盘时，该盘关联 token 全部直接删映射
- 后续如果发生 `consume`，也是直接删映射
- token 过期后直接删映射

因此所有失效态统一语义都是：

- 系统中已经不存在这条 token 映射

接口返回统一收成：

- `404`

无论是：

- token 过期
- token 手工删除
- 盘被删除导致 token 连带删除
- token 已消费

都统一返回 `404`。

### 4.3 交互指令

模拟器只保留下面这些最小指令。

#### `ad`

添加一个盘。

形态：

```text
ad <display_name> <server_addr> <claim_code>
```

行为：

- 添加成功后返回 `disk_id`
- 所有盘都可用，不区分活动盘、禁用盘

#### `rd`

删除一个盘。

形态：

```text
rd <disk_id>
```

行为：

- 删除该盘
- 同时删除该盘关联的全部 token 映射

#### `ld`

列出盘。

形态：

```text
ld
ld <disk_id>
```

展示表格字段至少包含：

- `disk_id`
- `display_name`
- `server_addr`
- `claim_code`

#### `issue`

生成 token。

形态：

```text
issue <disk_id>
```

返回信息建议至少包含：

- `token`
- `disk_id`
- `entry_url`
- `yumedisk_url`

#### `open`

触发协议。

两种互斥形态：

```text
open disk <disk_id>
open token <token>
```

行为：

- `open disk <disk_id>`
  - 先生成 token
  - 再触发 `yumedisk://...`
- `open token <token>`
  - 直接触发已有 token 对应的 `yumedisk://...`

两种参数不能同时存在。

#### `lt`

列出 token 映射。

形态：

```text
lt
lt disk <disk_id>
lt token <token>
```

展示只保留两列：

- `token`
- `disk_id`

#### `rt`

删除一条 token 映射。

形态：

```text
rt <token>
```

#### `baseurl`

查看或设置当前 base URL。

形态：

```text
baseurl
baseurl <url>
```

默认建议：

```text
http://127.0.0.1:39081
```

#### `exit`

退出程序。

## 5. 协议注册

本轮只在 `vm_win11` 注册 `yumedisk://`。

建议注册位置：

```text
HKCU\\Software\\Classes\\yumedisk
```

协议命令建议指向：

```text
rust-cli.exe \"%1\"
```

这样 Windows 在收到 `yumedisk://...` 时，就会直接拉起 `rust-cli` 本体。

## 6. 测试口径

### 6.1 热启动验证

热启动是当前主要可观测验证路径。

步骤：

1. 在 `vm_win11` 终端中先启动一个常驻 `rust-cli`
2. 在另一个终端中启动 Python 模拟器
3. 在模拟器中录入盘资料
4. 执行 `open disk <disk_id>`
5. Windows 会拉起第二个 `rust-cli` 进程
6. 第二个进程投递 URI 后退出
7. 原有常驻 `rust-cli` 终端中应直接看到协议打印结果

说明：

- 第二个 `rust-cli` 黑窗口闪退是允许的
- 这条链可以通过联调终端直接观察 stdout

### 6.2 冷启动验证

冷启动只能由用户人工观察。

步骤：

1. `vm_win11` 上不预先启动 `rust-cli`
2. 只启动 Python 模拟器
3. 执行 `open disk <disk_id>`
4. Windows 根据协议拉起新的 `rust-cli`
5. 新的 `rust-cli` 自己处理 URI，并打印结果
6. 打印完成后继续进入交互 shell

说明：

- 由于冷启动是系统新开窗口，这条日志不能直接通过当前联调终端采集
- 只能由用户观察后再回传结果

### 6.3 手工 auth 验证

无论热启动还是冷启动，只要协议输出拿到了：

- `server_addr`
- `claim_code`

就可以在 `rust-cli` shell 中继续手工执行：

```text
auth <server_addr> <claim_code>
```

验证真实网络认证链是否正常。

## 7. 实施顺序

建议严格按下面顺序落地：

1. 先修改 `rust-cli` 的单实例、冷热启动和 URI handoff
2. 再给 `rust-cli` 加 `entry` 请求与 stdout 打印
3. 再实现 Python 最小交互 shell 与 HTTP 服务
4. 在 `vm_win11` 注册 `yumedisk://`
5. 用本机 whole 的真实 `server_addr + claim_code` 做热启动验证
6. 最后做冷启动人工验证

## 8. 验收标准

本轮完成标准是：

- 热启动时，常驻 `rust-cli` 能收到协议并打印 `entry` 返回信息
- 冷启动时，系统拉起的 `rust-cli` 能直接打印同样信息
- token 失效后，`entry` 请求统一返回 `404`
- 打印出的 `server_addr + claim_code` 能被现有 `auth` 指令手工使用

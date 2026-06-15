# client-gateway

这里定义 `client <-> gateway` 边界上的协议语义。

固定主链：

```text
TCP
  -> Hello
  -> transport
  -> AuthStart / AuthFinish
  -> auth_id
  -> SessionOpen(auth_id)
  -> session_id
  -> SessionDescribe(session_id)
  -> ReadAt / WriteAt
  <- SessionDataChangedNotice
  <-> SessionCloseNotice
```

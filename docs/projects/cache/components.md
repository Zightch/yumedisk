# 主要组件

当前缓存层是一个独立子项目下的缓存子系统。

主结构固定为：

```text
Media user
  <-> cache
      <-> mux
      <-> resident
      <-> temp
      <-> AtIo
```

## `mux`

负责请求分流和收口，不负责：

- 对齐
- 拼接
- 裁剪
- 上游协议细节

## `resident`

负责：

- `2Q`
- dirty 管理
- pending patch
- miss 裁决

## `temp`

负责：

- snapshot
- spill
- flush

不是所有前台请求的必经层。

## `AtIo`

负责右侧对下游 I/O 的固定块访问。

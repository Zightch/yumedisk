# img SDK {{VERSION}} · {{HOST_DIR}}

用 [img 插件 ABI {{IMG_PLUGIN_ABI_VERSION}}](include/img/img_plugin.h) 打开镜像，通过嵌入的 [ByteIO ABI {{BYTEIO_ABI_VERSION}}](include/img/byteio.h) 读写。参考[插件规范](docs/img-sdk.md)和[字节访问契约](docs/SPEC.md)。旧版二进制需要重建。

从[最小插件](examples/minimal-plugin/README.md)开始。构建后，将 `yumedisk-img.example.{{PLUGIN_EXT}}` 放到 `host/{{HOST_DIR}}/`，与自带的 raw 插件和宿主并列。只在空测试目录创建新镜像：

```sh
./host/{{HOST_DIR}}/{{HOST_EXE}} --list
./host/{{HOST_DIR}}/{{HOST_EXE}} --path fresh.ydex --file-system fat32 --new 64
```

第二条命令通过 `.ydex` 选择示例插件，排他创建 64 MiB 逻辑盘。保留 `--new`，避免格式化已有盘。`host/` 仅供本平台验证，发布自己的插件只需交付插件及其运行时依赖。

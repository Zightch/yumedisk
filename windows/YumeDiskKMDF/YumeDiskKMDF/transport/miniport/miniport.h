#pragma once

#include "..\..\core\defs.h"

NTSTATUS
ControlOpenMiniportHandle(
    _Out_ HANDLE* Handle,
    _Out_opt_ PFILE_OBJECT* FileObject,
    _Out_opt_ PDEVICE_OBJECT* DeviceObject
);

NTSTATUS
ControlAttachMiniportEndpoint(
    _Inout_ PCTRL_FILE_CONTEXT Context
);

/* 把控制端点还给 miniport。没有等待上限；返回 detach 的确定结果，非
   STATUS_SUCCESS 表示 miniport 可能仍持有会话端点。 */
NTSTATUS
ControlDetachMiniportEndpoint(
    _Inout_ PCTRL_FILE_CONTEXT Context
);

NTSTATUS
ControlProxyCommand(
    _In_ PCTRL_FILE_CONTEXT Context,
    _Inout_updates_bytes_(BufferCapacity) PUCHAR Buffer,
    _In_ ULONG InputLength,
    _In_ ULONG BufferCapacity,
    _Out_ ULONG* BytesReturned
);

/* 先 detach 再关闭 miniport 句柄。返回 detach 的状态；失败不能被当成成功。 */
NTSTATUS
ControlCloseMiniportHandle(
    _Inout_ PCTRL_FILE_CONTEXT Context
);

/* 发一次关闭清扫并等它完成。没有等待上限，没有重发：本函数不注册完成
   例程、不释放 IRP，I/O manager 在 IRP 完成时写 IoStatus、signal DoneEvent
   并释放 IRP。 */
NTSTATUS
ControlSendSessionCleanup(
    _In_ PCTRL_FILE_CONTEXT Context
);

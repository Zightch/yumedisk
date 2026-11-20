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

/* 把控制端点还给 miniport。TimeoutMs 是本次调用可用的剩余关闭预算；
   超时返回 STATUS_TIMEOUT，调用方不得再关闭 miniport 句柄。 */
NTSTATUS
ControlDetachMiniportEndpoint(
    _Inout_ PCTRL_FILE_CONTEXT Context,
    _In_ ULONG TimeoutMs
);

NTSTATUS
ControlProxyCommand(
    _In_ PCTRL_FILE_CONTEXT Context,
    _Inout_updates_bytes_(BufferCapacity) PUCHAR Buffer,
    _In_ ULONG InputLength,
    _In_ ULONG BufferCapacity,
    _Out_ ULONG* BytesReturned
);

/* Synchronous direct call: the miniport runs the command on this thread and
   never defers it, so the caller gets the finished message back before this
   returns. Used by commands that do not own a slot (write acks). */
NTSTATUS
ControlSubmitSyncMessage(
    _In_ PCTRL_FILE_CONTEXT Context,
    _Inout_updates_bytes_(MessageSize) PYUMEDISK_MESSAGE Message,
    _In_ ULONG MessageSize,
    _Out_ ULONG* BytesReturned
);

/* 先 detach 再关闭 miniport 句柄。TimeoutMs 是 detach 可用的剩余关闭预算；
   预算用完时调用 ControlAbandonMiniportHandle，不关闭句柄、不解引用文件对象。 */
VOID
ControlCloseMiniportHandle(
    _Inout_ PCTRL_FILE_CONTEXT Context,
    _In_ ULONG TimeoutMs
);

/* 关闭消息超时后的收尾：不关闭 miniport 句柄/文件对象。挂起的 IRP 会让文件
   对象删除等待，直接放掉引用才能让进程退出；句柄引用泄漏到驱动卸载。 */
VOID
ControlAbandonMiniportHandle(
    _Inout_ PCTRL_FILE_CONTEXT Context
);

/* 有界关闭消息：TimeoutMs 为剩余关闭预算，0 表示只检查一次完成状态。本函数
   不注册完成例程、不释放 IRP：I/O manager 在 IRP 完成时写 IoStatus、signal
   DoneEvent 并释放 IRP。超时返回 STATUS_TIMEOUT，消息内存留给 IRP 使用。 */
NTSTATUS
ControlSendSessionCleanupBounded(
    _In_ PCTRL_FILE_CONTEXT Context,
    _In_ ULONG TimeoutMs
);

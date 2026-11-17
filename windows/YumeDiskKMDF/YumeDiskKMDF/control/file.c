#include "file.h"

#include "..\session\session.h"

VOID
ControlEvtFileCreate(
    _In_ WDFDEVICE Device,
    _In_ WDFREQUEST Request,
    _In_ WDFFILEOBJECT FileObject
)
{
    PCTRL_DEVICE_CONTEXT context;
    NTSTATUS status;

    context = ControlGetContext(Device);
    status = ControlSessionTryOpen(context, FileObject, NULL);
    if (status == STATUS_SHARING_VIOLATION && context->TestObserverEnabled) {
        /* 实验：第二个观察者句柄只发 TEST_EJECT，不持有 session。 */
        status = STATUS_SUCCESS;
    }
    WdfRequestComplete(Request, status);
}

VOID
ControlEvtFileCleanup(
    _In_ WDFFILEOBJECT FileObject
)
{
    WDFDEVICE device;
    PCTRL_DEVICE_CONTEXT context;

    device = WdfFileObjectGetDevice(FileObject);
    context = ControlGetContext(device);
    ControlSessionCleanup(context, FileObject);
}

VOID
ControlEvtFileClose(
    _In_ WDFFILEOBJECT FileObject
)
{
    UNREFERENCED_PARAMETER(FileObject);
}


#include "common/internal.h"

AK_STATUS AkStatusFromWin32(DWORD error)
{
    switch (error) {
    case ERROR_SUCCESS:
        return AK_STATUS_SUCCESS;
    case ERROR_FILE_NOT_FOUND:
    case ERROR_PATH_NOT_FOUND:
    case ERROR_NOT_FOUND:
    case ERROR_DEVICE_NOT_CONNECTED:
    case ERROR_NO_SUCH_DEVICE:
        return AK_STATUS_NOT_FOUND;
    case ERROR_INVALID_PARAMETER:
    case ERROR_INVALID_HANDLE:
    case ERROR_BAD_ARGUMENTS:
        return AK_STATUS_INVALID_PARAMETER;
    case ERROR_NOT_ENOUGH_MEMORY:
    case ERROR_OUTOFMEMORY:
    case ERROR_NO_SYSTEM_RESOURCES:
        return AK_STATUS_INSUFFICIENT_RESOURCES;
    case ERROR_NOT_SUPPORTED:
    case ERROR_INVALID_FUNCTION:
    case ERROR_CALL_NOT_IMPLEMENTED:
        return AK_STATUS_NOT_SUPPORTED;
    case ERROR_NOT_READY:
        return AK_STATUS_DEVICE_NOT_READY;
    case ERROR_ALREADY_EXISTS:
    case ERROR_FILE_EXISTS:
        return AK_STATUS_ALREADY_EXISTS;
    case ERROR_BUSY:
    case ERROR_RETRY:
        return AK_STATUS_DEVICE_BUSY;
    case ERROR_OPERATION_ABORTED:
    case ERROR_CANCELLED:
        return AK_STATUS_CANCELLED;
    case ERROR_TIMEOUT:
    case WAIT_TIMEOUT:
        return AK_STATUS_TIMEOUT;
    case ERROR_ACCESS_DENIED:
        return AK_STATUS_ACCESS_DENIED;
    case ERROR_SHARING_VIOLATION:
    case ERROR_LOCK_VIOLATION:
        return AK_STATUS_SHARING_VIOLATION;
    case ERROR_DELETE_PENDING:
        return AK_STATUS_DELETE_PENDING;
    default:
        return AK_STATUS_UNSUCCESSFUL;
    }
}

BOOLEAN AkStatusIsRetryable(AK_STATUS status)
{
    switch (status) {
    case AK_STATUS_DEVICE_BUSY:
    case AK_STATUS_DELETE_PENDING:
    case AK_STATUS_TIMEOUT:
    case AK_STATUS_CANCELLED:
        return TRUE;
    default:
        return FALSE;
    }
}

BOOLEAN AkStatusIsParameterError(AK_STATUS status)
{
    switch (status) {
    case AK_STATUS_INVALID_PARAMETER:
    case AK_STATUS_SHARING_VIOLATION:
        return TRUE;
    default:
        return FALSE;
    }
}

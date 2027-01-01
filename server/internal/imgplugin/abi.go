package imgplugin

import "runtime"

func isWindows() bool {
	return runtime.GOOS == "windows"
}

const (
	ABIVersion        uint32 = 2
	EntrySymbol              = "yumedisk_img_plugin_entry"
	imgPluginDescSize uint32 = 32
	formatNameMax     uint32 = FormatNameMax
	extensionMax      uint32 = ExtensionMax
	extensionCountMax uint32 = ExtensionMaxCount
)

// Image plugin ABI status codes from mkfs/include/img/img_status.h.
const (
	StatusOK                       int32 = 0
	StatusUsage                    int32 = 1
	StatusInvalidArgument          int32 = 2
	StatusNotFound                 int32 = 3
	StatusAlreadyExists            int32 = 4
	StatusIOError                  int32 = 5
	StatusUnsupported              int32 = 6
	StatusLayoutError              int32 = 7
	StatusNoMemory                 int32 = 8
	StatusNotImplemented           int32 = 9
	StatusAborted                  int32 = 10
	StatusPluginNotFound           int32 = 11
	StatusPluginLoadFailed         int32 = 12
	StatusPluginEntryMissing       int32 = 13
	StatusPluginABIVersionMismatch int32 = 14
	StatusPluginStructSizeMismatch int32 = 15
	StatusPluginExtensionInvalid   int32 = 16
	StatusPluginExtensionConflict  int32 = 17
	StatusPluginNoMatch            int32 = 18
)


// ByteIO status codes from byteio/include/byteio.h. These are a different
// vocabulary from img_status and are mapped explicitly at the storage boundary.
const (
	ByteIOStatusOK             int32 = 0
	ByteIOStatusInvalidArgument int32 = 1
	ByteIOStatusOutOfRange      int32 = 2
	ByteIOStatusReadOnly        int32 = 3
	ByteIOStatusIOError         int32 = 4
	ByteIOStatusUnsupported     int32 = 5
	ByteIOStatusInvalidState    int32 = 6
)

func byteioStatusText(status int32) string {
	switch status {
	case ByteIOStatusOK:
		return "ok"
	case ByteIOStatusInvalidArgument:
		return "invalid-argument"
	case ByteIOStatusOutOfRange:
		return "out-of-range"
	case ByteIOStatusReadOnly:
		return "read-only"
	case ByteIOStatusIOError:
		return "io-error"
	case ByteIOStatusUnsupported:
		return "unsupported"
	case ByteIOStatusInvalidState:
		return "invalid-state"
	default:
		return "unknown"
	}
}

// Image plugin open result states from mkfs/include/img/img_plugin.h.
type ImageState uint32

const (
	ImageStateUnknown      ImageState = 0
	ImageStateClean        ImageState = 1
	ImageStateRepairable   ImageState = 2
	ImageStateUnrepairable ImageState = 3
)

func (state ImageState) String() string {
	switch state {
	case ImageStateClean:
		return "clean"
	case ImageStateRepairable:
		return "repairable"
	case ImageStateUnrepairable:
		return "unrepairable"
	default:
		return "unknown"
	}
}

func imageStateFromRaw(value uint32) ImageState {
	state := ImageState(value)
	switch state {
	case ImageStateUnknown, ImageStateClean, ImageStateRepairable, ImageStateUnrepairable:
		return state
	default:
		return ImageStateUnknown
	}
}

// Image plugin open flags from mkfs/include/img/img_plugin.h.
const (
	OpenFlagNone         uint32 = 0
	OpenFlagOpenExisting uint32 = 1 << 0
	OpenFlagAllowCreate  uint32 = 1 << 1
	OpenFlagMustCreate   uint32 = 1 << 2
	OpenFlagReadOnly     uint32 = 1 << 3
	OpenFlagSafeRepair   uint32 = 1 << 4
)

func statusText(status int32) string {
	switch status {
	case StatusOK:
		return "ok"
	case StatusUsage:
		return "usage"
	case StatusInvalidArgument:
		return "invalid-argument"
	case StatusNotFound:
		return "not-found"
	case StatusAlreadyExists:
		return "already-exists"
	case StatusIOError:
		return "io-error"
	case StatusUnsupported:
		return "unsupported"
	case StatusLayoutError:
		return "layout-error"
	case StatusNoMemory:
		return "no-memory"
	case StatusNotImplemented:
		return "not-implemented"
	case StatusAborted:
		return "aborted"
	case StatusPluginNotFound:
		return "plugin-not-found"
	case StatusPluginLoadFailed:
		return "plugin-load-failed"
	case StatusPluginEntryMissing:
		return "plugin-entry-missing"
	case StatusPluginABIVersionMismatch:
		return "plugin-abi-version-mismatch"
	case StatusPluginStructSizeMismatch:
		return "plugin-struct-size-mismatch"
	case StatusPluginExtensionInvalid:
		return "plugin-extension-invalid"
	case StatusPluginExtensionConflict:
		return "plugin-extension-conflict"
	case StatusPluginNoMatch:
		return "plugin-no-match"
	default:
		return "unknown"
	}
}

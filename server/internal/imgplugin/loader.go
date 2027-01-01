package imgplugin

import (
	"fmt"
	"sync/atomic"
	"unsafe"
)

type pluginModule struct {
	handle uintptr
	path   string
	refs   atomic.Int32
}

func loadPluginModule(path string) (*pluginModule, error) {
	handle, err := platformLoadModule(path)
	if err != nil {
		return nil, err
	}
	module := &pluginModule{handle: handle, path: path}
	module.refs.Store(1)
	return module, nil
}

func (m *pluginModule) retain() {
	if m != nil {
		m.refs.Add(1)
	}
}

func (m *pluginModule) release() {
	if m == nil {
		return
	}
	if m.refs.Add(-1) == 0 {
		platformUnloadModule(m.handle)
	}
}

// Plugin is one validated, loaded image format plugin. Release drops the
// loader's module reference; open img_instance handles keep their own reference.
type Plugin struct {
	Name       string
	FileName   string
	Extensions []string
	open       pluginOpenFunc
	module     *pluginModule
	released   atomic.Bool
}

func (p *Plugin) Release() {
	if p == nil {
		return
	}
	if p.released.CompareAndSwap(false, true) {
		p.module.release()
	}
}

func loadPluginFile(path, format, fileName string) (*Plugin, *PluginLoadError) {
	loadError := func(kind PluginLoadErrorKind, detail string) *PluginLoadError {
		return &PluginLoadError{
			PluginFile: fileName,
			Format:     format,
			Kind:       kind,
			Detail:     detail,
		}
	}

	module, err := loadPluginModule(path)
	if err != nil {
		if err == ErrPluginsUnsupported {
			return nil, loadError(LoadErrorModuleLoadFailed, err.Error())
		}
		return nil, loadError(LoadErrorModuleLoadFailed, err.Error())
	}
	entryAddress, ok := platformLookupEntry(module.handle)
	if !ok {
		module.release()
		return nil, loadError(LoadErrorEntryMissing, "missing entry symbol "+EntrySymbol)
	}
	entry := newEntryFunc(entryAddress)
	descriptionPointer := entry()
	if descriptionPointer == nil {
		module.release()
		return nil, loadError(LoadErrorNullDescription, "entry returned a null description")
	}

	// Read only the two fixed leading fields before trusting the struct size.
	abiVersion := *(*uint32)(descriptionPointer)
	if abiVersion != ABIVersion {
		module.release()
		return nil, loadError(
			LoadErrorAbiVersionMismatch,
			fmt.Sprintf("ABI version %d, expected %d", abiVersion, ABIVersion),
		)
	}
	structSize := *(*uint32)(unsafe.Add(descriptionPointer, 4))
	expectedStructSize := uint32(unsafe.Sizeof(imgPluginDesc{}))
	if structSize != expectedStructSize {
		module.release()
		return nil, loadError(
			LoadErrorStructSizeMismatch,
			fmt.Sprintf("description size %d, expected %d", structSize, expectedStructSize),
		)
	}

	description := (*imgPluginDesc)(descriptionPointer)
	if description.Open == 0 {
		module.release()
		return nil, loadError(LoadErrorMissingOpen, "description has no open function")
	}
	extensions, detail := validateExtensions(description)
	if detail != "" {
		module.release()
		return nil, loadError(LoadErrorExtensionInvalid, detail)
	}

	open := newOpenFunc(description.Open)
	if open == nil {
		module.release()
		return nil, loadError(LoadErrorMissingOpen, "description has no open function")
	}
	return &Plugin{
		Name:       format,
		FileName:   fileName,
		Extensions: extensions,
		open:       open,
		module:     module,
	}, nil
}

func validateExtensions(description *imgPluginDesc) ([]string, string) {
	count := description.ExtensionCount
	if count > extensionCountMax {
		return nil, fmt.Sprintf("too many extensions: %d", count)
	}
	if count > 0 && description.Extensions == nil {
		return nil, fmt.Sprintf("%d extensions with a null list", count)
	}
	extensions := make([]string, 0, count)
	pointerSize := unsafe.Sizeof(uintptr(0))
	for index := uint32(0); index < count; index++ {
		slot := unsafe.Add(unsafe.Pointer(description.Extensions), uintptr(index)*pointerSize)
		extensionPointer := *(*unsafe.Pointer)(slot)
		if extensionPointer == nil {
			return nil, fmt.Sprintf("null extension at index %d", index)
		}
		bytes := readCStringLimited((*byte)(extensionPointer), int(extensionMax)+1)
		if bytes == nil {
			return nil, fmt.Sprintf("extension at index %d is not null-terminated or too long", index)
		}
		if !isValidExtensionBytes(bytes) {
			return nil, fmt.Sprintf("invalid extension %q", printableBytes(bytes))
		}
		extension := string(bytes)
		for _, existing := range extensions {
			if existing == extension {
				return nil, fmt.Sprintf("extension %q declared more than once", extension)
			}
		}
		extensions = append(extensions, extension)
	}
	return extensions, ""
}

func readCStringLimited(pointer *byte, limit int) []byte {
	if pointer == nil {
		return nil
	}
	out := make([]byte, 0, limit)
	for index := 0; index < limit; index++ {
		value := *(*byte)(unsafe.Add(unsafe.Pointer(pointer), index))
		if value == 0 {
			return out
		}
		out = append(out, value)
	}
	return nil
}

func isValidExtensionBytes(bytes []byte) bool {
	if len(bytes) < 2 || len(bytes) > int(extensionMax) {
		return false
	}
	if bytes[0] != '.' {
		return false
	}
	for _, ch := range bytes[1:] {
		if !isLowercaseFormatChar(ch) {
			return false
		}
	}
	return true
}

func printableBytes(bytes []byte) string {
	const maxPrintable = 48
	if len(bytes) > maxPrintable {
		bytes = bytes[:maxPrintable]
	}
	out := make([]byte, 0, len(bytes))
	for _, ch := range bytes {
		if ch >= 0x20 && ch < 0x7f {
			out = append(out, ch)
		} else {
			out = append(out, '?')
		}
	}
	return string(out)
}

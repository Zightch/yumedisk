package imgplugin

import (
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"sort"
	"strings"
)

// Opened is the format selection result. For the builtin raw format Instance
// is nil and the caller opens the file according to its own policy. For a
// plugin format Instance keeps the opened img_instance and module alive.
type Opened struct {
	Format     string
	Extensions []string
	PluginFile string
	Source     FormatSource
	Instance   *Instance
}

// PluginsSupported reports whether this build can load image format plugins.
func PluginsSupported() bool {
	return pluginsSupported
}

// ExecutableDir is the fixed plugin directory: the directory containing the
// running executable. CWD and PATH are never searched.
func ExecutableDir() (string, error) {
	exePath, err := os.Executable()
	if err != nil {
		return "", fmt.Errorf("resolve executable path: %w", err)
	}
	return filepath.Dir(exePath), nil
}

func pluginFilename(format string) string {
	return pluginPrefix + format + pluginSuffix()
}

type Host struct {
	plugins    []*Plugin
	extensions map[string]*Plugin
	loadErrors []PluginLoadError
	closed     bool
}

func newHost() *Host {
	return &Host{extensions: make(map[string]*Plugin)}
}

// LoadFromDir scans the plugin directory and loads every valid, non-reserved
// plugin. Bad plugins and extension conflicts are recorded in LoadErrors and
// skipped. Reserved raw/auto plugin names are skipped silently in any ASCII
// case.
func LoadFromDir(directory string) *Host {
	host := newHost()
	if !pluginsSupported {
		host.loadErrors = append(host.loadErrors, PluginLoadError{
			PluginFile: directory,
			Kind:       LoadErrorModuleLoadFailed,
			Detail:     ErrPluginsUnsupported.Error(),
		})
		return host
	}

	entries, err := os.ReadDir(directory)
	if err != nil {
		host.loadErrors = append(host.loadErrors, PluginLoadError{
			PluginFile: directory,
			Kind:       LoadErrorDirectoryUnreadable,
			Detail:     err.Error(),
		})
		return host
	}

	type candidate struct {
		fileName string
		format   string
		path     string
	}
	var candidates []candidate
	for _, entry := range entries {
		fileName := entry.Name()
		rawName, matched := extractPluginFormatPart(fileName)
		if !matched {
			continue
		}
		// Normalize the plugin format name to ASCII lowercase before checking
		// reserved names; auto and raw are skipped in any ASCII case.
		folded := asciiLower(rawName)
		if IsReservedFormatName(folded) {
			continue
		}
		if !isValidFormatNameBytes([]byte(rawName)) {
			continue
		}
		path := filepath.Join(directory, fileName)
		info, statErr := os.Stat(path)
		if statErr != nil || !info.Mode().IsRegular() {
			continue
		}
		candidates = append(candidates, candidate{
			fileName: fileName,
			format:   rawName,
			path:     path,
		})
	}

	sort.SliceStable(candidates, func(left, right int) bool {
		leftFolded := asciiLower(candidates[left].fileName)
		rightFolded := asciiLower(candidates[right].fileName)
		if leftFolded != rightFolded {
			return leftFolded < rightFolded
		}
		return candidates[left].fileName < candidates[right].fileName
	})

	for _, item := range candidates {
		plugin, loadError := loadPluginFile(item.path, item.format, item.fileName)
		if loadError != nil {
			host.loadErrors = append(host.loadErrors, *loadError)
			continue
		}
		conflictExtension, conflictExisting := "", ""
		for _, extension := range plugin.Extensions {
			if extension == ".img" || extension == ".raw" {
				conflictExtension = extension
				conflictExisting = "built-in raw"
				break
			}
			if existing := host.extensions[extension]; existing != nil {
				conflictExtension = extension
				conflictExisting = existing.FileName
				break
			}
		}
		if conflictExtension != "" {
			host.loadErrors = append(host.loadErrors, PluginLoadError{
				PluginFile: item.fileName,
				Format:     item.format,
				Kind:       LoadErrorExtensionConflict,
				Detail: fmt.Sprintf(
					"extension %s conflicts with %s",
					conflictExtension,
					conflictExisting,
				),
			})
			plugin.Release()
			continue
		}
		host.plugins = append(host.plugins, plugin)
		for _, extension := range plugin.Extensions {
			host.extensions[extension] = plugin
		}
	}
	return host
}

func (h *Host) Close() {
	if h == nil || h.closed {
		return
	}
	h.closed = true
	for _, plugin := range h.plugins {
		plugin.Release()
	}
	h.plugins = nil
	h.extensions = make(map[string]*Plugin)
}

func (h *Host) Formats() []FormatInfo {
	formats := []FormatInfo{{
		Name:       BuiltinRawFormat,
		Extensions: []string{".img", ".raw"},
		Source:     FormatSourceBuiltin,
	}}
	if h == nil {
		return formats
	}
	for _, plugin := range h.plugins {
		formats = append(formats, FormatInfo{
			Name:       plugin.Name,
			Extensions: append([]string(nil), plugin.Extensions...),
			Source:     FormatSourcePlugin,
			PluginFile: plugin.FileName,
		})
	}
	return formats
}

func (h *Host) LoadErrors() []PluginLoadError {
	if h == nil {
		return nil
	}
	return append([]PluginLoadError(nil), h.loadErrors...)
}

func (h *Host) LookupPlugin(format string) *Plugin {
	if h == nil {
		return nil
	}
	normalized, err := NormalizeFormatName(format)
	if err != nil {
		return nil
	}
	for _, plugin := range h.plugins {
		if plugin.Name == normalized {
			return plugin
		}
	}
	return nil
}

func (h *Host) extensionPlugin(extension string) *Plugin {
	if h == nil {
		return nil
	}
	return h.extensions[asciiLower(extension)]
}

func (h *Host) FormatForPath(path string) (string, error) {
	extension := TargetExtension(path)
	switch extension {
	case "", ".img", ".raw":
		return BuiltinRawFormat, nil
	}
	if plugin := h.extensionPlugin(extension); plugin != nil {
		return plugin.Name, nil
	}
	return "", &NoMatchingFormatError{
		Extension:  extension,
		Path:       path,
		LoadErrors: h.LoadErrors(),
	}
}

// OpenFile selects format using the executable's directory as the fixed
// plugin directory. Builtin raw selection never scans plugins or resolves the
// executable directory.
func OpenFile(path, format string, auto, readOnly bool) (*Opened, error) {
	raw, normalized, err := selectRaw(path, format, auto)
	if err != nil {
		return nil, err
	}
	if raw {
		return rawOpened(), nil
	}
	directory, err := ExecutableDir()
	if err != nil {
		return nil, err
	}
	return openPluginSelection(directory, path, format, auto, readOnly, normalized)
}

// OpenFileFromDir opens a disk using an explicit plugin directory. Automatic
// raw selection chooses builtin raw without scanning plugins; automatic
// non-raw selection scans all plugins; explicit non-raw selection loads only
// yumedisk-img.<format> from the directory.
func OpenFileFromDir(directory, path, format string, auto, readOnly bool) (*Opened, error) {
	raw, normalized, err := selectRaw(path, format, auto)
	if err != nil {
		return nil, err
	}
	if raw {
		return rawOpened(), nil
	}
	return openPluginSelection(directory, path, format, auto, readOnly, normalized)
}

func selectRaw(path, format string, auto bool) (bool, string, error) {
	if auto {
		extension := TargetExtension(path)
		if extension == "" || extension == ".img" || extension == ".raw" {
			if err := statExistingFile(path); err != nil {
				return false, "", err
			}
			return true, "", nil
		}
		return false, "", nil
	}
	normalized, err := NormalizeFormatName(format)
	if err != nil {
		return false, "", err
	}
	if normalized == BuiltinRawFormat {
		if err := statExistingFile(path); err != nil {
			return false, "", err
		}
		return true, normalized, nil
	}
	return false, normalized, nil
}

func rawOpened() *Opened {
	return &Opened{
		Format:     BuiltinRawFormat,
		Extensions: []string{".img", ".raw"},
		Source:     FormatSourceBuiltin,
	}
}

func openPluginSelection(directory, path, format string, auto, readOnly bool, normalized string) (*Opened, error) {
	if err := statExistingFile(path); err != nil {
		return nil, err
	}
	if auto {
		extension := TargetExtension(path)
		if !pluginsSupported {
			return nil, fmt.Errorf(
				"%w: automatic format selection for extension %s requires image format plugins",
				ErrPluginsUnsupported,
				extension,
			)
		}
		host := LoadFromDir(directory)
		defer host.Close()
		plugin := host.extensionPlugin(extension)
		if plugin == nil {
			return nil, &NoMatchingFormatError{
				Extension:  extension,
				Path:       path,
				LoadErrors: host.LoadErrors(),
			}
		}
		return openPlugin(plugin, path, readOnly)
	}

	if !pluginsSupported {
		return nil, fmt.Errorf("%w: format %s requires image format plugins", ErrPluginsUnsupported, normalized)
	}
	plugin, err := LoadExplicitPlugin(directory, normalized)
	if err != nil {
		return nil, err
	}
	defer plugin.Release()
	return openPlugin(plugin, path, readOnly)
}

// LoadExplicitPlugin loads only yumedisk-img.<format> from the directory. A
// missing file, invalid plugin or validation failure is returned to the caller
// so explicit-format startup fails.
func LoadExplicitPlugin(directory, format string) (*Plugin, error) {
	normalized, err := NormalizeFormatName(format)
	if err != nil {
		return nil, err
	}
	if normalized == BuiltinRawFormat {
		return nil, fmt.Errorf("%w: %q is a built-in format", ErrInvalidFormatName, normalized)
	}
	if !pluginsSupported {
		return nil, fmt.Errorf("%w: format %s requires image format plugins", ErrPluginsUnsupported, normalized)
	}
	path := filepath.Join(directory, pluginFilename(normalized))
	info, statErr := os.Stat(path)
	if statErr != nil {
		if errors.Is(statErr, os.ErrNotExist) {
			return nil, fmt.Errorf("%w: %s", ErrPluginNotFound, path)
		}
		return nil, fmt.Errorf("stat image plugin %s: %w", path, statErr)
	}
	if !info.Mode().IsRegular() {
		return nil, fmt.Errorf("%w: %s is not a regular file", ErrPluginNotFound, path)
	}
	plugin, loadError := loadPluginFile(path, normalized, filepath.Base(path))
	if loadError != nil {
		return nil, loadError
	}
	return plugin, nil
}

func statExistingFile(path string) error {
	if strings.IndexByte(path, 0) >= 0 {
		return fmt.Errorf("%w: path contains NUL", ErrFileNotFound)
	}
	info, err := os.Stat(path)
	if err != nil {
		if errors.Is(err, os.ErrNotExist) {
			return fmt.Errorf("%w: %s", ErrFileNotFound, path)
		}
		return fmt.Errorf("stat image file %s: %w", path, err)
	}
	if !info.Mode().IsRegular() {
		return fmt.Errorf("%w: %s is not a regular file", ErrFileNotFound, path)
	}
	return nil
}

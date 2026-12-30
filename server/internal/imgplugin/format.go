package imgplugin

import (
	"errors"
	"fmt"
	"strings"
)

const (
	BuiltinRawFormat  = "raw"
	ReservedAutoName  = "auto"
	FormatNameMax     = 64
	ExtensionMax      = 32
	ExtensionMaxCount = 64

	pluginPrefix = "yumedisk-img."
)

var (
	ErrPluginsUnsupported = errors.New("image format plugins are not supported on this platform")
	ErrPluginNotFound     = errors.New("image format plugin not found")
	ErrInvalidFormatName  = errors.New("invalid image format name")
	ErrNoMatchingFormat   = errors.New("no matching image format")
	ErrFileNotFound       = errors.New("image file not found")
	ErrOpenFailed         = errors.New("plugin failed to open image")
)

type FormatSource string

const (
	FormatSourceBuiltin FormatSource = "builtin"
	FormatSourcePlugin  FormatSource = "plugin"
)

type FormatInfo struct {
	Name       string
	Extensions []string
	Source     FormatSource
	PluginFile string
}

type PluginLoadErrorKind string

const (
	LoadErrorDirectoryUnreadable PluginLoadErrorKind = "directory-unreadable"
	LoadErrorModuleLoadFailed    PluginLoadErrorKind = "module-load-failed"
	LoadErrorEntryMissing        PluginLoadErrorKind = "entry-missing"
	LoadErrorNullDescription     PluginLoadErrorKind = "null-description"
	LoadErrorAbiVersionMismatch  PluginLoadErrorKind = "abi-version-mismatch"
	LoadErrorStructSizeMismatch  PluginLoadErrorKind = "struct-size-mismatch"
	LoadErrorMissingOpen         PluginLoadErrorKind = "missing-open"
	LoadErrorExtensionInvalid    PluginLoadErrorKind = "extension-invalid"
	LoadErrorExtensionConflict   PluginLoadErrorKind = "extension-conflict"
)

type OpenError struct {
	Plugin     string
	PluginFile string
	Path       string
	Status     int32
	ImageState ImageState
}

func (e *OpenError) Error() string {
	return fmt.Sprintf(
		"%s: plugin %s (%s) failed to open %s: %s (status %d, image_state %s)",
		ErrOpenFailed,
		e.Plugin,
		e.PluginFile,
		e.Path,
		statusText(e.Status),
		e.Status,
		e.ImageState,
	)
}

func (e *OpenError) Unwrap() error {
	return ErrOpenFailed
}

type PluginLoadError struct {
	PluginFile string
	Format     string
	Kind       PluginLoadErrorKind
	Detail     string
}

func (e *PluginLoadError) Error() string {
	prefix := e.PluginFile
	if prefix == "" {
		prefix = "<plugin>"
	}
	if e.Format != "" {
		prefix += " (" + e.Format + ")"
	}
	if e.Detail != "" {
		return fmt.Sprintf("%s: %s: %s", prefix, e.Kind, e.Detail)
	}
	return fmt.Sprintf("%s: %s", prefix, e.Kind)
}

type NoMatchingFormatError struct {
	Extension  string
	Path       string
	LoadErrors []PluginLoadError
}

func (e *NoMatchingFormatError) Error() string {
	var builder strings.Builder
	fmt.Fprintf(&builder, "no format matches extension %s for %s", e.Extension, e.Path)
	if len(e.LoadErrors) == 0 {
		builder.WriteString("; no loaded plugin declares this extension (place yumedisk-img.<format> plugin next to the executable)")
		return builder.String()
	}
	builder.WriteString("; plugin load errors: ")
	for index := range e.LoadErrors {
		if index > 0 {
			builder.WriteString("; ")
		}
		builder.WriteString(e.LoadErrors[index].Error())
	}
	return builder.String()
}

func (e *NoMatchingFormatError) Unwrap() error {
	return ErrNoMatchingFormat
}

// asciiLower lowercases ASCII A-Z only, matching the mkfs and img-host rules.
func asciiLower(input string) string {
	for index := 0; index < len(input); index++ {
		if input[index] >= 'A' && input[index] <= 'Z' {
			buffer := []byte(input)
			for cursor := index; cursor < len(buffer); cursor++ {
				if buffer[cursor] >= 'A' && buffer[cursor] <= 'Z' {
					buffer[cursor] = buffer[cursor] - 'A' + 'a'
				}
			}
			return string(buffer)
		}
	}
	return input
}

func isLowercaseFormatChar(ch byte) bool {
	return (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '_' || ch == '-'
}

func isValidFormatNameBytes(name []byte) bool {
	if len(name) == 0 || len(name) > FormatNameMax {
		return false
	}
	first := name[0]
	if !((first >= 'a' && first <= 'z') || (first >= '0' && first <= '9')) {
		return false
	}
	for _, ch := range name[1:] {
		if !isLowercaseFormatChar(ch) {
			return false
		}
	}
	return true
}

// NormalizeFormatName applies the mkfs format name rules: ASCII lowercase and
// [a-z0-9][a-z0-9_-]*, at most 64 bytes. The reserved name "auto" is rejected
// because automatic selection is never a plugin format.
func NormalizeFormatName(input string) (string, error) {
	normalized := asciiLower(input)
	if !isValidFormatNameBytes([]byte(normalized)) || normalized == ReservedAutoName {
		return "", fmt.Errorf("%w: %q", ErrInvalidFormatName, input)
	}
	return normalized, nil
}

// IsReservedFormatName reports whether the ASCII-lowercased format name is
// reserved. "auto" is reserved everywhere; "raw" is reserved for server's
// built-in raw backend.
func IsReservedFormatName(format string) bool {
	folded := asciiLower(format)
	return folded == ReservedAutoName || folded == BuiltinRawFormat
}

// TargetExtension returns the lowercase last-path-segment suffix including the
// leading dot, or "" when the path has no suffix (including a trailing dot).
// Both '/' and '\' are treated as separators to match the client rules.
func TargetExtension(path string) string {
	base := path
	for index := len(path) - 1; index >= 0; index-- {
		if path[index] == '/' || path[index] == '\\' {
			base = path[index+1:]
			break
		}
	}
	dot := strings.LastIndexByte(base, '.')
	if dot < 0 || dot+1 == len(base) {
		return ""
	}
	return asciiLower(base[dot:])
}

func pluginSuffix() string {
	if isWindows() {
		return ".dll"
	}
	return ".so"
}

// extractPluginFormatPart matches yumedisk-img.<format>.<suffix> and returns
// the raw <format> part. Prefix/suffix comparison is case-insensitive on
// Windows only, matching img-host.
func extractPluginFormatPart(fileName string) (string, bool) {
	suffix := pluginSuffix()
	if len(fileName) <= len(pluginPrefix)+len(suffix) {
		return "", false
	}
	if !matchFilenamePart(fileName[:len(pluginPrefix)], pluginPrefix) {
		return "", false
	}
	if !matchFilenamePart(fileName[len(fileName)-len(suffix):], suffix) {
		return "", false
	}
	rawName := fileName[len(pluginPrefix) : len(fileName)-len(suffix)]
	if rawName == "" {
		return "", false
	}
	return rawName, true
}

func matchFilenamePart(actual, expected string) bool {
	if isWindows() {
		return strings.EqualFold(actual, expected)
	}
	return actual == expected
}

// ParsePluginFilename extracts the plugin format name from a file name. The
// format part is ASCII-lowercased before reserved-name matching: any case
// variant of yumedisk-img.auto or yumedisk-img.raw is rejected (reserved).
// Non-reserved names must already be lowercase valid format names.
func ParsePluginFilename(fileName string) (string, bool) {
	rawName, ok := extractPluginFormatPart(fileName)
	if !ok {
		return "", false
	}
	folded := asciiLower(rawName)
	if IsReservedFormatName(folded) {
		return "", false
	}
	if !isValidFormatNameBytes([]byte(rawName)) {
		return "", false
	}
	return rawName, true
}

// isReservedPluginFilename reports whether a conforming plugin filename names
// a reserved format (any ASCII case). It is used by tests and loaders that
// need to distinguish a reserved skip from a non-conforming file.
func isReservedPluginFilename(fileName string) bool {
	rawName, ok := extractPluginFormatPart(fileName)
	if !ok {
		return false
	}
	return IsReservedFormatName(asciiLower(rawName))
}

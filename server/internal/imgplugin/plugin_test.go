//go:build (linux && (amd64 || arm64)) || (windows && amd64)

package imgplugin

import (
	"bytes"
	"errors"
	"os"
	"path/filepath"
	"runtime"
	"strings"
	"sync"
	"testing"

	"yumedisk/byteio"
)

func TestHostLoadsValidPluginsAndRecordsBadOnes(t *testing.T) {
	sourceDir := findTestPluginDir(t)
	directory := t.TempDir()
	for _, format := range []string{"mock", "mockcpp", "noext", "segmented", "badabi", "badsize", "badentry", "badext"} {
		copyTestPlugin(t, sourceDir, format, directory, pluginFilename(format))
	}

	host := LoadFromDir(directory)
	defer host.Close()

	var names []string
	for _, format := range host.Formats() {
		names = append(names, format.Name)
	}
	wantNames := []string{"raw", "mock", "noext", "segmented"}
	if strings.Join(names, ",") != strings.Join(wantNames, ",") {
		t.Fatalf("formats = %v, want %v (errors: %v)", names, wantNames, host.LoadErrors())
	}
	if host.Formats()[0].Source != FormatSourceBuiltin {
		t.Fatal("raw must be builtin")
	}

	errorsByFile := make(map[string]PluginLoadError)
	for _, loadError := range host.LoadErrors() {
		errorsByFile[loadError.PluginFile] = loadError
	}
	if len(errorsByFile) != 5 {
		t.Fatalf("load error count = %d, want 5: %+v", len(errorsByFile), host.LoadErrors())
	}
	if got := errorsByFile[pluginFilename("badabi")].Kind; got != LoadErrorAbiVersionMismatch {
		t.Fatalf("badabi kind = %q", got)
	}
	if detail := errorsByFile[pluginFilename("badabi")].Detail; !strings.Contains(detail, "ABI version 1, expected 2") {
		t.Fatalf("badabi detail = %q, want ABI 1 rejected before layout read", detail)
	}
	if got := errorsByFile[pluginFilename("badsize")].Kind; got != LoadErrorStructSizeMismatch {
		t.Fatalf("badsize kind = %q", got)
	}
	if got := errorsByFile[pluginFilename("badentry")].Kind; got != LoadErrorEntryMissing {
		t.Fatalf("badentry kind = %q", got)
	}
	if got := errorsByFile[pluginFilename("badext")].Kind; got != LoadErrorExtensionInvalid {
		t.Fatalf("badext kind = %q", got)
	}
	conflict := errorsByFile[pluginFilename("mockcpp")]
	if conflict.Kind != LoadErrorExtensionConflict || !strings.Contains(conflict.Detail, ".mock") ||
		!strings.Contains(conflict.Detail, pluginFilename("mock")) {
		t.Fatalf("mockcpp conflict = %+v", conflict)
	}

	if format, err := host.FormatForPath("disk.mock"); err != nil || format != "mock" {
		t.Fatalf("FormatForPath(disk.mock) = %q, %v", format, err)
	}
	if _, err := host.FormatForPath("disk.seg"); err != nil {
		t.Fatalf("FormatForPath(disk.seg) = %v", err)
	}
	if _, err := host.FormatForPath("disk.unknown"); !errors.Is(err, ErrNoMatchingFormat) {
		t.Fatalf("FormatForPath(disk.unknown) = %v", err)
	}
}

func TestHostSkipsReservedPluginNamesInAnyCase(t *testing.T) {
	sourceDir := findTestPluginDir(t)
	reservedVariants := []string{"auto", "AUTO", "AuTo", "aUtO", "raw", "RAW", "RaW", "rAw"}
	for _, variant := range reservedVariants {
		directory := t.TempDir()
		fileName := "yumedisk-img." + variant + pluginSuffix()
		copyTestPlugin(t, sourceDir, "mock", directory, fileName)

		host := LoadFromDir(directory)
		formats := host.Formats()
		if len(formats) != 1 || formats[0].Name != BuiltinRawFormat {
			host.Close()
			t.Fatalf("reserved plugin %q was loaded: %+v", fileName, formats)
		}
		if len(host.LoadErrors()) != 0 {
			host.Close()
			t.Fatalf("reserved plugin %q produced load errors: %+v", fileName, host.LoadErrors())
		}
		if _, err := host.FormatForPath("disk.mock"); !errors.Is(err, ErrNoMatchingFormat) {
			host.Close()
			t.Fatalf("reserved plugin %q registered .mock: %v", fileName, err)
		}
		host.Close()

		existing := filepath.Join(directory, "disk.mock")
		if err := os.WriteFile(existing, make([]byte, 4096), 0o644); err != nil {
			t.Fatal(err)
		}
		if _, err := OpenFileFromDir(directory, existing, "", true, false); !errors.Is(err, ErrNoMatchingFormat) {
			t.Fatalf("auto open with reserved plugin %q error = %v, want ErrNoMatchingFormat", fileName, err)
		}
	}

	directory := t.TempDir()
	copyTestPlugin(t, sourceDir, "mock", directory, "yumedisk-img.MOCK"+pluginSuffix())
	host := LoadFromDir(directory)
	defer host.Close()
	if len(host.Formats()) != 1 || len(host.LoadErrors()) != 0 {
		t.Fatalf("non-lowercase format name should be ignored silently: formats=%+v errors=%+v", host.Formats(), host.LoadErrors())
	}
}

func TestOpenFileWithMockPluginReadWriteClose(t *testing.T) {
	sourceDir := findTestPluginDir(t)
	directory := t.TempDir()
	copyTestPlugin(t, sourceDir, "mock", directory, pluginFilename("mock"))

	path := filepath.Join(directory, "disk.mock")
	initial := make([]byte, 4096)
	for index := range initial {
		initial[index] = byte(index)
	}
	if err := os.WriteFile(path, initial, 0o644); err != nil {
		t.Fatal(err)
	}

	opened, err := OpenFileFromDir(directory, path, "", true, false)
	if err != nil {
		t.Fatalf("open mock plugin: %v", err)
	}
	if opened.Format != "mock" || opened.Source != FormatSourcePlugin || opened.PluginFile != pluginFilename("mock") {
		t.Fatalf("unexpected opened metadata: %+v", opened)
	}
	if opened.Instance == nil {
		t.Fatal("plugin open must provide an instance")
	}
	ioView := opened.Instance.ByteIO()
	if ioView == nil || ioView.SizeBytes() != 4096 {
		t.Fatalf("plugin byteio size = %v, want 4096", ioView)
	}

	payload := []byte("PLUGIN")
	if err := ioView.WriteAt(128, payload); err != nil {
		t.Fatalf("plugin write: %v", err)
	}
	readback := make([]byte, len(payload))
	if err := ioView.ReadAt(128, readback); err != nil {
		t.Fatalf("plugin read: %v", err)
	}
	if !bytes.Equal(readback, payload) {
		t.Fatalf("readback = %q, want %q", readback, payload)
	}
	if err := ioView.ReadAt(4090, make([]byte, 16)); byteio.StatusOf(err) != byteio.StatusOutOfRange {
		t.Fatalf("out-of-range error = %v, want out of range", err)
	}
	if err := ioView.Flush(); err != nil {
		t.Fatalf("flush plugin: %v", err)
	}
	if err := opened.Instance.Close(); err != nil {
		t.Fatalf("close plugin instance: %v", err)
	}

	fileData, err := os.ReadFile(path)
	if err != nil {
		t.Fatal(err)
	}
	if !bytes.Equal(fileData[128:128+len(payload)], payload) {
		t.Fatalf("host file was not updated: %q", fileData[128:128+len(payload)])
	}
	logData, err := os.ReadFile(path + ".mocklog")
	if err != nil {
		t.Fatalf("read mock log: %v", err)
	}
	logText := string(logData)
	if !strings.Contains(logText, "open\n") || !strings.Contains(logText, "flush\n") || !strings.Contains(logText, "close\n") {
		t.Fatalf("mock log missing lifecycle entries: %q", logText)
	}
	if strings.Index(logText, "flush\n") > strings.Index(logText, "close\n") {
		t.Fatalf("flush must happen before close: %q", logText)
	}

	// Explicit format ignores the path extension.
	otherPath := filepath.Join(directory, "disk.bin")
	if err := os.WriteFile(otherPath, make([]byte, 1024), 0o644); err != nil {
		t.Fatal(err)
	}
	explicit, err := OpenFileFromDir(directory, otherPath, "MOCK", false, false)
	if err != nil {
		t.Fatalf("explicit mock open: %v", err)
	}
	if explicit.Format != "mock" || explicit.Instance.SizeBytes() != 1024 {
		t.Fatalf("explicit open metadata: %+v size=%d", explicit, explicit.Instance.SizeBytes())
	}
	if err := explicit.Instance.Close(); err != nil {
		t.Fatal(err)
	}
}

func TestAutoRawSelectionDoesNotScanPlugins(t *testing.T) {
	directory := filepath.Join(t.TempDir(), "does-not-exist")
	base := t.TempDir()
	for _, name := range []string{"disk.img", "disk.raw", "disk", "disk."} {
		path := filepath.Join(base, name)
		if err := os.WriteFile(path, make([]byte, 4096), 0o644); err != nil {
			t.Fatal(err)
		}
		opened, err := OpenFileFromDir(directory, path, "", true, false)
		if err != nil {
			t.Fatalf("raw auto open %q: %v", name, err)
		}
		if opened.Format != BuiltinRawFormat || opened.Source != FormatSourceBuiltin || opened.Instance != nil {
			t.Fatalf("auto raw %q opened as %+v", name, opened)
		}
		explicit, err := OpenFileFromDir(directory, path, "raw", false, false)
		if err != nil {
			t.Fatalf("explicit raw open %q: %v", name, err)
		}
		if explicit.Format != BuiltinRawFormat || explicit.Source != FormatSourceBuiltin || explicit.Instance != nil {
			t.Fatalf("explicit raw %q opened as %+v", name, explicit)
		}
	}

	existing := filepath.Join(base, "disk.vdi")
	if err := os.WriteFile(existing, make([]byte, 4096), 0o644); err != nil {
		t.Fatal(err)
	}
	if _, err := OpenFileFromDir(directory, existing, "", true, false); err == nil {
		t.Fatal("plugin extension with missing plugin directory should fail")
	}
}

func TestExplicitPluginMissingInvalidAndOpenFailure(t *testing.T) {
	sourceDir := findTestPluginDir(t)
	directory := t.TempDir()
	path := filepath.Join(directory, "disk.any")
	if err := os.WriteFile(path, make([]byte, 4096), 0o644); err != nil {
		t.Fatal(err)
	}

	if _, err := OpenFileFromDir(directory, path, "vdi", false, false); !errors.Is(err, ErrPluginNotFound) {
		t.Fatalf("missing plugin error = %v, want ErrPluginNotFound", err)
	}
	if _, err := OpenFileFromDir(directory, path, "AUTO", false, false); !errors.Is(err, ErrInvalidFormatName) {
		t.Fatalf("explicit AUTO error = %v, want ErrInvalidFormatName", err)
	}

	copyTestPlugin(t, sourceDir, "badabi", directory, pluginFilename("badabi"))
	_, err := OpenFileFromDir(directory, path, "badabi", false, false)
	var loadError *PluginLoadError
	if !errors.As(err, &loadError) || loadError.Kind != LoadErrorAbiVersionMismatch {
		t.Fatalf("badabi error = %v", err)
	}
	if _, statErr := os.Stat(path + ".opened"); !errors.Is(statErr, os.ErrNotExist) {
		t.Fatal("invalid explicit plugin must not be opened")
	}

	copyTestPlugin(t, sourceDir, "segmented", directory, pluginFilename("segmented"))
	segmentedPath := filepath.Join(directory, "disk.seg")
	if err := os.WriteFile(segmentedPath, make([]byte, 4096), 0o644); err != nil {
		t.Fatal(err)
	}
	if _, err := OpenFileFromDir(directory, segmentedPath, "", true, false); !errors.Is(err, ErrOpenFailed) {
		t.Fatalf("segmented open failure = %v, want ErrOpenFailed", err)
	}

	missing := filepath.Join(directory, "missing.mock")
	if _, err := OpenFileFromDir(directory, missing, "", true, false); !errors.Is(err, ErrFileNotFound) {
		t.Fatalf("missing storage file error = %v, want ErrFileNotFound", err)
	}
	if _, statErr := os.Stat(missing); !errors.Is(statErr, os.ErrNotExist) {
		t.Fatal("missing storage file must not be created")
	}
}

func TestPluginBackendSerializesCallbacksAndReleasesModule(t *testing.T) {
	sourceDir := findTestPluginDir(t)
	directory := t.TempDir()
	pluginPath := copyTestPlugin(t, sourceDir, "mock", directory, pluginFilename("mock"))
	path := filepath.Join(directory, "disk.mock")
	if err := os.WriteFile(path, make([]byte, 4096), 0o644); err != nil {
		t.Fatal(err)
	}

	opened, err := OpenFileFromDir(directory, path, "", true, false)
	if err != nil {
		t.Fatalf("open mock plugin: %v", err)
	}
	ioView := opened.Instance.ByteIO()

	var wg sync.WaitGroup
	for worker := 0; worker < 8; worker++ {
		wg.Add(1)
		go func(worker int) {
			defer wg.Done()
			offset := uint64(worker * 64)
			payload := bytes.Repeat([]byte{byte(worker + 1)}, 32)
			for iteration := 0; iteration < 50; iteration++ {
				if err := ioView.WriteAt(offset, payload); err != nil {
					t.Errorf("worker %d write: %v", worker, err)
					return
				}
				readback := make([]byte, len(payload))
				if err := ioView.ReadAt(offset, readback); err != nil {
					t.Errorf("worker %d read: %v", worker, err)
					return
				}
				if !bytes.Equal(readback, payload) {
					t.Errorf("worker %d readback mismatch", worker)
					return
				}
			}
		}(worker)
	}
	wg.Wait()

	if runtime.GOOS == "windows" {
		if err := os.Remove(pluginPath); err == nil {
			t.Fatal("plugin module should still be loaded while instance is open")
		}
	}
	if err := opened.Instance.Close(); err != nil {
		t.Fatalf("close plugin instance: %v", err)
	}
	if err := os.Remove(pluginPath); err != nil {
		if runtime.GOOS == "windows" {
			t.Fatalf("plugin module was not unloaded after instance close: %v", err)
		}
	}
}

func TestFirstPartyPluginsLoadWithoutErrors(t *testing.T) {
	directory := findFirstPartyPluginDir(t)
	host := LoadFromDir(directory)
	defer host.Close()
	if len(host.LoadErrors()) != 0 {
		t.Fatalf("unexpected first-party load errors: %+v", host.LoadErrors())
	}
	var names []string
	for _, format := range host.Formats() {
		names = append(names, format.Name)
	}
	want := "raw,qcow2,vdi,vmdk"
	if strings.Join(names, ",") != want {
		t.Fatalf("first-party formats = %v, want %s", names, want)
	}
}

func TestOpenPluginInitializesOpenResultAndPreservesFailureState(t *testing.T) {
	cases := []struct {
		name      string
		rawState  uint32
		status    int32
		wantState ImageState
	}{
		{"repairable-layout", uint32(ImageStateRepairable), StatusLayoutError, ImageStateRepairable},
		{"unrepairable-layout", uint32(ImageStateUnrepairable), StatusLayoutError, ImageStateUnrepairable},
		{"repairable-unsupported", uint32(ImageStateRepairable), StatusUnsupported, ImageStateRepairable},
		{"unknown-other-error", uint32(ImageStateUnknown), StatusIOError, ImageStateUnknown},
		{"invalid-state-value", 99, StatusLayoutError, ImageStateUnknown},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			called := false
			plugin := &Plugin{
				Name:     "fake",
				FileName: "yumedisk-img.fake.so",
				open: func(request *imgOpenRequest, io *imgInstance, result *imgOpenResult) int32 {
					called = true
					if request == nil || io == nil || result == nil {
						t.Error("open arguments must not be nil")
						return StatusInvalidArgument
					}
					if request.OpenFlags != OpenFlagOpenExisting {
						t.Errorf("open flags = %d, want %d", request.OpenFlags, OpenFlagOpenExisting)
					}
					if result.StructSize != 8 {
						t.Errorf("result.StructSize = %d, want 8", result.StructSize)
					}
					if result.ImageState != uint32(ImageStateUnknown) {
						t.Errorf("result.ImageState = %d, want unknown", result.ImageState)
					}
					result.ImageState = tc.rawState
					return tc.status
				},
			}

			_, err := openPlugin(plugin, "disk.fake", false)
			if !called {
				t.Fatal("plugin open was not called")
			}
			if !errors.Is(err, ErrOpenFailed) {
				t.Fatalf("openPlugin error = %v, want ErrOpenFailed", err)
			}
			var openError *OpenError
			if !errors.As(err, &openError) {
				t.Fatalf("openPlugin error type = %T, want *OpenError", err)
			}
			if openError.Status != tc.status || openError.ImageState != tc.wantState {
				t.Fatalf(
					"OpenError status/state = %d/%s, want %d/%s",
					openError.Status,
					openError.ImageState,
					tc.status,
					tc.wantState,
				)
			}
			if openError.Plugin != "fake" || openError.PluginFile != "yumedisk-img.fake.so" || openError.Path != "disk.fake" {
				t.Fatalf("OpenError context = %+v", openError)
			}
		})
	}
}

func TestOpenPluginRejectsIncompleteIoFromSuccessfulOpen(t *testing.T) {
	plugin := &Plugin{
		Name:     "fake",
		FileName: "yumedisk-img.fake.so",
		open: func(request *imgOpenRequest, io *imgInstance, result *imgOpenResult) int32 {
			if result.StructSize != 8 || result.ImageState != uint32(ImageStateUnknown) {
				t.Errorf("result initialized as %+v", result)
			}
			result.ImageState = uint32(ImageStateClean)
			return StatusOK
		},
	}

	opened, err := openPlugin(plugin, "disk.fake", false)
	if opened != nil {
		_ = opened.Instance.Close()
		t.Fatal("incomplete img_instance must not produce an opened instance")
	}
	if !errors.Is(err, ErrOpenFailed) {
		t.Fatalf("incomplete io error = %v, want ErrOpenFailed", err)
	}
}

package backend

import (
	"bytes"
	"errors"
	"math/bits"
	"os"
	"path/filepath"
	"runtime"
	"strings"
	"testing"

	"yumedisk/server/internal/config"
	"yumedisk/server/internal/storage"
)

func TestPrepareReadOnlyRAM(t *testing.T) {
	p, err := PrepareWithOptions(config.StorerConfig{RamSizeMB: 1}, Options{ReadOnly: true})
	if err != nil {
		t.Fatal(err)
	}
	defer p.Close()
	store, err := storage.NewStore(p.Access)
	if err != nil {
		t.Fatal(err)
	}
	defer store.Close()
	if err := store.FillRange(0, 1, 7); !errors.Is(err, storage.ErrReadOnly) || p.Access.Region[0] != 0 {
		t.Fatalf("read-only RAM fill: %v, byte=%d", err, p.Access.Region[0])
	}
}

func currentMmapExpected() bool {
	return bits.UintSize == 64 && (runtime.GOOS == "linux" || runtime.GOOS == "windows")
}

func TestPrepareRAMIsZeroedAndIgnoresFileOptions(t *testing.T) {
	cfg := config.StorerConfig{
		RamSizeMB:         1,
		StorageFileFormat: "not a valid format",
		StorageMmap:       false,
	}
	prepared, err := Prepare(cfg)
	if err != nil {
		t.Fatalf("Prepare RAM: %v", err)
	}
	if prepared.Access.Region == nil || prepared.Access.IO != nil {
		t.Fatalf("RAM access must be a bounded memory region: %+v", prepared.Access)
	}
	if len(prepared.Access.Region) != 1<<20 || prepared.Access.Size != 1<<20 {
		t.Fatalf("RAM size = %d/%d", len(prepared.Access.Region), prepared.Access.Size)
	}
	for index, value := range prepared.Access.Region {
		if value != 0 {
			t.Fatalf("RAM byte %d = %d, want zero", index, value)
		}
	}
	if prepared.ReadOnly() || prepared.MmapActive || prepared.Format != "ram" || prepared.Path != "ram:1MB" {
		t.Fatalf("unexpected RAM metadata: %+v", prepared)
	}
	store, err := newPreparedStore(prepared)
	if err != nil {
		t.Fatal(err)
	}
	if err := store.WriteAt(0, []byte("RAM")); err != nil {
		t.Fatal(err)
	}
	if err := store.Close(); err != nil {
		t.Fatal(err)
	}
	if err := prepared.Close(); err != nil {
		t.Fatal(err)
	}
	if err := prepared.Close(); err != nil {
		t.Fatal(err)
	}

	mappedCfg := cfg
	mappedCfg.StorageMmap = true
	mapped, err := Prepare(mappedCfg)
	if err != nil {
		t.Fatal(err)
	}
	if mapped.MmapActive || mapped.MmapConfigured != true || mapped.Access.Region == nil {
		t.Fatalf("RAM must ignore storage_mmap: %+v", mapped)
	}
	_ = mapped.Close()
}

func TestPrepareRAMRejectsConflictsAndCapacityOverflow(t *testing.T) {
	base := t.TempDir()
	rawPath := filepath.Join(base, "disk.raw")
	if err := os.WriteFile(rawPath, make([]byte, 16), 0o644); err != nil {
		t.Fatal(err)
	}
	if _, err := Prepare(config.StorerConfig{StorageFilePath: rawPath, RamSizeMB: 1}); err == nil {
		t.Fatal("both storage_file_path and ram_size must fail")
	}
	if _, err := Prepare(config.StorerConfig{}); err == nil {
		t.Fatal("neither storage_file_path nor ram_size must fail")
	}
	const maxUint64 = ^uint64(0)
	if _, err := Prepare(config.StorerConfig{RamSizeMB: maxUint64/(1<<20) + 1}); err == nil {
		t.Fatal("ram_size overflow must fail")
	}

	oldMax := maxMemoryBytes
	maxMemoryBytes = 16
	defer func() { maxMemoryBytes = oldMax }()
	if _, err := Prepare(config.StorerConfig{RamSizeMB: 1}); err == nil {
		t.Fatal("memory exceeding addressable range must fail")
	}
	if _, err := allocateZeroed(0); err == nil {
		t.Fatal("zero allocation must fail")
	}
	if _, err := allocateZeroed(17); err == nil {
		t.Fatal("allocation above address limit must fail")
	}
}

func TestPrepareRAWFormatCasesAndMmapSelection(t *testing.T) {
	base := t.TempDir()
	names := []string{"disk", "disk.img", "disk.IMG", "disk.raw", "disk.RAW", "disk."}
	for _, name := range names {
		name := name
		t.Run(name, func(t *testing.T) {
			path := filepath.Join(base, name)
			initial := []byte("0123456789")
			if err := os.WriteFile(path, initial, 0o644); err != nil {
				t.Fatal(err)
			}
			prepared, err := Prepare(config.StorerConfig{
				StorageFilePath:   path,
				StorageFileFormat: "AUTO",
				StorageMmap:       true,
			})
			if err != nil {
				t.Fatalf("Prepare auto raw: %v", err)
			}
			if prepared.Format != "raw" || prepared.Source != "builtin" || prepared.SizeBytes() != uint64(len(initial)) {
				t.Fatalf("unexpected raw metadata: %+v", prepared)
			}
			if wantMapped := currentMmapExpected(); prepared.MmapActive != wantMapped {
				t.Fatalf("MmapActive = %v, want %v", prepared.MmapActive, wantMapped)
			}
			if prepared.MmapConfigured != true {
				t.Fatal("MmapConfigured must preserve configured value")
			}
			if prepared.MmapActive {
				if prepared.Access.Region == nil || prepared.Access.IO != nil {
					t.Fatalf("mapped RAW must deliver a bounded memory region: %+v", prepared.Access)
				}
				if cap(prepared.Access.Region) != len(prepared.Access.Region) {
					t.Fatalf("memory region cap=%d len=%d", cap(prepared.Access.Region), len(prepared.Access.Region))
				}
			} else if prepared.Access.IO == nil || prepared.Access.Region != nil {
				t.Fatalf("unmapped RAW must deliver file ByteIO: %+v", prepared.Access)
			}
			store, err := newPreparedStore(prepared)
			if err != nil {
				t.Fatal(err)
			}
			if err := store.WriteAt(5, []byte("AB")); err != nil {
				t.Fatal(err)
			}
			got := make([]byte, 4)
			if err := store.ReadAt(2, got); err != nil || string(got) != "234A" {
				t.Fatalf("readback = %q err=%v", got, err)
			}
			if err := store.Close(); err != nil {
				t.Fatal(err)
			}
			if err := prepared.Close(); err != nil {
				t.Fatal(err)
			}
			updated, err := os.ReadFile(path)
			if err != nil {
				t.Fatal(err)
			}
			if string(updated) != "01234AB789" {
				t.Fatalf("updated file = %q", updated)
			}

			explicit, err := Prepare(config.StorerConfig{
				StorageFilePath:   path,
				StorageFileFormat: "RAW",
				StorageMmap:       false,
			})
			if err != nil {
				t.Fatalf("explicit raw: %v", err)
			}
			if explicit.Format != "raw" || explicit.MmapActive || explicit.MmapConfigured || explicit.Access.IO == nil {
				t.Fatalf("disabled mmap RAW metadata: %+v", explicit)
			}
			_ = explicit.Close()
		})
	}
}

func TestPrepareRAWMappingFailureFallsBackAndReusesOpenFile(t *testing.T) {
	base := t.TempDir()
	path := filepath.Join(base, "disk.raw")
	if err := os.WriteFile(path, make([]byte, 4096), 0o644); err != nil {
		t.Fatal(err)
	}

	openCalls := 0
	oldOpenFile := openFile
	openFile = func(name string, flag int, perm os.FileMode) (*os.File, error) {
		openCalls++
		return oldOpenFile(name, flag, perm)
	}
	var zeroMapping mappingHandle
	oldOpenMapping := openMapping
	openMapping = func(*os.File, uint64, bool) ([]byte, mappingHandle, error) {
		return nil, zeroMapping, errors.New("injected mapping failure")
	}
	defer func() {
		openFile = oldOpenFile
		openMapping = oldOpenMapping
	}()

	prepared, err := Prepare(config.StorerConfig{
		StorageFilePath:   path,
		StorageFileFormat: "AUTO",
		StorageMmap:       true,
	})
	if err != nil {
		t.Fatalf("Prepare fallback: %v", err)
	}
	if openCalls != 1 {
		t.Fatalf("file open calls = %d, want 1 (fallback must reuse open file)", openCalls)
	}
	if prepared.MmapConfigured != true || prepared.MmapActive || prepared.Access.IO == nil || prepared.Access.Region != nil {
		t.Fatalf("fallback metadata: %+v", prepared)
	}
	store, err := newPreparedStore(prepared)
	if err != nil {
		t.Fatal(err)
	}
	if err := store.WriteAt(100, []byte("FALLBACK")); err != nil {
		t.Fatal(err)
	}
	if err := store.Flush(); err != nil {
		t.Fatal(err)
	}
	if err := store.Close(); err != nil {
		t.Fatal(err)
	}
	if err := prepared.Close(); err != nil {
		t.Fatal(err)
	}
	updated, err := os.ReadFile(path)
	if err != nil {
		t.Fatal(err)
	}
	if string(updated[100:108]) != "FALLBACK" {
		t.Fatalf("fallback write missing: %q", updated[100:108])
	}
}

func TestPrepareSyncAndCloseFailuresRemainObservable(t *testing.T) {
	base := t.TempDir()
	path := filepath.Join(base, "disk.raw")
	if err := os.WriteFile(path, make([]byte, 4096), 0o644); err != nil {
		t.Fatal(err)
	}
	oldSyncFile := syncFile
	oldCloseFile := closeFile
	syncFile = func(*os.File) error { return errors.New("injected file sync failure") }
	closeFile = func(file *os.File) error {
		if err := file.Close(); err != nil {
			return err
		}
		return errors.New("injected file close failure")
	}
	defer func() {
		syncFile = oldSyncFile
		closeFile = oldCloseFile
	}()

	prepared, err := Prepare(config.StorerConfig{
		StorageFilePath:   path,
		StorageFileFormat: "AUTO",
		StorageMmap:       false,
	})
	if err != nil {
		t.Fatal(err)
	}
	store, err := newPreparedStore(prepared)
	if err != nil {
		t.Fatal(err)
	}
	if err := store.WriteAt(0, []byte("SYNC")); err != nil {
		t.Fatal(err)
	}
	if err := store.Close(); err != nil {
		t.Fatal(err)
	}
	if err := prepared.Close(); err == nil ||
		!strings.Contains(err.Error(), "injected file sync failure") ||
		!strings.Contains(err.Error(), "injected file close failure") {
		t.Fatalf("close error = %v, want observable sync and close failures", err)
	}
	if err := os.Remove(path); err != nil {
		t.Fatalf("file was not closed after sync failure: %v", err)
	}
	if err := prepared.Close(); err == nil {
		t.Fatal("repeated close should expose the cached failure")
	}

	if currentMmapExpected() {
		path2 := filepath.Join(base, "mapped.raw")
		if err := os.WriteFile(path2, make([]byte, 4096), 0o644); err != nil {
			t.Fatal(err)
		}
		oldSyncMapping := syncMapping
		oldCloseMapping := closeMapping
		syncMapping = func([]byte, mappingHandle) error { return errors.New("injected msync failure") }
		closeMapping = func(region []byte, handle mappingHandle) error {
			if err := oldCloseMapping(region, handle); err != nil {
				return err
			}
			return errors.New("injected unmap failure")
		}
		defer func() {
			syncMapping = oldSyncMapping
			closeMapping = oldCloseMapping
		}()
		mapped, err := Prepare(config.StorerConfig{
			StorageFilePath:   path2,
			StorageFileFormat: "raw",
			StorageMmap:       true,
		})
		if err != nil {
			t.Fatal(err)
		}
		closeErr := mapped.Close()
		if closeErr == nil || !strings.Contains(closeErr.Error(), "injected msync failure") ||
			!strings.Contains(closeErr.Error(), "injected unmap failure") {
			t.Fatalf("mapped close error = %v", closeErr)
		}
		if err := os.Remove(path2); err != nil {
			t.Fatalf("mapped file not closed after failure: %v", err)
		}
	}
}

func TestPrepareFailureMatrixDoesNotCreateOrModifyFiles(t *testing.T) {
	base := t.TempDir()
	pluginDir := filepath.Join(base, "plugins")
	if err := os.MkdirAll(pluginDir, 0o755); err != nil {
		t.Fatal(err)
	}
	opts := Options{PluginDir: pluginDir}

	t.Run("missing-file", func(t *testing.T) {
		path := filepath.Join(base, "missing.raw")
		if _, err := PrepareWithOptions(config.StorerConfig{StorageFilePath: path}, opts); !errors.Is(err, os.ErrNotExist) &&
			!strings.Contains(err.Error(), "not found") {
			t.Fatalf("missing file error = %v", err)
		}
		if _, statErr := os.Stat(path); !errors.Is(statErr, os.ErrNotExist) {
			t.Fatalf("missing file was created: %v", statErr)
		}
	})
	t.Run("missing-parent", func(t *testing.T) {
		path := filepath.Join(base, "missing-dir", "disk.vdi")
		if _, err := PrepareWithOptions(config.StorerConfig{StorageFilePath: path}, opts); err == nil {
			t.Fatal("missing parent must fail")
		}
		if _, statErr := os.Stat(filepath.Join(base, "missing-dir")); !errors.Is(statErr, os.ErrNotExist) {
			t.Fatalf("missing parent was created: %v", statErr)
		}
	})
	t.Run("empty-disk", func(t *testing.T) {
		path := filepath.Join(base, "empty.raw")
		if err := os.WriteFile(path, nil, 0o644); err != nil {
			t.Fatal(err)
		}
		_, err := PrepareWithOptions(config.StorerConfig{StorageFilePath: path}, opts)
		if !errors.Is(err, ErrEmptyStorageBackend) {
			t.Fatalf("empty disk error = %v", err)
		}
		if err := os.Remove(path); err != nil {
			t.Fatalf("empty disk handle leaked: %v", err)
		}
	})
	t.Run("unknown-extension", func(t *testing.T) {
		path := filepath.Join(base, "disk.unknown")
		original := []byte("UNCHANGED")
		if err := os.WriteFile(path, original, 0o644); err != nil {
			t.Fatal(err)
		}
		_, err := PrepareWithOptions(config.StorerConfig{StorageFilePath: path}, opts)
		if !errors.Is(err, errNoMatching()) {
			t.Fatalf("unknown extension error = %v", err)
		}
		after, readErr := os.ReadFile(path)
		if readErr != nil || !bytes.Equal(after, original) {
			t.Fatalf("unknown extension file modified: %v %q", readErr, after)
		}
		if _, statErr := os.Stat(path + ".opened"); !errors.Is(statErr, os.ErrNotExist) {
			t.Fatal("unknown format must not open plugin")
		}
	})
	t.Run("explicit-missing-plugin", func(t *testing.T) {
		path := filepath.Join(base, "disk.data")
		if err := os.WriteFile(path, make([]byte, 4096), 0o644); err != nil {
			t.Fatal(err)
		}
		_, err := PrepareWithOptions(config.StorerConfig{
			StorageFilePath:   path,
			StorageFileFormat: "nosuchformat",
		}, opts)
		if !errors.Is(err, errPluginNotFound()) {
			t.Fatalf("explicit missing plugin error = %v", err)
		}
	})
	t.Run("invalid-format", func(t *testing.T) {
		path := filepath.Join(base, "disk.bin")
		if err := os.WriteFile(path, make([]byte, 4096), 0o644); err != nil {
			t.Fatal(err)
		}
		if _, err := PrepareWithOptions(config.StorerConfig{
			StorageFilePath:   path,
			StorageFileFormat: "bad format",
		}, opts); err == nil {
			t.Fatal("invalid format must fail")
		}
	})
	t.Run("directory", func(t *testing.T) {
		if _, err := PrepareWithOptions(config.StorerConfig{StorageFilePath: base}, opts); err == nil {
			t.Fatal("directory path must fail")
		}
	})
	t.Run("nul-path", func(t *testing.T) {
		if _, err := PrepareWithOptions(config.StorerConfig{StorageFilePath: "disk\x00.raw"}, opts); err == nil {
			t.Fatal("NUL path must fail")
		}
	})
}

func TestPreparePluginUsesEmbeddedByteIOAndNotHostMmap(t *testing.T) {
	pluginDir := t.TempDir()
	sourceDir := backendTestPluginDir(t)
	copyPlugin(t, sourceDir, "mock", pluginDir, "yumedisk-img.mock"+backendPluginSuffix())
	path := filepath.Join(pluginDir, "disk.mock")
	if err := os.WriteFile(path, make([]byte, 4096), 0o644); err != nil {
		t.Fatal(err)
	}

	prepared, err := PrepareWithOptions(config.StorerConfig{
		StorageFilePath:   path,
		StorageFileFormat: "AUTO",
		StorageMmap:       true,
	}, Options{PluginDir: pluginDir})
	if err != nil {
		t.Fatalf("Prepare plugin: %v", err)
	}
	if prepared.Format != "mock" || prepared.Source != "plugin" ||
		prepared.PluginFile != "yumedisk-img.mock"+backendPluginSuffix() {
		t.Fatalf("unexpected plugin metadata: %+v", prepared)
	}
	if prepared.MmapActive || !prepared.MmapConfigured {
		t.Fatalf("plugin mmap flags configured=%v actual=%v", prepared.MmapConfigured, prepared.MmapActive)
	}
	if prepared.Access.Region != nil || prepared.Access.IO == nil || prepared.SizeBytes() != 4096 {
		t.Fatalf("plugin must deliver embedded ByteIO: %+v", prepared.Access)
	}

	store, err := newPreparedStore(prepared)
	if err != nil {
		t.Fatal(err)
	}
	if err := store.WriteAt(128, []byte("PLUGIN")); err != nil {
		t.Fatal(err)
	}
	if err := store.FillRange(256, 4, 0x5A); err != nil {
		t.Fatal(err)
	}
	if err := store.Flush(); err != nil {
		t.Fatal(err)
	}
	readback := make([]byte, 6)
	if err := store.ReadAt(128, readback); err != nil || string(readback) != "PLUGIN" {
		t.Fatalf("readback = %q err=%v", readback, err)
	}
	if err := store.Close(); err != nil {
		t.Fatal(err)
	}
	if err := prepared.Close(); err != nil {
		t.Fatal(err)
	}
	if err := prepared.Close(); err != nil {
		t.Fatal(err)
	}
	logText := readFileString(t, path+".mocklog")
	if strings.Count(logText, "close\n") != 1 {
		t.Fatalf("plugin closed more than once: %q", logText)
	}
	if strings.Index(logText, "flush\n") > strings.Index(logText, "close\n") {
		t.Fatalf("plugin flush must precede close: %q", logText)
	}
	fileData, err := os.ReadFile(path)
	if err != nil {
		t.Fatal(err)
	}
	if !bytes.Equal(fileData[128:134], []byte("PLUGIN")) || !bytes.Equal(fileData[256:260], []byte{0x5A, 0x5A, 0x5A, 0x5A}) {
		t.Fatalf("plugin did not update host file")
	}
	// The loader must have unloaded the module on release.
	if runtime.GOOS == "windows" {
		if err := os.Remove(filepath.Join(pluginDir, "yumedisk-img.mock.dll")); err != nil {
			t.Fatalf("plugin module still loaded: %v", err)
		}
	}
}

func TestPreparePluginFailureAndReservedNames(t *testing.T) {
	sourceDir := backendTestPluginDir(t)
	pluginDir := t.TempDir()
	copyPlugin(t, sourceDir, "badabi", pluginDir, "yumedisk-img.badabi"+backendPluginSuffix())
	path := filepath.Join(pluginDir, "disk.any")
	if err := os.WriteFile(path, make([]byte, 4096), 0o644); err != nil {
		t.Fatal(err)
	}
	if _, err := PrepareWithOptions(config.StorerConfig{
		StorageFilePath:   path,
		StorageFileFormat: "badabi",
	}, Options{PluginDir: pluginDir}); err == nil {
		t.Fatal("bad ABI plugin must fail startup")
	}

	reservedDir := t.TempDir()
	for _, name := range []string{"raw", "RAW", "auto", "Auto"} {
		copyPlugin(t, sourceDir, "mock", reservedDir, "yumedisk-img."+name+backendPluginSuffix())
	}
	mockPath := filepath.Join(reservedDir, "disk.mock")
	if err := os.WriteFile(mockPath, make([]byte, 4096), 0o644); err != nil {
		t.Fatal(err)
	}
	if _, err := PrepareWithOptions(config.StorerConfig{StorageFilePath: mockPath}, Options{PluginDir: reservedDir}); err == nil {
		t.Fatal("reserved plugin names must not register .mock")
	}

	emptyPluginDir := t.TempDir()
	copyPlugin(t, sourceDir, "mock", emptyPluginDir, "yumedisk-img.mock"+backendPluginSuffix())
	emptyPath := filepath.Join(emptyPluginDir, "empty.mock")
	if err := os.WriteFile(emptyPath, nil, 0o644); err != nil {
		t.Fatal(err)
	}
	_, err := PrepareWithOptions(config.StorerConfig{StorageFilePath: emptyPath}, Options{PluginDir: emptyPluginDir})
	if !errors.Is(err, ErrEmptyStorageBackend) {
		t.Fatalf("zero logical plugin capacity error = %v", err)
	}
	logText := readFileString(t, emptyPath+".mocklog")
	if !strings.Contains(logText, "close\n") {
		t.Fatalf("zero-sized plugin instance was not closed: %q", logText)
	}
}

func TestPrepareHasNoNetworkSideEffects(t *testing.T) {
	base := t.TempDir()
	path := filepath.Join(base, "disk.raw")
	if err := os.WriteFile(path, make([]byte, 4096), 0o644); err != nil {
		t.Fatal(err)
	}
	// Occupy the port the config would use; Prepare must never try to listen.
	listener, addr := occupyLocalAddr(t)
	defer listener.Close()

	prepared, err := PrepareWithOptions(config.StorerConfig{
		Role:            config.StorerRoleWhole,
		StorageFilePath: path,
		Whole:           config.StorerWholeConfig{ListenAddr: addr},
	}, Options{})
	if err != nil {
		t.Fatalf("Prepare must not bind configured listener: %v", err)
	}
	_ = prepared.Close()

	missing := filepath.Join(base, "missing.raw")
	_, err = PrepareWithOptions(config.StorerConfig{
		Role:            config.StorerRoleWhole,
		StorageFilePath: missing,
		Whole:           config.StorerWholeConfig{ListenAddr: addr},
	}, Options{})
	if err == nil || strings.Contains(err.Error(), "listen") {
		t.Fatalf("backend failure must surface before any network action: %v", err)
	}
}

func TestPreparePluginOptionsReadOnly(t *testing.T) {
	sourceDir := backendTestPluginDir(t)
	pluginDir := t.TempDir()
	copyPlugin(t, sourceDir, "mock", pluginDir, "yumedisk-img.mock"+backendPluginSuffix())
	path := filepath.Join(pluginDir, "disk.mock")
	if err := os.WriteFile(path, make([]byte, 4096), 0o644); err != nil {
		t.Fatal(err)
	}
	prepared, err := PrepareWithOptions(config.StorerConfig{StorageFilePath: path}, Options{
		PluginDir: pluginDir,
		ReadOnly:  true,
	})
	if err != nil {
		t.Fatal(err)
	}
	if !prepared.ReadOnly() || prepared.Access.ReadOnly != true {
		t.Fatal("read-only option must set backend permission")
	}
	store, err := newPreparedStore(prepared)
	if err != nil {
		t.Fatal(err)
	}
	if err := store.WriteAt(0, []byte("X")); !errors.Is(err, errReadOnly()) {
		t.Fatalf("read-only plugin write error = %v", err)
	}
	_ = store.Close()
	if err := prepared.Close(); err != nil {
		t.Fatal(err)
	}
}

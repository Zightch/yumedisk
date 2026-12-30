package imgplugin

import (
	"runtime"
	"strings"
	"testing"
)

func TestNormalizeFormatName(t *testing.T) {
	t.Parallel()

	valid := map[string]string{
		"VDI":                   "vdi",
		"vdi-1_a":               "vdi-1_a",
		"QCOW2":                 "qcow2",
		"raw":                   "raw",
		"0format":               "0format",
		"a":                     "a",
		strings.Repeat("a", 64): strings.Repeat("a", 64),
	}
	for input, want := range valid {
		got, err := NormalizeFormatName(input)
		if err != nil {
			t.Fatalf("NormalizeFormatName(%q) returned error: %v", input, err)
		}
		if got != want {
			t.Fatalf("NormalizeFormatName(%q) = %q, want %q", input, got, want)
		}
	}

	invalid := []string{
		"",
		"auto",
		"AUTO",
		"Auto",
		"../evil",
		"a/b",
		"a\\b",
		"a.b",
		"-abc",
		"_abc",
		"a b",
		strings.Repeat("a", 65),
		"café",
	}
	for _, input := range invalid {
		if _, err := NormalizeFormatName(input); err == nil {
			t.Fatalf("NormalizeFormatName(%q) should fail", input)
		}
	}
}

func TestTargetExtensionMatchesImageHostRules(t *testing.T) {
	t.Parallel()

	cases := []struct {
		path string
		want string
	}{
		{"disk.img", ".img"},
		{`C:\dir\disk.VDI`, ".vdi"},
		{"dir/foo.vdi", ".vdi"},
		{".vdi", ".vdi"},
		{"dir.vdi/disk", ""},
		{"disk", ""},
		{"disk.", ""},
		{"", ""},
		{"disk.QCOW2", ".qcow2"},
	}
	for _, item := range cases {
		if got := TargetExtension(item.path); got != item.want {
			t.Fatalf("TargetExtension(%q) = %q, want %q", item.path, got, item.want)
		}
	}
}

func TestParsePluginFilenameReservedAndInvalidNames(t *testing.T) {
	t.Parallel()

	suffix := pluginSuffix()
	if got, ok := ParsePluginFilename("yumedisk-img.vdi" + suffix); !ok || got != "vdi" {
		t.Fatalf("lowercase plugin filename = %q, %v", got, ok)
	}
	if got, ok := ParsePluginFilename("yumedisk-img.vdi-1_a" + suffix); !ok || got != "vdi-1_a" {
		t.Fatalf("hyphen underscore filename = %q, %v", got, ok)
	}

	for _, name := range []string{"auto", "AUTO", "AuTo", "aUtO", "raw", "RAW", "RaW"} {
		fileName := "yumedisk-img." + name + suffix
		if _, ok := ParsePluginFilename(fileName); ok {
			t.Fatalf("reserved plugin filename %q should be skipped", fileName)
		}
		if !isReservedPluginFilename(fileName) {
			t.Fatalf("plugin filename %q should be classified as reserved", fileName)
		}
	}

	nonconforming := []string{
		"yumedisk-img.VDI" + suffix,
		"yumedisk-img.." + suffix,
		"yumedisk-img" + suffix,
		"yumedisk-img.a.b" + suffix,
		"yumedisk-img.bad name" + suffix,
		"other" + suffix,
	}
	for _, fileName := range nonconforming {
		if _, ok := ParsePluginFilename(fileName); ok {
			t.Fatalf("nonconforming plugin filename %q should be rejected", fileName)
		}
	}

	if runtime.GOOS == "windows" {
		if got, ok := ParsePluginFilename("YUMEDISK-IMG.vdi.DLL"); !ok || got != "vdi" {
			t.Fatalf("windows prefix/suffix matching = %q, %v", got, ok)
		}
		if _, ok := ParsePluginFilename("yumedisk-img.AUTO.DLL"); ok {
			t.Fatal("uppercase reserved filename should be skipped on windows")
		}
	} else {
		if _, ok := ParsePluginFilename("YUMEDISK-IMG.vdi.SO"); ok {
			t.Fatal("unix plugin filename matching is case-sensitive")
		}
	}
}

func TestImageStateValuesAndText(t *testing.T) {
	if ImageStateUnknown != 0 || ImageStateClean != 1 || ImageStateRepairable != 2 || ImageStateUnrepairable != 3 {
		t.Fatalf("unexpected image state values: %d %d %d %d",
			ImageStateUnknown, ImageStateClean, ImageStateRepairable, ImageStateUnrepairable)
	}
	if ImageStateUnknown.String() != "unknown" ||
		ImageStateClean.String() != "clean" ||
		ImageStateRepairable.String() != "repairable" ||
		ImageStateUnrepairable.String() != "unrepairable" {
		t.Fatal("unexpected image state text")
	}
	if got := imageStateFromRaw(99); got != ImageStateUnknown {
		t.Fatalf("imageStateFromRaw(99) = %s, want unknown", got)
	}
}

package main

import (
	"bytes"
	"fmt"
	"io/fs"
	"os"
	"path"
	"path/filepath"
	"strconv"
	"strings"
)

// Assets are an allow-list. A build directory, editor file or example output
// under templates can never silently become part of a release.
var assets = map[string][]string{
	"appkernel": {"cmake/YumeDiskAppKernelConfig.cmake", "examples/minimal/main.c", "examples/minimal/README.md", "examples/minimal/CMakeLists.txt"},
	"img":       {"cmake/YumeDiskImgPlugin.cmake", "examples/minimal-plugin/CMakeLists.txt", "examples/minimal-plugin/README.md", "examples/minimal-plugin/minimal_plugin.c", "examples/minimal-plugin/ydex.c", "examples/minimal-plugin/ydex.h", "examples/minimal-plugin/file.h", "examples/minimal-plugin/check.c"},
	"byteio":    {"docs/byteio-sdk.md", "examples/run_matrix.sh", "examples/host.c", "examples/memory.c", "examples/memory.rs", "examples/memory.go"},
}

func (p *packageBuilder) source(src, dst string) error {
	data, err := os.ReadFile(filepath.Join(p.RepoRoot, src))
	if err != nil {
		return err
	}
	// Only text sources take this path. Keep archives independent of core.autocrlf.
	return p.add(dst, bytes.ReplaceAll(data, []byte("\r\n"), []byte("\n")), 0644)
}

func (p *packageBuilder) templates() error {
	for _, name := range append([]string{"README.md"}, assets[p.meta.SDK]...) {
		src := name
		if strings.HasSuffix(name, ".go") {
			src += ".in"
		}
		data, err := os.ReadFile(filepath.Join(p.RepoRoot, "tools/sdk/templates", p.meta.SDK, src))
		if err != nil {
			return err
		}
		text := strings.ReplaceAll(string(data), "\r\n", "\n")
		if strings.HasSuffix(name, ".md") {
			text, err = renderTemplate(text, p.vars)
			if err != nil {
				return fmt.Errorf("%s: %w", name, err)
			}
		}
		mode := fs.FileMode(0644)
		if strings.HasSuffix(name, ".sh") {
			mode = 0755
		}
		if err = p.add(name, []byte(text), mode); err != nil {
			return err
		}
	}
	return nil
}

func (p *packageBuilder) guide(src string) error {
	data, err := os.ReadFile(filepath.Join(p.RepoRoot, src))
	if err != nil {
		return err
	}
	text := strings.ReplaceAll(string(data), "\r\n", "\n")
	if p.meta.SDK == "img" {
		var found bool
		text, _, found = strings.Cut(text, "<!-- sdk:end -->")
		if !found {
			return fmt.Errorf("%s: missing sdk:end", src)
		}
		text = strings.NewReplacer("mkfs/include/img/", "include/img/", "byteio/include/byteio.h", "include/img/byteio.h", "../../byteio/SPEC.md", "./SPEC.md").Replace(text)
	}
	text = strings.NewReplacer("windows/shared/yumedisk_proto.h", "include/yumedisk_proto.h", "(./include/appkernel.h)", "(../include/appkernel.h)").Replace(text)
	// These documents describe the rest of the repository. Preserve the titles
	// in the standalone guide without making a relative link outside the SDK.
	text = markdownLinkRE.ReplaceAllStringFunc(text, func(link string) string {
		label, url, _ := strings.Cut(link, "](")
		switch url {
		case "./AppKernel设计文档.md)", "../../docs/overview/architecture.md)", "../../docs/public/byteio-sdk.md)", "./byteio-sdk.md)":
			return label[1:] + "（另见仓库文档）"
		}
		return link
	})
	return p.add("docs/"+path.Base(src), []byte(text), 0644)
}

func (b build) prepare(t target) (*packageBuilder, error) {
	p := &packageBuilder{RepoRoot: b.root, Files: map[string]packageFile{}, vars: map[string]string{}}
	m := &p.meta
	m.SDK, m.Platform, m.Arch = t.sdk, t.platform, t.arch
	m.Build = map[string]any{}
	var err error
	if t.sdk == "img" || t.sdk == "byteio" {
		m.PackageVersion, err = readClientVersion(b.root)
	} else {
		m.ComponentVersion, err = readComponentVersion(b.root)
		m.PackageVersion = m.ComponentVersion
	}
	if err != nil {
		return nil, err
	}
	p.vars["VERSION"] = m.PackageVersion
	if err = p.source("LICENSE", "LICENSE"); err != nil {
		return nil, err
	}
	if t.sdk != "appkernel" {
		m.ByteIOABIVersion, err = readABI(b.root, "byteio/include/byteio.h", "BYTEIO_ABI_VERSION")
		if err != nil {
			return nil, err
		}
		m.ABI = map[string]any{"byteio_abi_version": m.ByteIOABIVersion}
		p.vars["BYTEIO_ABI_VERSION"] = strconv.Itoa(m.ByteIOABIVersion)
	}
	switch t.sdk {
	case "appkernel":
		m.DisplayName = "AppKernel SDK"
		m.Archive = "yumedisk-ak-sdk-" + m.PackageVersion + "-windows-x64.zip"
		m.ABI = map[string]any{"kind": "c-abi", "calling_convention": "__cdecl", "pointer_bits": 64, "import_libraries": []string{"msvc", "mingw"}, "runtime_dll_build": "mingw"}
		for _, src := range []string{"windows/AppKernel/include/appkernel.h", "windows/shared/yumedisk_proto.h"} {
			if err = p.source(src, "include/"+path.Base(src)); err != nil {
				return nil, err
			}
		}
		if err = p.guide("windows/AppKernel/AppKernel-SDK文档.md"); err != nil {
			return nil, err
		}
		if err = b.appKernel(p, t); err != nil {
			return nil, err
		}
	case "byteio":
		m.DisplayName = "ByteIO SDK"
		m.Archive = "yumedisk-byteio-sdk-" + m.PackageVersion + ".zip"
		m.ABI["kind"], m.ABI["descriptor_bits"], m.ABI["layout_bytes"], m.ABI["calling_convention"] = "byteio", 64, 56, "C"
		m.Build["source_only"], m.Build["languages"] = true, []string{"c", "rust", "go"}
		for _, name := range []string{"include/byteio.h", "SPEC.md", "rust/Cargo.toml", "rust/Cargo.lock", "rust/src/lib.rs", "rust/src/ranges.rs"} {
			if err = p.source("byteio/"+name, name); err != nil {
				return nil, err
			}
		}
		for _, name := range []string{"go.mod", "go.sum", "byteio.go", "byteio_test.go", "alloc_unix.go", "alloc_windows.go"} {
			if err = p.source("byteio/"+name, "go/"+name); err != nil {
				return nil, err
			}
		}
	case "img":
		m.DisplayName = "img SDK"
		m.ImgPluginABIVersion, err = readABI(b.root, "mkfs/include/img/img_plugin.h", "IMG_PLUGIN_ABI_VERSION")
		if err != nil {
			return nil, err
		}
		m.ABI["kind"], m.ABI["img_plugin_abi_version"] = "img-plugin", m.ImgPluginABIVersion
		p.vars["IMG_PLUGIN_ABI_VERSION"] = strconv.Itoa(m.ImgPluginABIVersion)
		for _, name := range []string{"img_status.h", "img_instance.h", "img_plugin.h"} {
			if err = p.source("mkfs/include/img/"+name, "include/img/"+name); err != nil {
				return nil, err
			}
		}
		if err = p.source("byteio/include/byteio.h", "include/img/byteio.h"); err != nil {
			return nil, err
		}
		if err = p.source("byteio/SPEC.md", "docs/SPEC.md"); err != nil {
			return nil, err
		}
		if err = p.guide("docs/public/img-sdk.md"); err != nil {
			return nil, err
		}
		if err = b.addHost(p, t); err != nil {
			return nil, err
		}
	default:
		return nil, fmt.Errorf("unknown SDK %s", t.sdk)
	}
	return p, p.templates()
}

func (b build) addHost(pkg *packageBuilder, t target) error {
	dir, tag, err := b.imgHost(t)
	if err != nil {
		return err
	}
	label := t.platform + "-" + t.arch
	ext, exe, format := "so", "yumedisk-mkfs", ".tar.gz"
	if t.platform == "windows" {
		ext, exe, format = "dll", "yumedisk-mkfs.exe", ".zip"
	}
	pkg.meta.Archive = "yumedisk-img-sdk-" + pkg.meta.PackageVersion + "-" + label + format
	pkg.meta.Build["host_build"] = tag
	pkg.vars["HOST_DIR"], pkg.vars["HOST_EXE"], pkg.vars["PLUGIN_EXT"] = label, exe, ext
	for _, name := range []string{exe, "yumedisk-img.raw." + ext} {
		inputs := []string{"mkfs/include", "byteio/include", "mkfs/CMakeLists.txt", "mkfs/formats/common"}
		if name == exe {
			inputs = append(inputs, "mkfs/src")
		} else {
			inputs = append(inputs, "mkfs/formats/raw")
		}
		data, _, err := readFreshArtifact(b.root, filepath.Join(dir, name), inputs, "rebuild the host and raw plugin")
		if err != nil {
			return err
		}
		if err = checkBinary(t, data, name != exe); err != nil {
			return fmt.Errorf("%s: %w", name, err)
		}
		if err = pkg.add("host/"+label+"/"+name, data, 0755); err != nil {
			return err
		}
	}
	return nil
}

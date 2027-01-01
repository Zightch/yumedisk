package main

import (
	"bytes"
	"fmt"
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
		data, err := os.ReadFile(filepath.Join(p.RepoRoot, "tools/sdk/templates", p.meta.SDK, name))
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
		if err = p.add(name, []byte(text), 0644); err != nil {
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
	if t.sdk == "img" {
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
	case "img":
		m.DisplayName = "img SDK"
		if err = p.imgSources(); err != nil {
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

func (p *packageBuilder) imgSources() error {
	m := &p.meta
	var err error
	m.ImgPluginABIVersion, err = readABI(p.RepoRoot, "mkfs/include/img/img_plugin.h", "IMG_PLUGIN_ABI_VERSION")
	if err != nil {
		return err
	}
	m.ByteIOABIVersion, err = readABI(p.RepoRoot, "byteio/include/byteio.h", "BYTEIO_ABI_VERSION")
	if err != nil {
		return err
	}
	m.ABI = map[string]any{"kind": "img-plugin", "img_plugin_abi_version": m.ImgPluginABIVersion, "byteio_abi_version": m.ByteIOABIVersion}
	p.vars["IMG_PLUGIN_ABI_VERSION"] = strconv.Itoa(m.ImgPluginABIVersion)
	p.vars["BYTEIO_ABI_VERSION"] = strconv.Itoa(m.ByteIOABIVersion)
	for _, name := range []string{"img_status.h", "img_instance.h", "img_plugin.h"} {
		if err = p.source("mkfs/include/img/"+name, "include/img/"+name); err != nil {
			return err
		}
	}
	if err = p.source("byteio/include/byteio.h", "include/img/byteio.h"); err != nil {
		return err
	}
	if err = p.source("byteio/SPEC.md", "docs/SPEC.md"); err != nil {
		return err
	}
	return p.guide("docs/public/img-sdk.md")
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

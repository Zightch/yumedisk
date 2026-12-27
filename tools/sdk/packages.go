package main

import (
	"errors"
	"fmt"
	"io/fs"
	"os"
	"path/filepath"
	"strings"
	"time"
)

func latestSourceModTime(repoRoot string, rels []string) (time.Time, error) {
	var latest time.Time
	for _, rel := range rels {
		root := filepath.Join(repoRoot, filepath.FromSlash(rel))
		err := filepath.WalkDir(root, func(p string, d fs.DirEntry, walkErr error) error {
			if walkErr != nil {
				return walkErr
			}
			if d.IsDir() {
				return nil
			}
			info, err := d.Info()
			if err != nil {
				return err
			}
			if info.ModTime().After(latest) {
				latest = info.ModTime()
			}
			return nil
		})
		if err != nil {
			return time.Time{}, fmt.Errorf("scan source %s: %w", rel, err)
		}
	}
	return latest, nil
}

func readFreshArtifact(
	repoRoot, artifactRel string,
	sourceRels []string,
	hint string,
) ([]byte, string, error) {
	full := filepath.Join(repoRoot, filepath.FromSlash(artifactRel))
	info, err := os.Stat(full)
	if err != nil {
		return nil, "", fmt.Errorf("required build artifact %s: %w (%s)", artifactRel, err, hint)
	}
	if !info.Mode().IsRegular() {
		return nil, "", fmt.Errorf("build artifact %s is not a regular file", artifactRel)
	}
	data, err := os.ReadFile(full)
	if err != nil {
		return nil, "", err
	}
	latest, err := latestSourceModTime(repoRoot, sourceRels)
	if err != nil {
		return nil, "", err
	}
	if latest.After(info.ModTime()) {
		return nil, "", fmt.Errorf(
			"stale build artifact %s (mtime %s) is older than source inputs (latest %s); rebuild before packaging (%s)",
			artifactRel,
			info.ModTime().Format(time.RFC3339),
			latest.Format(time.RFC3339),
			hint,
		)
	}
	return data, sha256Hex(data), nil
}

func buildAppKernelPackage(repoRoot, templateRoot, version string) (*packageBuilder, error) {
	const (
		msvcDLLRel  = "windows/AppKernel/build-vs2026/Release/AppKernel.dll"
		msvcLibRel  = "windows/AppKernel/build-vs2026/Release/AppKernel.lib"
		mingwDLLRel = "windows/AppKernel/build/AppKernel.dll"
		mingwLibRel = "windows/AppKernel/build/libAppKernel.dll.a"
	)
	sourceRels := []string{
		"windows/AppKernel/include",
		"windows/AppKernel/src",
		"windows/AppKernel/CMakeLists.txt",
		"windows/shared/yumedisk_proto.h",
	}
	msvcHint := "use the Visual Studio bundled cmake: <VS>/Common7/IDE/CommonExtensions/Microsoft/CMake/CMake/bin/cmake.exe --build windows/AppKernel/build-vs2026 --target AppKernel --config Release"
	minGWBuildHint := "cmake --build windows/AppKernel/build"

	msvcDLL, msvcDLLSum, err := readFreshArtifact(repoRoot, msvcDLLRel, sourceRels, msvcHint)
	if err != nil {
		return nil, err
	}
	msvcLib, msvcLibSum, err := readFreshArtifact(repoRoot, msvcLibRel, sourceRels, msvcHint)
	if err != nil {
		return nil, err
	}
	mingwDLL, mingwDLLSum, err := readFreshArtifact(repoRoot, mingwDLLRel, sourceRels, minGWBuildHint)
	if err != nil {
		return nil, err
	}
	mingwLib, mingwLibSum, err := readFreshArtifact(repoRoot, mingwLibRel, sourceRels, minGWBuildHint)
	if err != nil {
		return nil, err
	}

	if err := checkPE64(msvcDLL); err != nil {
		return nil, fmt.Errorf("%s: %w", msvcDLLRel, err)
	}
	if err := checkPE64(mingwDLL); err != nil {
		return nil, fmt.Errorf("%s: %w", mingwDLLRel, err)
	}
	if err := checkArchiveLib(msvcLib); err != nil {
		return nil, fmt.Errorf("%s: %w", msvcLibRel, err)
	}
	if err := checkArchiveLib(mingwLib); err != nil {
		return nil, fmt.Errorf("%s: %w", mingwLibRel, err)
	}

	// Both DLLs are rebuilt from the same current source and export the same
	// C ABI.  The MinGW build is shipped as the runtime DLL because it has no
	// VCRUNTIME dependency; both import libraries link against it.
	abi := map[string]any{
		"kind":               "c-abi",
		"calling_convention": "__cdecl",
		"pointer_bits":       64,
		"import_libraries":   []string{"msvc", "mingw"},
		"runtime_dll_build":  "mingw",
	}
	b := newPackageBuilder(
		"appkernel",
		"AppKernel SDK",
		fmt.Sprintf("yumedisk-ak-sdk-%s-windows-x64.zip", version),
		"zip",
		"windows",
		"x64",
		version,
		version,
		abi,
		nil,
		repoRoot,
		templateRoot,
	)
	b.Build = map[string]any{
		"runtime_dll_build":       "mingw",
		"msvc_dll_sha256":         msvcDLLSum,
		"msvc_import_lib_sha256":  msvcLibSum,
		"mingw_dll_sha256":        mingwDLLSum,
		"mingw_import_lib_sha256": mingwLibSum,
	}

	if err := b.addRepoFile("windows/AppKernel/include/appkernel.h", "include/appkernel.h", 0o644); err != nil {
		return nil, err
	}
	if err := b.addRepoFile("windows/shared/yumedisk_proto.h", "include/yumedisk_proto.h", 0o644); err != nil {
		return nil, err
	}
	b.add("lib/msvc/x64/AppKernel.lib", msvcLib, 0o644)
	b.add("lib/mingw/x64/libAppKernel.dll.a", mingwLib, 0o644)
	b.add("bin/x64/AppKernel.dll", mingwDLL, 0o755)

	templates := []struct {
		src string
		dst string
	}{
		{"appkernel/README.md", "README.md"},
		{"appkernel/cmake/YumeDiskAppKernelConfig.cmake", "cmake/YumeDiskAppKernelConfig.cmake"},
		{"appkernel/examples/minimal/main.c", "examples/minimal/main.c"},
		{"appkernel/examples/minimal/CMakeLists.txt", "examples/minimal/CMakeLists.txt"},
		{"appkernel/examples/minimal/README.md", "examples/minimal/README.md"},
	}
	for _, item := range templates {
		if err := b.addTemplate(item.src, item.dst, 0o644); err != nil {
			return nil, err
		}
	}

	doc, err := transformAppKernelDoc(repoRoot)
	if err != nil {
		return nil, err
	}
	b.add("docs/AppKernel-SDK文档.md", doc, 0o644)
	if err := b.addRepoFile("LICENSE", "LICENSE", 0o644); err != nil {
		return nil, err
	}
	return b, nil
}

func transformAppKernelDoc(repoRoot string) ([]byte, error) {
	data, err := os.ReadFile(filepath.Join(repoRoot, "windows", "AppKernel", "AppKernel-SDK文档.md"))
	if err != nil {
		return nil, err
	}
	text := strings.ReplaceAll(string(data), "\r\n", "\n")
	replacements := []struct {
		old string
		new string
	}{
		{
			"[AppKernel设计文档](./AppKernel设计文档.md)",
			"`AppKernel设计文档`（不随本 SDK 包分发）",
		},
		{
			"[include/appkernel.h](./include/appkernel.h)",
			"[include/appkernel.h](../include/appkernel.h)",
		},
		{
			"windows/shared/yumedisk_proto.h",
			"include/yumedisk_proto.h",
		},
	}
	for _, item := range replacements {
		text = strings.ReplaceAll(text, item.old, item.new)
	}
	return []byte(text), nil
}

func buildImgPackage(
	repoRoot, templateRoot, clientVersion string,
	imgABIVersion int,
	platform, targetArch, linuxHostDir string,
) (*packageBuilder, error) {
	var (
		arch          string
		platformLabel string
		hostDir       string
		hostExe       string
		pluginExt     string
		rawName       string
		archiveName   string
		archiveFormat string
		mkfsData      []byte
		rawData       []byte
		buildInfo     map[string]any
		checkELF      func([]byte) error
	)

	switch platform {
	case "windows":
		arch = "x64"
		platformLabel = "Windows x64"
		hostDir = "windows-x64"
		hostExe = "yumedisk-mkfs.exe"
		pluginExt = "dll"
		rawName = "yumedisk-img.raw.dll"
		archiveName = fmt.Sprintf("yumedisk-img-sdk-%s-windows-x64.zip", clientVersion)
		archiveFormat = "zip"

		mkfsSourceRels := []string{
			"mkfs/include",
			"mkfs/src",
			"mkfs/CMakeLists.txt",
		}
		rawSourceRels := []string{
			"mkfs/include",
			"mkfs/formats/raw",
			"mkfs/formats/common",
			"mkfs/CMakeLists.txt",
		}
		hint := "cmake --build mkfs/build-verify"
		var err error
		mkfsData, _, err = readFreshArtifact(
			repoRoot, "mkfs/build-verify/Release/yumedisk-mkfs.exe", mkfsSourceRels, hint)
		if err != nil {
			return nil, err
		}
		rawData, _, err = readFreshArtifact(
			repoRoot, "mkfs/build-verify/Release/yumedisk-img.raw.dll", rawSourceRels, hint)
		if err != nil {
			return nil, err
		}
		if err := checkPE64(mkfsData); err != nil {
			return nil, fmt.Errorf("mkfs/build-verify/Release/yumedisk-mkfs.exe: %w", err)
		}
		if err := checkPE64(rawData); err != nil {
			return nil, fmt.Errorf("mkfs/build-verify/Release/yumedisk-img.raw.dll: %w", err)
		}
		buildInfo = map[string]any{"host_build": "mingw-w64-x64-release"}

	case "linux":
		arch = targetArch
		hostExe = "yumedisk-mkfs"
		pluginExt = "so"
		rawName = "yumedisk-img.raw.so"
		switch arch {
		case "amd64":
			platformLabel = "Linux amd64"
			hostDir = "linux-amd64"
			archiveName = fmt.Sprintf("yumedisk-img-sdk-%s-linux-amd64.tar.gz", clientVersion)
			checkELF = checkELF64AMD64
		case "arm64":
			platformLabel = "Linux arm64"
			hostDir = "linux-arm64"
			archiveName = fmt.Sprintf("yumedisk-img-sdk-%s-linux-arm64.tar.gz", clientVersion)
			checkELF = checkELF64ARM64
		default:
			return nil, fmt.Errorf("unsupported Linux img architecture %q", arch)
		}
		archiveFormat = "tar.gz"

		mkfsPath := filepath.Join(linuxHostDir, "yumedisk-mkfs")
		rawPath := filepath.Join(linuxHostDir, "yumedisk-img.raw.so")
		var err error
		mkfsData, err = os.ReadFile(mkfsPath)
		if err != nil {
			return nil, fmt.Errorf("read Linux host %s: %w", mkfsPath, err)
		}
		rawData, err = os.ReadFile(rawPath)
		if err != nil {
			return nil, fmt.Errorf("read Linux host %s: %w", rawPath, err)
		}
		if err := checkELF(mkfsData); err != nil {
			return nil, fmt.Errorf("%s: %w", mkfsPath, err)
		}
		if err := checkELF(rawData); err != nil {
			return nil, fmt.Errorf("%s: %w", rawPath, err)
		}
		buildInfo = map[string]any{"host_build": "linux-" + arch + "-prebuilt"}

	default:
		return nil, fmt.Errorf("unsupported img platform %q", platform)
	}

	abi := map[string]any{
		"kind":                   "img-plugin",
		"img_plugin_abi_version": imgABIVersion,
	}
	abiCopy := imgABIVersion
	b := newPackageBuilder(
		"img",
		"img SDK",
		archiveName,
		archiveFormat,
		platform,
		arch,
		clientVersion,
		"",
		abi,
		&abiCopy,
		repoRoot,
		templateRoot,
	)
	b.Build = buildInfo
	linuxHostDirLabel := "linux-<arch>"
	if platform == "linux" {
		linuxHostDirLabel = hostDir
	}
	b.Vars = map[string]string{
		"VERSION":                clientVersion,
		"IMG_PLUGIN_ABI_VERSION": fmt.Sprintf("%d", imgABIVersion),
		"PLATFORM_LABEL":         platformLabel,
		"HOST_DIR":               hostDir,
		"LINUX_HOST_DIR":         linuxHostDirLabel,
		"HOST_EXE":               hostExe,
		"PLUGIN_EXT":             pluginExt,
	}

	for _, name := range []string{"img_status.h", "img_io.h", "img_plugin.h"} {
		if err := b.addRepoFile(
			"mkfs/include/img/"+name, "include/img/"+name, 0o644); err != nil {
			return nil, err
		}
	}
	if err := b.addTemplate(
		"img/cmake/YumeDiskImgPlugin.cmake",
		"cmake/YumeDiskImgPlugin.cmake",
		0o644,
	); err != nil {
		return nil, err
	}
	exampleTemplates := []struct {
		src string
		dst string
	}{
		{"img/examples/minimal-plugin/minimal_plugin.c", "examples/minimal-plugin/minimal_plugin.c"},
		{"img/examples/minimal-plugin/CMakeLists.txt", "examples/minimal-plugin/CMakeLists.txt"},
		{"img/examples/minimal-plugin/README.md", "examples/minimal-plugin/README.md"},
		{"img/README.md", "README.md"},
	}
	for _, item := range exampleTemplates {
		if err := b.addTemplate(item.src, item.dst, 0o644); err != nil {
			return nil, err
		}
	}

	b.add("host/"+hostDir+"/"+hostExe, mkfsData, 0o755)
	b.add("host/"+hostDir+"/"+rawName, rawData, 0o755)

	doc, err := transformImgDoc(repoRoot, templateRoot, b.Vars)
	if err != nil {
		return nil, err
	}
	b.add("docs/img-sdk.md", doc, 0o644)
	if err := b.addRepoFile("LICENSE", "LICENSE", 0o644); err != nil {
		return nil, err
	}
	return b, nil
}

func transformImgDoc(repoRoot, templateRoot string, vars map[string]string) ([]byte, error) {
	data, err := os.ReadFile(filepath.Join(repoRoot, "docs", "public", "img-sdk.md"))
	if err != nil {
		return nil, err
	}
	text := strings.ReplaceAll(string(data), "\r\n", "\n")
	text = strings.ReplaceAll(text, "mkfs/include/img/", "include/img/")
	const marker = "## 7. 仓内接入方"
	index := strings.Index(text, marker)
	if index < 0 {
		return nil, errors.New("docs/public/img-sdk.md: section 7 marker not found")
	}
	tailRaw, err := os.ReadFile(filepath.Join(templateRoot, "img", "docs-tail.md"))
	if err != nil {
		return nil, err
	}
	tail, err := renderTemplate(string(tailRaw), vars)
	if err != nil {
		return nil, err
	}
	head := strings.TrimRight(text[:index], "\r\n") + "\n\n"
	out := head + strings.TrimRight(strings.ReplaceAll(tail, "\r\n", "\n"), "\r\n") + "\n"
	return []byte(out), nil
}

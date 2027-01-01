package main

import (
	"bytes"
	"debug/elf"
	"debug/pe"
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
	"runtime"
	"strings"
)

func command(exe string, args ...string) error {
	cmd := exec.Command(exe, args...)
	cmd.Stdout, cmd.Stderr = os.Stderr, os.Stderr
	if err := cmd.Run(); err != nil {
		return fmt.Errorf("%s: %w", cmd, err)
	}
	return nil
}

func (b build) compile(name, source string, targets []string, args ...string) (string, error) {
	dir := filepath.Join(b.work, name)
	cmake := "cmake"
	if name == "msvc" {
		// Use Visual Studio's CMake so the generator matches the installed toolset.
		vswhere := filepath.Join(os.Getenv("ProgramFiles(x86)"), "Microsoft Visual Studio", "Installer", "vswhere.exe")
		root, err := exec.Command(vswhere, "-latest", "-products", "*", "-requires", "Microsoft.VisualStudio.Component.VC.Tools.x86.x64", "-property", "installationPath", "-utf8").Output()
		if err != nil {
			return "", fmt.Errorf("locate Visual Studio: %w", err)
		}
		vs := strings.TrimSpace(string(root))
		if vs == "" {
			return "", fmt.Errorf("Visual Studio C++ tools not found")
		}
		cmake = filepath.Join(vs, "Common7/IDE/CommonExtensions/Microsoft/CMake/CMake/bin/cmake.exe")
		args = append(args, "-A", "x64", "-DCMAKE_GENERATOR_INSTANCE="+vs)
	} else if runtime.GOOS == "windows" {
		args = append(args, "-G", "Ninja", "-DCMAKE_C_COMPILER=gcc")
	}
	configure := []string{"-S", filepath.Join(b.root, source), "-B", dir}
	if name != "msvc" {
		configure = append(configure, "-DCMAKE_BUILD_TYPE=Release")
	}
	if err := command(cmake, append(configure, args...)...); err != nil {
		return "", err
	}
	buildArgs := []string{"--build", dir, "--config", "Release", "--parallel", "--target"}
	if err := command(cmake, append(buildArgs, targets...)...); err != nil {
		return "", err
	}
	return dir, nil
}

func (b build) imgHost(t target) (string, string, error) {
	if dir := b.hostDir(t); dir != "" {
		return dir, "linux-" + t.arch + "-prebuilt", nil
	}
	args := []string{"-DMKFS_BUILD_TESTS=OFF"}
	tag := "mingw-w64-x64-release"
	if t.platform == "linux" {
		tag = "linux-" + t.arch + "-native"
		if runtime.GOARCH != t.arch {
			triplet := map[string]string{"amd64": "x86_64-linux-gnu", "arm64": "aarch64-linux-gnu"}[t.arch]
			args = append(args, "-DCMAKE_SYSTEM_NAME=Linux", "-DCMAKE_SYSTEM_PROCESSOR="+strings.Split(triplet, "-")[0], "-DCMAKE_C_COMPILER="+triplet+"-gcc", "-DCMAKE_LIBRARY_PATH=/usr/"+triplet+"/lib")
			tag = "linux-" + t.arch + "-cross"
		}
	}
	dir, err := b.compile(t.name, "mkfs", []string{"yumedisk-mkfs", "yumedisk-img-raw"}, args...)
	return filepath.Join(dir, "Release"), tag, err
}

func checkBinary(t target, data []byte, library bool) error {
	if t.platform == "windows" {
		f, err := pe.NewFile(bytes.NewReader(data))
		if err != nil {
			return err
		}
		_, is64 := f.OptionalHeader.(*pe.OptionalHeader64)
		if !is64 || f.Machine != pe.IMAGE_FILE_MACHINE_AMD64 || (f.Characteristics&pe.IMAGE_FILE_DLL != 0) != library {
			return fmt.Errorf("expected PE x64 (DLL=%t)", library)
		}
		return nil
	}
	f, err := elf.NewFile(bytes.NewReader(data))
	if err != nil {
		return err
	}
	machine := map[string]elf.Machine{"amd64": elf.EM_X86_64, "arm64": elf.EM_AARCH64}[t.arch]
	if f.Class != elf.ELFCLASS64 || f.Data != elf.ELFDATA2LSB || f.Machine != machine {
		return fmt.Errorf("expected ELF64 little-endian %s", machine)
	}
	if library {
		symbols, err := f.DynamicSymbols()
		if err != nil {
			return err
		}
		for _, s := range symbols {
			if s.Name == "yumedisk_img_plugin_entry" && s.Section != elf.SHN_UNDEF && f.Type == elf.ET_DYN {
				return nil
			}
		}
		return fmt.Errorf("missing img plugin entry")
	}
	if (f.Type != elf.ET_EXEC && f.Type != elf.ET_DYN) || f.Entry == 0 {
		return fmt.Errorf("missing executable entry point")
	}
	return nil
}

func (b build) appKernel(pkg *packageBuilder, t target) error {
	inputs := []string{"windows/AppKernel/include", "windows/AppKernel/src", "windows/AppKernel/CMakeLists.txt", "windows/shared/yumedisk_proto.h"}
	pkg.meta.Build["runtime_dll_build"] = "mingw"
	for _, cc := range []string{"mingw", "msvc"} {
		dir, err := b.compile(cc, "windows/AppKernel", []string{"AppKernel"})
		if err != nil {
			return err
		}
		lib := "libAppKernel.dll.a"
		if cc == "msvc" {
			dir = filepath.Join(dir, "Release")
			lib = "AppKernel.lib"
		}
		dll, hash, err := readFreshArtifact(b.root, filepath.Join(dir, "AppKernel.dll"), inputs, "rebuild AppKernel")
		if err != nil {
			return err
		}
		if err := checkBinary(t, dll, true); err != nil {
			return err
		}
		pkg.meta.Build[cc+"_dll_sha256"] = hash
		if cc == "mingw" {
			if err = pkg.add("bin/x64/AppKernel.dll", dll, 0755); err != nil {
				return err
			}
		}
		data, hash, err := readFreshArtifact(b.root, filepath.Join(dir, lib), inputs, "rebuild AppKernel")
		if err != nil {
			return err
		}
		if !bytes.HasPrefix(data, []byte("!<arch>\n")) || !bytes.Contains(data, []byte("AkQueryComponentVersions")) {
			return fmt.Errorf("invalid import library %s", lib)
		}
		pkg.meta.Build[cc+"_import_lib_sha256"] = hash
		if err = pkg.add("lib/"+cc+"/x64/"+lib, data, 0644); err != nil {
			return err
		}
	}
	return nil
}

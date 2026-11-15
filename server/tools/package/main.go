// Command package builds the server release archives.
//
// It exists so the same Makefile works on Windows and Linux without relying
// on external zip/tar tools. Linux archives get 0755 on every entry so the
// extracted binaries run directly.
package main

import (
	"archive/tar"
	"archive/zip"
	"compress/gzip"
	"flag"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"sort"
)

func main() {
	format := flag.String("format", "zip", "archive format: zip or tar.gz")
	src := flag.String("src", "", "directory whose contents become the archive root")
	out := flag.String("out", "", "archive path")
	flag.Parse()

	if *src == "" || *out == "" {
		fail("both -src and -out are required")
	}
	switch *format {
	case "zip", "tar.gz":
	default:
		fail("unsupported format %q", *format)
	}

	entries, err := collect(*src)
	if err != nil {
		fail("%v", err)
	}
	if err := os.MkdirAll(filepath.Dir(*out), 0o755); err != nil {
		fail("create output directory: %v", err)
	}
	if *format == "zip" {
		err = writeZip(*out, entries)
	} else {
		err = writeTarGz(*out, entries)
	}
	if err != nil {
		fail("%v", err)
	}
	fmt.Println(*out)
}

type entry struct {
	name string
	path string
	info os.FileInfo
}

func collect(root string) ([]entry, error) {
	info, err := os.Stat(root)
	if err != nil {
		return nil, fmt.Errorf("stat source: %w", err)
	}
	if !info.IsDir() {
		return nil, fmt.Errorf("source %q is not a directory", root)
	}

	var entries []entry
	err = filepath.Walk(root, func(path string, info os.FileInfo, walkErr error) error {
		if walkErr != nil {
			return walkErr
		}
		if path == root || info.IsDir() {
			return nil
		}
		relative, err := filepath.Rel(root, path)
		if err != nil {
			return err
		}
		entries = append(entries, entry{
			name: filepath.ToSlash(relative),
			path: path,
			info: info,
		})
		return nil
	})
	if err != nil {
		return nil, fmt.Errorf("walk source: %w", err)
	}
	sort.Slice(entries, func(i, j int) bool { return entries[i].name < entries[j].name })
	return entries, nil
}

func writeZip(out string, entries []entry) error {
	file, err := os.Create(out)
	if err != nil {
		return fmt.Errorf("create zip: %w", err)
	}
	defer file.Close()

	writer := zip.NewWriter(file)
	for _, item := range entries {
		header := &zip.FileHeader{
			Name:     item.name,
			Method:   zip.Deflate,
			Modified: item.info.ModTime(),
		}
		header.SetMode(0o755)
		part, err := writer.CreateHeader(header)
		if err != nil {
			_ = writer.Close()
			return fmt.Errorf("create zip entry %s: %w", item.name, err)
		}
		if err := copyFile(part, item.path); err != nil {
			_ = writer.Close()
			return err
		}
	}
	if err := writer.Close(); err != nil {
		return fmt.Errorf("finish zip: %w", err)
	}
	return nil
}

func writeTarGz(out string, entries []entry) error {
	file, err := os.Create(out)
	if err != nil {
		return fmt.Errorf("create tar.gz: %w", err)
	}
	defer file.Close()

	gzipWriter := gzip.NewWriter(file)
	tarWriter := tar.NewWriter(gzipWriter)
	for _, item := range entries {
		header := &tar.Header{
			Name:     item.name,
			Mode:     0o755,
			Size:     item.info.Size(),
			ModTime:  item.info.ModTime(),
			Typeflag: tar.TypeReg,
		}
		if err := tarWriter.WriteHeader(header); err != nil {
			_ = tarWriter.Close()
			_ = gzipWriter.Close()
			return fmt.Errorf("write tar header %s: %w", item.name, err)
		}
		source, err := os.Open(item.path)
		if err != nil {
			_ = tarWriter.Close()
			_ = gzipWriter.Close()
			return fmt.Errorf("open %s: %w", item.path, err)
		}
		_, copyErr := io.Copy(tarWriter, source)
		closeErr := source.Close()
		if copyErr != nil {
			_ = tarWriter.Close()
			_ = gzipWriter.Close()
			return fmt.Errorf("copy %s: %w", item.name, copyErr)
		}
		if closeErr != nil {
			_ = tarWriter.Close()
			_ = gzipWriter.Close()
			return fmt.Errorf("close %s: %w", item.path, closeErr)
		}
	}
	if err := tarWriter.Close(); err != nil {
		return fmt.Errorf("finish tar: %w", err)
	}
	if err := gzipWriter.Close(); err != nil {
		return fmt.Errorf("finish gzip: %w", err)
	}
	return nil
}

func copyFile(destination io.Writer, source string) error {
	file, err := os.Open(source)
	if err != nil {
		return fmt.Errorf("open %s: %w", source, err)
	}
	defer file.Close()
	if _, err := io.Copy(destination, file); err != nil {
		return fmt.Errorf("copy %s: %w", source, err)
	}
	return nil
}

func fail(format string, args ...any) {
	fmt.Fprintf(os.Stderr, "package: "+format+"\n", args...)
	os.Exit(1)
}

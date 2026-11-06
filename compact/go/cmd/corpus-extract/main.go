//go:build windows

// corpus-extract 从已经挂载的 FAT32 或 NTFS 卷上切出数据面窗口。
//
// 它只读卷和文件，把窗口写到输出目录。个人文件内容留在本机，不进入 git。
package main

import (
	"crypto/sha256"
	"encoding/binary"
	"encoding/hex"
	"encoding/json"
	"errors"
	"flag"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"strings"
	"syscall"
	"unsafe"
)

const (
	attrData        = 0x80
	fsctlPointers   = 0x00090073
	genericRead     = 0x80000000
	fileShareRead   = 0x00000001
	fileShareWrite  = 0x00000002
	fileShareDelete = 0x00000004
	openExisting    = 3
)

type sliceMeta struct {
	ID     string `json:"id"`
	FS     string `json:"fs"`
	Region string `json:"region"`
	Class  string `json:"class"`
	Size   int    `json:"size"`
	File   string `json:"file"`
	SHA256 string `json:"sha256"`
}

type volume struct {
	handle      syscall.Handle
	clusterSize int
	// lcnBias 加到 FSCTL_GET_RETRIEVAL_POINTERS 的 LCN 上，得到从卷首计数的簇号。
	// FAT32 上这个差值是数据区起点；NTFS 上是 0。
	lcnBias int64
}

func main() {
	volumeLetter := flag.String("volume", "", "盘符，例如 R")
	fsName := flag.String("fs", "", "fat32 或 ntfs")
	root := flag.String("root", "", "卷上的数据目录，例如 R:\\data")
	outDir := flag.String("out", "", "切片输出目录")
	limit := flag.Int("limit", 16, "每个区域、每种长度最多保留的窗口数")
	flag.Parse()
	if *volumeLetter == "" || *fsName == "" || *root == "" || *outDir == "" {
		fmt.Fprintln(os.Stderr, "usage: corpus-extract -volume R -fs fat32|exfat|ntfs -root R:\\data -out slices")
		os.Exit(2)
	}

	letter := strings.TrimRight(strings.ToUpper(*volumeLetter), `:`)
	handle, err := openPath(`\\.\` + letter + `:`)
	if err != nil {
		exitErr(err)
	}
	defer syscall.CloseHandle(handle)

	boot := make([]byte, 512)
	if err := readExact(handle, 0, boot); err != nil {
		exitErr(err)
	}

	var vol volume
	vol.handle = handle
	var metas []sliceMeta
	switch *fsName {
	case "fat32":
		layout, parseErr := ParseFat32(boot)
		if parseErr != nil {
			exitErr(parseErr)
		}
		vol.clusterSize = layout.ClusterSize()
		fmt.Printf("fat32 cluster=%d fatBytes=%d reserved=%d root=%q limit=%d\n", layout.ClusterSize(), layout.FatBytes(), layout.ReservedSectors, *root, *limit)
		metas, err = extractFat32(&vol, layout, *root, *outDir, *limit)
	case "exfat":
		layout, parseErr := ParseExfat(boot)
		if parseErr != nil {
			exitErr(parseErr)
		}
		vol.clusterSize = layout.ClusterSize()
		fmt.Printf("exfat cluster=%d fatBytes=%d root=%d limit=%d\n", layout.ClusterSize(), layout.FatBytes(), layout.RootCluster, *limit)
		metas, err = extractExfat(&vol, layout, *root, *outDir, *limit)
	case "ntfs":
		layout, parseErr := ParseNtfs(boot)
		if parseErr != nil {
			exitErr(parseErr)
		}
		vol.clusterSize = layout.ClusterSize()
		fmt.Printf("ntfs cluster=%d mftLCN=%d record=%d root=%q limit=%d\n", layout.ClusterSize(), layout.MftLCN, layout.RecordSize, *root, *limit)
		metas, err = extractNtfs(&vol, layout, *root, *outDir, *limit)
	default:
		exitErr(errors.New("fs must be fat32, exfat, or ntfs"))
	}
	if err != nil {
		exitErr(err)
	}
	if err := writeManifest(*outDir, metas); err != nil {
		exitErr(err)
	}
	fmt.Printf("wrote %d slices to %s\n", len(metas), *outDir)
}

func extractFat32(vol *volume, layout Fat32Layout, root, outDir string, limit int) ([]sliceMeta, error) {
	fat := make([]byte, layout.FatBytes())
	if err := readExact(vol.handle, layout.FatStart(), fat); err != nil {
		return nil, err
	}
	var metas []sliceMeta
	var err error
	metas, err = appendRegion(metas, outDir, "fat32", "fat-span", "meta", fat, limit)
	if err != nil {
		return nil, err
	}

	files, err := walkData(root)
	if err != nil {
		return nil, err
	}
	if layout.DataStart()%int64(layout.ClusterSize()) != 0 {
		return nil, errors.New("fat data area is not cluster aligned")
	}
	fmt.Printf("fat32 files=%d\n", len(files))
	var fatIndices []int64
	biasSet := false
	for _, file := range files {
		extents, err := retrievalExtents(file.path)
		if err != nil {
			return nil, fmt.Errorf("extents %s: %w", file.path, err)
		}
		if !biasSet {
			if err := chooseFatBias(vol, layout, file.path, extents); err != nil {
				return nil, err
			}
			biasSet = true
			fmt.Printf("fat lcn bias=%d\n", vol.lcnBias)
		} else if err := checkExtentMatchesFile(vol, file.path, extents); err != nil {
			return nil, err
		}
		indices := fatIndicesOf(layout, vol, extents)
		if file.class == "small" {
			if err := validateFatChain(fat, indices); err != nil {
				return nil, fmt.Errorf("%s: %w", file.path, err)
			}
			fatIndices = append(fatIndices, indices...)
		}
		if (file.class == "large" || file.class == "frag") && len(indices) > 0 {
			region := "fat-chain"
			if file.class == "frag" {
				region = "fat-frag"
			}
			if err := validateFatChain(fat, indices); err != nil {
				return nil, fmt.Errorf("%s: %w", file.path, err)
			}
			chain := fatEntries(fat, indices)
			got, err := appendRegion(nil, outDir, "fat32", region, "meta", chain, limit)
			if err != nil {
				return nil, err
			}
			metas = append(metas, got...)
			fmt.Printf("%s file %s runs=%d bytes=%d fat=%d\n", file.class, file.path, len(extents), file.size, len(chain))
		}
		windows, err := fileWindows(vol, extents, file.size, limit)
		if err != nil {
			return nil, err
		}
		got, err := appendWindows(nil, outDir, "fat32", "file", file.class, windows)
		if err != nil {
			return nil, err
		}
		metas = append(metas, got...)
	}
	if len(fatIndices) > 0 {
		got, err := appendRegion(nil, outDir, "fat32", "fat-small", "meta", fatEntries(fat, fatIndices), limit)
		if err != nil {
			return nil, err
		}
		metas = append(metas, got...)
	}

	dirBytes, err := collectDirBytes(vol, root)
	if err != nil {
		return nil, err
	}
	got, err := appendRegion(nil, outDir, "fat32", "dir", "meta", dirBytes, limit)
	if err != nil {
		return nil, err
	}
	metas = append(metas, got...)

	free := readFreeFatClusters(vol, layout, fat, 8)
	got, err = appendRegion(nil, outDir, "fat32", "free", "meta", free, 4)
	if err != nil {
		return nil, err
	}
	return append(metas, got...), nil
}

func extractExfat(vol *volume, layout ExfatLayout, root, outDir string, limit int) ([]sliceMeta, error) {
	var metas []sliceMeta
	rootBytes, err := readAtCopy(vol.handle, layout.ClusterOffset(layout.RootCluster), 256*1024)
	if err != nil {
		return nil, err
	}
	if bitmap, ok := FindExfatStream(rootBytes, 0x81); ok {
		raw, err := readExfatStream(vol, layout, bitmap, 8*1024*1024)
		if err != nil {
			return nil, err
		}
		metas, err = appendRegion(metas, outDir, "exfat", "bitmap", "meta", raw, limit)
		if err != nil {
			return nil, err
		}
	} else {
		fmt.Printf("exfat bitmap directory entry was not found\n")
	}
	if upcase, ok := FindExfatStream(rootBytes, 0x82); ok {
		raw, err := readExfatStream(vol, layout, upcase, 1024*1024)
		if err != nil {
			return nil, err
		}
		metas, err = appendRegion(metas, outDir, "exfat", "upcase", "meta", raw, limit)
		if err != nil {
			return nil, err
		}
	}
	if layout.NumberOfFats > 0 && layout.FatBytes() > 0 {
		fatLen := layout.FatBytes()
		if fatLen > 8*1024*1024 {
			fatLen = 8 * 1024 * 1024
		}
		fat := make([]byte, fatLen)
		if err := readExact(vol.handle, layout.FatStart(), fat); err != nil {
			return nil, err
		}
		metas, err = appendRegion(metas, outDir, "exfat", "fat-span", "meta", fat, limit)
		if err != nil {
			return nil, err
		}
	}

	files, err := walkData(root)
	if err != nil {
		return nil, err
	}
	fmt.Printf("exfat files=%d\n", len(files))
	biasSet := false
	for _, file := range files {
		extents, err := retrievalExtents(file.path)
		if err != nil {
			return nil, fmt.Errorf("extents %s: %w", file.path, err)
		}
		if len(extents) == 0 {
			continue
		}
		if !biasSet {
			if err := chooseExfatBias(vol, layout, file.path, extents); err != nil {
				return nil, err
			}
			biasSet = true
			fmt.Printf("exfat lcn bias=%d\n", vol.lcnBias)
		} else if err := checkExtentMatchesFile(vol, file.path, extents); err != nil {
			return nil, err
		}
		windows, err := fileWindows(vol, extents, file.size, limit)
		if err != nil {
			return nil, err
		}
		got, err := appendWindows(nil, outDir, "exfat", "file", file.class, windows)
		if err != nil {
			return nil, err
		}
		metas = append(metas, got...)
	}

	dirBytes, err := collectDirBytes(vol, root)
	if err != nil {
		return nil, err
	}
	return appendRegion(metas, outDir, "exfat", "dir", "meta", dirBytes, limit)
}

func chooseExfatBias(vol *volume, layout ExfatLayout, path string, extents []extent) error {
	heapClusters := layout.HeapStart() / int64(layout.ClusterSize())
	var last error
	for _, bias := range []int64{0, heapClusters} {
		vol.lcnBias = bias
		last = checkExtentMatchesFile(vol, path, extents)
		if last == nil {
			return nil
		}
	}
	return last
}

func readExfatStream(vol *volume, layout ExfatLayout, stream ExfatStream, max int) ([]byte, error) {
	size := int(stream.Length)
	if size > max {
		size = max
	}
	if size <= 0 {
		return nil, errors.New("exfat stream is empty")
	}
	return readAtCopy(vol.handle, layout.ClusterOffset(stream.Cluster), size)
}

func extractNtfs(vol *volume, layout NtfsLayout, root, outDir string, limit int) ([]sliceMeta, error) {
	record0, err := readAtCopy(vol.handle, layout.MftLCN*int64(vol.clusterSize), layout.RecordSize)
	if err != nil {
		return nil, err
	}
	if err := ApplyFixup(record0); err != nil {
		return nil, fmt.Errorf("mft record 0: %w", err)
	}
	attrs, err := ParseAttributes(record0)
	if err != nil {
		return nil, err
	}
	dataAttr, ok := UnnamedAttr(attrs, attrData)
	if !ok || dataAttr.Resident {
		return nil, errors.New("mft $DATA is missing or resident")
	}
	mftRaw, err := readRuns(vol, dataAttr.Runs, dataAttr.DataSize, 32*1024*1024)
	if err != nil {
		return nil, err
	}

	var metas []sliceMeta
	head := mftRaw
	if len(head) > 64*1024 {
		head = head[:64*1024]
	}
	metas, err = appendRegion(metas, outDir, "ntfs", "mft-head", "meta", head, limit)
	if err != nil {
		return nil, err
	}
	if len(mftRaw) > 24*layout.RecordSize {
		metas, err = appendRegion(metas, outDir, "ntfs", "mft-files", "meta", mftRaw[24*layout.RecordSize:], limit)
		if err != nil {
			return nil, err
		}
	}

	if bitmap, err := readRecordData(vol, layout, mftRaw, 6, attrData, ""); err == nil {
		metas, err = appendRegion(metas, outDir, "ntfs", "bitmap", "meta", bitmap, limit)
		if err != nil {
			return nil, err
		}
	} else {
		fmt.Printf("bitmap skipped: %v\n", err)
	}
	if runs, err := recordRuns(layout, mftRaw, 2, attrData, ""); err == nil {
		windows := mappedWindows(vol, runs, logFileSize(layout, mftRaw), limit)
		got, err := appendWindows(nil, outDir, "ntfs", "logfile", "meta", windows)
		if err != nil {
			return nil, err
		}
		metas = append(metas, got...)
	} else {
		fmt.Printf("logfile skipped: %v\n", err)
	}

	files, err := walkData(root)
	if err != nil {
		return nil, err
	}
	fmt.Printf("ntfs files=%d\n", len(files))
	resident := 0
	for _, file := range files {
		extents, err := retrievalExtents(file.path)
		if err != nil {
			return nil, fmt.Errorf("extents %s: %w", file.path, err)
		}
		if len(extents) == 0 {
			resident++
			continue
		}
		if err := checkExtentMatchesFile(vol, file.path, extents); err != nil {
			return nil, err
		}
		if file.class == "large" {
			fmt.Printf("large file %s runs=%d bytes=%d\n", file.path, len(extents), file.size)
		}
		windows, err := fileWindows(vol, extents, file.size, limit)
		if err != nil {
			return nil, err
		}
		got, err := appendWindows(nil, outDir, "ntfs", "file", file.class, windows)
		if err != nil {
			return nil, err
		}
		metas = append(metas, got...)
	}
	fmt.Printf("ntfs resident=%d\n", resident)

	dirBytes, err := collectDirBytes(vol, root)
	if err != nil {
		return nil, err
	}
	return appendRegion(metas, outDir, "ntfs", "dir", "meta", dirBytes, limit)
}

type extent struct {
	lcn      int64
	clusters int64
}

type dataFile struct {
	path  string
	class string
	size  int64
}

func walkData(root string) ([]dataFile, error) {
	var files []dataFile
	err := filepath.WalkDir(root, func(path string, entry os.DirEntry, err error) error {
		if err != nil || entry.IsDir() {
			return err
		}
		info, err := entry.Info()
		if err != nil {
			return err
		}
		if info.Size() == 0 {
			return nil
		}
		rel, err := filepath.Rel(root, path)
		if err != nil {
			return err
		}
		class := strings.Split(rel, string(os.PathSeparator))[0]
		files = append(files, dataFile{path: path, class: class, size: info.Size()})
		return nil
	})
	return files, err
}

func collectDirBytes(vol *volume, root string) ([]byte, error) {
	dirs, err := walkDirs(root)
	if err != nil {
		return nil, err
	}
	var dirBytes []byte
	skipped := 0
	for _, dir := range dirs {
		raw, err := readDirBytes(vol, dir)
		if err != nil {
			skipped++
			fmt.Printf("dir skip %s: %v\n", dir, err)
			continue
		}
		dirBytes = append(dirBytes, raw...)
	}
	if len(dirBytes) == 0 {
		return nil, fmt.Errorf("no directory bytes, skipped %d", skipped)
	}
	fmt.Printf("dirs kept=%d skipped=%d bytes=%d\n", len(dirs)-skipped, skipped, len(dirBytes))
	return dirBytes, nil
}

func readDirBytes(vol *volume, path string) ([]byte, error) {
	candidates := []string{path, path + `:$I30:$INDEX_ALLOCATION`}
	var last error
	for _, candidate := range candidates {
		extents, err := retrievalExtents(candidate)
		if err != nil {
			last = err
			continue
		}
		raw, err := readExtents(vol, extents, 1024*1024)
		if err != nil {
			last = err
			continue
		}
		if err := checkDirBytes(candidate, raw); err != nil {
			last = err
			continue
		}
		return raw, nil
	}
	if last == nil {
		last = errors.New("no extents")
	}
	return nil, last
}

func checkDirBytes(path string, raw []byte) error {
	if len(raw) == 0 {
		return fmt.Errorf("directory %s has no clusters", path)
	}
	if raw[0] == '.' || raw[0] == 0x81 || raw[0] == 0x83 || raw[0] == 0x85 || (len(raw) >= 4 && string(raw[:4]) == "INDX") {
		return nil
	}
	head := raw
	if len(head) > 16 {
		head = head[:16]
	}
	return fmt.Errorf("directory %s does not look like a fat entry or ntfs index, head %x", path, head)
}

func walkDirs(root string) ([]string, error) {
	var dirs []string
	err := filepath.WalkDir(root, func(path string, entry os.DirEntry, err error) error {
		if err != nil {
			return err
		}
		if entry.IsDir() {
			dirs = append(dirs, path)
		}
		return nil
	})
	return dirs, err
}

func fileWindows(vol *volume, extents []extent, size int64, limit int) (map[int][][]byte, error) {
	out := map[int][][]byte{}
	for _, window := range []int{4096, 32 * 1024, 60 * 1024} {
		for _, start := range PickStarts(int(size), window, limit) {
			buf, err := readExtentRange(vol, extents, int64(start), window)
			if err != nil {
				return nil, err
			}
			if len(buf) == window {
				out[window] = append(out[window], buf)
			}
		}
	}
	return out, nil
}

func mappedWindows(vol *volume, runs []Run, size int64, limit int) map[int][][]byte {
	extents := runsToExtents(runs)
	windows, err := fileWindows(vol, extents, size, limit)
	if err != nil {
		fmt.Printf("mapped windows skipped: %v\n", err)
		return nil
	}
	return windows
}

func runsToExtents(runs []Run) []extent {
	out := make([]extent, 0, len(runs))
	for _, run := range runs {
		out = append(out, extent{lcn: run.LCN, clusters: run.Clusters})
	}
	return out
}

func chooseFatBias(vol *volume, layout Fat32Layout, path string, extents []extent) error {
	dataClusters := layout.DataStart() / int64(layout.ClusterSize())
	var last error
	for _, bias := range []int64{dataClusters, 0} {
		vol.lcnBias = bias
		last = checkExtentMatchesFile(vol, path, extents)
		if last == nil {
			return nil
		}
	}
	return last
}

func fatIndicesOf(layout Fat32Layout, vol *volume, extents []extent) []int64 {
	dataClusters := layout.DataStart() / int64(layout.ClusterSize())
	var indices []int64
	for _, extent := range extents {
		if extent.lcn < 0 {
			continue
		}
		for cluster := int64(0); cluster < extent.clusters; cluster++ {
			volumeLCN := extent.lcn + cluster + vol.lcnBias
			indices = append(indices, volumeLCN-dataClusters+2)
		}
	}
	return indices
}

func validateFatChain(fat []byte, clusters []int64) error {
	for i, cluster := range clusters {
		entry := fatEntry(fat, cluster)
		if i+1 == len(clusters) {
			if entry < 0x0FFFFFF8 {
				return fmt.Errorf("cluster %d ends with %08x", cluster, entry)
			}
			continue
		}
		if int64(entry) != clusters[i+1] {
			return fmt.Errorf("cluster %d points to %d, next cluster is %d", cluster, entry, clusters[i+1])
		}
	}
	return nil
}

func fatEntry(fat []byte, cluster int64) uint32 {
	off := cluster * 4
	if off < 0 || off+4 > int64(len(fat)) {
		return 0
	}
	return binary.LittleEndian.Uint32(fat[off:off+4]) & 0x0FFFFFFF
}

func fatEntries(fat []byte, clusters []int64) []byte {
	out := make([]byte, 0, len(clusters)*4)
	for _, cluster := range clusters {
		off := cluster * 4
		if off < 0 || off+4 > int64(len(fat)) {
			continue
		}
		out = append(out, fat[off:off+4]...)
	}
	return out
}

func readFreeFatClusters(vol *volume, layout Fat32Layout, fat []byte, count int) []byte {
	var out []byte
	clusterSize := layout.ClusterSize()
	for index := int64(2); index+1 < int64(len(fat)/4) && count > 0; index++ {
		if fatEntry(fat, index) != 0 {
			continue
		}
		buf := make([]byte, clusterSize)
		off := layout.DataStart() + (index-2)*int64(clusterSize)
		if err := readExact(vol.handle, off, buf); err != nil {
			break
		}
		out = append(out, buf...)
		count--
		index += 16
	}
	return out
}

func readRecordData(vol *volume, layout NtfsLayout, mft []byte, recordNumber int, attrType uint32, name string) ([]byte, error) {
	runs, err := recordRuns(layout, mft, recordNumber, attrType, name)
	if err != nil {
		return nil, err
	}
	size := recordDataSize(layout, mft, recordNumber, attrType, name)
	limit := size
	if limit > 8*1024*1024 {
		limit = 8 * 1024 * 1024
	}
	return readRuns(vol, runs, limit, int(limit))
}

func logFileSize(layout NtfsLayout, mft []byte) int64 {
	size := recordDataSize(layout, mft, 2, attrData, "")
	if size > 64*1024*1024 {
		return 64 * 1024 * 1024
	}
	return size
}

func recordRuns(layout NtfsLayout, mft []byte, recordNumber int, attrType uint32, name string) ([]Run, error) {
	attr, err := recordAttr(layout, mft, recordNumber, attrType, name)
	if err != nil {
		return nil, err
	}
	if attr.Resident {
		return nil, errors.New("attribute is resident")
	}
	return attr.Runs, nil
}

func recordDataSize(layout NtfsLayout, mft []byte, recordNumber int, attrType uint32, name string) int64 {
	attr, err := recordAttr(layout, mft, recordNumber, attrType, name)
	if err != nil {
		return 0
	}
	return attr.DataSize
}

func recordAttr(layout NtfsLayout, mft []byte, recordNumber int, attrType uint32, name string) (attribute, error) {
	off := recordNumber * layout.RecordSize
	if off < 0 || off+layout.RecordSize > len(mft) {
		return attribute{}, errors.New("mft record is outside the loaded table")
	}
	record := append([]byte(nil), mft[off:off+layout.RecordSize]...)
	if err := ApplyFixup(record); err != nil {
		return attribute{}, err
	}
	attrs, err := ParseAttributes(record)
	if err != nil {
		return attribute{}, err
	}
	for _, attr := range attrs {
		if attr.Type == attrType && attr.Name == name {
			return attr, nil
		}
	}
	return attribute{}, errors.New("attribute was not found")
}

func readRuns(vol *volume, runs []Run, size int64, max int) ([]byte, error) {
	if size > int64(max) {
		size = int64(max)
	}
	return readExtentRange(vol, runsToExtents(runs), 0, int(size))
}

func readExtents(vol *volume, extents []extent, max int) ([]byte, error) {
	total := int64(0)
	for _, item := range extents {
		total += item.clusters * int64(vol.clusterSize)
	}
	if total > int64(max) {
		total = int64(max)
	}
	return readExtentRange(vol, extents, 0, int(total))
}

func readExtentRange(vol *volume, extents []extent, offset int64, size int) ([]byte, error) {
	out := make([]byte, 0, size)
	skip := offset
	for _, item := range extents {
		bytes := item.clusters * int64(vol.clusterSize)
		if bytes <= 0 {
			continue
		}
		if skip >= bytes {
			skip -= bytes
			continue
		}
		lcn := item.lcn
		if lcn >= 0 {
			lcn += vol.lcnBias
		}
		if lcn < 0 {
			hole := bytes - skip
			if hole > int64(size-len(out)) {
				hole = int64(size - len(out))
			}
			out = append(out, make([]byte, hole)...)
			skip = 0
			if len(out) == size {
				return out, nil
			}
			continue
		}
		pos := lcn*int64(vol.clusterSize) + skip
		need := int64(size - len(out))
		avail := bytes - skip
		if need > avail {
			need = avail
		}
		buf := make([]byte, need)
		if err := readExact(vol.handle, pos, buf); err != nil {
			return nil, err
		}
		out = append(out, buf...)
		skip = 0
		if len(out) == size {
			return out, nil
		}
	}
	return out, nil
}

func checkExtentMatchesFile(vol *volume, path string, extents []extent) error {
	if len(extents) == 0 {
		return fmt.Errorf("%s has no extents", path)
	}
	file, err := os.Open(path)
	if err != nil {
		return err
	}
	defer file.Close()
	want := make([]byte, 16)
	gotN, err := io.ReadFull(file, want)
	if err != nil && !errors.Is(err, io.ErrUnexpectedEOF) && !errors.Is(err, io.EOF) {
		return err
	}
	want = want[:gotN]
	got, err := readExtentRange(vol, extents, 0, len(want))
	if err != nil {
		return err
	}
	if string(got) != string(want) {
		return fmt.Errorf("extent bytes do not match %s extents=%+v got=%x want=%x", path, extents, got, want)
	}
	return nil
}

func retrievalExtents(path string) ([]extent, error) {
	pathPtr, err := syscall.UTF16PtrFromString(path)
	if err != nil {
		return nil, err
	}
	handle, err := syscall.CreateFile(pathPtr, genericRead, fileShareRead|fileShareWrite|fileShareDelete, nil, openExisting, 0x02000000, 0)
	if err != nil {
		return nil, err
	}
	defer syscall.CloseHandle(handle)

	var extents []extent
	var startVCN int64
	for {
		input := startVCN
		buf := make([]byte, 16+16*64)
		var returned uint32
		err := syscall.DeviceIoControl(handle, fsctlPointers, (*byte)(unsafe.Pointer(&input)), 8, &buf[0], uint32(len(buf)), &returned, nil)
		if err != nil && !errors.Is(err, syscall.ERROR_MORE_DATA) && !errors.Is(err, syscall.ERROR_HANDLE_EOF) {
			return nil, fmt.Errorf("retrieval pointers %s: %w", path, err)
		}
		if returned < 16 {
			break
		}
		count := binary.LittleEndian.Uint32(buf[0:4])
		if count == 0 {
			break
		}
		cursor := int64(binary.LittleEndian.Uint64(buf[8:16]))
		off := 16
		for i := uint32(0); i < count && off+16 <= int(returned); i++ {
			next := int64(binary.LittleEndian.Uint64(buf[off : off+8]))
			lcn := int64(binary.LittleEndian.Uint64(buf[off+8 : off+16]))
			off += 16
			clusters := next - cursor
			if clusters > 0 {
				extents = append(extents, extent{lcn: lcn, clusters: clusters})
			}
			cursor = next
			startVCN = next
		}
		if !errors.Is(err, syscall.ERROR_MORE_DATA) {
			break
		}
	}
	return extents, nil
}

func appendRegion(metas []sliceMeta, outDir, fsName, region, class string, raw []byte, limit int) ([]sliceMeta, error) {
	windows := map[int][][]byte{}
	for _, window := range []int{4096, 32 * 1024, 60 * 1024} {
		for _, start := range PickStarts(len(raw), window, limit) {
			windows[window] = append(windows[window], append([]byte(nil), raw[start:start+window]...))
		}
	}
	got, err := appendWindows(nil, outDir, fsName, region, class, windows)
	if err != nil {
		return nil, err
	}
	return append(metas, got...), nil
}

var sliceSeq int

func appendWindows(metas []sliceMeta, outDir, fsName, region, class string, windows map[int][][]byte) ([]sliceMeta, error) {
	for _, window := range []int{4096, 32 * 1024, 60 * 1024} {
		for _, raw := range windows[window] {
			sliceSeq++
			id := fmt.Sprintf("%s-%s-%s-%d-%05d", fsName, region, class, window, sliceSeq)
			name := id + ".bin"
			path := filepath.Join(outDir, "bins", name)
			if err := os.MkdirAll(filepath.Dir(path), 0o755); err != nil {
				return nil, err
			}
			if err := os.WriteFile(path, raw, 0o644); err != nil {
				return nil, err
			}
			sum := sha256.Sum256(raw)
			metas = append(metas, sliceMeta{
				ID:     id,
				FS:     fsName,
				Region: region,
				Class:  class,
				Size:   window,
				File:   filepath.ToSlash(filepath.Join("bins", name)),
				SHA256: hex.EncodeToString(sum[:]),
			})
		}
	}
	return metas, nil
}

func writeManifest(outDir string, metas []sliceMeta) error {
	if err := os.MkdirAll(outDir, 0o755); err != nil {
		return err
	}
	var builder strings.Builder
	for _, meta := range metas {
		line, err := json.Marshal(meta)
		if err != nil {
			return err
		}
		builder.Write(line)
		builder.WriteByte('\n')
	}
	return os.WriteFile(filepath.Join(outDir, "manifest.jsonl"), []byte(builder.String()), 0o644)
}

func openPath(path string) (syscall.Handle, error) {
	ptr, err := syscall.UTF16PtrFromString(path)
	if err != nil {
		return 0, err
	}
	return syscall.CreateFile(ptr, genericRead, fileShareRead|fileShareWrite|fileShareDelete, nil, openExisting, 0, 0)
}

func readAtCopy(handle syscall.Handle, offset int64, size int) ([]byte, error) {
	buf := make([]byte, size)
	if err := readExact(handle, offset, buf); err != nil {
		return nil, err
	}
	return buf, nil
}

func readExact(handle syscall.Handle, offset int64, buf []byte) error {
	if len(buf) == 0 {
		return nil
	}
	// 卷句柄的 ReadFile 要求偏移和长度都按扇区对齐。
	const sector = 512
	lead := int(offset % sector)
	aligned := offset - int64(lead)
	total := lead + len(buf)
	pad := (sector - total%sector) % sector
	if lead == 0 && pad == 0 {
		return readAligned(handle, offset, buf)
	}
	tmp := make([]byte, total+pad)
	if err := readAligned(handle, aligned, tmp); err != nil {
		return err
	}
	copy(buf, tmp[lead:lead+len(buf)])
	return nil
}

func readAligned(handle syscall.Handle, offset int64, buf []byte) error {
	var moved int64
	r, _, err := syscall.NewLazyDLL("kernel32.dll").NewProc("SetFilePointerEx").Call(
		uintptr(handle),
		uintptr(offset),
		uintptr(unsafe.Pointer(&moved)),
		0,
	)
	if r == 0 {
		return fmt.Errorf("seek to %d: %w", offset, err)
	}
	var done uint32
	if err := syscall.ReadFile(handle, buf, &done, nil); err != nil {
		return fmt.Errorf("read %d bytes at %d: %w", len(buf), offset, err)
	}
	if int(done) != len(buf) {
		return fmt.Errorf("read %d bytes at %d, got %d", len(buf), offset, done)
	}
	return nil
}

func exitErr(err error) {
	fmt.Fprintln(os.Stderr, err)
	os.Exit(1)
}

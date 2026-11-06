package main

import (
	"encoding/binary"
	"errors"
	"fmt"
)

const windowAlign = 4096

// Fat32Layout 是 FAT32 引导扇区里切片需要的字段。
type Fat32Layout struct {
	BytesPerSector    uint32
	SectorsPerCluster uint32
	ReservedSectors   uint32
	NumFATs           uint32
	FatSectors        uint32
	RootCluster       uint32
	TotalSectors      uint32
}

func (l Fat32Layout) ClusterSize() int {
	return int(l.BytesPerSector * l.SectorsPerCluster)
}

func (l Fat32Layout) FatStart() int64 {
	return int64(l.ReservedSectors) * int64(l.BytesPerSector)
}

func (l Fat32Layout) FatBytes() int64 {
	return int64(l.FatSectors) * int64(l.BytesPerSector)
}

// DataStart 是 FAT32 数据区的字节偏移。簇 2 从这里开始。
func (l Fat32Layout) DataStart() int64 {
	return (int64(l.ReservedSectors) + int64(l.NumFATs)*int64(l.FatSectors)) * int64(l.BytesPerSector)
}

// LCNToFat 把 FSCTL_GET_RETRIEVAL_POINTERS 的卷 LCN 换成 FAT 簇号。
// 卷 LCN 从卷首按簇计数；FAT 簇号从数据区开始，并且簇 2 是第一簇。
func (l Fat32Layout) LCNToFat(lcn int64) (int64, error) {
	if lcn < 0 {
		return 0, errors.New("sparse lcn has no fat index")
	}
	cluster := int64(l.ClusterSize())
	byteOff := lcn * cluster
	data := l.DataStart()
	if byteOff < data || (byteOff-data)%cluster != 0 {
		return 0, fmt.Errorf("lcn %d is outside the fat data area", lcn)
	}
	return (byteOff-data)/cluster + 2, nil
}

// ExfatLayout 是 exFAT 引导扇区里切片需要的字段。
type ExfatLayout struct {
	BytesPerSector     uint32
	SectorsPerCluster  uint32
	FatOffsetSectors   uint32
	FatLengthSectors   uint32
	HeapOffsetSectors  uint32
	ClusterCount       uint32
	RootCluster        uint32
	NumberOfFats       uint32
}

func (l ExfatLayout) ClusterSize() int {
	return int(l.BytesPerSector * l.SectorsPerCluster)
}

func (l ExfatLayout) FatStart() int64 {
	return int64(l.FatOffsetSectors) * int64(l.BytesPerSector)
}

func (l ExfatLayout) FatBytes() int64 {
	return int64(l.FatLengthSectors) * int64(l.BytesPerSector) * int64(l.NumberOfFats)
}

func (l ExfatLayout) HeapStart() int64 {
	return int64(l.HeapOffsetSectors) * int64(l.BytesPerSector)
}

// ClusterOffset 返回簇号对应的卷内字节偏移。簇号从 2 开始。
func (l ExfatLayout) ClusterOffset(cluster uint32) int64 {
	return l.HeapStart() + int64(cluster-2)*int64(l.ClusterSize())
}

// ParseExfat 读取 exFAT 主引导扇区。
func ParseExfat(boot []byte) (ExfatLayout, error) {
	if len(boot) < 512 {
		return ExfatLayout{}, errors.New("boot sector is shorter than 512 bytes")
	}
	if boot[510] != 0x55 || boot[511] != 0xAA {
		return ExfatLayout{}, errors.New("boot sector is missing the 0x55AA signature")
	}
	if string(boot[3:11]) != "EXFAT   " {
		return ExfatLayout{}, fmt.Errorf("filesystem label is %q, want EXFAT", boot[3:11])
	}
	sectorShift := boot[0x6C]
	clusterShift := boot[0x6D]
	if sectorShift < 9 || sectorShift > 12 || clusterShift > 16 {
		return ExfatLayout{}, fmt.Errorf("exfat shift sector=%d cluster=%d is out of range", sectorShift, clusterShift)
	}
	layout := ExfatLayout{
		BytesPerSector:    1 << sectorShift,
		SectorsPerCluster: 1 << clusterShift,
		FatOffsetSectors:  binary.LittleEndian.Uint32(boot[0x50:0x54]),
		FatLengthSectors:  binary.LittleEndian.Uint32(boot[0x54:0x58]),
		HeapOffsetSectors: binary.LittleEndian.Uint32(boot[0x58:0x5C]),
		ClusterCount:      binary.LittleEndian.Uint32(boot[0x5C:0x60]),
		RootCluster:       binary.LittleEndian.Uint32(boot[0x60:0x64]),
		NumberOfFats:      uint32(boot[0x6E]),
	}
	if layout.RootCluster < 2 || layout.ClusterCount == 0 || layout.HeapOffsetSectors == 0 {
		return ExfatLayout{}, errors.New("exfat boot sector has an empty layout field")
	}
	return layout, nil
}

// ExfatStream 是分配位图或 Up-case 表在目录项里的位置。
type ExfatStream struct {
	Cluster uint32
	Length  int64
}

// FindExfatStream 在根目录字节里查找指定类型的目录项。0x81 是分配位图，0x82 是 Up-case 表。
func FindExfatStream(root []byte, entryType byte) (ExfatStream, bool) {
	for off := 0; off+32 <= len(root); off += 32 {
		kind := root[off]
		if kind == 0x00 {
			break
		}
		if kind != entryType {
			continue
		}
		cluster := binary.LittleEndian.Uint32(root[off+20 : off+24])
		length := int64(binary.LittleEndian.Uint64(root[off+24 : off+32]))
		if cluster >= 2 && length > 0 {
			return ExfatStream{Cluster: cluster, Length: length}, true
		}
	}
	return ExfatStream{}, false
}

// ParseFat32 读取 FAT32 引导扇区。
func ParseFat32(boot []byte) (Fat32Layout, error) {
	if len(boot) < 512 {
		return Fat32Layout{}, errors.New("boot sector is shorter than 512 bytes")
	}
	if boot[510] != 0x55 || boot[511] != 0xAA {
		return Fat32Layout{}, errors.New("boot sector is missing the 0x55AA signature")
	}
	layout := Fat32Layout{
		BytesPerSector:    uint32(binary.LittleEndian.Uint16(boot[11:13])),
		SectorsPerCluster: uint32(boot[13]),
		ReservedSectors:   uint32(binary.LittleEndian.Uint16(boot[14:16])),
		NumFATs:           uint32(boot[16]),
		FatSectors:        binary.LittleEndian.Uint32(boot[36:40]),
		RootCluster:       binary.LittleEndian.Uint32(boot[44:48]),
		TotalSectors:      binary.LittleEndian.Uint32(boot[32:36]),
	}
	if layout.BytesPerSector == 0 || layout.SectorsPerCluster == 0 || layout.NumFATs == 0 || layout.FatSectors == 0 {
		return Fat32Layout{}, errors.New("fat32 boot sector has an empty layout field")
	}
	if string(boot[82:90]) != "FAT32   " {
		return Fat32Layout{}, fmt.Errorf("filesystem label is %q, want FAT32", boot[82:90])
	}
	return layout, nil
}

// NtfsLayout 是 NTFS 引导扇区里切片需要的字段。
type NtfsLayout struct {
	BytesPerSector    uint32
	SectorsPerCluster uint32
	MftLCN            int64
	RecordSize        int
	TotalSectors      int64
}

func (l NtfsLayout) ClusterSize() int {
	return int(l.BytesPerSector * l.SectorsPerCluster)
}

// ParseNtfs 读取 NTFS 引导扇区。
func ParseNtfs(boot []byte) (NtfsLayout, error) {
	if len(boot) < 512 {
		return NtfsLayout{}, errors.New("boot sector is shorter than 512 bytes")
	}
	if boot[510] != 0x55 || boot[511] != 0xAA {
		return NtfsLayout{}, errors.New("boot sector is missing the 0x55AA signature")
	}
	if string(boot[3:11]) != "NTFS    " {
		return NtfsLayout{}, fmt.Errorf("oem name is %q, want NTFS", boot[3:11])
	}
	layout := NtfsLayout{
		BytesPerSector:    uint32(binary.LittleEndian.Uint16(boot[11:13])),
		SectorsPerCluster: uint32(boot[13]),
		TotalSectors:      int64(binary.LittleEndian.Uint64(boot[40:48])),
		MftLCN:            int64(binary.LittleEndian.Uint64(boot[48:56])),
	}
	if layout.BytesPerSector == 0 || layout.SectorsPerCluster == 0 || layout.MftLCN < 0 {
		return NtfsLayout{}, errors.New("ntfs boot sector has an empty layout field")
	}
	layout.RecordSize = encodedSize(int8(boot[64]), layout.ClusterSize())
	if layout.RecordSize < 512 || layout.RecordSize%512 != 0 {
		return NtfsLayout{}, fmt.Errorf("unexpected mft record size %d", layout.RecordSize)
	}
	return layout, nil
}

func encodedSize(code int8, clusterSize int) int {
	if code < 0 {
		return 1 << -code
	}
	return int(code) * clusterSize
}

// Run 是一个 NTFS runlist 区间。LCN 为 -1 时表示稀疏空洞。
type Run struct {
	LCN      int64
	Clusters int64
}

// ParseRuns 解析非驻留属性的 runlist。
func ParseRuns(buf []byte) ([]Run, error) {
	var runs []Run
	var lcn int64
	i := 0
	for i < len(buf) {
		header := buf[i]
		i++
		if header == 0 {
			break
		}
		lenSize := int(header & 0x0F)
		offSize := int(header >> 4)
		if lenSize == 0 || i+lenSize+offSize > len(buf) {
			return nil, errors.New("truncated ntfs runlist")
		}
		clusters := readUnsigned(buf[i : i+lenSize])
		i += lenSize
		if clusters <= 0 {
			return nil, errors.New("ntfs run has an empty cluster count")
		}
		if offSize == 0 {
			runs = append(runs, Run{LCN: -1, Clusters: clusters})
			continue
		}
		lcn += readSigned(buf[i : i+offSize])
		i += offSize
		if lcn < 0 {
			return nil, errors.New("ntfs run has a negative lcn")
		}
		runs = append(runs, Run{LCN: lcn, Clusters: clusters})
	}
	if len(runs) == 0 {
		return nil, errors.New("ntfs runlist is empty")
	}
	return runs, nil
}

func readUnsigned(buf []byte) int64 {
	var value int64
	for i, b := range buf {
		value |= int64(b) << (8 * i)
	}
	return value
}

func readSigned(buf []byte) int64 {
	value := readUnsigned(buf)
	bits := len(buf) * 8
	if bits < 64 && value&(1<<(bits-1)) != 0 {
		value |= -1 << bits
	}
	return value
}

// ApplyFixup 把 MFT 记录里的更新序列展开回每个扇区尾部。调用方传入副本。
func ApplyFixup(record []byte) error {
	if len(record) < 8 || string(record[:4]) != "FILE" {
		return errors.New("mft record is missing the FILE signature")
	}
	usaOff := int(binary.LittleEndian.Uint16(record[4:6]))
	usaCount := int(binary.LittleEndian.Uint16(record[6:8]))
	if usaCount < 2 || usaOff < 0 || usaOff+usaCount*2 > len(record) {
		return errors.New("mft update sequence is out of range")
	}
	sector := len(record) / (usaCount - 1)
	if sector < 512 || len(record)%sector != 0 {
		return errors.New("mft record size does not match the update sequence")
	}
	usn := record[usaOff : usaOff+2]
	for i := 1; i < usaCount; i++ {
		pos := i*sector - 2
		if record[pos] != usn[0] || record[pos+1] != usn[1] {
			return errors.New("mft update sequence does not match the sector trailer")
		}
		copy(record[pos:pos+2], record[usaOff+i*2:usaOff+i*2+2])
	}
	return nil
}

type attribute struct {
	Type       uint32
	Resident   bool
	Name       string
	ResidentOf int
	Value      []byte
	Runs       []Run
	DataSize   int64
}

// ParseAttributes 读取一条已经做完 fixup 的 MFT 记录里的属性。
func ParseAttributes(record []byte) ([]attribute, error) {
	if len(record) < 0x18 || string(record[:4]) != "FILE" {
		return nil, errors.New("mft record is missing the FILE signature")
	}
	offset := int(binary.LittleEndian.Uint16(record[0x14:0x16]))
	var attrs []attribute
	for offset+8 <= len(record) {
		attrType := binary.LittleEndian.Uint32(record[offset : offset+4])
		if attrType == 0xFFFFFFFF {
			break
		}
		length := int(binary.LittleEndian.Uint32(record[offset+4 : offset+8]))
		if length < 24 || offset+length > len(record) {
			return nil, errors.New("mft attribute length is out of range")
		}
		body := record[offset : offset+length]
		nameLen := int(body[9])
		nameOff := int(binary.LittleEndian.Uint16(body[10:12]))
		attr := attribute{Type: attrType, Resident: body[8] == 0}
		if nameLen > 0 {
			if nameOff < 0 || nameOff+nameLen*2 > len(body) {
				return nil, errors.New("mft attribute name is out of range")
			}
			units := make([]uint16, nameLen)
			for i := range units {
				units[i] = binary.LittleEndian.Uint16(body[nameOff+i*2 : nameOff+i*2+2])
			}
			attr.Name = string(utf16ToRunes(units))
		}
		if attr.Resident {
			valueLen := int(binary.LittleEndian.Uint32(body[0x10:0x14]))
			valueOff := int(binary.LittleEndian.Uint16(body[0x14:0x16]))
			if valueOff < 0 || valueLen < 0 || valueOff+valueLen > len(body) {
				return nil, errors.New("resident attribute value is out of range")
			}
			attr.Value = append([]byte(nil), body[valueOff:valueOff+valueLen]...)
			attr.DataSize = int64(valueLen)
		} else {
			runOff := int(binary.LittleEndian.Uint16(body[0x20:0x22]))
			if runOff < 0 || runOff > len(body) {
				return nil, errors.New("nonresident runlist is out of range")
			}
			runs, err := ParseRuns(body[runOff:])
			if err != nil {
				return nil, err
			}
			attr.Runs = runs
			attr.DataSize = int64(binary.LittleEndian.Uint64(body[0x30:0x38]))
		}
		attrs = append(attrs, attr)
		offset += length
	}
	return attrs, nil
}

func utf16ToRunes(units []uint16) []rune {
	out := make([]rune, 0, len(units))
	for i := 0; i < len(units); i++ {
		if units[i] >= 0xD800 && units[i] <= 0xDBFF && i+1 < len(units) {
			out = append(out, rune(units[i])<<10+rune(units[i+1])-0x35FDC00)
			i++
			continue
		}
		out = append(out, rune(units[i]))
	}
	return out
}

// UnnamedAttr 返回第一个指定类型、没有名字的属性。
func UnnamedAttr(attrs []attribute, attrType uint32) (attribute, bool) {
	for _, attr := range attrs {
		if attr.Type == attrType && attr.Name == "" {
			return attr, true
		}
	}
	return attribute{}, false
}

// PickStarts 在 4 KiB 边界上挑选最多 limit 个窗口起点，并始终包含 0。
func PickStarts(length, window, limit int) []int {
	if window <= 0 || window%windowAlign != 0 || length < window || limit <= 0 {
		return nil
	}
	var all []int
	for off := 0; off+window <= length; off += windowAlign {
		all = append(all, off)
	}
	if len(all) == 0 {
		return nil
	}
	if len(all) <= limit {
		return all
	}
	if limit == 1 {
		return []int{all[0]}
	}
	out := make([]int, 0, limit)
	for i := 0; i < limit; i++ {
		off := all[i*(len(all)-1)/(limit-1)]
		if len(out) == 0 || out[len(out)-1] != off {
			out = append(out, off)
		}
	}
	return out
}

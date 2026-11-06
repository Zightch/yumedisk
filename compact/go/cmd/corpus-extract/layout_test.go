package main

import (
	"encoding/binary"
	"testing"
)

func TestLCNToFat(t *testing.T) {
	layout := Fat32Layout{
		BytesPerSector:    512,
		SectorsPerCluster: 8,
		ReservedSectors:   32,
		NumFATs:           2,
		FatSectors:        2048,
	}
	// 数据区之前有 32*512 + 2*2048*512 = 2,113,536 字节，合 516 个 4 KiB 簇。
	got, err := layout.LCNToFat(516)
	if err != nil || got != 2 {
		t.Fatalf("first data cluster = %d, %v", got, err)
	}
	got, err = layout.LCNToFat(517)
	if err != nil || got != 3 {
		t.Fatalf("next cluster = %d, %v", got, err)
	}
}

func TestParseExfat(t *testing.T) {
	boot := make([]byte, 512)
	copy(boot[3:11], []byte("EXFAT   "))
	binary.LittleEndian.PutUint32(boot[0x50:0x54], 24)
	binary.LittleEndian.PutUint32(boot[0x54:0x58], 256)
	binary.LittleEndian.PutUint32(boot[0x58:0x5C], 280)
	binary.LittleEndian.PutUint32(boot[0x5C:0x60], 1000)
	binary.LittleEndian.PutUint32(boot[0x60:0x64], 4)
	boot[0x6C] = 9
	boot[0x6D] = 3
	boot[0x6E] = 1
	boot[510] = 0x55
	boot[511] = 0xAA
	layout, err := ParseExfat(boot)
	if err != nil {
		t.Fatal(err)
	}
	if layout.ClusterSize() != 4096 || layout.RootCluster != 4 || layout.FatBytes() != 256*512 {
		t.Fatalf("layout = %+v", layout)
	}
	if layout.ClusterOffset(4) != int64(280*512)+2*4096 {
		t.Fatalf("cluster offset = %d", layout.ClusterOffset(4))
	}

	root := make([]byte, 96)
	root[0] = 0x81
	binary.LittleEndian.PutUint32(root[20:24], 2)
	binary.LittleEndian.PutUint64(root[24:32], 128)
	root[32] = 0x82
	binary.LittleEndian.PutUint32(root[52:56], 3)
	binary.LittleEndian.PutUint64(root[56:64], 5836)
	bitmap, ok := FindExfatStream(root, 0x81)
	if !ok || bitmap.Cluster != 2 || bitmap.Length != 128 {
		t.Fatalf("bitmap = %+v ok=%v", bitmap, ok)
	}
	upcase, ok := FindExfatStream(root, 0x82)
	if !ok || upcase.Cluster != 3 || upcase.Length != 5836 {
		t.Fatalf("upcase = %+v ok=%v", upcase, ok)
	}
}

func TestParseRuns(t *testing.T) {
	runs, err := ParseRuns([]byte{0x21, 0x10, 0x20, 0x00})
	if err != nil {
		t.Fatal(err)
	}
	if len(runs) != 1 || runs[0].LCN != 0x20 || runs[0].Clusters != 0x10 {
		t.Fatalf("runs = %+v", runs)
	}

	sparse, err := ParseRuns([]byte{0x01, 0x04, 0x21, 0x08, 0x30, 0x00})
	if err != nil {
		t.Fatal(err)
	}
	if len(sparse) != 2 || sparse[0].LCN != -1 || sparse[0].Clusters != 4 || sparse[1].LCN != 0x30 {
		t.Fatalf("sparse runs = %+v", sparse)
	}
}

func TestPickStartsIncludesEnds(t *testing.T) {
	starts := PickStarts(1024*1024, 4096, 4)
	if len(starts) != 4 || starts[0] != 0 || starts[len(starts)-1] != 1024*1024-4096 {
		t.Fatalf("starts = %v", starts)
	}
}

func TestApplyFixup(t *testing.T) {
	record := make([]byte, 1024)
	copy(record, []byte("FILE"))
	record[4] = 0x30
	record[5] = 0x00
	record[6] = 0x03
	record[7] = 0x00
	record[0x30] = 0xAA
	record[0x31] = 0x55
	record[0x32] = 0x11
	record[0x33] = 0x22
	record[0x34] = 0x33
	record[0x35] = 0x44
	record[510] = 0xAA
	record[511] = 0x55
	record[1022] = 0xAA
	record[1023] = 0x55
	if err := ApplyFixup(record); err != nil {
		t.Fatal(err)
	}
	if record[510] != 0x11 || record[511] != 0x22 || record[1022] != 0x33 || record[1023] != 0x44 {
		t.Fatalf("fixup bytes were not restored")
	}
}

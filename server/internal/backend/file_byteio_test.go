package backend

import (
	"bytes"
	"os"
	"sync"
	"testing"

	"yumedisk/byteio"
)

func TestFileByteIOWholeRange(t *testing.T) {
	const size = 3*65536 + 1
	file, err := os.CreateTemp(t.TempDir(), "range")
	if err != nil {
		t.Fatal(err)
	}
	defer file.Close()
	io := newFileByteIO(file, size, false)
	if err := io.FillRange(0, size, 1); err != nil {
		t.Fatal(err)
	}
	if byteio.StatusOf(io.FillRange(1, size, 3)) != byteio.StatusOutOfRange {
		t.Fatal("accepted oversized fill")
	}
	var wg sync.WaitGroup
	for op := range 3 {
		wg.Add(1)
		go func() {
			defer wg.Done()
			buf := bytes.Repeat([]byte{2}, size)
			for range 32 {
				var err error
				switch op {
				case 0:
					err = io.FillRange(0, size, 1)
				case 1:
					err = io.WriteAt(0, buf)
				case 2:
					err = io.ReadAt(0, buf)
					if (buf[0] != 1 && buf[0] != 2) || bytes.Count(buf, buf[:1]) != size {
						t.Error("mixed range")
						return
					}
				}
				if err != nil {
					t.Error(err)
					return
				}
			}
		}()
	}
	wg.Wait()
}

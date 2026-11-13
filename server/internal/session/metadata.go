package session

// MaxDataPlaneRawBytes limits the business-level raw data bytes carried by a
// single ReadAt or WriteAt message: before encoding/compression on send, and
// after decoding/decompression on receive. It is independent from transport
// frame sizing.
const MaxDataPlaneRawBytes uint32 = 60 * 1024

type Metadata struct {
	DiskID        string
	DiskSizeBytes uint64
	ReadOnly      bool
	BackendID     [16]byte
}

type Record struct {
	ID             uint64
	Connection     uint64
	Closing        bool
	CompactVersion uint16
	Metadata       Metadata
}

type OpenResult struct {
	SessionID              uint64
	SelectedCompactVersion uint16
	ServerCompactVersions  []uint16
	Warning                uint8
}

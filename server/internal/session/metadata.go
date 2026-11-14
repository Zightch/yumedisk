package session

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
	Paused         bool
	CompactVersion uint16
	Metadata       Metadata
}

type OpenResult struct {
	SessionID uint64
}

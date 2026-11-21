package session

type GrantRegistry interface {
	LookupDisk(authID uint64, connectionID uint64) (string, uint16, bool)
	ConsumeDisk(authID uint64) (string, bool)
}

type ConnectionState interface {
	ConnectionID() uint64
	BeginSessionOpen() error
	FinishSessionOpen() error
	FailSessionOpen()
	MarkHeartbeat()
}

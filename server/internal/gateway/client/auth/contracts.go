package clientauth

type ConnectionState interface {
	ConnectionID() uint64
	BeginAuth() error
	FinishAuth() error
	FailAuth()
	PendingAuth() bool
}

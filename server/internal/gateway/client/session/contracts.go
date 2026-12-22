package session

type ConnectionState interface {
	ConnectionID() uint64
	BeginSessionOpen() error
	FinishSessionOpen() error
	FailSessionOpen()
}

type CloseNotifier interface {
	NotifySessionClosed(sessionID uint64, clientConnectionID uint64, body []byte)
}

package session

import "context"

type admittedBeforePauseKey struct{}

// WithAdmittedBeforePause marks a data request that was admitted before the
// SessionPause for its session. The marker survives the local proxy path; on a
// real gateway→storer link the receiving runtime reconstructs it from its own
// read loop instead.
func WithAdmittedBeforePause(ctx context.Context, admitted bool) context.Context {
	return context.WithValue(ctx, admittedBeforePauseKey{}, admitted)
}

func AdmittedBeforePause(ctx context.Context) bool {
	admitted, _ := ctx.Value(admittedBeforePauseKey{}).(bool)
	return admitted
}

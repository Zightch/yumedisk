module yumedisk/server

go 1.25.1

require (
	github.com/klauspost/compress v1.17.11
	yumedisk/compact v0.0.0
)

replace yumedisk/compact => ../compact/go

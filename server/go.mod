module yumedisk/server

go 1.25.1

require (
	yumedisk/byteio v0.0.0
	yumedisk/compact v0.0.0
)

require (
	github.com/ebitengine/purego v0.11.3
	github.com/klauspost/compress v1.17.11 // indirect
)

replace yumedisk/compact => ../compact/go

replace yumedisk/byteio => ../byteio

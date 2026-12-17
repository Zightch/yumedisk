package storer

import (
	"bytes"
	"context"
	"fmt"
	"net"
	"os"
	"path/filepath"
	"strconv"
	"testing"
	"time"

	"yumedisk/server/internal/auth"
	"yumedisk/server/internal/config"
	"yumedisk/server/internal/frame"
	"yumedisk/server/internal/proto"
)

func TestWholeRuntimeMinimalClosure(t *testing.T) {
	t.Parallel()

	rawPath, material := newRuntimeDisk(t)
	cfg := config.StorerConfig{
		Role:            config.StorerRoleWhole,
		StorageFilePath: rawPath,
		ClaimCodeRW:     material.ClaimCode,
		Whole:           config.StorerWholeConfig{ListenAddr: reserveLocalAddr(t)},
		Storer:          config.StorerRemoteConfig{GatewayAddr: config.DefaultStorerGatewayAddr},
	}

	runtime, err := newRoleRuntimeForTest(t, cfg)
	if err != nil {
		t.Fatalf("new runtime: %v", err)
	}
	t.Cleanup(func() { _ = runtime.Close() })

	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()

	serverDone := make(chan error, 1)
	go func() {
		serverDone <- runtime.Run(ctx)
	}()
	waitForTCP(t, cfg.Whole.ListenAddr)

	conn, err := net.Dial("tcp", cfg.Whole.ListenAddr)
	if err != nil {
		t.Fatalf("dial server: %v", err)
	}
	defer conn.Close()
	conn = mustHello(t, conn)

	requestID := uint64(1)
	authID := authenticateConnection(t, conn, material, &requestID)

	openResp := mustRoundTrip(t, conn, buildRequest(proto.OpSessionOpen, requestID, 0, proto.BuildSessionOpenRequestBody(authID)))
	openHeader := mustParseHeader(t, openResp)
	if openHeader.StatusCode != proto.StatusOK {
		t.Fatalf("session open status: %d", openHeader.StatusCode)
	}
	sessionID := openHeader.SessionID
	if sessionID == 0 {
		t.Fatal("expected non-zero session id")
	}
	requestID++
	resumeTestSession(t, conn, sessionID, &requestID)

	describeResp := mustRoundTrip(t, conn, buildRequest(proto.OpSessionDescribe, requestID, sessionID, nil))
	describeHeader := mustParseHeader(t, describeResp)
	if describeHeader.StatusCode != proto.StatusOK {
		t.Fatalf("describe status: %d", describeHeader.StatusCode)
	}
	diskSize, readOnly, _, err := proto.ParseSessionDescribeResponseBody(describeResp[proto.HeaderSize:])
	if err != nil {
		t.Fatalf("parse describe response: %v", err)
	}
	if diskSize != 4096 || readOnly {
		t.Fatalf("unexpected describe response: size=%d readOnly=%v", diskSize, readOnly)
	}
	requestID++

	writePayload := append(proto.BuildReadWriteBody(8, 4), []byte("YUME")...)
	writeResp := mustRoundTrip(t, conn, buildRequest(proto.OpWriteAt, requestID, sessionID, writePayload))
	if header := mustParseHeader(t, writeResp); header.StatusCode != proto.StatusOK {
		t.Fatalf("write status: %d", header.StatusCode)
	}
	requestID++

	readResp := mustRoundTrip(t, conn, buildRequest(proto.OpReadAt, requestID, sessionID, proto.BuildReadBody(8, 4)))
	readHeader := mustParseHeader(t, readResp)
	if readHeader.StatusCode != proto.StatusOK {
		t.Fatalf("read status: %d", readHeader.StatusCode)
	}
	if !bytes.Equal(readResp[proto.HeaderSize:], proto.BuildReadResponseBody([]byte("YUME"))) {
		t.Fatalf("unexpected read payload: %q", string(readResp[proto.HeaderSize:]))
	}
	requestID++

	if err := frame.WriteFrame(conn, buildNotice(
		proto.OpSessionCloseNotice,
		sessionID,
		proto.BuildSessionCloseNoticeBody(proto.SessionCloseReasonNormalClose),
	)); err != nil {
		t.Fatalf("write close notice: %v", err)
	}
	requestID++

	readAfterCloseResp := mustRoundTrip(t, conn, buildRequest(proto.OpReadAt, requestID, sessionID, proto.BuildReadBody(0, 1)))
	if header := mustParseHeader(t, readAfterCloseResp); header.StatusCode != proto.StatusSessionUnavailable {
		t.Fatalf("read-after-close status: %d", header.StatusCode)
	}

	cancel()
	select {
	case err := <-serverDone:
		if err != nil {
			t.Fatalf("server run exited with error: %v", err)
		}
	case <-time.After(3 * time.Second):
		t.Fatal("server did not stop in time")
	}
}

func TestWholeRuntimeCloseNoticeAcceptsNonNormalReason(t *testing.T) {
	t.Parallel()

	rawPath, material := newRuntimeDisk(t)
	cfg := config.StorerConfig{
		Role:            config.StorerRoleWhole,
		StorageFilePath: rawPath,
		ClaimCodeRW:     material.ClaimCode,
		Whole:           config.StorerWholeConfig{ListenAddr: reserveLocalAddr(t)},
		Storer:          config.StorerRemoteConfig{GatewayAddr: config.DefaultStorerGatewayAddr},
	}

	runtime, err := newRoleRuntimeForTest(t, cfg)
	if err != nil {
		t.Fatalf("new runtime: %v", err)
	}
	t.Cleanup(func() { _ = runtime.Close() })

	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()

	serverDone := make(chan error, 1)
	go func() {
		serverDone <- runtime.Run(ctx)
	}()
	waitForTCP(t, cfg.Whole.ListenAddr)

	conn, err := net.Dial("tcp", cfg.Whole.ListenAddr)
	if err != nil {
		t.Fatalf("dial server: %v", err)
	}
	defer conn.Close()
	conn = mustHello(t, conn)

	requestID := uint64(1)
	authID := authenticateConnection(t, conn, material, &requestID)

	openResp := mustRoundTrip(t, conn, buildRequest(proto.OpSessionOpen, requestID, 0, proto.BuildSessionOpenRequestBody(authID)))
	openHeader := mustParseHeader(t, openResp)
	if openHeader.StatusCode != proto.StatusOK {
		t.Fatalf("session open status: %d", openHeader.StatusCode)
	}
	sessionID := openHeader.SessionID
	if sessionID == 0 {
		t.Fatal("expected non-zero session id")
	}
	requestID++
	resumeTestSession(t, conn, sessionID, &requestID)

	if err := frame.WriteFrame(conn, buildNotice(
		proto.OpSessionCloseNotice,
		sessionID,
		proto.BuildSessionCloseNoticeBody(proto.SessionCloseReasonProtocolError),
	)); err != nil {
		t.Fatalf("write close notice: %v", err)
	}
	requestID++

	readAfterCloseResp := mustRoundTrip(t, conn, buildRequest(proto.OpReadAt, requestID, sessionID, proto.BuildReadBody(0, 1)))
	if header := mustParseHeader(t, readAfterCloseResp); header.StatusCode != proto.StatusSessionUnavailable {
		t.Fatalf("read-after-close status: %d", header.StatusCode)
	}

	cancel()
	select {
	case err := <-serverDone:
		if err != nil {
			t.Fatalf("server run exited with error: %v", err)
		}
	case <-time.After(3 * time.Second):
		t.Fatal("server did not stop in time")
	}
}

func TestWholeRuntimeSecondClientOpenIsRejectedButAuthIDStaysValid(t *testing.T) {
	t.Parallel()

	rawPath, material := newRuntimeDisk(t)
	cfg := config.StorerConfig{
		Role:            config.StorerRoleWhole,
		StorageFilePath: rawPath,
		ClaimCodeRW:     material.ClaimCode,
		Whole:           config.StorerWholeConfig{ListenAddr: reserveLocalAddr(t)},
		Storer:          config.StorerRemoteConfig{GatewayAddr: config.DefaultStorerGatewayAddr},
	}

	runtime, err := newRoleRuntimeForTest(t, cfg)
	if err != nil {
		t.Fatalf("new runtime: %v", err)
	}
	t.Cleanup(func() { _ = runtime.Close() })

	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()

	serverDone := make(chan error, 1)
	go func() {
		serverDone <- runtime.Run(ctx)
	}()
	waitForTCP(t, cfg.Whole.ListenAddr)

	connOne, err := net.Dial("tcp", cfg.Whole.ListenAddr)
	if err != nil {
		t.Fatalf("dial first client: %v", err)
	}
	defer connOne.Close()
	connOne = mustHello(t, connOne)

	requestIDOne := uint64(1)
	authIDOne := authenticateConnection(t, connOne, material, &requestIDOne)
	openRespOne := mustRoundTrip(t, connOne, buildRequest(proto.OpSessionOpen, requestIDOne, 0, proto.BuildSessionOpenRequestBody(authIDOne)))
	openHeaderOne := mustParseHeader(t, openRespOne)
	if openHeaderOne.StatusCode != proto.StatusOK {
		t.Fatalf("first open status: %d", openHeaderOne.StatusCode)
	}
	resumeTestSession(t, connOne, openHeaderOne.SessionID, &requestIDOne)

	connTwo, err := net.Dial("tcp", cfg.Whole.ListenAddr)
	if err != nil {
		t.Fatalf("dial second client: %v", err)
	}
	defer connTwo.Close()
	connTwo = mustHello(t, connTwo)

	requestIDTwo := uint64(1)
	authIDTwo := authenticateConnection(t, connTwo, material, &requestIDTwo)
	openRespTwo := mustRoundTrip(t, connTwo, buildRequest(proto.OpSessionOpen, requestIDTwo, 0, proto.BuildSessionOpenRequestBody(authIDTwo)))
	openHeaderTwo := mustParseHeader(t, openRespTwo)
	if openHeaderTwo.StatusCode != proto.StatusSessionOpenRejected {
		t.Fatalf("expected second open rejected, got %d", openHeaderTwo.StatusCode)
	}
	if openHeaderTwo.SessionID != 0 {
		t.Fatalf("expected zero second session id, got %d", openHeaderTwo.SessionID)
	}
	requestIDTwo++

	if err := frame.WriteFrame(connOne, buildNotice(
		proto.OpSessionCloseNotice,
		openHeaderOne.SessionID,
		proto.BuildSessionCloseNoticeBody(proto.SessionCloseReasonNormalClose),
	)); err != nil {
		t.Fatalf("write first close notice: %v", err)
	}
	requestIDOne++

	readAfterCloseRespOne := mustRoundTrip(t, connOne, buildRequest(proto.OpReadAt, requestIDOne, openHeaderOne.SessionID, proto.BuildReadBody(0, 1)))
	if readAfterCloseHeaderOne := mustParseHeader(t, readAfterCloseRespOne); readAfterCloseHeaderOne.StatusCode != proto.StatusSessionUnavailable {
		t.Fatalf("expected read-after-close unavailable, got %d", readAfterCloseHeaderOne.StatusCode)
	}

	var retryOpenHeaderTwo proto.Header
	deadline := time.Now().Add(3 * time.Second)
	for {
		retryOpenRespTwo := mustRoundTrip(t, connTwo, buildRequest(proto.OpSessionOpen, requestIDTwo, 0, proto.BuildSessionOpenRequestBody(authIDTwo)))
		retryOpenHeaderTwo = mustParseHeader(t, retryOpenRespTwo)
		if retryOpenHeaderTwo.StatusCode == proto.StatusOK {
			break
		}
		if time.Now().After(deadline) {
			t.Fatalf("expected retry open success, got %d", retryOpenHeaderTwo.StatusCode)
		}
		if retryOpenHeaderTwo.StatusCode != proto.StatusSessionOpenRejected {
			t.Fatalf("unexpected retry open status while waiting for drain: %d", retryOpenHeaderTwo.StatusCode)
		}
		time.Sleep(50 * time.Millisecond)
	}
	if retryOpenHeaderTwo.SessionID == 0 {
		t.Fatal("expected non-zero retry session id")
	}
	resumeTestSession(t, connTwo, retryOpenHeaderTwo.SessionID, &requestIDTwo)

	cancel()
	select {
	case err := <-serverDone:
		if err != nil {
			t.Fatalf("server run exited with error: %v", err)
		}
	case <-time.After(3 * time.Second):
		t.Fatal("server did not stop in time")
	}
}

func TestWholeRuntimeSupportsRWAndROSessionsTogether(t *testing.T) {
	t.Parallel()

	rawPath, rwMaterial := newRuntimeDisk(t)
	roClaimCode, err := auth.GenerateClaimCode(64)
	if err != nil {
		t.Fatalf("generate claim code ro: %v", err)
	}
	roMaterial, err := auth.ParseClaimCode(roClaimCode)
	if err != nil {
		t.Fatalf("parse claim code ro: %v", err)
	}

	cfg := config.StorerConfig{
		Role:            config.StorerRoleWhole,
		StorageFilePath: rawPath,
		ClaimCodeRW:     rwMaterial.ClaimCode,
		ClaimCodeRO:     roClaimCode,
		Whole:           config.StorerWholeConfig{ListenAddr: reserveLocalAddr(t)},
		Storer:          config.StorerRemoteConfig{GatewayAddr: config.DefaultStorerGatewayAddr},
	}

	runtime, err := newRoleRuntimeForTest(t, cfg)
	if err != nil {
		t.Fatalf("new runtime: %v", err)
	}
	t.Cleanup(func() { _ = runtime.Close() })

	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()

	serverDone := make(chan error, 1)
	go func() {
		serverDone <- runtime.Run(ctx)
	}()
	waitForTCP(t, cfg.Whole.ListenAddr)

	rwConn, err := net.Dial("tcp", cfg.Whole.ListenAddr)
	if err != nil {
		t.Fatalf("dial rw client: %v", err)
	}
	defer rwConn.Close()
	rwConn = mustHello(t, rwConn)
	rwRequestID := uint64(1)
	rwAuthID := authenticateConnection(t, rwConn, rwMaterial, &rwRequestID)
	rwOpenResp := mustRoundTrip(t, rwConn, buildRequest(proto.OpSessionOpen, rwRequestID, 0, proto.BuildSessionOpenRequestBody(rwAuthID)))
	rwOpenHeader := mustParseHeader(t, rwOpenResp)
	if rwOpenHeader.StatusCode != proto.StatusOK {
		t.Fatalf("rw open status: %d", rwOpenHeader.StatusCode)
	}
	rwSessionID := rwOpenHeader.SessionID
	rwRequestID++
	resumeTestSession(t, rwConn, rwSessionID, &rwRequestID)

	roConnOne, err := net.Dial("tcp", cfg.Whole.ListenAddr)
	if err != nil {
		t.Fatalf("dial ro client one: %v", err)
	}
	defer roConnOne.Close()
	roConnOne = mustHello(t, roConnOne)
	roRequestIDOne := uint64(1)
	roAuthIDOne := authenticateConnection(t, roConnOne, roMaterial, &roRequestIDOne)
	roOpenRespOne := mustRoundTrip(t, roConnOne, buildRequest(proto.OpSessionOpen, roRequestIDOne, 0, proto.BuildSessionOpenRequestBody(roAuthIDOne)))
	roOpenHeaderOne := mustParseHeader(t, roOpenRespOne)
	if roOpenHeaderOne.StatusCode != proto.StatusOK {
		t.Fatalf("ro open one status: %d", roOpenHeaderOne.StatusCode)
	}
	roSessionIDOne := roOpenHeaderOne.SessionID
	roRequestIDOne++
	resumeTestSession(t, roConnOne, roSessionIDOne, &roRequestIDOne)

	roConnTwo, err := net.Dial("tcp", cfg.Whole.ListenAddr)
	if err != nil {
		t.Fatalf("dial ro client two: %v", err)
	}
	defer roConnTwo.Close()
	roConnTwo = mustHello(t, roConnTwo)
	roRequestIDTwo := uint64(1)
	roAuthIDTwo := authenticateConnection(t, roConnTwo, roMaterial, &roRequestIDTwo)
	roOpenRespTwo := mustRoundTrip(t, roConnTwo, buildRequest(proto.OpSessionOpen, roRequestIDTwo, 0, proto.BuildSessionOpenRequestBody(roAuthIDTwo)))
	roOpenHeaderTwo := mustParseHeader(t, roOpenRespTwo)
	if roOpenHeaderTwo.StatusCode != proto.StatusOK {
		t.Fatalf("ro open two status: %d", roOpenHeaderTwo.StatusCode)
	}
	roRequestIDTwo++
	resumeTestSession(t, roConnTwo, roOpenHeaderTwo.SessionID, &roRequestIDTwo)

	rwDescribeResp := mustRoundTrip(t, rwConn, buildRequest(proto.OpSessionDescribe, rwRequestID, rwSessionID, nil))
	rwDescribeHeader := mustParseHeader(t, rwDescribeResp)
	if rwDescribeHeader.StatusCode != proto.StatusOK {
		t.Fatalf("rw describe status: %d", rwDescribeHeader.StatusCode)
	}
	_, rwReadOnly, rwBackendID, err := proto.ParseSessionDescribeResponseBody(rwDescribeResp[proto.HeaderSize:])
	if err != nil {
		t.Fatalf("parse rw describe response: %v", err)
	}
	if rwReadOnly {
		t.Fatal("rw session should not be read only")
	}
	rwRequestID++

	roDescribeResp := mustRoundTrip(t, roConnOne, buildRequest(proto.OpSessionDescribe, roRequestIDOne, roSessionIDOne, nil))
	roDescribeHeader := mustParseHeader(t, roDescribeResp)
	if roDescribeHeader.StatusCode != proto.StatusOK {
		t.Fatalf("ro describe status: %d", roDescribeHeader.StatusCode)
	}
	_, roReadOnly, roBackendID, err := proto.ParseSessionDescribeResponseBody(roDescribeResp[proto.HeaderSize:])
	if err != nil {
		t.Fatalf("parse ro describe response: %v", err)
	}
	if !roReadOnly {
		t.Fatal("ro session should be read only")
	}
	if rwBackendID != roBackendID {
		t.Fatal("rw and ro exports should share one backend id")
	}
	roRequestIDOne++

	rwWritePayload := append(proto.BuildReadWriteBody(32, 4), []byte("SHRD")...)
	rwWriteResp := mustRoundTrip(t, rwConn, buildRequest(proto.OpWriteAt, rwRequestID, rwSessionID, rwWritePayload))
	if header := mustParseHeader(t, rwWriteResp); header.StatusCode != proto.StatusOK {
		t.Fatalf("rw write status: %d", header.StatusCode)
	}
	rwRequestID++

	dataChangedNotice := mustReadFrame(t, roConnOne)
	dataChangedHeader := mustParseHeader(t, dataChangedNotice)
	if dataChangedHeader.Flags != proto.FlagNotice {
		t.Fatalf("expected data changed notice, got flags=%d", dataChangedHeader.Flags)
	}
	if dataChangedHeader.OpCode != proto.OpSessionDataChangedNotice {
		t.Fatalf("unexpected notice op: %d", dataChangedHeader.OpCode)
	}
	if dataChangedHeader.SessionID != roSessionIDOne {
		t.Fatalf("unexpected notice session id: %d", dataChangedHeader.SessionID)
	}
	if len(dataChangedNotice) != proto.HeaderSize {
		t.Fatalf("unexpected data changed notice body length: %d", len(dataChangedNotice)-proto.HeaderSize)
	}

	roReadResp := mustRoundTrip(t, roConnOne, buildRequest(proto.OpReadAt, roRequestIDOne, roSessionIDOne, proto.BuildReadBody(32, 4)))
	roReadHeader := mustParseHeader(t, roReadResp)
	if roReadHeader.StatusCode != proto.StatusOK {
		t.Fatalf("ro read status: %d", roReadHeader.StatusCode)
	}
	if !bytes.Equal(roReadResp[proto.HeaderSize:], proto.BuildReadResponseBody([]byte("SHRD"))) {
		t.Fatalf("unexpected ro read payload: %q", string(roReadResp[proto.HeaderSize:]))
	}
	roRequestIDOne++

	roWritePayload := append(proto.BuildReadWriteBody(32, 4), []byte("FAIL")...)
	roWriteResp := mustRoundTrip(t, roConnOne, buildRequest(proto.OpWriteAt, roRequestIDOne, roSessionIDOne, roWritePayload))
	if header := mustParseHeader(t, roWriteResp); header.StatusCode != proto.StatusIOReadOnly {
		t.Fatalf("ro write status: %d", header.StatusCode)
	}
	roRequestIDOne++

	rwConnTwo, err := net.Dial("tcp", cfg.Whole.ListenAddr)
	if err != nil {
		t.Fatalf("dial second rw client: %v", err)
	}
	defer rwConnTwo.Close()
	rwConnTwo = mustHello(t, rwConnTwo)
	rwRequestIDTwo := uint64(1)
	rwAuthIDTwo := authenticateConnection(t, rwConnTwo, rwMaterial, &rwRequestIDTwo)
	rwOpenRespTwo := mustRoundTrip(t, rwConnTwo, buildRequest(proto.OpSessionOpen, rwRequestIDTwo, 0, proto.BuildSessionOpenRequestBody(rwAuthIDTwo)))
	rwOpenHeaderTwo := mustParseHeader(t, rwOpenRespTwo)
	if rwOpenHeaderTwo.StatusCode != proto.StatusSessionOpenRejected {
		t.Fatalf("second rw open status: %d", rwOpenHeaderTwo.StatusCode)
	}

	cancel()
	select {
	case err := <-serverDone:
		if err != nil {
			t.Fatalf("server run exited with error: %v", err)
		}
	case <-time.After(3 * time.Second):
		t.Fatal("server did not stop in time")
	}
}

func TestStorerRuntimeServesDataPlaneWithoutClientAuth(t *testing.T) {
	t.Parallel()

	rawPath, material := newRuntimeDisk(t)
	gatewayAddr := reserveLocalAddr(t)
	cfg := config.StorerConfig{
		Role:            config.StorerRoleStorer,
		StorageFilePath: rawPath,
		ClaimCodeRW:     material.ClaimCode,
		Whole:           config.StorerWholeConfig{ListenAddr: config.DefaultWholeListenAddr},
		Storer: config.StorerRemoteConfig{
			GatewayAddr:  gatewayAddr,
			GatewayToken: "gateway-token",
		},
	}

	listener, err := net.Listen("tcp", gatewayAddr)
	if err != nil {
		t.Fatalf("listen mock gateway: %v", err)
	}
	defer listener.Close()

	runtime, err := newRoleRuntimeForTest(t, cfg)
	if err != nil {
		t.Fatalf("new runtime: %v", err)
	}
	t.Cleanup(func() { _ = runtime.Close() })

	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()

	done := make(chan error, 1)
	go func() {
		done <- runtime.Run(ctx)
	}()

	conn, err := listener.Accept()
	if err != nil {
		t.Fatalf("accept storer runtime: %v", err)
	}
	defer conn.Close()
	conn = acceptTestGatewayTLS(t, conn)

	registerReq := mustReadFrame(t, conn)
	registerHeader := mustParseHeader(t, registerReq)
	if registerHeader.OpCode != proto.OpStorerRegister {
		t.Fatalf("unexpected register opcode: %d", registerHeader.OpCode)
	}
	registerBody, err := proto.ParseStorerRegisterRequestBody(registerReq[proto.HeaderSize:])
	if err != nil {
		t.Fatalf("parse register body: %v", err)
	}
	if registerBody.GatewayToken != "gateway-token" {
		t.Fatalf("unexpected gateway token: %q", registerBody.GatewayToken)
	}
	if registerBody.DiskID != material.DiskID {
		t.Fatalf("unexpected register disk id: got=%q want=%q", registerBody.DiskID, material.DiskID)
	}
	if registerBody.AuthVerifier != material.AuthVerifier {
		t.Fatal("unexpected register auth verifier")
	}
	if err := frame.WriteFrame(conn, proto.BuildSuccessResponse(registerHeader, nil)); err != nil {
		t.Fatalf("write register response: %v", err)
	}

	authResp := mustRoundTrip(t, conn, buildRequest(proto.OpAuthStart, 2, 0, []byte(material.DiskID)))
	if header := mustParseHeader(t, authResp); header.StatusCode != proto.StatusUnsupportedOp {
		t.Fatalf("expected auth op to be unsupported, got %d", header.StatusCode)
	}

	openResp := mustRoundTrip(t, conn, buildRequest(proto.OpSessionOpen, 3, 0, nil))
	openHeader := mustParseHeader(t, openResp)
	if openHeader.StatusCode != proto.StatusOK {
		t.Fatalf("session open status: %d", openHeader.StatusCode)
	}
	sessionID := openHeader.SessionID
	if sessionID == 0 {
		t.Fatal("expected non-zero storer session id")
	}
	resumeRequestID := uint64(90)
	resumeTestSession(t, conn, sessionID, &resumeRequestID)

	writePayload := append(proto.BuildReadWriteBody(16, 4), []byte("DATA")...)
	writeResp := mustRoundTrip(t, conn, buildRequest(proto.OpWriteAt, 4, sessionID, writePayload))
	if header := mustParseHeader(t, writeResp); header.StatusCode != proto.StatusOK {
		t.Fatalf("write status: %d", header.StatusCode)
	}

	readResp := mustRoundTrip(t, conn, buildRequest(proto.OpReadAt, 5, sessionID, proto.BuildReadBody(16, 4)))
	readHeader := mustParseHeader(t, readResp)
	if readHeader.StatusCode != proto.StatusOK {
		t.Fatalf("read status: %d", readHeader.StatusCode)
	}
	if !bytes.Equal(readResp[proto.HeaderSize:], proto.BuildReadResponseBody([]byte("DATA"))) {
		t.Fatalf("unexpected read payload: %q", string(readResp[proto.HeaderSize:]))
	}

	cancel()
	select {
	case err := <-done:
		if err != nil {
			t.Fatalf("storer runtime exited with error: %v", err)
		}
	case <-time.After(3 * time.Second):
		t.Fatal("storer runtime did not stop in time")
	}
}

func newRuntimeDisk(t *testing.T) (string, auth.Material) {
	t.Helper()

	tempDir := t.TempDir()
	rawPath := filepath.Join(tempDir, "disk.raw")
	if err := os.WriteFile(rawPath, make([]byte, 4096), 0o644); err != nil {
		t.Fatalf("write raw file: %v", err)
	}

	claimCode, err := auth.GenerateClaimCode(64)
	if err != nil {
		t.Fatalf("generate claim code: %v", err)
	}
	material, err := auth.ParseClaimCode(claimCode)
	if err != nil {
		t.Fatalf("parse claim code: %v", err)
	}
	return rawPath, material
}

func authenticateConnection(t *testing.T, conn net.Conn, material auth.Material, requestID *uint64) uint64 {
	t.Helper()

	startResp := mustRoundTrip(t, conn, buildRequest(proto.OpAuthStart, *requestID, 0, []byte(material.DiskID)))
	startHeader := mustParseHeader(t, startResp)
	if startHeader.StatusCode != proto.StatusOK {
		t.Fatalf("auth start status: %d", startHeader.StatusCode)
	}
	startBody, err := proto.ParseAuthStartResponseBody(startResp[proto.HeaderSize:])
	if err != nil {
		t.Fatalf("parse auth start response: %v", err)
	}

	*requestID++
	proof := auth.ComputeProof(material.AuthVerifier, startBody.Salt[:])
	finishBody := proto.BuildAuthFinishRequestBody(startBody.ChallengeToken, proof)
	finishResp := mustRoundTrip(t, conn, buildRequest(proto.OpAuthFinish, *requestID, 0, finishBody))
	finishHeader := mustParseHeader(t, finishResp)
	if finishHeader.StatusCode != proto.StatusOK {
		t.Fatalf("auth finish status: %d", finishHeader.StatusCode)
	}
	authID, err := proto.ParseAuthFinishResponseBody(finishResp[proto.HeaderSize:])
	if err != nil {
		t.Fatalf("parse auth finish response: %v", err)
	}

	*requestID++
	return authID
}

func waitForTCP(t *testing.T, addr string) {
	t.Helper()

	deadline := time.Now().Add(3 * time.Second)
	for time.Now().Before(deadline) {
		conn, err := net.DialTimeout("tcp", addr, 100*time.Millisecond)
		if err == nil {
			_ = conn.Close()
			return
		}
		time.Sleep(50 * time.Millisecond)
	}
	t.Fatalf("server did not start listening on %s", addr)
}

func reserveLocalAddr(t *testing.T) string {
	t.Helper()

	listener, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		t.Fatalf("reserve local addr: %v", err)
	}
	defer listener.Close()

	tcpAddr, ok := listener.Addr().(*net.TCPAddr)
	if !ok {
		t.Fatalf("unexpected listener addr type: %T", listener.Addr())
	}
	return net.JoinHostPort("127.0.0.1", strconv.Itoa(tcpAddr.Port))
}

// resumeTestSession leaves the paused state every session opens in.
func resumeTestSession(t *testing.T, conn net.Conn, sessionID uint64, requestID *uint64) {
	t.Helper()
	resp := mustRoundTrip(t, conn, buildRequest(proto.OpSessionResume, *requestID, sessionID, nil))
	if header := mustParseHeader(t, resp); header.StatusCode != proto.StatusOK || header.OpCode != proto.OpSessionResume || header.Flags != proto.FlagResponse || header.RequestID != *requestID {
		t.Fatalf("expected ResumeAck, got %+v", header)
	}
	*requestID++
}

func mustRoundTrip(t *testing.T, conn net.Conn, payload []byte) []byte {
	t.Helper()

	if err := frame.WriteFrame(conn, payload); err != nil {
		t.Fatalf("write frame: %v", err)
	}
	return mustReadFrame(t, conn)
}

func mustReadFrame(t *testing.T, conn net.Conn) []byte {
	t.Helper()

	buffer := make([]byte, frame.MaxPayloadSize)
	resp, err := frame.ReadFrameInto(conn, buffer)
	if err != nil {
		t.Fatalf("read frame: %v", err)
	}
	out := make([]byte, len(resp))
	copy(out, resp)
	return out
}

func mustParseHeader(t *testing.T, payload []byte) proto.Header {
	t.Helper()

	header, err := proto.ParseHeader(payload)
	if err != nil {
		t.Fatalf("parse header: %v", err)
	}
	return header
}

func buildRequest(opCode uint8, requestID uint64, sessionID uint64, body []byte) []byte {
	payload := make([]byte, proto.HeaderSize+len(body))
	proto.EncodeHeader(proto.Header{
		ProtocolVersion: proto.ProtocolVersion,
		HeaderLen:       proto.HeaderSize,
		OpCode:          opCode,
		RequestID:       requestID,
		SessionID:       sessionID,
	}, payload)
	copy(payload[proto.HeaderSize:], body)
	return payload
}

func buildNotice(opCode uint8, sessionID uint64, body []byte) []byte {
	return proto.BuildNotice(opCode, sessionID, body)
}

func mustHello(t *testing.T, conn net.Conn) net.Conn {
	t.Helper()
	return connectTestClientTLS(t, conn)
}

// TestWorkloadTrace 通过真实的 whole 运行时发送一段混合负载，把客户端实际
// 发送的 (offset, length) 顺序写到 YUMEDISK_TRACE_OUT（可选）。compact 回放
// 只消费这份顺序和阶段标签，不关心内容字节。
func TestWorkloadTrace(t *testing.T) {
	out := os.Getenv("YUMEDISK_TRACE_OUT")
	if out == "" {
		t.Skip("set YUMEDISK_TRACE_OUT to record a request trace")
	}

	claimCode, err := auth.GenerateClaimCode(64)
	if err != nil {
		t.Fatalf("generate claim code: %v", err)
	}
	material, err := auth.ParseClaimCode(claimCode)
	if err != nil {
		t.Fatalf("parse claim code: %v", err)
	}
	cfg := config.StorerConfig{
		Role:        config.StorerRoleWhole,
		RamSizeMB:   64,
		ClaimCodeRW: claimCode,
		Whole:       config.StorerWholeConfig{ListenAddr: reserveLocalAddr(t)},
		Storer:      config.StorerRemoteConfig{GatewayAddr: config.DefaultStorerGatewayAddr},
	}
	runtime, err := newRoleRuntimeForTest(t, cfg)
	if err != nil {
		t.Fatalf("new runtime: %v", err)
	}
	t.Cleanup(func() { _ = runtime.Close() })

	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	serverDone := make(chan error, 1)
	go func() { serverDone <- runtime.Run(ctx) }()
	waitForTCP(t, cfg.Whole.ListenAddr)

	conn, err := net.Dial("tcp", cfg.Whole.ListenAddr)
	if err != nil {
		t.Fatalf("dial server: %v", err)
	}
	defer conn.Close()
	conn = mustHello(t, conn)

	requestID := uint64(1)
	authID := authenticateConnection(t, conn, material, &requestID)
	openResp := mustRoundTrip(t, conn, buildRequest(proto.OpSessionOpen, requestID, 0, proto.BuildSessionOpenRequestBody(authID)))
	openHeader := mustParseHeader(t, openResp)
	if openHeader.StatusCode != proto.StatusOK {
		t.Fatalf("session open status: %d", openHeader.StatusCode)
	}
	sessionID := openHeader.SessionID
	requestID++

	trace, err := os.Create(out)
	if err != nil {
		t.Fatalf("create trace: %v", err)
	}
	defer trace.Close()

	const diskSize = 64 << 20
	states := map[string]uint64{"meta": 1 << 20, "jpg": 4 << 20, "text": 24 << 20, "pcm": 40 << 20}
	phases := []struct {
		name   string
		length uint64
		random bool
		repeat int
	}{
		{"meta", 4096, true, 200},
		{"jpg", 61440, false, 200},
		{"text", 32768, false, 200},
		{"pcm", 4096, true, 200},
	}
	for _, phase := range phases {
		for index := 0; index < phase.repeat; index++ {
			offset := states[phase.name]
			if phase.random {
				state := uint64(index)*6364136223846793005 + 1442695040888963407
				offset = (state % (diskSize - phase.length)) &^ 4095
			} else {
				offset += uint64(index) * phase.length
				if offset+phase.length > diskSize {
					offset = offset % (diskSize - phase.length)
				}
			}
			if _, err := fmt.Fprintf(trace, "%s\tread\t%d\t%d\n", phase.name, offset, phase.length); err != nil {
				t.Fatalf("write trace: %v", err)
			}
			resp := mustRoundTrip(t, conn, buildRequest(proto.OpReadAt, requestID, sessionID, proto.BuildReadBody(offset, uint32(phase.length))))
			if header := mustParseHeader(t, resp); header.StatusCode != proto.StatusOK {
				t.Fatalf("%s read %d status: %d", phase.name, index, header.StatusCode)
			}
			requestID++
		}
	}

	cancel()
	select {
	case <-serverDone:
	case <-time.After(3 * time.Second):
		t.Fatal("server did not stop in time")
	}
}

func TestWholeRuntimePausesAndRenegotiatesCompression(t *testing.T) {
	t.Parallel()

	rawPath, material := newRuntimeDisk(t)
	cfg := config.StorerConfig{
		Role:            config.StorerRoleWhole,
		StorageFilePath: rawPath,
		ClaimCodeRW:     material.ClaimCode,
		Whole:           config.StorerWholeConfig{ListenAddr: reserveLocalAddr(t)},
		Storer:          config.StorerRemoteConfig{GatewayAddr: config.DefaultStorerGatewayAddr},
	}

	runtime, err := newRoleRuntimeForTest(t, cfg)
	if err != nil {
		t.Fatalf("new runtime: %v", err)
	}
	t.Cleanup(func() { _ = runtime.Close() })

	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	serverDone := make(chan error, 1)
	go func() {
		serverDone <- runtime.Run(ctx)
	}()
	waitForTCP(t, cfg.Whole.ListenAddr)

	conn, err := net.Dial("tcp", cfg.Whole.ListenAddr)
	if err != nil {
		t.Fatalf("dial server: %v", err)
	}
	defer conn.Close()
	conn = mustHello(t, conn)

	requestID := uint64(1)
	authID := authenticateConnection(t, conn, material, &requestID)

	openResp := mustRoundTrip(t, conn, buildRequest(proto.OpSessionOpen, requestID, 0, proto.BuildSessionOpenRequestBody(authID)))
	openHeader := mustParseHeader(t, openResp)
	if openHeader.StatusCode != proto.StatusOK {
		t.Fatalf("session open status: %d", openHeader.StatusCode)
	}
	sessionID := openHeader.SessionID
	requestID++

	if resp := mustRoundTrip(t, conn, buildRequest(proto.OpSessionResume, requestID, sessionID, nil)); mustParseHeader(t, resp).StatusCode != proto.StatusOK {
		t.Fatalf("resume status: %d", mustParseHeader(t, resp).StatusCode)
	}
	requestID++

	payload := append(proto.BuildReadWriteBody(0, 4), []byte("PAUS")...)
	if resp := mustRoundTrip(t, conn, buildRequest(proto.OpWriteAt, requestID, sessionID, payload)); mustParseHeader(t, resp).StatusCode != proto.StatusOK {
		t.Fatalf("write status: %d", mustParseHeader(t, resp).StatusCode)
	}
	requestID++

	// Both success and error responses must precede PauseAck, in either order.
	expected := map[uint64]uint16{requestID: proto.StatusOK, requestID + 1: proto.StatusIOOutOfRange}
	for _, offset := range []uint64{0, 1 << 40} {
		if err := frame.WriteFrame(conn, buildRequest(proto.OpReadAt, requestID, sessionID, proto.BuildReadBody(offset, 4))); err != nil {
			t.Fatal(err)
		}
		requestID++
	}
	if err := frame.WriteFrame(conn, buildRequest(proto.OpSessionPause, requestID, sessionID, nil)); err != nil {
		t.Fatal(err)
	}
	for len(expected) > 0 {
		h := mustParseHeader(t, mustReadFrame(t, conn))
		if status, ok := expected[h.RequestID]; !ok || h.OpCode != proto.OpReadAt || h.StatusCode != status {
			t.Fatalf("unexpected response during drain: %+v", h)
		}
		delete(expected, h.RequestID)
	}
	if h := mustParseHeader(t, mustReadFrame(t, conn)); h.OpCode != proto.OpSessionPause || h.RequestID != requestID || h.StatusCode != proto.StatusOK {
		t.Fatalf("expected PauseAck: %+v", h)
	}
	requestID++

	renegotiateResp := mustRoundTrip(t, conn, buildRequest(
		proto.OpCompactRenegotiate,
		requestID,
		sessionID,
		proto.BuildCompactVersionsBody([]uint16{0}),
	))
	renegotiateHeader := mustParseHeader(t, renegotiateResp)
	if renegotiateHeader.StatusCode != proto.StatusOK {
		t.Fatalf("renegotiate status: %d", renegotiateHeader.StatusCode)
	}
	selected, _, _, err := proto.ParseCompactRenegotiateResponseBody(renegotiateResp[proto.HeaderSize:])
	if err != nil || selected != 0 {
		t.Fatalf("renegotiate selected=%d err=%v", selected, err)
	}
	requestID++

	if resp := mustRoundTrip(t, conn, buildRequest(proto.OpSessionResume, requestID, sessionID, nil)); mustParseHeader(t, resp).StatusCode != proto.StatusOK {
		t.Fatalf("second resume status: %d", mustParseHeader(t, resp).StatusCode)
	}
	requestID++

	readResp := mustRoundTrip(t, conn, buildRequest(proto.OpReadAt, requestID, sessionID, proto.BuildReadBody(0, 4)))
	if header := mustParseHeader(t, readResp); header.StatusCode != proto.StatusOK {
		t.Fatalf("read status: %d", header.StatusCode)
	}
	body := readResp[proto.HeaderSize:]
	if len(body) < proto.ReadResponseHeaderSize+4 || body[0] != proto.CompressRaw {
		t.Fatalf("expected raw read after renegotiate, code=%d", body[0])
	}
	if !bytes.Equal(body[proto.ReadResponseHeaderSize:], []byte("PAUS")) {
		t.Fatalf("unexpected read payload: %q", body[proto.ReadResponseHeaderSize:])
	}

	cancel()
	select {
	case err := <-serverDone:
		if err != nil {
			t.Fatalf("server run exited with error: %v", err)
		}
	case <-time.After(3 * time.Second):
		t.Fatal("server did not stop in time")
	}
}

package main

import (
	"bufio"
	"bytes"
	"context"
	"encoding/binary"
	"fmt"
	"io"
	"net"
	"net/http"
	"net/http/httptest"
	"os"
	"path/filepath"
	"strconv"
	"strings"
	"sync"
	"sync/atomic"
	"testing"
	"time"
)

type mockNativePlayer struct {
	ln       net.Listener
	mu       sync.Mutex
	commands []string
	status   string
	wg       sync.WaitGroup
}

func startMockNativePlayer(t *testing.T, sockPath string) *mockNativePlayer {
	t.Helper()
	_ = os.Remove(sockPath)
	ln, err := net.Listen("unix", sockPath)
	if err != nil {
		t.Skipf("unix socket not available: %v", err)
	}
	m := &mockNativePlayer{
		ln:     ln,
		status: "STATE\tSTOPPED\t0\t0\t60\t0\t",
	}
	m.wg.Add(1)
	go func() {
		defer m.wg.Done()
		for {
			conn, err := ln.Accept()
			if err != nil {
				return
			}
			go m.handleConn(conn)
		}
	}()
	t.Cleanup(func() {
		_ = ln.Close()
		m.wg.Wait()
		_ = os.Remove(sockPath)
	})
	return m
}

func (m *mockNativePlayer) handleConn(conn net.Conn) {
	defer conn.Close()
	r := bufio.NewReader(conn)
	line, err := r.ReadString('\n')
	if err != nil {
		return
	}
	line = strings.TrimSpace(line)
	m.mu.Lock()
	m.commands = append(m.commands, line)
	resp := "OK\n"
	if line == "STATUS" {
		resp = m.status + "\n"
	} else if strings.HasPrefix(line, "ERRTEST") {
		resp = "ERR\tboom\n"
	}
	m.mu.Unlock()
	_, _ = conn.Write([]byte(resp))
}

func (m *mockNativePlayer) lastCmd() string {
	m.mu.Lock()
	defer m.mu.Unlock()
	if len(m.commands) == 0 {
		return ""
	}
	return m.commands[len(m.commands)-1]
}

func (m *mockNativePlayer) setStatus(s string) {
	m.mu.Lock()
	m.status = s
	m.mu.Unlock()
}

func TestNativePlayerCommandsAndBreakpoints(t *testing.T) {
	dir := t.TempDir()
	sockPath := filepath.Join(dir, "player.sock")
	mock := startMockNativePlayer(t, sockPath)

	logger := NewLogger(dir)
	defer logger.Close()
	app := NewApp(dir, 18888, logger)
	app.playerMode = "native"
	app.nativeSock = sockPath
	app.cmdDir = filepath.Join(dir, "cmd")

	ctx := context.Background()
	if err := app.nativePlay(ctx, "http://127.0.0.1:18888/audio/abc.mp3", "podcast", "Ep\t1", "Feed\nName", 120, 3600); err != nil {
		t.Fatalf("nativePlay failed: %v", err)
	}
	wantPlay := "PLAY\thttp://127.0.0.1:18888/audio/abc.mp3\tpodcast\tEp 1\tFeed Name\t120\t3600"
	if got := mock.lastCmd(); got != wantPlay {
		t.Fatalf("PLAY cmd = %q, want %q", got, wantPlay)
	}

	if err := app.SetVolume(75); err != nil {
		t.Fatalf("SetVolume failed: %v", err)
	}
	if got := mock.lastCmd(); got != "VOLUME\t75" {
		t.Fatalf("VOLUME cmd = %q, want VOLUME\\t75", got)
	}
	if app.getStatus().Volume != 75 {
		t.Fatalf("status.Volume = %d, want 75", app.getStatus().Volume)
	}

	// Simulate PlayStream against a local HTTP server in native mode
	audioPayload := bytes.Repeat([]byte("A"), 8192)
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		w.Header().Set("Content-Type", "audio/mpeg")
		w.Header().Set("Accept-Ranges", "bytes")
		w.WriteHeader(http.StatusOK)
		_, _ = w.Write(audioPayload)
	}))
	defer srv.Close()
	epURL := srv.URL + "/ep1.mp3"

	app.podcasts = []PodcastFeed{
		{
			ID:    "p1",
			Title: "测试播客",
			Episodes: []PodcastItem{
				{ID: "e1", Title: "第一集", AudioURL: epURL, Duration: "01:00:00"},
			},
		},
	}
	app.setBreakpoint(epURL, "第一集", 245, 3600, "测试播客")
	if err := app.PlayStream(ctx, epURL, "第一集", "测试播客", "", "podcast"); err != nil {
		t.Fatalf("PlayStream online native failed: %v", err)
	}
	cmd := mock.lastCmd()
	if !strings.HasPrefix(cmd, "PLAY\thttp://127.0.0.1:18888/audio/") || !strings.HasSuffix(cmd, "\t245\t3600") {
		t.Fatalf("unexpected PlayStream PLAY cmd: %q", cmd)
	}

	if err := app.Seek(300); err != nil {
		t.Fatalf("Seek failed: %v", err)
	}
	if got := mock.lastCmd(); got != "SEEK\t300" {
		t.Fatalf("SEEK cmd = %q, want SEEK\\t300", got)
	}
	if app.getStatus().Position != 300 {
		t.Fatalf("status.Position = %d, want 300", app.getStatus().Position)
	}

	if err := app.PausePlay(); err != nil {
		t.Fatalf("PausePlay failed: %v", err)
	}
	if got := mock.lastCmd(); got != "PAUSE" {
		t.Fatalf("PAUSE cmd = %q, want PAUSE", got)
	}
	if app.getStatus().RendererState != "PAUSED_PLAYBACK" {
		t.Fatalf("state after pause = %q", app.getStatus().RendererState)
	}

	if err := app.ResumePlay(); err != nil {
		t.Fatalf("ResumePlay failed: %v", err)
	}
	if got := mock.lastCmd(); got != "RESUME" {
		t.Fatalf("RESUME cmd = %q, want RESUME", got)
	}

	// Simulate status ticks: PLAYING records breakpoint, FINISHED clears it.
	var lastState string
	var lastSave time.Time
	nsPlay, err := parseNativeStatus("STATE\tPLAYING\t420\t3600\t75\t1\t")
	if err != nil {
		t.Fatalf("parseNativeStatus failed: %v", err)
	}
	if !nsPlay.BTActive || nsPlay.PosSec != 420 || nsPlay.DurSec != 3600 {
		t.Fatalf("unexpected parsed status: %+v", nsPlay)
	}
	app.pollNativeTick(nsPlay, time.Now(), &lastState, &lastSave)
	bp, ok := app.getBreakpoint(epURL, "第一集", "测试播客")
	if !ok || bp.Position != 420 {
		t.Fatalf("breakpoint not recorded: ok=%v bp=%+v", ok, bp)
	}

	nsFin, err := parseNativeStatus("STATE\tFINISHED\t3600\t3600\t75\t1\t")
	if err != nil {
		t.Fatalf("parseNativeStatus FINISHED failed: %v", err)
	}
	app.pollNativeTick(nsFin, time.Now().Add(time.Second), &lastState, &lastSave)
	if _, ok := app.getBreakpoint(epURL, "第一集", "测试播客"); ok {
		t.Fatalf("expected breakpoint cleared on FINISHED")
	}

	if err := app.nativeCancel(ctx); err != nil {
		t.Fatalf("nativeCancel failed: %v", err)
	}
	if got := mock.lastCmd(); got != "CANCEL" {
		t.Fatalf("CANCEL cmd = %q, want CANCEL", got)
	}

	if err := app.StopPlay(); err != nil {
		t.Fatalf("StopPlay failed: %v", err)
	}
	if got := mock.lastCmd(); got != "STOP" {
		t.Fatalf("STOP cmd = %q, want STOP", got)
	}

	mock.setStatus("STATE\tERROR\t0\t0\t50\t0\tdecode failed")
	gotErr, err := app.nativeGetStatus(ctx)
	if err != nil || gotErr.State != "ERROR" || gotErr.ErrMsg != "decode failed" {
		t.Fatalf("nativeGetStatus error case mismatch: %+v err=%v", gotErr, err)
	}
}

func TestUnwrapRedirectParamURL(t *testing.T) {
	in := "https://jt.ximalaya.com//GKwRIMAO-Gf-Ak2fkgUOdU0Q.m4a?channel=rss&album_id=5574153&jt=https://podcast.xmcdn.com/storages/e92b-audiofreehighqps/8A/F2/GKwRIMAO-Gf-Ak2fkgUOdU0Q.m4a"
	want := "https://podcast.xmcdn.com/storages/e92b-audiofreehighqps/8A/F2/GKwRIMAO-Gf-Ak2fkgUOdU0Q.m4a"
	if got := unwrapRedirectParamURL(in); got != want {
		t.Fatalf("unwrapRedirectParamURL = %q, want %q", got, want)
	}
	if got := unwrapRedirectParamURL("https://media.xyzcdn.net/ep.m4a?jt=https://evil.example/x.m4a"); got != "" {
		t.Fatalf("non-ximalaya host should not unwrap, got %q", got)
	}
	if got := unwrapRedirectParamURL("https://jt.ximalaya.com/a.m4a?jt=ftp://invalid"); got != "" {
		t.Fatalf("non-http jt param should not unwrap, got %q", got)
	}
}

func TestPreopenedStreamHandoff(t *testing.T) {
	payload := append([]byte{0x00, 0x00, 0x00, 0x20, 'f', 't', 'y', 'p', 'M', '4', 'A', ' ', 0, 0, 0, 1}, bytes.Repeat([]byte("M"), 8192)...)
	slow := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		time.Sleep(250 * time.Millisecond)
		w.Header().Set("Content-Type", "audio/mp4")
		w.Header().Set("Accept-Ranges", "bytes")
		w.Header().Set("Content-Length", strconv.Itoa(len(payload)))
		w.WriteHeader(http.StatusOK)
		_, _ = w.Write(payload)
	}))
	defer slow.Close()

	dir := t.TempDir()
	sockPath := filepath.Join(dir, "player.sock")
	startMockNativePlayer(t, sockPath)

	logger := NewLogger(dir)
	defer logger.Close()
	app := NewApp(dir, 18889, logger)
	app.playerMode = "native"
	app.nativeSock = sockPath
	app.cmdDir = filepath.Join(dir, "cmd")
	defer app.closeAllPreopened()

	epURL := slow.URL + "/ritan.m4a"
	if err := app.PlayStream(context.Background(), epURL, "日谈", "日谈公园", "", "podcast"); err != nil {
		t.Fatalf("PlayStream failed: %v", err)
	}

	proxyURL := app.getStatus().ProxyURL
	if proxyURL == "" {
		t.Fatalf("missing proxyURL")
	}
	idx := strings.Index(proxyURL, "/audio/")
	if idx < 0 {
		t.Fatalf("unexpected proxyURL: %s", proxyURL)
	}
	req := httptest.NewRequest(http.MethodGet, proxyURL[idx:], nil)
	req.Header.Set("Range", "bytes=0-")
	rec := httptest.NewRecorder()

	t0 := time.Now()
	app.handleAudio(rec, req)
	elapsed := time.Since(t0)

	if rec.Code != http.StatusPartialContent {
		t.Fatalf("status = %d, want 206 Partial Content", rec.Code)
	}
	if cr := rec.Header().Get("Content-Range"); !strings.HasPrefix(cr, "bytes 0-") {
		t.Fatalf("missing/invalid Content-Range: %q", cr)
	}
	body, _ := io.ReadAll(rec.Result().Body)
	if !bytes.Equal(body, payload) {
		t.Fatalf("body len = %d, want %d", len(body), len(payload))
	}
	if elapsed >= 100*time.Millisecond {
		t.Fatalf("expected instant handoff from preopened stream (<100ms), got %v", elapsed)
	}
}

func TestNativeReportErrorAndRadioRace(t *testing.T) {
	dir := t.TempDir()
	sockPath := filepath.Join(dir, "player.sock")
	mock := startMockNativePlayer(t, sockPath)

	logger := NewLogger(dir)
	defer logger.Close()
	app := NewApp(dir, 18890, logger)
	app.playerMode = "native"
	app.nativeSock = sockPath

	app.nativeReportError(context.Background(), "连接电台/音频流超时")
	if got := mock.lastCmd(); got != "ERROR\t连接电台/音频流超时" {
		t.Fatalf("ERROR cmd = %q, want %q", got, "ERROR\t连接电台/音频流超时")
	}

	wantBody := bytes.Repeat([]byte("F"), 8192)
	winnerCanceled := make(chan error, 1)
	fastSrv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		w.Header().Set("Content-Type", "audio/mpeg")
		w.WriteHeader(http.StatusOK)
		if f, ok := w.(http.Flusher); ok {
			f.Flush()
		}
		time.Sleep(60 * time.Millisecond)
		if err := r.Context().Err(); err != nil {
			winnerCanceled <- err
			return
		}
		winnerCanceled <- nil
		_, _ = w.Write(wantBody)
	}))
	defer fastSrv.Close()

	slowSrv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		select {
		case <-time.After(2 * time.Second):
			w.WriteHeader(http.StatusOK)
		case <-r.Context().Done():
		}
	}))
	defer slowSrv.Close()

	t0 := time.Now()
	resp, err := app.raceRadioVariants(context.Background(), slowSrv.URL, fastSrv.URL)
	if err != nil {
		t.Fatalf("raceRadioVariants failed: %v", err)
	}
	defer resp.Body.Close()
	body, readErr := io.ReadAll(resp.Body)
	if readErr != nil {
		t.Fatalf("reading winner body failed: %v", readErr)
	}
	if ctxErr := <-winnerCanceled; ctxErr != nil {
		t.Fatalf("winning request context was canceled prematurely: %v", ctxErr)
	}
	if !bytes.Equal(body, wantBody) {
		t.Fatalf("winner body len = %d, want %d", len(body), len(wantBody))
	}
	if time.Since(t0) >= 500*time.Millisecond {
		t.Fatalf("race took too long: %v", time.Since(t0))
	}
}

func makeMP3Stream(prefixLen, frameCount int) []byte {
	var buf bytes.Buffer
	for i := 0; i < prefixLen; i++ {
		buf.WriteByte(byte((i*37 + 13) & 0x7F))
	}
	frame := make([]byte, 192)
	frame[0] = 0xFF
	frame[1] = 0xFB
	frame[2] = 0x54
	frame[3] = 0x64
	for i := 0; i < frameCount; i++ {
		buf.Write(frame)
	}
	return buf.Bytes()
}

func TestRadioRaceSkipsStalled200OKAndAlignsMP3(t *testing.T) {
	// 1. Verify findAudioFrameSync on garbage+MP3, already aligned MP3, and ID3.
	raw := makeMP3Stream(108, 80)
	if got := findAudioFrameSync(raw, "audio/mpeg"); got != 108 {
		t.Fatalf("findAudioFrameSync offset = %d, want 108", got)
	}
	aligned := makeMP3Stream(0, 10)
	if got := findAudioFrameSync(aligned, "audio/mpeg"); got != 0 {
		t.Fatalf("findAudioFrameSync aligned = %d, want 0", got)
	}
	id3 := append([]byte("ID3\x04\x00\x00\x00\x00\x00\x00"), raw...)
	if got := findAudioFrameSync(id3, "audio/mpeg"); got != 0 {
		t.Fatalf("findAudioFrameSync ID3 = %d, want 0", got)
	}

	dir := t.TempDir()
	logger := NewLogger(dir)
	defer logger.Close()
	app := NewApp(dir, 18891, logger)
	defer app.closeAllPreopened()

	// 2. Stalled 200 OK server must lose the race to a healthy streaming server.
	stalledSrv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		w.Header().Set("Content-Type", "audio/mpeg")
		w.WriteHeader(http.StatusOK)
		if f, ok := w.(http.Flusher); ok {
			f.Flush()
		}
		<-r.Context().Done()
	}))
	defer stalledSrv.Close()

	goodSrv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		w.Header().Set("Content-Type", "audio/mpeg")
		w.WriteHeader(http.StatusOK)
		if f, ok := w.(http.Flusher); ok {
			f.Flush()
		}
		time.Sleep(80 * time.Millisecond)
		_, _ = w.Write(raw)
	}))
	defer goodSrv.Close()

	resp, err := app.raceRadioVariants(context.Background(), stalledSrv.URL, goodSrv.URL)
	if err != nil {
		t.Fatalf("raceRadioVariants failed: %v", err)
	}
	defer resp.Body.Close()
	gotBody, err := io.ReadAll(resp.Body)
	if err != nil {
		t.Fatalf("reading winning radio body failed: %v", err)
	}
	if !bytes.Equal(gotBody, raw) {
		t.Fatalf("winner body mismatch: got %d bytes, want %d", len(gotBody), len(raw))
	}

	// 3. preopenDirectStreamOnce must align MP3 sync and discard leading garbage.
	ps, err := app.preopenDirectStreamOnce(context.Background(), goodSrv.URL, true)
	if err != nil {
		t.Fatalf("preopenDirectStreamOnce goodSrv failed: %v", err)
	}
	defer app.closePreopened(ps)
	if ps.syncSkip != 108 {
		t.Fatalf("ps.syncSkip = %d, want 108", ps.syncSkip)
	}
	head, _ := ps.br.Peek(4)
	if !bytes.Equal(head, []byte{0xFF, 0xFB, 0x54, 0x64}) {
		t.Fatalf("aligned head = %x, want fffb5464", head)
	}

	// 4. preopenDirectStreamOnce must NOT return a cancelled/timed-out partial stream.
	partialStallSrv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		w.Header().Set("Content-Type", "audio/mpeg")
		w.WriteHeader(http.StatusOK)
		_, _ = w.Write(bytes.Repeat([]byte{0x11}, 500))
		if f, ok := w.(http.Flusher); ok {
			f.Flush()
		}
		<-r.Context().Done()
	}))
	defer partialStallSrv.Close()

	prevTimeout := radioPreopenTimeout
	radioPreopenTimeout = 250 * time.Millisecond
	defer func() { radioPreopenTimeout = prevTimeout }()

	psStall, stallErr := app.preopenDirectStreamOnce(context.Background(), partialStallSrv.URL, true)
	if psStall != nil {
		app.closePreopened(psStall)
		t.Fatalf("expected nil preopenedStream on timed-out partial stream")
	}
	if stallErr == nil {
		t.Fatalf("expected timeout error on partial stalled stream")
	}
}

func TestRadioRelayServesMultipleConnectionsWithoutUpstreamRedial(t *testing.T) {
	var hits atomic.Int32
	prefix := makeMP3Stream(108, 70)
	chunk := makeMP3Stream(0, 10)
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		hits.Add(1)
		time.Sleep(200 * time.Millisecond)
		w.Header().Set("Content-Type", "audio/mpeg")
		w.WriteHeader(http.StatusOK)
		flusher, _ := w.(http.Flusher)
		_, _ = w.Write(prefix)
		if flusher != nil {
			flusher.Flush()
		}
		ticker := time.NewTicker(15 * time.Millisecond)
		defer ticker.Stop()
		for {
			select {
			case <-r.Context().Done():
				return
			case <-ticker.C:
				if _, err := w.Write(chunk); err != nil {
					return
				}
				if flusher != nil {
					flusher.Flush()
				}
			}
		}
	}))
	defer srv.Close()

	dir := t.TempDir()
	logger := NewLogger(dir)
	defer logger.Close()
	app := NewApp(dir, 18892, logger)
	defer app.closeAllPreopened()

	entry := app.registerMedia("radio", "relaytest1", srv.URL, "测试电台", "新闻", "", "mp3", "audio/mpeg", "")
	relay, skip, err := app.startRadioRelay(context.Background(), entry.Token, srv.URL)
	if err != nil {
		t.Fatalf("startRadioRelay failed: %v", err)
	}
	if relay == nil {
		t.Fatalf("expected non-nil radioRelay")
	}
	if skip != 108 {
		t.Fatalf("relay syncSkip = %d, want 108", skip)
	}
	if got := hits.Load(); got != 1 {
		t.Fatalf("upstream hits after startRadioRelay = %d, want 1", got)
	}

	readAtLeast := func(rangeHdr string, minBytes int) ([]byte, http.Header, time.Duration, <-chan error) {
		mux := http.NewServeMux()
		mux.HandleFunc("/audio/", app.handleAudio)
		proxy := httptest.NewServer(mux)
		t.Cleanup(proxy.Close)

		reqCtx, reqCancel := context.WithCancel(context.Background())
		req, _ := http.NewRequestWithContext(reqCtx, http.MethodGet, proxy.URL+"/audio/"+entry.Token+".mp3", nil)
		if rangeHdr != "" {
			req.Header.Set("Range", rangeHdr)
		}
		t0 := time.Now()
		resp, doErr := (&http.Client{}).Do(req)
		if doErr != nil {
			reqCancel()
			t.Fatalf("proxy GET failed: %v", doErr)
		}
		buf := make([]byte, minBytes)
		_, readErr := io.ReadFull(resp.Body, buf)
		elapsed := time.Since(t0)
		if readErr != nil {
			_ = resp.Body.Close()
			reqCancel()
			t.Fatalf("proxy ReadFull failed: %v", readErr)
		}
		done := make(chan error, 1)
		if rangeHdr == "bytes=0-" {
			// Caller will stop relay and wait for this connection to exit cleanly.
			go func() {
				_, e := io.Copy(io.Discard, resp.Body)
				_ = resp.Body.Close()
				reqCancel()
				done <- e
			}()
		} else {
			_ = resp.Body.Close()
			reqCancel()
			close(done)
		}
		return buf, resp.Header, elapsed, done
	}

	// Connection #1 (avformat_open_input)
	buf1, hdr1, elapsed1, _ := readAtLeast("", 12288)
	if elapsed1 >= 100*time.Millisecond {
		t.Fatalf("connection #1 too slow: %v", elapsed1)
	}
	if !bytes.Equal(buf1[:4], []byte{0xFF, 0xFB, 0x54, 0x64}) {
		t.Fatalf("connection #1 head = %x, want fffb5464", buf1[:4])
	}
	if ar := hdr1.Get("Accept-Ranges"); ar != "none" {
		t.Fatalf("connection #1 Accept-Ranges = %q, want none", ar)
	}

	// Connection #2 (AudioCodecOpen unconditional avformat_seek_file(0))
	buf2, hdr2, elapsed2, done2 := readAtLeast("bytes=0-", 12288)
	if elapsed2 >= 100*time.Millisecond {
		t.Fatalf("connection #2 too slow: %v", elapsed2)
	}
	if !bytes.Equal(buf2[:4], []byte{0xFF, 0xFB, 0x54, 0x64}) {
		t.Fatalf("connection #2 head = %x, want fffb5464", buf2[:4])
	}
	if ar := hdr2.Get("Accept-Ranges"); ar != "none" {
		t.Fatalf("connection #2 Accept-Ranges = %q, want none", ar)
	}
	if got := hits.Load(); got != 1 {
		t.Fatalf("upstream redialed! hits = %d, want 1", got)
	}

	app.stopRadioRelay()
	select {
	case <-done2:
	case <-time.After(2 * time.Second):
		t.Fatalf("connection #2 did not exit after stopRadioRelay")
	}
}

func TestRadioRelayKeepAliveAndUpstreamStallReconnect(t *testing.T) {
	prevKA := radioKeepAliveInterval
	prevStall := radioUpstreamStallTimeout
	prevMaxIdle := radioMaxKeepAliveIdle
	radioKeepAliveInterval = 60 * time.Millisecond
	radioUpstreamStallTimeout = 300 * time.Millisecond
	radioMaxKeepAliveIdle = 5 * time.Second
	defer func() {
		radioKeepAliveInterval = prevKA
		radioUpstreamStallTimeout = prevStall
		radioMaxKeepAliveIdle = prevMaxIdle
	}()

	var hits atomic.Int32
	initialFrames := makeMP3Stream(108, 70) // 192B * 70 = 13440B of zero-payload frames
	markerFrame := make([]byte, 192)
	markerFrame[0] = 0xFF
	markerFrame[1] = 0xFB
	markerFrame[2] = 0x54
	markerFrame[3] = 0x64
	for i := 4; i < len(markerFrame); i++ {
		markerFrame[i] = 0x2A
	}
	reconnFrames := bytes.Repeat(markerFrame, 80)

	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		hit := hits.Add(1)
		w.Header().Set("Content-Type", "audio/mpeg")
		w.WriteHeader(http.StatusOK)
		flusher, _ := w.(http.Flusher)
		if hit == 1 {
			_, _ = w.Write(initialFrames)
			if flusher != nil {
				flusher.Flush()
			}
			// Simulate silent half-open TCP stall until watchdog cancels context.
			<-r.Context().Done()
			return
		}
		_, _ = w.Write(reconnFrames)
		if flusher != nil {
			flusher.Flush()
		}
		ticker := time.NewTicker(15 * time.Millisecond)
		defer ticker.Stop()
		for {
			select {
			case <-r.Context().Done():
				return
			case <-ticker.C:
				if _, err := w.Write(markerFrame); err != nil {
					return
				}
				if flusher != nil {
					flusher.Flush()
				}
			}
		}
	}))
	defer srv.Close()

	dir := t.TempDir()
	logger := NewLogger(dir)
	defer logger.Close()
	app := NewApp(dir, 18893, logger)
	defer app.closeAllPreopened()

	entry := app.registerMedia("radio", "relaystall1", srv.URL, "保活测试电台", "新闻", "", "mp3", "audio/mpeg", "")
	relay, _, err := app.startRadioRelay(context.Background(), entry.Token, srv.URL)
	if err != nil {
		t.Fatalf("startRadioRelay failed: %v", err)
	}
	if len(relay.silentFrame) != 192 || !bytes.Equal(relay.silentFrame[:4], []byte{0xFF, 0xFB, 0x54, 0x64}) {
		t.Fatalf("unexpected silentFrame: len=%d head=%x", len(relay.silentFrame), relay.silentFrame[:min(4, len(relay.silentFrame))])
	}

	mux := http.NewServeMux()
	mux.HandleFunc("/audio/", app.handleAudio)
	proxy := httptest.NewServer(mux)
	defer proxy.Close()

	reqCtx, reqCancel := context.WithCancel(context.Background())
	defer reqCancel()
	req, _ := http.NewRequestWithContext(reqCtx, http.MethodGet, proxy.URL+"/audio/"+entry.Token+".mp3", nil)
	resp, err := (&http.Client{}).Do(req)
	if err != nil {
		t.Fatalf("proxy GET failed: %v", err)
	}
	defer resp.Body.Close()

	// Drain initial burst (13440 bytes).
	initBuf := make([]byte, 13440)
	if _, err := io.ReadFull(resp.Body, initBuf); err != nil {
		t.Fatalf("reading initial burst failed: %v", err)
	}
	if !bytes.Equal(initBuf[:4], []byte{0xFF, 0xFB, 0x54, 0x64}) {
		t.Fatalf("initial burst misaligned: %x", initBuf[:4])
	}

	// During the 300ms upstream stall, keep-alive frame (192B zero payload) must arrive.
	kaBuf := make([]byte, 192)
	if _, err := io.ReadFull(resp.Body, kaBuf); err != nil {
		t.Fatalf("reading keep-alive frame failed: %v", err)
	}
	if !bytes.Equal(kaBuf[:4], []byte{0xFF, 0xFB, 0x54, 0x64}) || kaBuf[10] != 0x00 {
		t.Fatalf("expected silent MP3 keep-alive frame, got head=%x byte10=%02x", kaBuf[:4], kaBuf[10])
	}

	// Wait for watchdog-triggered reconnect and verify marker frames (0x2A) arrive on the SAME connection.
	deadline := time.Now().Add(2 * time.Second)
	foundMarker := false
	tmp := make([]byte, 4096)
	markerNeedle := bytes.Repeat([]byte{0x2A}, 32)
	for time.Now().Before(deadline) {
		n, rerr := resp.Body.Read(tmp)
		if n > 0 && bytes.Contains(tmp[:n], markerNeedle) {
			foundMarker = true
			break
		}
		if rerr != nil {
			t.Fatalf("stream ended before reconnect marker arrived: %v", rerr)
		}
	}
	if !foundMarker {
		t.Fatalf("did not receive marker frames after upstream stall reconnect (hits=%d)", hits.Load())
	}
	if got := hits.Load(); got < 2 {
		t.Fatalf("expected upstream reconnect hit >= 2, got %d", got)
	}
}

func TestMP3FrameAssemblerNoPartialSplices(t *testing.T) {
	stream := makeMP3Stream(108, 5) // 108B garbage + 5 * 192B frames
	chunkSizes := []int{70, 130, 250, 500}
	var asm mp3FrameAssembler
	var totalOut []byte
	pos := 0
	for _, sz := range chunkSizes {
		end := pos + sz
		if end > len(stream) {
			end = len(stream)
		}
		emitted := asm.push(stream[pos:end])
		pos = end
		if len(emitted)%192 != 0 {
			t.Fatalf("emitted len=%d not multiple of 192", len(emitted))
		}
		for i := 0; i < len(emitted); i += 192 {
			if !bytes.Equal(emitted[i:i+4], []byte{0xFF, 0xFB, 0x54, 0x64}) {
				t.Fatalf("emitted frame header = %x, want fffb5464", emitted[i:i+4])
			}
		}
		totalOut = append(totalOut, emitted...)
	}
	if pos < len(stream) {
		emitted := asm.push(stream[pos:])
		if len(emitted)%192 != 0 {
			t.Fatalf("final emitted len=%d not multiple of 192", len(emitted))
		}
		for i := 0; i < len(emitted); i += 192 {
			if !bytes.Equal(emitted[i:i+4], []byte{0xFF, 0xFB, 0x54, 0x64}) {
				t.Fatalf("final frame header = %x, want fffb5464", emitted[i:i+4])
			}
		}
		totalOut = append(totalOut, emitted...)
	}
	if len(totalOut) != 5*192 {
		t.Fatalf("total emitted bytes = %d, want %d (5 frames)", len(totalOut), 5*192)
	}

	// Partial 100B followed by reset() and a single 192B frame must emit only the clean frame.
	partial := makeMP3Stream(0, 1)[:100]
	if got := asm.push(partial); len(got) != 0 {
		t.Fatalf("expected no output for partial 100B frame, got %d bytes", len(got))
	}
	asm.reset()
	cleanFrame := makeMP3Stream(0, 1)
	got := asm.push(cleanFrame)
	if !bytes.Equal(got, cleanFrame) {
		t.Fatalf("post-reset emitted len=%d, want clean 192B frame", len(got))
	}
}

func TestMP3SilentFrameAndMuteResume(t *testing.T) {
	// 1. buildSilentMP3Frame must keep side_info zeroed and fill main_data with 0xFF.
	sil := buildSilentMP3Frame(nil)
	if len(sil) != 192 || !bytes.Equal(sil[:4], []byte{0xFF, 0xFB, 0x54, 0x64}) {
		t.Fatalf("unexpected silent frame header/len: len=%d head=%x", len(sil), sil[:4])
	}
	for i := 4; i < 36; i++ {
		if sil[i] != 0x00 {
			t.Fatalf("silent side_info[%d] = %02x, want 00", i, sil[i])
		}
	}
	for i := 36; i < 192; i++ {
		if sil[i] != 0xFF {
			t.Fatalf("silent main_data[%d] = %02x, want ff", i, sil[i])
		}
	}

	// 2. muteMP3FramesKeepMain zeros side_info on first 4 frames while preserving main_data, leaving frame 5 untouched.
	makeFilledFrame := func() []byte {
		f := make([]byte, 192)
		f[0] = 0xFF
		f[1] = 0xFB
		f[2] = 0x54
		f[3] = 0x64
		for i := 4; i < len(f); i++ {
			f[i] = 0x2A
		}
		return f
	}
	stream := bytes.Repeat(makeFilledFrame(), 5)
	if got := muteMP3FramesKeepMain(stream, 4); got != 4 {
		t.Fatalf("muteMP3FramesKeepMain muted = %d, want 4", got)
	}
	for idx := 0; idx < 4; idx++ {
		base := idx * 192
		for i := 4; i < 36; i++ {
			if stream[base+i] != 0x00 {
				t.Fatalf("frame %d side_info[%d] = %02x, want 00", idx, i, stream[base+i])
			}
		}
		for i := 36; i < 192; i++ {
			if stream[base+i] != 0x2A {
				t.Fatalf("frame %d main_data[%d] = %02x, want 2a", idx, i, stream[base+i])
			}
		}
	}
	for i := 4; i < 192; i++ {
		if stream[4*192+i] != 0x2A {
			t.Fatalf("frame 4 byte %d = %02x, want untouched 2a", i, stream[4*192+i])
		}
	}

	// 3. mp3FrameAssembler.reset() must mute side_info on first 4 post-reset frames only.
	var asm mp3FrameAssembler
	asm.reset()
	out := asm.push(bytes.Repeat(makeFilledFrame(), 5))
	if len(out) != 5*192 {
		t.Fatalf("post-reset out len = %d, want %d", len(out), 5*192)
	}
	for idx := 0; idx < 4; idx++ {
		base := idx * 192
		for i := 4; i < 36; i++ {
			if out[base+i] != 0x00 {
				t.Fatalf("asm frame %d side_info[%d] = %02x, want 00", idx, i, out[base+i])
			}
		}
		for i := 36; i < 192; i++ {
			if out[base+i] != 0x2A {
				t.Fatalf("asm frame %d main_data[%d] = %02x, want 2a", idx, i, out[base+i])
			}
		}
	}
	for i := 4; i < 192; i++ {
		if out[4*192+i] != 0x2A {
			t.Fatalf("asm frame 4 byte %d = %02x, want untouched 2a", i, out[4*192+i])
		}
	}
}

func makeIndexedMP3(id3PayloadLen int, withInfoTOC bool, frameCount int) []byte {
	var buf bytes.Buffer
	if id3PayloadLen > 0 {
		buf.WriteString("ID3")
		buf.WriteByte(4)
		buf.WriteByte(0)
		buf.WriteByte(0)
		buf.WriteByte(byte((id3PayloadLen >> 21) & 0x7F))
		buf.WriteByte(byte((id3PayloadLen >> 14) & 0x7F))
		buf.WriteByte(byte((id3PayloadLen >> 7) & 0x7F))
		buf.WriteByte(byte(id3PayloadLen & 0x7F))
		buf.Write(bytes.Repeat([]byte{0x00}, id3PayloadLen))
	}
	if withInfoTOC {
		f := make([]byte, 192)
		f[0] = 0xFF
		f[1] = 0xFB
		f[2] = 0x54 // 64kbps MPEG1 L3 48kHz -> 192B/frame, 1152 samples/frame
		f[3] = 0x64
		pos := 36 // 4 + 32 stereo side info
		copy(f[pos:pos+4], []byte("Info"))
		binary.BigEndian.PutUint32(f[pos+4:pos+8], 0x07) // frames | bytes | toc
		binary.BigEndian.PutUint32(f[pos+8:pos+12], uint32(frameCount))
		binary.BigEndian.PutUint32(f[pos+12:pos+16], uint32(frameCount*192))
		for i := 0; i < 100; i++ {
			f[pos+16+i] = byte(i * 256 / 100)
		}
		buf.Write(f)
	}
	for i := 0; i < frameCount; i++ {
		f := make([]byte, 192)
		f[0] = 0xFF
		f[1] = 0xFB
		f[2] = 0x54
		f[3] = 0x64
		binary.BigEndian.PutUint32(f[4:8], uint32(i))
		buf.Write(f)
	}
	return buf.Bytes()
}

func makeRangeMP3Server(t *testing.T, data []byte, hits *atomic.Int32, ranges *[]string, mu *sync.Mutex) *httptest.Server {
	t.Helper()
	return httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		if hits != nil {
			hits.Add(1)
		}
		rng := r.Header.Get("Range")
		if mu != nil && ranges != nil {
			mu.Lock()
			*ranges = append(*ranges, rng)
			mu.Unlock()
		}
		w.Header().Set("Content-Type", "audio/mpeg")
		w.Header().Set("Accept-Ranges", "bytes")
		if strings.HasPrefix(rng, "bytes=") {
			spec := strings.TrimPrefix(rng, "bytes=")
			parts := strings.SplitN(spec, "-", 2)
			start, err := strconv.ParseInt(parts[0], 10, 64)
			if err != nil || start < 0 || start >= int64(len(data)) {
				w.WriteHeader(http.StatusRequestedRangeNotSatisfiable)
				return
			}
			end := int64(len(data) - 1)
			if len(parts) == 2 && parts[1] != "" {
				if e, eerr := strconv.ParseInt(parts[1], 10, 64); eerr == nil && e < end {
					end = e
				}
			}
			w.Header().Set("Content-Range", fmt.Sprintf("bytes %d-%d/%d", start, end, len(data)))
			w.Header().Set("Content-Length", strconv.FormatInt(end-start+1, 10))
			w.WriteHeader(http.StatusPartialContent)
			_, _ = w.Write(data[start : end+1])
			return
		}
		w.Header().Set("Content-Length", strconv.Itoa(len(data)))
		w.WriteHeader(http.StatusOK)
		_, _ = w.Write(data)
	}))
}

func TestMP3HeadMetaAndSeekOffset(t *testing.T) {
	// 1. ID3v2 + Info TOC frame
	data := makeIndexedMP3(110, true, 500)
	meta, id3End, parsed := parseMP3HeadMeta(data[:4096], int64(len(data)))
	if !parsed {
		t.Fatalf("expected Info TOC MP3 header parsed")
	}
	if id3End != 120 {
		t.Fatalf("id3End = %d, want 120", id3End)
	}
	if !meta.hasTOC {
		t.Fatalf("expected hasTOC=true")
	}
	if meta.dataStart != 120+192 {
		t.Fatalf("dataStart = %d, want %d", meta.dataStart, 120+192)
	}
	if meta.bitrateBps != 64000 || meta.sampleRate != 48000 {
		t.Fatalf("unexpected bitrate/rate: %d/%d", meta.bitrateBps, meta.sampleRate)
	}
	off, method := meta.calcSeekByteOffset(int(meta.durationSec/2), 0)
	if method != "toc" {
		t.Fatalf("method = %q, want toc", method)
	}
	wantMid := meta.dataStart + int64(len(data)-int(meta.dataStart))/2
	if off < wantMid-1000 || off > wantMid+1000 {
		t.Fatalf("toc midpoint offset = %d, want ~%d", off, wantMid)
	}

	// 2. Linear CBR fallback without Xing/Info header (500 frames * 192B = 96000B = 12.0s exact)
	cbr := makeIndexedMP3(0, false, 500)
	cbrMeta, _, cbrParsed := parseMP3HeadMeta(cbr[:4096], int64(len(cbr)))
	if !cbrParsed || cbrMeta.hasTOC {
		t.Fatalf("expected parsed CBR without TOC: parsed=%v hasTOC=%v", cbrParsed, cbrMeta.hasTOC)
	}
	cbrOff, cbrMethod := cbrMeta.calcSeekByteOffset(3, 0)
	if cbrMethod != "linear" {
		t.Fatalf("method = %q, want linear", cbrMethod)
	}
	wantQuarter := int64(len(cbr)) / 4
	if cbrOff < wantQuarter-500 || cbrOff > wantQuarter+500 {
		t.Fatalf("linear quarter offset = %d, want ~%d", cbrOff, wantQuarter)
	}

	// 3. Large ID3v2 (>16KB) triggers post-ID3 Range probe
	bigID3 := makeIndexedMP3(20000, false, 200)
	var ranges []string
	var mu sync.Mutex
	srv := makeRangeMP3Server(t, bigID3, nil, &ranges, &mu)
	defer srv.Close()

	dir := t.TempDir()
	logger := NewLogger(dir)
	defer logger.Close()
	app := NewApp(dir, 18894, logger)
	gotMeta, err := app.ensureMP3SeekMeta(context.Background(), "bigid3", srv.URL+"/big.mp3")
	if err != nil {
		t.Fatalf("ensureMP3SeekMeta failed: %v", err)
	}
	if gotMeta.dataStart < 20010 || gotMeta.bitrateBps != 64000 {
		t.Fatalf("unexpected big-ID3 meta: %+v", gotMeta)
	}
	if len(ranges) < 2 || !strings.HasPrefix(ranges[1], "bytes=20010-") {
		t.Fatalf("expected post-ID3 probe range, got %v", ranges)
	}
}

func TestMP3ProxyByteOffsetSeekAndHeadCache(t *testing.T) {
	// 1200 frames * 192B = 230,400B (>128KB slicedHeadMaxBytes) so Request #2 tests BOTH head cache AND continuation!
	data := makeIndexedMP3(110, true, 1200)
	var hits atomic.Int32
	var ranges []string
	var mu sync.Mutex
	srv := makeRangeMP3Server(t, data, &hits, &ranges, &mu)
	defer srv.Close()

	dir := t.TempDir()
	logger := NewLogger(dir)
	defer logger.Close()
	app := NewApp(dir, 18895, logger)
	defer app.closeAllPreopened()

	entry := app.registerMedia("podcast", "mp3seek1", srv.URL+"/ep.mp3", "测试MP3", "机核", "", "mp3", "audio/mpeg", "")

	mux := http.NewServeMux()
	mux.HandleFunc("/audio/", app.handleAudio)
	proxy := httptest.NewServer(mux)
	defer proxy.Close()

	// Request #1: cold seek to 10s (total dur = 1200 * 1152 / 48000 = 28.8s)
	resp1, err := http.Get(proxy.URL + "/audio/" + entry.Token + ".mp3?seek=10&dur=29")
	if err != nil {
		t.Fatalf("req1 failed: %v", err)
	}
	body1, _ := io.ReadAll(resp1.Body)
	_ = resp1.Body.Close()
	if resp1.StatusCode != http.StatusOK {
		t.Fatalf("req1 status = %d, want 200", resp1.StatusCode)
	}
	if ar := resp1.Header.Get("Accept-Ranges"); ar != "none" {
		t.Fatalf("req1 Accept-Ranges = %q, want none", ar)
	}
	if len(body1) < 100000 || !bytes.Equal(body1[:4], []byte{0xFF, 0xFB, 0x54, 0x64}) {
		t.Fatalf("req1 bad body: len=%d head=%x", len(body1), body1[:min(4, len(body1))])
	}
	// Verify body1 matches exact slice of upstream data
	wantIdx := bytes.Index(data, body1[:32])
	if wantIdx < 312 {
		t.Fatalf("req1 body did not align into upstream audio body (idx=%d)", wantIdx)
	}
	if !bytes.Equal(body1, data[wantIdx:]) {
		t.Fatalf("req1 body bytes differ from upstream slice")
	}

	// Request #2: same seek hits warm slicedHead cache (128KB) and continues seamlessly via Range
	t0 := time.Now()
	resp2, err := http.Get(proxy.URL + "/audio/" + entry.Token + ".mp3?seek=10&dur=29")
	if err != nil {
		t.Fatalf("req2 failed: %v", err)
	}
	headBuf := make([]byte, 32<<10)
	if _, err := io.ReadFull(resp2.Body, headBuf); err != nil {
		_ = resp2.Body.Close()
		t.Fatalf("req2 head read failed: %v", err)
	}
	firstReadElapsed := time.Since(t0)
	rest2, _ := io.ReadAll(resp2.Body)
	_ = resp2.Body.Close()
	body2 := append(headBuf, rest2...)
	if resp2.StatusCode != http.StatusOK {
		t.Fatalf("req2 status = %d, want 200", resp2.StatusCode)
	}
	if firstReadElapsed >= 100*time.Millisecond {
		t.Fatalf("req2 warm head cache too slow: %v", firstReadElapsed)
	}
	if !bytes.Equal(body2, body1) {
		t.Fatalf("req2 body mismatch vs req1 (len2=%d len1=%d)", len(body2), len(body1))
	}

	// Verify preopenMP3SeekSlice handoff (Branch 1)
	if err := app.preopenMP3SeekSlice(context.Background(), entry.Token, srv.URL+"/ep.mp3", 14, 29); err != nil {
		t.Fatalf("preopenMP3SeekSlice failed: %v", err)
	}
	resp3, err := http.Get(proxy.URL + "/audio/" + entry.Token + ".mp3?seek=14&dur=29")
	if err != nil {
		t.Fatalf("req3 failed: %v", err)
	}
	body3, _ := io.ReadAll(resp3.Body)
	_ = resp3.Body.Close()
	if resp3.StatusCode != http.StatusOK || !bytes.Equal(body3[:4], []byte{0xFF, 0xFB, 0x54, 0x64}) {
		t.Fatalf("req3 preopen seek failed: status=%d len=%d", resp3.StatusCode, len(body3))
	}
}

func TestCancelAllActiveStreamsAcrossTokens(t *testing.T) {
	started := make(chan struct{})
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		w.Header().Set("Content-Type", "audio/mpeg")
		w.WriteHeader(http.StatusOK)
		flusher, _ := w.(http.Flusher)
		_, _ = w.Write(bytes.Repeat([]byte{0x55}, 4096))
		if flusher != nil {
			flusher.Flush()
		}
		select {
		case <-started:
		default:
			close(started)
		}
		<-r.Context().Done()
	}))
	defer srv.Close()

	dir := t.TempDir()
	logger := NewLogger(dir)
	defer logger.Close()
	app := NewApp(dir, 18896, logger)
	defer app.closeAllPreopened()

	entryA := app.registerMedia("podcast", "cancelA", srv.URL+"/a.mp3", "A", "Feed", "", "mp3", "audio/mpeg", "")

	mux := http.NewServeMux()
	mux.HandleFunc("/audio/", app.handleAudio)
	proxy := httptest.NewServer(mux)
	defer proxy.Close()

	done := make(chan error, 1)
	go func() {
		resp, err := http.Get(proxy.URL + "/audio/" + entryA.Token + ".mp3")
		if err != nil {
			done <- err
			return
		}
		_, rerr := io.Copy(io.Discard, resp.Body)
		_ = resp.Body.Close()
		done <- rerr
	}()

	select {
	case <-started:
	case <-time.After(2 * time.Second):
		t.Fatalf("stream A never started")
	}
	deadline := time.Now().Add(time.Second)
	for atomic.LoadInt32(&app.activeStreams) == 0 && time.Now().Before(deadline) {
		time.Sleep(10 * time.Millisecond)
	}
	if atomic.LoadInt32(&app.activeStreams) != 1 {
		t.Fatalf("activeStreams = %d, want 1", atomic.LoadInt32(&app.activeStreams))
	}

	app.cancelAllActiveStreams()

	select {
	case <-done:
	case <-time.After(1 * time.Second):
		t.Fatalf("stream A was not canceled promptly by cancelAllActiveStreams")
	}
}

func makeADTSAACFrame(frameLen int, fill byte) []byte {
	f := make([]byte, frameLen)
	f[0] = 0xFF
	f[1] = 0xF9
	f[2] = 0x58
	f[3] = 0x80 | byte((frameLen>>11)&0x03)
	f[4] = byte((frameLen >> 3) & 0xFF)
	f[5] = byte(((frameLen & 0x07) << 5) | 0x1F)
	f[6] = 0xFC
	for i := 7; i < frameLen; i++ {
		f[i] = fill
	}
	return f
}

func makeTSSegmentWithADTS(adtsPayload []byte) []byte {
	var out bytes.Buffer
	writePkt := func(pid int, pusi bool, payload []byte) {
		pkt := make([]byte, 188)
		pkt[0] = 0x47
		pkt[1] = byte((pid >> 8) & 0x1F)
		if pusi {
			pkt[1] |= 0x40
		}
		pkt[2] = byte(pid & 0xFF)
		pkt[3] = 0x10 // payload only
		copy(pkt[4:], payload)
		for i := 4 + len(payload); i < 188; i++ {
			pkt[i] = 0xFF
		}
		out.Write(pkt)
	}
	// PAT -> PMT PID 0x1001
	pat := []byte{
		0x00,                   // pointer_field
		0x00, 0xB0, 0x0D,       // table_id, section_length=13
		0x00, 0x01, 0xC1, 0x00, 0x00,
		0x00, 0x01, 0xF0, 0x01, // program 1 -> PID 0x1001
		0x00, 0x00, 0x00, 0x00,
	}
	writePkt(0x0000, true, pat)
	// PMT -> audio stream_type 0x0F PID 0x0101
	pmt := []byte{
		0x00,                   // pointer_field
		0x02, 0xB0, 0x12,       // table_id, section_length=18
		0x00, 0x01, 0xC1, 0x00, 0x00,
		0xE1, 0x01, 0xF0, 0x00, // PCR_PID, program_info_length=0
		0x0F, 0xE1, 0x01, 0xF0, 0x00, // ADTS AAC on PID 0x0101
		0x00, 0x00, 0x00, 0x00,
	}
	writePkt(0x1001, true, pmt)
	// PES audio packet(s)
	pes := append([]byte{0x00, 0x00, 0x01, 0xC0, 0x00, 0x00, 0x80, 0x00, 0x00}, adtsPayload...)
	first := true
	for off := 0; off < len(pes); off += 184 {
		end := off + 184
		if end > len(pes) {
			end = len(pes)
		}
		writePkt(0x0101, first, pes[off:end])
		first = false
	}
	return out.Bytes()
}

func TestQingtingHLSUpgradeAndRelay(t *testing.T) {
	if got := qingtingHLSURL("https://lhttp.qtfm.cn/live/1259/64k.mp3"); got != "http://ls.qingting.fm/live/1259/64k.m3u8" {
		t.Fatalf("qingtingHLSURL(qtfm) = %q", got)
	}
	if got := qingtingHLSURL("http://lhttp.qingting.fm/live/270/64k.mp3"); got != "http://ls.qingting.fm/live/270/64k.m3u8" {
		t.Fatalf("qingtingHLSURL(qingting) = %q", got)
	}
	if got := qingtingHLSURL("https://stream.radioparadise.com/mp3-128"); got != "" {
		t.Fatalf("non-qingting URL should return empty, got %q", got)
	}
	if got := qingtingHLSURL("https://lhttp.qtfm.cn/live/abc/64k.mp3"); got != "" {
		t.Fatalf("non-numeric station id should return empty, got %q", got)
	}

	// Build mock HLS server using protocol-relative //host/segN.ts URLs
	var seq atomic.Int32
	seq.Store(100)
	var segHits sync.Map // segName -> *atomic.Int32
	var srvURL string
	hlsSrv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		hostPort := strings.TrimPrefix(srvURL, "http://")
		if r.URL.Path == "/live/1259/64k.m3u8" {
			base := int(seq.Load())
			var sb strings.Builder
			sb.WriteString("#EXTM3U\n#EXT-X-VERSION:3\n#EXT-X-TARGETDURATION:4\n")
			sb.WriteString(fmt.Sprintf("#EXT-X-MEDIA-SEQUENCE:%d\n", base))
			for i := 0; i < 3; i++ {
				sb.WriteString("#EXTINF:4.0,\n")
				sb.WriteString(fmt.Sprintf("//%s/seg/%d.ts\n", hostPort, base+i))
			}
			w.Header().Set("Content-Type", "application/vnd.apple.mpegurl")
			_, _ = w.Write([]byte(sb.String()))
			return
		}
		if strings.HasPrefix(r.URL.Path, "/seg/") {
			name := strings.TrimPrefix(r.URL.Path, "/seg/")
			v, _ := segHits.LoadOrStore(name, &atomic.Int32{})
			v.(*atomic.Int32).Add(1)
			fill := byte(0x33)
			if name == "103.ts" {
				fill = 0x77
			}
			ts := makeTSSegmentWithADTS(bytes.Repeat(makeADTSAACFrame(128, fill), 20))
			w.Header().Set("Content-Type", "video/mp2t")
			_, _ = w.Write(ts)
			return
		}
		http.NotFound(w, r)
	}))
	defer hlsSrv.Close()
	srvURL = hlsSrv.URL

	dir := t.TempDir()
	logger := NewLogger(dir)
	defer logger.Close()
	app := NewApp(dir, 18897, logger)
	defer app.closeAllPreopened()

	entry := app.registerMedia("radio", "hlsrelay1", srvURL+"/live/1259/64k.m3u8", "HLS测试台", "新闻", "", "aac", "audio/aac", "hls")
	relay, err := app.startRadioRelayHLS(context.Background(), entry.Token, entry.URL, entry.URL)
	if err != nil {
		t.Fatalf("startRadioRelayHLS failed: %v", err)
	}
	if relay.ct != "audio/aac" {
		t.Fatalf("relay.ct = %q, want audio/aac", relay.ct)
	}

	mux := http.NewServeMux()
	mux.HandleFunc("/audio/", app.handleAudio)
	proxy := httptest.NewServer(mux)
	defer proxy.Close()

	// Conn #1 hits RAM immediately
	t1 := time.Now()
	resp1, err := http.Get(proxy.URL + "/audio/" + entry.Token + ".aac")
	if err != nil {
		t.Fatalf("conn1 failed: %v", err)
	}
	b1 := make([]byte, 512)
	if _, err := io.ReadFull(resp1.Body, b1); err != nil {
		_ = resp1.Body.Close()
		t.Fatalf("conn1 read failed: %v", err)
	}
	_ = resp1.Body.Close()
	if time.Since(t1) >= 100*time.Millisecond {
		t.Fatalf("conn1 too slow: %v", time.Since(t1))
	}
	if b1[0] != 0xFF || (b1[1]&0xF6) != 0xF0 {
		t.Fatalf("conn1 not ADTS aligned: %x", b1[:4])
	}

	// Conn #2 (AudioCodecOpen internal reopen) hits RAM immediately without re-downloading segments
	t2 := time.Now()
	resp2, err := http.Get(proxy.URL + "/audio/" + entry.Token + ".aac")
	if err != nil {
		t.Fatalf("conn2 failed: %v", err)
	}
	b2 := make([]byte, 512)
	if _, err := io.ReadFull(resp2.Body, b2); err != nil {
		_ = resp2.Body.Close()
		t.Fatalf("conn2 read failed: %v", err)
	}
	if time.Since(t2) >= 100*time.Millisecond {
		_ = resp2.Body.Close()
		t.Fatalf("conn2 too slow: %v", time.Since(t2))
	}
	if b2[0] != 0xFF || (b2[1]&0xF6) != 0xF0 {
		_ = resp2.Body.Close()
		t.Fatalf("conn2 not ADTS aligned: %x", b2[:4])
	}

	// Advance playlist to expose 103.ts (marker 0x77) and verify it arrives cleanly
	seq.Store(101)
	found77 := make(chan bool, 1)
	go func() {
		needle := bytes.Repeat([]byte{0x77}, 32)
		buf := make([]byte, 4096)
		for {
			n, rerr := resp2.Body.Read(buf)
			if n > 0 && bytes.Contains(buf[:n], needle) {
				found77 <- true
				return
			}
			if rerr != nil {
				found77 <- false
				return
			}
		}
	}()
	select {
	case ok := <-found77:
		_ = resp2.Body.Close()
		if !ok {
			t.Fatalf("stream ended before seg 103 (0x77) arrived")
		}
	case <-time.After(4 * time.Second):
		_ = resp2.Body.Close()
		t.Fatalf("timed out waiting for seg 103 (0x77)")
	}
	for _, segName := range []string{"100.ts", "101.ts", "102.ts", "103.ts"} {
		v, ok := segHits.Load(segName)
		if !ok || v.(*atomic.Int32).Load() != 1 {
			cnt := int32(0)
			if ok {
				cnt = v.(*atomic.Int32).Load()
			}
			t.Fatalf("segment %s hit count = %d, want 1 (monotonic dedup)", segName, cnt)
		}
	}
}

func TestNativeRoutesNoWebUI(t *testing.T) {
	dir := t.TempDir()
	logger := NewLogger(dir)
	defer logger.Close()
	app := NewApp(dir, 18895, logger)
	app.playerMode = "native"

	mux := http.NewServeMux()
	app.RegisterRoutes(mux)

	cases := []struct {
		method string
		path   string
		want   int
	}{
		{http.MethodGet, "/api/health", http.StatusOK},
		{http.MethodGet, "/", http.StatusNotFound},
		{http.MethodGet, "/api/status", http.StatusNotFound},
		{http.MethodPost, "/api/player/play", http.StatusNotFound},
	}
	for _, tc := range cases {
		req := httptest.NewRequest(tc.method, tc.path, strings.NewReader("{}"))
		rec := httptest.NewRecorder()
		mux.ServeHTTP(rec, req)
		if rec.Code != tc.want {
			t.Fatalf("%s %s status = %d, want %d", tc.method, tc.path, rec.Code, tc.want)
		}
	}
}

func TestKeepWriteDeadlineUnblocksStalledWrite(t *testing.T) {
	ctx, cancel := context.WithCancel(context.Background())
	handlerDone := make(chan error, 1)
	started := make(chan struct{})

	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		w.WriteHeader(http.StatusOK)
		if f, ok := w.(http.Flusher); ok {
			f.Flush()
		}
		stopDeadline := keepWriteDeadline(ctx, w)
		defer stopDeadline()
		close(started)

		// Infinite payload to fill the loopback TCP send buffer until ctx cancel interrupts Write.
		pr, pw := io.Pipe()
		go func() {
			defer pw.Close()
			chunk := bytes.Repeat([]byte{0x5A}, 32<<10)
			for {
				if ctx.Err() != nil {
					return
				}
				if _, err := pw.Write(chunk); err != nil {
					return
				}
			}
		}()
		handlerDone <- copyAndFlush(ctx, w, pr, true)
		_ = pr.Close()
	}))
	defer srv.Close()

	// Open raw TCP connection and never read the HTTP response body so TCP send buffer fills.
	conn, err := net.DialTimeout("tcp", srv.Listener.Addr().String(), time.Second)
	if err != nil {
		t.Fatalf("dial failed: %v", err)
	}
	defer conn.Close()
	if _, err := conn.Write([]byte("GET / HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n")); err != nil {
		t.Fatalf("write request failed: %v", err)
	}

	<-started
	// Give the server time to saturate the loopback socket buffer and block inside Write.
	time.Sleep(150 * time.Millisecond)

	t0 := time.Now()
	cancel()
	select {
	case herr := <-handlerDone:
		elapsed := time.Since(t0)
		if elapsed >= 500*time.Millisecond {
			t.Fatalf("keepWriteDeadline took too long to unblock write: %v (err=%v)", elapsed, herr)
		}
		if herr == nil {
			t.Fatalf("expected non-nil error after cancelling stalled write")
		}
	case <-time.After(1500 * time.Millisecond):
		t.Fatalf("handler remained blocked in Write after ctx cancel")
	}
}

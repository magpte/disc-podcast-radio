package main

import (
	"bufio"
	"bytes"
	"context"
	"crypto/tls"
	"encoding/binary"
	"errors"
	"fmt"
	"io"
	"mime"
	"net/http"
	"net/url"
	"os"
	"os/exec"
	"path"
	"path/filepath"
	"strconv"
	"strings"
	"sync"
	"sync/atomic"
	"time"
)

const maxPlaylistBytes = 4 << 20

// --- HTTP clients ---

func newHTTPClients() (*http.Client, *http.Client) {
	base := &http.Transport{
		Proxy:                 nil,
		DialContext:           dialIPv4First,
		ForceAttemptHTTP2:     false,
		MaxIdleConns:          8,
		MaxIdleConnsPerHost:   4,
		IdleConnTimeout:       30 * time.Second,
		TLSHandshakeTimeout:   12 * time.Second,
		ResponseHeaderTimeout: 18 * time.Second,
		ExpectContinueTimeout: 1 * time.Second,
		TLSClientConfig:       &tls.Config{MinVersion: tls.VersionTLS10},
	}
	insecureTransport := base.Clone()
	insecureTransport.TLSClientConfig = &tls.Config{
		InsecureSkipVerify: true, // fallback for players/streams with old or invalid certs
		MinVersion:         tls.VersionTLS10,
	}
	return &http.Client{Transport: base}, &http.Client{Transport: insecureTransport}
}

func isTLSError(err error) bool {
	if err == nil {
		return false
	}
	s := strings.ToLower(err.Error())
	return strings.Contains(s, "x509") || strings.Contains(s, "certificate") ||
		strings.Contains(s, "tls:") || strings.Contains(s, "handshake") ||
		strings.Contains(s, "server name")
}

// tlsBrokenHosts remembers hosts whose certificate does not verify (expired RTC
// or an old CA chain). Retrying the verifying client first costs an extra TLS
// handshake on every request, which is noticeable on the X2000 with a weak
// Wi-Fi link, so the fallback is remembered for the rest of the session.
var tlsBrokenHosts sync.Map // "host:port" -> struct{}

func (a *App) doWithFallback(req *http.Request) (*http.Response, error) {
	host := ""
	if req.URL != nil && req.URL.Scheme == "https" {
		host = req.URL.Host
		if _, broken := tlsBrokenHosts.Load(host); broken {
			return a.insecureClient.Do(req)
		}
	}
	resp, err := a.client.Do(req)
	if err == nil {
		return resp, nil
	}
	if req.Context().Err() != nil || !isTLSError(err) {
		return nil, err
	}
	if host != "" {
		if _, loaded := tlsBrokenHosts.LoadOrStore(host, struct{}{}); !loaded {
			a.log.Warnf("TLS 校验失败，本次运行内该主机改用兼容模式: %s (%v)", host, err)
		}
	} else {
		a.log.Warnf("TLS 校验失败，用兼容模式重试: %s (%v)", req.URL.Redacted(), err)
	}
	req2 := req.Clone(req.Context())
	if req.GetBody != nil {
		if body, berr := req.GetBody(); berr == nil {
			req2.Body = body
		}
	}
	return a.insecureClient.Do(req2)
}

func (a *App) fetchBytes(ctx context.Context, rawURL string, max int64) ([]byte, string, error) {
	if err := validateHTTPURL(rawURL); err != nil {
		return nil, "", err
	}
	req, err := http.NewRequestWithContext(ctx, http.MethodGet, rawURL, nil)
	if err != nil {
		return nil, "", err
	}
	req.Header.Set("User-Agent", userAgent)
	req.Header.Set("Accept", "*/*")
	resp, err := a.doWithFallback(req)
	if err != nil {
		return nil, "", err
	}
	defer resp.Body.Close()
	if resp.StatusCode < 200 || resp.StatusCode >= 300 {
		return nil, "", httpStatusError(resp)
	}
	ct := resp.Header.Get("Content-Type")
	data, err := io.ReadAll(io.LimitReader(resp.Body, max+1))
	if err != nil {
		return nil, ct, err
	}
	if int64(len(data)) > max {
		return nil, ct, fmt.Errorf("响应超过 %d 字节限制", max)
	}
	return data, ct, nil
}

func httpStatusError(resp *http.Response) error {
	excerpt, _ := io.ReadAll(io.LimitReader(resp.Body, 300))
	msg := fmt.Sprintf("HTTP %d %s", resp.StatusCode, http.StatusText(resp.StatusCode))
	if s := strings.TrimSpace(string(excerpt)); s != "" {
		s = strings.Join(strings.Fields(s), " ")
		if len(s) > 180 {
			s = s[:180] + "…"
		}
		msg += ": " + s
	}
	return errors.New(msg)
}

func validateHTTPURL(raw string) error {
	raw = strings.TrimSpace(raw)
	if raw == "" {
		return errors.New("音频地址为空")
	}
	u, err := url.Parse(raw)
	if err != nil {
		return fmt.Errorf("音频地址格式错误: %w", err)
	}
	if u.Scheme != "http" && u.Scheme != "https" {
		return fmt.Errorf("仅支持 http/https 地址，当前为 %q", u.Scheme)
	}
	if u.Host == "" {
		return errors.New("音频地址缺少主机名")
	}
	return nil
}

type preopenedStream struct {
	resp      *http.Response
	br        *bufio.Reader
	cancel    context.CancelFunc
	timer     *time.Timer
	finalURL  string
	ct        string
	syncSkip  int
	createdAt time.Time
}

var radioPreopenTimeout = 9 * time.Second

func unwrapRedirectParamURL(rawURL string) string {
	u, err := url.Parse(strings.TrimSpace(rawURL))
	if err != nil || !strings.EqualFold(u.Hostname(), "jt.ximalaya.com") {
		return ""
	}
	target := strings.TrimSpace(u.Query().Get("jt"))
	if target == "" {
		return ""
	}
	lower := strings.ToLower(target)
	if !strings.HasPrefix(lower, "http://") && !strings.HasPrefix(lower, "https://") {
		return ""
	}
	if err := validateHTTPURL(target); err != nil {
		return ""
	}
	return target
}

func (a *App) closePreopened(ps *preopenedStream) {
	if ps == nil {
		return
	}
	if ps.timer != nil {
		ps.timer.Stop()
	}
	if ps.cancel != nil {
		ps.cancel()
	}
	if ps.resp != nil && ps.resp.Body != nil {
		_ = ps.resp.Body.Close()
	}
}

func (a *App) storePreopened(token string, ps *preopenedStream) {
	if token == "" || ps == nil {
		a.closePreopened(ps)
		return
	}
	ps.timer = time.AfterFunc(15*time.Second, func() {
		a.preopenMu.Lock()
		cur, ok := a.preopened[token]
		if ok && cur == ps {
			delete(a.preopened, token)
		} else {
			cur = nil
		}
		a.preopenMu.Unlock()
		if cur != nil {
			a.closePreopened(cur)
		}
	})
	a.preopenMu.Lock()
	old := a.preopened[token]
	a.preopened[token] = ps
	a.preopenMu.Unlock()
	if old != nil && old != ps {
		a.closePreopened(old)
	}
}

func (a *App) takePreopened(token string) *preopenedStream {
	if token == "" {
		return nil
	}
	a.preopenMu.Lock()
	ps, ok := a.preopened[token]
	if ok {
		delete(a.preopened, token)
	}
	a.preopenMu.Unlock()
	if ok && ps != nil && ps.timer != nil {
		ps.timer.Stop()
	}
	return ps
}

func (a *App) closeAllPreopened() {
	a.stopRadioRelay()
	a.clearSlicedPreopen()
	a.preopenMu.Lock()
	items := make([]*preopenedStream, 0, len(a.preopened))
	for k, ps := range a.preopened {
		items = append(items, ps)
		delete(a.preopened, k)
	}
	a.preopenMu.Unlock()
	for _, ps := range items {
		a.closePreopened(ps)
	}
}

const (
	radioRelayRingSize      = 256 << 10
	radioRelayStartBurst    = 48 << 10
	radioRelayHLSStartBurst = 160 << 10
	radioRelayBurstPass     = 64 << 10
	radioRelayIdleTimeout   = 45 * time.Second
	radioRelayMaxReconnects = 8
	mp3SlicedHeadMaxBytes   = 128 << 10
)

var (
	radioKeepAliveInterval    = 1400 * time.Millisecond
	radioMaxKeepAliveIdle     = 20 * time.Second
	radioUpstreamStallTimeout = 5 * time.Second
	radioRebufferBytes        = int64(20 << 10)
	radioRebufferMaxWait      = 3500 * time.Millisecond
)

type mp3SeekMeta struct {
	contentLength int64
	dataStart     int64
	bitrateBps    int
	sampleRate    int
	durationSec   float64
	hasTOC        bool
	toc           [100]byte
}

type mp3SlicedHead struct {
	token         string
	seekSec       int
	upstreamStart int64
	totalLen      int64
	data          []byte
	createdAt     time.Time
}

type mp3SlicedPreopen struct {
	ps            *preopenedStream
	token         string
	seekSec       int
	upstreamStart int64
	totalLen      int64
}

type radioRelay struct {
	token       string
	rawURL      string
	finalURL    string
	ct          string
	silentFrame []byte
	paceBps     int
	startBurst  int64
	isHLS       bool
	asm         *mp3FrameAssembler
	adtsAsm     *adtsFrameAssembler

	ctx    context.Context
	cancel context.CancelFunc

	mu         sync.Mutex
	cond       *sync.Cond
	ring       []byte
	total      int64
	closed     bool
	err        error
	readers    int
	lastActive time.Time
}

func newRadioRelay(parent context.Context, token, rawURL, finalURL, ct string) *radioRelay {
	ctx, cancel := context.WithCancel(parent)
	if ct == "" {
		ct = "audio/mpeg"
	}
	r := &radioRelay{
		token:      token,
		rawURL:     rawURL,
		finalURL:   finalURL,
		ct:         ct,
		startBurst: radioRelayStartBurst,
		ctx:        ctx,
		cancel:     cancel,
		ring:       make([]byte, radioRelayRingSize),
		lastActive: time.Now(),
	}
	r.cond = sync.NewCond(&r.mu)
	return r
}

func (r *radioRelay) append(p []byte) {
	if len(p) == 0 {
		return
	}
	r.mu.Lock()
	n := len(r.ring)
	for len(p) > 0 {
		off := int(r.total % int64(n))
		space := n - off
		if space > len(p) {
			space = len(p)
		}
		copy(r.ring[off:off+space], p[:space])
		r.total += int64(space)
		p = p[space:]
	}
	r.cond.Broadcast()
	r.mu.Unlock()
}

// readSnapshot copies bytes [from, to) out of the circular ring buffer.
// Caller must hold r.mu.
func (r *radioRelay) readSnapshot(from, to int64) []byte {
	oldest := r.total - int64(len(r.ring))
	if oldest < 0 {
		oldest = 0
	}
	if from < oldest {
		from = oldest
	}
	if to > r.total {
		to = r.total
	}
	if from >= to {
		return nil
	}
	out := make([]byte, to-from)
	n := len(r.ring)
	rem := out
	pos := from
	for len(rem) > 0 {
		off := int(pos % int64(n))
		chunk := n - off
		if chunk > len(rem) {
			chunk = len(rem)
		}
		copy(rem[:chunk], r.ring[off:off+chunk])
		pos += int64(chunk)
		rem = rem[chunk:]
	}
	return out
}

func (r *radioRelay) bufferedBytes() int64 {
	r.mu.Lock()
	defer r.mu.Unlock()
	if r.total > int64(len(r.ring)) {
		return int64(len(r.ring))
	}
	return r.total
}

func (r *radioRelay) closeWithErr(err error) {
	r.mu.Lock()
	if !r.closed {
		r.closed = true
		r.err = err
		r.cond.Broadcast()
	}
	r.mu.Unlock()
	r.cancel()
}

func (r *radioRelay) stop() {
	r.closeWithErr(context.Canceled)
}

func (a *App) getRadioRelay(token string) *radioRelay {
	if token == "" {
		return nil
	}
	a.radioRelayMu.Lock()
	relay := a.radioRelay
	a.radioRelayMu.Unlock()
	if relay == nil || relay.token != token {
		return nil
	}
	relay.mu.Lock()
	closed := relay.closed
	relay.mu.Unlock()
	if closed {
		return nil
	}
	return relay
}

func (a *App) stopRadioRelay() {
	a.radioRelayMu.Lock()
	relay := a.radioRelay
	a.radioRelay = nil
	a.radioRelayMu.Unlock()
	if relay != nil {
		relay.stop()
	}
}

func qingtingHLSURL(rawURL string) string {
	u, err := url.Parse(strings.TrimSpace(rawURL))
	if err != nil {
		return ""
	}
	host := strings.ToLower(u.Hostname())
	if host != "lhttp.qtfm.cn" && host != "lhttp.qingting.fm" {
		return ""
	}
	parts := strings.Split(u.Path, "/")
	if len(parts) != 4 || parts[0] != "" || parts[1] != "live" || parts[2] == "" {
		return ""
	}
	id := parts[2]
	for i := 0; i < len(id); i++ {
		if id[i] < '0' || id[i] > '9' {
			return ""
		}
	}
	file := parts[3]
	if !strings.HasSuffix(strings.ToLower(file), ".mp3") || len(file) <= 4 {
		return ""
	}
	quality := file[:len(file)-4]
	return fmt.Sprintf("http://ls.qingting.fm/live/%s/%s.m3u8", id, quality)
}

func (a *App) startRadioRelayHLS(playCtx context.Context, token, rawURL, hlsURL string) (*radioRelay, error) {
	initCtx, initCancel := context.WithTimeout(playCtx, 7*time.Second)
	defer initCancel()

	pl, err := a.loadMediaPlaylist(initCtx, hlsURL, 0)
	if err != nil {
		return nil, err
	}
	start := 0
	if !pl.EndList && len(pl.Segments) > 3 {
		start = len(pl.Segments) - 3
	}
	end := len(pl.Segments)
	if pl.EndList && end > 3 {
		end = 3
	}

	demux := &tsDemux{}
	var initAudio []byte
	var totalDur float64
	var nextSeq int64
	outCT := ""
	gotSegs := 0
	var lastSegErr error

	for i := start; i < end; i++ {
		seg := pl.Segments[i]
		data, _, ferr := a.fetchHLSSegment(initCtx, seg)
		if ferr != nil {
			lastSegErr = ferr
			if gotSegs > 0 {
				nextSeq = seg.Seq + 1
				continue
			}
			continue
		}
		format := detectSegmentFormat(data)
		switch format {
		case "ts":
			var segBuf bytes.Buffer
			if _, derr := demux.feed(data, &segBuf); derr != nil {
				lastSegErr = derr
				continue
			}
			if segBuf.Len() > 0 {
				initAudio = append(initAudio, segBuf.Bytes()...)
			}
			if demux.audioFormat == "mp3" {
				outCT = "audio/mpeg"
			} else {
				outCT = "audio/aac"
			}
		case "aac":
			initAudio = append(initAudio, data...)
			outCT = "audio/aac"
		case "mp3":
			initAudio = append(initAudio, data...)
			outCT = "audio/mpeg"
		case "mp4":
			return nil, errors.New("HLS fMP4 暂走直出")
		default:
			initAudio = append(initAudio, data...)
			if outCT == "" {
				outCT = "audio/aac"
			}
		}
		gotSegs++
		totalDur += seg.Duration
		nextSeq = seg.Seq + 1
	}

	if gotSegs == 0 || len(initAudio) == 0 {
		if lastSegErr != nil {
			return nil, lastSegErr
		}
		return nil, errors.New("HLS 初始分片无有效音频数据")
	}
	if outCT == "" {
		outCT = "audio/aac"
	}

	relay := newRadioRelay(a.ctx, token, rawURL, pl.URL, outCT)
	relay.isHLS = true
	relay.startBurst = radioRelayHLSStartBurst
	if totalDur > 0 {
		pace := int(float64(len(initAudio)) / totalDur * 1.05)
		if pace < 8000 {
			pace = 8000
		} else if pace > 64000 {
			pace = 64000
		}
		relay.paceBps = pace
	} else {
		relay.paceBps = 12000
	}

	if relay.ct == "audio/mpeg" {
		relay.asm = &mp3FrameAssembler{}
		aligned := relay.asm.push(initAudio)
		relay.append(aligned)
		src := aligned
		if len(src) == 0 {
			src = initAudio
		}
		relay.silentFrame = buildSilentMP3Frame(src)
	} else if relay.ct == "audio/aac" {
		relay.adtsAsm = &adtsFrameAssembler{}
		aligned := relay.adtsAsm.push(initAudio)
		if len(aligned) > 0 {
			relay.append(aligned)
		} else {
			relay.append(initAudio)
		}
	} else {
		relay.append(initAudio)
	}

	a.radioRelayMu.Lock()
	old := a.radioRelay
	a.radioRelay = relay
	a.radioRelayMu.Unlock()
	if old != nil {
		old.stop()
	}

	go a.runRadioRelayHLSPump(relay, pl, demux, nextSeq)
	return relay, nil
}

func (a *App) runRadioRelayHLSPump(relay *radioRelay, pl *hlsPlaylist, demux *tsDemux, nextSeq int64) {
	consecErr := 0
	segsFetched := 0
	lastHealthLog := time.Now()
	var lastDL time.Duration
	var segBuf bytes.Buffer

	for relay.ctx.Err() == nil {
		relay.mu.Lock()
		idle := relay.readers == 0 && time.Since(relay.lastActive) > radioRelayIdleTimeout
		relay.mu.Unlock()
		if idle {
			relay.closeWithErr(context.Canceled)
			return
		}

		progress := false
		for _, seg := range pl.Segments {
			if seg.Seq < nextSeq {
				continue
			}
			if relay.ctx.Err() != nil {
				return
			}
			dlStart := time.Now()
			segCtx, segCancel := context.WithTimeout(relay.ctx, 6*time.Second)
			data, _, ferr := a.fetchHLSSegment(segCtx, seg)
			segCancel()
			if ferr != nil {
				if relay.ctx.Err() != nil {
					return
				}
				consecErr++
				if a.log != nil {
					a.log.Warnf("[RelayHLS] 分片拉取失败 (%d/12 seq=%d): %v", consecErr, seg.Seq, ferr)
				}
				if consecErr >= 12 {
					relay.closeWithErr(ferr)
					return
				}
				break
			}
			lastDL = time.Since(dlStart)
			format := detectSegmentFormat(data)
			var chunk []byte
			if format == "ts" {
				segBuf.Reset()
				if _, derr := demux.feed(data, &segBuf); derr != nil {
					consecErr++
					if a.log != nil {
						a.log.Warnf("[RelayHLS] 分片解复用失败 (%d/12 seq=%d): %v", consecErr, seg.Seq, derr)
					}
					if consecErr >= 12 {
						relay.closeWithErr(derr)
						return
					}
					break
				}
				chunk = segBuf.Bytes()
			} else {
				chunk = data
			}
			if relay.asm != nil {
				chunk = relay.asm.push(chunk)
			} else if relay.adtsAsm != nil {
				chunk = relay.adtsAsm.push(chunk)
			}
			if len(chunk) > 0 {
				relay.append(chunk)
			}
			consecErr = 0
			nextSeq = seg.Seq + 1
			segsFetched++
			progress = true

			if time.Since(lastHealthLog) >= 60*time.Second && a.log != nil {
				lastHealthLog = time.Now()
				a.log.Infof("[RelayHLS] 健康状态: seq=%d segs=%d ring_buf=%dB last_dl=%s",
					nextSeq-1, segsFetched, relay.bufferedBytes(), lastDL.Round(time.Millisecond))
			}
		}

		if progress {
			continue
		}
		if pl.EndList {
			relay.closeWithErr(nil)
			return
		}

		wait := time.Duration(pl.TargetDuration * float64(time.Second) / 3.0)
		if wait < 1*time.Second {
			wait = 1 * time.Second
		}
		if wait > 2500*time.Millisecond {
			wait = 2500 * time.Millisecond
		}
		timer := time.NewTimer(wait)
		select {
		case <-relay.ctx.Done():
			timer.Stop()
			return
		case <-timer.C:
		}

		refreshCtx, refreshCancel := context.WithTimeout(relay.ctx, 5*time.Second)
		nextPL, err := a.loadMediaPlaylist(refreshCtx, pl.URL, 0)
		refreshCancel()
		if err != nil {
			if relay.ctx.Err() != nil {
				return
			}
			consecErr++
			if a.log != nil {
				a.log.Warnf("[RelayHLS] 刷新播放列表失败 (%d/12): %v", consecErr, err)
			}
			if consecErr >= 12 {
				relay.closeWithErr(err)
				return
			}
			continue
		}
		if len(nextPL.Segments) > 0 {
			lastSeq := nextPL.Segments[len(nextPL.Segments)-1].Seq
			firstSeq := nextPL.Segments[0].Seq
			if nextSeq > lastSeq+1 {
				if a.log != nil {
					a.log.Warnf("[RelayHLS] 序列跳变重置: next=%d latest=%d", nextSeq, lastSeq)
				}
				nextSeq = lastSeq
			} else if nextSeq < firstSeq {
				if a.log != nil {
					a.log.Warnf("[RelayHLS] 序列落后跳过 %d 片: next=%d first=%d", firstSeq-nextSeq, nextSeq, firstSeq)
				}
				nextSeq = firstSeq
			}
		}
		pl = nextPL
	}
}

func (a *App) startRadioRelay(playCtx context.Context, token, rawURL string) (*radioRelay, int, error) {
	a.stopRadioRelay()
	if looksLikeHLSURL(rawURL) {
		relay, err := a.startRadioRelayHLS(playCtx, token, rawURL, rawURL)
		return relay, 0, err
	}
	if hlsURL := qingtingHLSURL(rawURL); hlsURL != "" {
		relay, herr := a.startRadioRelayHLS(playCtx, token, rawURL, hlsURL)
		if herr == nil && relay != nil {
			if a.log != nil {
				a.log.Infof("[Native] 蜻蜓电台自动升级 HLS 稳定源: %s -> %s (ct=%s buf=%dB)", rawURL, hlsURL, relay.ct, relay.bufferedBytes())
			}
			return relay, 0, nil
		}
		if playCtx.Err() != nil {
			return nil, 0, playCtx.Err()
		}
		if a.log != nil {
			a.log.Warnf("[Native] 蜻蜓 HLS 源不可用，回退 MP3 直链 (%s): %v", rawURL, herr)
		}
	}
	ps, err := a.preopenDirectStream(playCtx, rawURL, true)
	if err != nil || ps == nil {
		return nil, 0, err
	}
	relay := newRadioRelay(a.ctx, token, rawURL, ps.finalURL, ps.ct)
	var initBuf []byte
	if n := ps.br.Buffered(); n > 0 {
		initBuf = make([]byte, n)
		readN, _ := io.ReadFull(ps.br, initBuf)
		if readN > 0 {
			initBuf = initBuf[:readN]
		} else {
			initBuf = nil
		}
	}
	if relay.ct == "audio/mpeg" {
		relay.asm = &mp3FrameAssembler{}
		aligned := relay.asm.push(initBuf)
		relay.append(aligned)
		src := aligned
		if len(src) == 0 {
			src = initBuf
		}
		relay.silentFrame = buildSilentMP3Frame(src)
		if bps := detectMP3ByteRate(src); bps > 0 {
			pace := bps * 105 / 100
			if pace < 8000 {
				pace = 8000
			} else if pace > 64000 {
				pace = 64000
			}
			relay.paceBps = pace
		} else {
			relay.paceBps = 16000
		}
	} else {
		relay.paceBps = 16000
		relay.append(initBuf)
	}
	a.radioRelayMu.Lock()
	old := a.radioRelay
	a.radioRelay = relay
	a.radioRelayMu.Unlock()
	if old != nil {
		old.stop()
	}
	go a.runRadioRelayPump(relay, ps)
	return relay, ps.syncSkip, nil
}

func (a *App) runRadioRelayPump(relay *radioRelay, ps *preopenedStream) {
	readCurrent := func(cur *preopenedStream) (int64, int64, bool, time.Duration, time.Duration, error) {
		done := make(chan struct{})
		go func() {
			select {
			case <-relay.ctx.Done():
				cur.cancel()
			case <-done:
			}
		}()
		defer func() {
			close(done)
			a.closePreopened(cur)
		}()

		var stalled atomic.Bool
		stallTimer := time.AfterFunc(radioUpstreamStallTimeout, func() {
			stalled.Store(true)
			cur.cancel()
		})
		defer stallTimer.Stop()

		buf := make([]byte, 8<<10)
		var bytesRead int64
		var emittedBytes int64
		tStart := time.Now()
		lastAt := tStart
		var maxGap time.Duration
		for {
			relay.mu.Lock()
			idle := relay.readers == 0 && time.Since(relay.lastActive) > radioRelayIdleTimeout
			relay.mu.Unlock()
			if idle {
				return bytesRead, emittedBytes, false, time.Since(tStart), maxGap, context.Canceled
			}
			n, rerr := cur.br.Read(buf)
			if n > 0 {
				now := time.Now()
				if gap := now.Sub(lastAt); gap > maxGap {
					maxGap = gap
				}
				lastAt = now
				stallTimer.Reset(radioUpstreamStallTimeout)
				chunk := buf[:n]
				if relay.asm != nil {
					chunk = relay.asm.push(chunk)
				}
				if len(chunk) > 0 {
					relay.append(chunk)
					emittedBytes += int64(len(chunk))
				}
				bytesRead += int64(n)
			}
			if rerr != nil {
				return bytesRead, emittedBytes, stalled.Load(), time.Since(tStart), maxGap, rerr
			}
		}
	}

	consecFails := 0
	cur := ps
	for cur != nil {
		curFinalURL := cur.finalURL
		bytesRead, emittedBytes, wasStalled, alive, maxGap, rerr := readCurrent(cur)
		cur = nil
		if relay.ctx.Err() != nil {
			return
		}
		relay.mu.Lock()
		idle := relay.readers == 0 && time.Since(relay.lastActive) > radioRelayIdleTimeout
		relay.mu.Unlock()
		if idle {
			relay.closeWithErr(context.Canceled)
			return
		}
		if bytesRead >= 4096 {
			consecFails = 0
		}
		consecFails++
		if consecFails > radioRelayMaxReconnects {
			relay.closeWithErr(rerr)
			return
		}
		if a.log != nil {
			reason := "upstream_err"
			if wasStalled {
				reason = "stall_timeout"
			}
			asmDrop := int64(0)
			if relay.asm != nil {
				asmDrop = relay.asm.droppedBytes
			}
			a.log.Warnf("[Native] 电台上游断开/超时，后台静默重连 (%s -> %s): reason=%s read=%dB emitted=%dB asm_drop=%dB alive=%s max_gap=%s err=%v",
				relay.rawURL, curFinalURL, reason, bytesRead, emittedBytes, asmDrop, alive.Round(time.Millisecond), maxGap.Round(time.Millisecond), rerr)
		}
		for attempt := consecFails; attempt <= radioRelayMaxReconnects; attempt++ {
			select {
			case <-relay.ctx.Done():
				return
			case <-time.After(300 * time.Millisecond):
			}
			reconnCtx, reconnCancel := context.WithCancel(relay.ctx)
			var timedOut atomic.Bool
			timer := time.AfterFunc(radioPreopenTimeout, func() {
				timedOut.Store(true)
				reconnCancel()
			})
			reconnStart := time.Now()
			resp, br, err := a.openRadioUpstreamFast(reconnCtx, relay.rawURL)
			if err != nil {
				timer.Stop()
				reconnCancel()
				if timedOut.Load() {
					err = context.DeadlineExceeded
				}
				if relay.ctx.Err() != nil {
					return
				}
				consecFails = attempt
				if attempt >= radioRelayMaxReconnects {
					relay.closeWithErr(err)
					return
				}
				continue
			}
			peek, perr := br.Peek(12288)
			timer.Stop()
			if relay.ctx.Err() != nil {
				_ = resp.Body.Close()
				reconnCancel()
				return
			}
			if timedOut.Load() || (perr != nil && perr != io.EOF) || len(peek) == 0 {
				_ = resp.Body.Close()
				reconnCancel()
				consecFails = attempt
				if attempt >= radioRelayMaxReconnects {
					if timedOut.Load() {
						perr = context.DeadlineExceeded
					} else if perr == nil {
						perr = errors.New("上游返回空音频流")
					}
					relay.closeWithErr(perr)
					return
				}
				continue
			}
			skip := findAudioFrameSync(peek, relay.ct)
			if skip > 0 {
				_, _ = br.Discard(skip)
			}
			if relay.asm != nil {
				relay.asm.reset()
			}
			if a.log != nil {
				a.log.Infof("[Native] 电台上游重连成功: %s -> %s (attempt=%d elapsed=%s peek=%dB skip=%dB)",
					relay.rawURL, resp.Request.URL.String(), attempt, time.Since(reconnStart).Round(time.Millisecond), len(peek), skip)
			}
			cur = &preopenedStream{
				resp:      resp,
				br:        br,
				cancel:    reconnCancel,
				finalURL:  resp.Request.URL.String(),
				ct:        relay.ct,
				createdAt: time.Now(),
			}
			break
		}
	}
}

func (a *App) serveRadioRelay(ctx context.Context, w http.ResponseWriter, r *http.Request, relay *radioRelay) (retErr error) {
	ct := relay.ct
	if ct == "" {
		ct = "audio/mpeg"
	}
	h := w.Header()
	h.Set("Content-Type", ct)
	h.Set("Access-Control-Allow-Origin", "*")
	h.Set("Cache-Control", "no-cache, no-store")
	h.Set("Accept-Ranges", "none")
	w.WriteHeader(http.StatusOK)
	if r.Method == http.MethodHead {
		return nil
	}
	if f, ok := w.(http.Flusher); ok {
		f.Flush()
	}

	relay.mu.Lock()
	relay.readers++
	relay.lastActive = time.Now()
	oldest := relay.total - int64(len(relay.ring))
	if oldest < 0 {
		oldest = 0
	}
	startBurst := relay.startBurst
	if startBurst <= 0 {
		startBurst = radioRelayStartBurst
	}
	pos := relay.total - startBurst
	if pos < oldest {
		pos = oldest
	}
	if pos < relay.total {
		snap := relay.readSnapshot(pos, relay.total)
		pos += int64(findAudioFrameSync(snap, relay.ct))
	}
	relay.mu.Unlock()

	var realBytes int64
	var silentFrames int
	var ringDrops int
	var maxGap time.Duration

	waitDone := make(chan struct{})
	go func() {
		tick := radioKeepAliveInterval / 3
		if tick < 10*time.Millisecond {
			tick = 10 * time.Millisecond
		}
		if tick > 250*time.Millisecond {
			tick = 250 * time.Millisecond
		}
		keepAliveTicker := time.NewTicker(tick)
		defer keepAliveTicker.Stop()
		for {
			select {
			case <-ctx.Done():
				relay.mu.Lock()
				relay.cond.Broadcast()
				relay.mu.Unlock()
				return
			case <-keepAliveTicker.C:
				relay.mu.Lock()
				relay.cond.Broadcast()
				relay.mu.Unlock()
			case <-waitDone:
				return
			}
		}
	}()
	defer func() {
		close(waitDone)
		relay.mu.Lock()
		relay.readers--
		relay.lastActive = time.Now()
		ringAvail := relay.total - pos
		if ringAvail < 0 {
			ringAvail = 0
		}
		relay.mu.Unlock()
		if a.log != nil {
			a.log.Infof("[Proxy] 电台中继读者统计: real=%dB silent=%d drops=%d ring_avail=%dB max_gap=%s err=%v",
				realBytes, silentFrames, ringDrops, ringAvail, maxGap.Round(time.Millisecond), retErr)
		}
	}()

	lastWrite := time.Now()
	lastRealData := time.Now()
	muteNextReal := 0
	needRebuffer := false
	var rebufferSince time.Time
	var nextPaceAt time.Time
	paceChunk := int64(relay.paceBps) / 5
	if paceChunk < 1024 {
		paceChunk = 1024
	} else if paceChunk > 16<<10 {
		paceChunk = 16 << 10
	}
	paceAvailLimit := int64(len(relay.ring)) * 3 / 4

	for {
		relay.mu.Lock()
		emitKeepAlive := false
		for !relay.closed && ctx.Err() == nil {
			avail := relay.total - pos
			if needRebuffer {
				if avail > 0 && rebufferSince.IsZero() {
					rebufferSince = time.Now()
				}
				if avail >= radioRebufferBytes || (!rebufferSince.IsZero() && time.Since(rebufferSince) >= radioRebufferMaxWait) {
					needRebuffer = false
					rebufferSince = time.Time{}
					break
				}
			} else if avail > 0 {
				break
			}
			if len(relay.silentFrame) > 0 &&
				time.Since(lastWrite) >= radioKeepAliveInterval &&
				time.Since(lastRealData) < radioMaxKeepAliveIdle {
				emitKeepAlive = true
				break
			}
			relay.cond.Wait()
		}
		if ctx.Err() != nil {
			relay.mu.Unlock()
			return ctx.Err()
		}
		if !emitKeepAlive && pos < relay.total {
			needRebuffer = false
			rebufferSince = time.Time{}
			avail := relay.total - pos
			shouldPace := realBytes >= radioRelayBurstPass && avail < paceAvailLimit
			if shouldPace && !nextPaceAt.IsZero() {
				if wait := time.Until(nextPaceAt); wait > 0 {
					relay.mu.Unlock()
					t := time.NewTimer(wait)
					select {
					case <-ctx.Done():
						t.Stop()
						return ctx.Err()
					case <-t.C:
					}
					relay.mu.Lock()
					if ctx.Err() != nil {
						relay.mu.Unlock()
						return ctx.Err()
					}
					if pos >= relay.total {
						relay.mu.Unlock()
						continue
					}
				}
			}
			oldest = relay.total - int64(len(relay.ring))
			if oldest < 0 {
				oldest = 0
			}
			if pos < oldest {
				ringDrops++
				pos = oldest
				snap := relay.readSnapshot(pos, relay.total)
				pos += int64(findAudioFrameSync(snap, relay.ct))
			}
			maxChunk := int64(16 << 10)
			if shouldPace && paceChunk < maxChunk {
				maxChunk = paceChunk
			}
			end := relay.total
			if end-pos > maxChunk {
				end = pos + maxChunk
			}
			chunk := relay.readSnapshot(pos, end)
			pos = end
			relay.lastActive = time.Now()
			relay.mu.Unlock()
			if len(chunk) > 0 {
				if muteNextReal > 0 && relay.ct == "audio/mpeg" {
					muted := muteMP3FramesKeepMain(chunk, muteNextReal)
					muteNextReal -= muted
					if muteNextReal < 0 {
						muteNextReal = 0
					}
				}
				if _, err := w.Write(chunk); err != nil {
					return err
				}
				if f, ok := w.(http.Flusher); ok {
					f.Flush()
				}
				now := time.Now()
				if gap := now.Sub(lastWrite); gap > maxGap {
					maxGap = gap
				}
				realBytes += int64(len(chunk))
				lastRealData = now
				lastWrite = now
				if shouldPace && int64(len(chunk)) >= paceChunk {
					nextPaceAt = now.Add(200 * time.Millisecond)
				} else {
					nextPaceAt = time.Time{}
				}
			}
			continue
		}
		if !relay.closed && len(relay.silentFrame) > 0 &&
			time.Since(lastWrite) >= radioKeepAliveInterval &&
			time.Since(lastRealData) < radioMaxKeepAliveIdle {
			frame := relay.silentFrame
			relay.lastActive = time.Now()
			relay.mu.Unlock()
			if _, err := w.Write(frame); err != nil {
				return err
			}
			if f, ok := w.(http.Flusher); ok {
				f.Flush()
			}
			now := time.Now()
			if gap := now.Sub(lastWrite); gap > maxGap {
				maxGap = gap
			}
			silentFrames++
			muteNextReal = 4
			needRebuffer = true
			nextPaceAt = time.Time{}
			lastWrite = now
			continue
		}
		err := relay.err
		relay.mu.Unlock()
		return err
	}
}

type cancelOnCloseReadCloser struct {
	io.ReadCloser
	cancel context.CancelFunc
	once   sync.Once
}

func (c *cancelOnCloseReadCloser) Close() error {
	err := c.ReadCloser.Close()
	c.once.Do(c.cancel)
	return err
}

type bufferedReadCloser struct {
	io.Reader
	closer io.Closer
}

func (b *bufferedReadCloser) Close() error {
	return b.closer.Close()
}

var mpeg1L1Bitrates = [16]int{0, 32, 64, 96, 128, 160, 192, 224, 256, 288, 320, 352, 384, 416, 448, 0}
var mpeg1L2Bitrates = [16]int{0, 32, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 384, 0}
var mpeg1L3Bitrates = [16]int{0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 0}
var mpeg2L1Bitrates = [16]int{0, 32, 48, 56, 64, 80, 96, 112, 128, 144, 160, 176, 192, 224, 256, 0}
var mpeg2L23Bitrates = [16]int{0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160, 0}

var mpegSampleRates = [4][4]int{
	{11025, 12000, 8000, 0},  // MPEG 2.5
	{0, 0, 0, 0},             // reserved
	{22050, 24000, 16000, 0}, // MPEG 2
	{44100, 48000, 32000, 0}, // MPEG 1
}

func mp3FrameDetails(b []byte) (frameLen, bitrateBps, sampleRate, samplesPerFrame, sideInfoLen int, noCRC bool, ok bool) {
	if len(b) < 4 || b[0] != 0xFF || (b[1]&0xE0) != 0xE0 {
		return 0, 0, 0, 0, 0, false, false
	}
	b1 := b[1]
	ver := (b1 >> 3) & 0x03
	layer := (b1 >> 1) & 0x03
	if ver == 1 || layer == 0 {
		return 0, 0, 0, 0, 0, false, false
	}
	b2 := b[2]
	brIdx := (b2 >> 4) & 0x0F
	srIdx := (b2 >> 2) & 0x03
	if brIdx == 0 || brIdx == 15 || srIdx == 3 {
		return 0, 0, 0, 0, 0, false, false
	}
	sr := mpegSampleRates[ver][srIdx]
	if sr == 0 {
		return 0, 0, 0, 0, 0, false, false
	}
	var kbps int
	if ver == 3 {
		switch layer {
		case 3:
			kbps = mpeg1L1Bitrates[brIdx]
		case 2:
			kbps = mpeg1L2Bitrates[brIdx]
		case 1:
			kbps = mpeg1L3Bitrates[brIdx]
		}
	} else {
		if layer == 3 {
			kbps = mpeg2L1Bitrates[brIdx]
		} else {
			kbps = mpeg2L23Bitrates[brIdx]
		}
	}
	if kbps == 0 {
		return 0, 0, 0, 0, 0, false, false
	}
	bitrate := kbps * 1000
	pad := int((b2 >> 1) & 0x01)
	switch layer {
	case 3:
		frameLen = (12*bitrate/sr + pad) * 4
		samplesPerFrame = 384
	case 2:
		frameLen = 144*bitrate/sr + pad
		samplesPerFrame = 1152
	case 1:
		if ver == 3 {
			frameLen = 144*bitrate/sr + pad
			samplesPerFrame = 1152
		} else {
			frameLen = 72*bitrate/sr + pad
			samplesPerFrame = 576
		}
		isMono := ((b[3] >> 6) & 0x03) == 3
		if ver == 3 {
			if isMono {
				sideInfoLen = 17
			} else {
				sideInfoLen = 32
			}
		} else {
			if isMono {
				sideInfoLen = 9
			} else {
				sideInfoLen = 17
			}
		}
	}
	if frameLen < 24 || frameLen > 2880 {
		return 0, 0, 0, 0, 0, false, false
	}
	noCRC = (b1 & 0x01) != 0
	return frameLen, bitrate, sr, samplesPerFrame, sideInfoLen, noCRC, true
}

func mp3FrameInfo(b []byte) (frameLen, bitrateBps, sideInfoLen int, noCRC bool, ok bool) {
	frameLen, bitrateBps, _, _, sideInfoLen, noCRC, ok = mp3FrameDetails(b)
	return frameLen, bitrateBps, sideInfoLen, noCRC, ok
}

func parseContentRangeTotal(cr string) int64 {
	cr = strings.TrimSpace(cr)
	if cr == "" {
		return -1
	}
	idx := strings.LastIndexByte(cr, '/')
	if idx < 0 || idx+1 >= len(cr) {
		return -1
	}
	totalStr := strings.TrimSpace(cr[idx+1:])
	if totalStr == "" || totalStr == "*" {
		return -1
	}
	total, err := strconv.ParseInt(totalStr, 10, 64)
	if err != nil || total <= 0 {
		return -1
	}
	return total
}

func parseMP3HeadMeta(head []byte, totalLen int64) (meta mp3SeekMeta, id3End int64, parsed bool) {
	meta.contentLength = totalLen
	if len(head) >= 10 && string(head[:3]) == "ID3" {
		tagSize := (int64(head[6]&0x7F) << 21) | (int64(head[7]&0x7F) << 14) |
			(int64(head[8]&0x7F) << 7) | int64(head[9]&0x7F)
		id3End = 10 + tagSize
		if head[5]&0x10 != 0 {
			id3End += 10
		}
	}
	if id3End >= int64(len(head)) {
		return meta, id3End, false
	}
	sub := head[id3End:]
	syncOff := findAudioFrameSync(sub, "audio/mpeg")
	frameOff := id3End + int64(syncOff)
	if frameOff+4 > int64(len(head)) {
		return meta, id3End, false
	}
	frameLen, bitrateBps, sampleRate, samplesPerFrame, sideInfoLen, _, ok := mp3FrameDetails(head[frameOff:])
	if !ok {
		found := -1
		limit := len(sub) - 4
		if limit > 2048 {
			limit = 2048
		}
		for i := 0; i <= limit; i++ {
			if _, _, _, _, _, _, fok := mp3FrameDetails(sub[i:]); fok {
				found = i
				break
			}
		}
		if found < 0 {
			return meta, id3End, false
		}
		frameOff = id3End + int64(found)
		frameLen, bitrateBps, sampleRate, samplesPerFrame, sideInfoLen, _, ok = mp3FrameDetails(head[frameOff:])
		if !ok {
			return meta, id3End, false
		}
	}
	meta.bitrateBps = bitrateBps
	meta.sampleRate = sampleRate
	meta.dataStart = frameOff

	frameEnd := int(frameOff) + frameLen
	if frameEnd > len(head) {
		frameEnd = len(head)
	}
	frameData := head[int(frameOff):frameEnd]
	tagPos := -1
	stdOff := 4 + sideInfoLen
	if stdOff+4 <= len(frameData) {
		sig := string(frameData[stdOff : stdOff+4])
		if sig == "Xing" || sig == "Info" {
			tagPos = stdOff
		}
	}
	if tagPos < 0 {
		if idx := bytes.Index(frameData, []byte("Xing")); idx >= 0 {
			tagPos = idx
		} else if idx := bytes.Index(frameData, []byte("Info")); idx >= 0 {
			tagPos = idx
		}
	}
	if tagPos >= 0 && tagPos+8 <= len(frameData) {
		flags := binary.BigEndian.Uint32(frameData[tagPos+4 : tagPos+8])
		p := tagPos + 8
		if flags&0x01 != 0 && p+4 <= len(frameData) {
			frames := binary.BigEndian.Uint32(frameData[p : p+4])
			p += 4
			if frames > 0 && sampleRate > 0 && samplesPerFrame > 0 {
				meta.durationSec = float64(uint64(frames)*uint64(samplesPerFrame)) / float64(sampleRate)
			}
		}
		if flags&0x02 != 0 && p+4 <= len(frameData) {
			p += 4
		}
		if flags&0x04 != 0 && p+100 <= len(frameData) {
			copy(meta.toc[:], frameData[p:p+100])
			meta.hasTOC = true
		}
		meta.dataStart = frameOff + int64(frameLen)
	}
	if meta.durationSec <= 0 && totalLen > meta.dataStart && bitrateBps > 0 {
		meta.durationSec = float64(totalLen-meta.dataStart) * 8.0 / float64(bitrateBps)
	}
	return meta, id3End, true
}

func (m *mp3SeekMeta) calcSeekByteOffset(seekSec, hintDurSec int) (int64, string) {
	dur := m.durationSec
	if dur <= 0 && hintDurSec > 0 {
		dur = float64(hintDurSec)
	}
	if dur <= 0 && m.contentLength > m.dataStart && m.bitrateBps > 0 {
		dur = float64(m.contentLength-m.dataStart) * 8.0 / float64(m.bitrateBps)
	}
	targetSec := float64(seekSec)
	if dur > 2 && targetSec > dur-2 {
		targetSec = dur - 2
	}
	if targetSec < 0 {
		targetSec = 0
	}
	audioBytes := m.contentLength - m.dataStart
	var startByte int64
	var method string
	if m.hasTOC && dur > 0 && audioBytes > 0 {
		pct := targetSec * 100.0 / dur
		if pct < 0 {
			pct = 0
		} else if pct > 99.999 {
			pct = 99.999
		}
		idx := int(pct)
		if idx < 0 {
			idx = 0
		} else if idx > 99 {
			idx = 99
		}
		fa := float64(m.toc[idx])
		fb := 256.0
		if idx < 99 {
			fb = float64(m.toc[idx+1])
		}
		fx := fa + (fb-fa)*(pct-float64(idx))
		startByte = m.dataStart + int64(fx/256.0*float64(audioBytes))
		method = "toc"
	} else if dur > 0 && audioBytes > 0 {
		startByte = m.dataStart + int64(targetSec/dur*float64(audioBytes))
		method = "linear"
	} else if m.bitrateBps > 0 {
		startByte = m.dataStart + int64(targetSec*float64(m.bitrateBps)/8.0)
		method = "bitrate"
	} else {
		startByte = m.dataStart
		method = "fallback"
	}
	if startByte < m.dataStart {
		startByte = m.dataStart
	}
	if m.contentLength > m.dataStart+4096 && startByte > m.contentLength-4096 {
		startByte = m.contentLength - 4096
	}
	return startByte, method
}

func (a *App) storeMP3Meta(token string, meta *mp3SeekMeta) {
	if token == "" || meta == nil {
		return
	}
	cp := *meta
	a.mp3MetaMu.Lock()
	if a.mp3Meta == nil {
		a.mp3Meta = make(map[string]*mp3SeekMeta)
	}
	a.mp3Meta[token] = &cp
	a.mp3MetaMu.Unlock()
}

func (a *App) getMP3Meta(token string) *mp3SeekMeta {
	if token == "" {
		return nil
	}
	a.mp3MetaMu.Lock()
	defer a.mp3MetaMu.Unlock()
	if a.mp3Meta == nil {
		return nil
	}
	m, ok := a.mp3Meta[token]
	if !ok || m == nil {
		return nil
	}
	cp := *m
	return &cp
}

func (a *App) cacheMP3MetaFromPreopened(token string, ps *preopenedStream) {
	if token == "" || ps == nil || ps.resp == nil || ps.br == nil {
		return
	}
	totalLen := ps.resp.ContentLength
	if ps.resp.StatusCode == http.StatusPartialContent {
		if t := parseContentRangeTotal(ps.resp.Header.Get("Content-Range")); t > 0 {
			totalLen = t
		}
	}
	n := ps.br.Buffered()
	if n <= 0 {
		return
	}
	if n > 16384 {
		n = 16384
	}
	head, _ := ps.br.Peek(n)
	if len(head) == 0 {
		return
	}
	meta, _, parsed := parseMP3HeadMeta(head, totalLen)
	if parsed {
		a.storeMP3Meta(token, &meta)
	}
}

func (a *App) ensureMP3SeekMeta(ctx context.Context, token, target string) (*mp3SeekMeta, error) {
	if cached := a.getMP3Meta(token); cached != nil && cached.contentLength > 0 {
		return cached, nil
	}
	metaCtx, metaCancel := context.WithTimeout(ctx, 8*time.Second)
	defer metaCancel()
	resp, err := a.openUpstream(metaCtx, target, "bytes=0-16383")
	if err != nil {
		return nil, err
	}
	totalLen := resp.ContentLength
	if resp.StatusCode == http.StatusPartialContent {
		if t := parseContentRangeTotal(resp.Header.Get("Content-Range")); t > 0 {
			totalLen = t
		}
	}
	head, rerr := io.ReadAll(io.LimitReader(resp.Body, 16384))
	_ = resp.Body.Close()
	if rerr != nil && len(head) == 0 {
		return nil, rerr
	}
	meta, id3End, parsed := parseMP3HeadMeta(head, totalLen)
	if !parsed && id3End > 0 && (totalLen <= 0 || id3End < totalLen) {
		rangeHdr := fmt.Sprintf("bytes=%d-%d", id3End, id3End+4095)
		resp2, err2 := a.openUpstream(metaCtx, target, rangeHdr)
		if err2 == nil {
			postID3, _ := io.ReadAll(io.LimitReader(resp2.Body, 4096))
			_ = resp2.Body.Close()
			if len(postID3) > 0 && resp2.StatusCode == http.StatusPartialContent {
				meta2, _, parsed2 := parseMP3HeadMeta(postID3, totalLen)
				if parsed2 {
					meta = meta2
					meta.dataStart = id3End + meta2.dataStart
					if meta.durationSec <= 0 && meta.contentLength > meta.dataStart && meta.bitrateBps > 0 {
						meta.durationSec = float64(meta.contentLength-meta.dataStart) * 8.0 / float64(meta.bitrateBps)
					}
				} else {
					meta.dataStart = id3End
				}
			} else {
				meta.dataStart = id3End
			}
		} else {
			meta.dataStart = id3End
		}
	}
	a.storeMP3Meta(token, &meta)
	cp := meta
	return &cp, nil
}

func (a *App) storeSlicedHead(h *mp3SlicedHead) {
	if h == nil || h.token == "" || len(h.data) == 0 {
		return
	}
	cp := &mp3SlicedHead{
		token:         h.token,
		seekSec:       h.seekSec,
		upstreamStart: h.upstreamStart,
		totalLen:      h.totalLen,
		data:          make([]byte, len(h.data)),
		createdAt:     time.Now(),
	}
	copy(cp.data, h.data)
	a.slicedHeadMu.Lock()
	a.slicedHead = cp
	a.slicedHeadMu.Unlock()
}

func (a *App) getSlicedHead(token string, seekSec int) *mp3SlicedHead {
	a.slicedHeadMu.Lock()
	defer a.slicedHeadMu.Unlock()
	h := a.slicedHead
	if h == nil || h.token != token || h.seekSec != seekSec || len(h.data) == 0 {
		return nil
	}
	if time.Since(h.createdAt) >= 30*time.Second {
		a.slicedHead = nil
		return nil
	}
	return h
}

func (a *App) storeSlicedPreopen(sp *mp3SlicedPreopen) {
	a.slicedPreopenMu.Lock()
	old := a.slicedPreopen
	a.slicedPreopen = sp
	a.slicedPreopenMu.Unlock()
	if old != nil && old != sp && old.ps != nil {
		a.closePreopened(old.ps)
	}
}

func (a *App) takeSlicedPreopen(token string, seekSec int) *mp3SlicedPreopen {
	a.slicedPreopenMu.Lock()
	sp := a.slicedPreopen
	if sp != nil && sp.token == token && sp.seekSec == seekSec {
		a.slicedPreopen = nil
		a.slicedPreopenMu.Unlock()
		if sp.ps != nil && sp.ps.timer != nil {
			sp.ps.timer.Stop()
		}
		return sp
	}
	a.slicedPreopenMu.Unlock()
	return nil
}

func (a *App) clearSlicedPreopen() {
	a.slicedPreopenMu.Lock()
	old := a.slicedPreopen
	a.slicedPreopen = nil
	a.slicedPreopenMu.Unlock()
	if old != nil && old.ps != nil {
		a.closePreopened(old.ps)
	}
}

type slicedHeadTee struct {
	src           io.Reader
	app           *App
	token         string
	seekSec       int
	upstreamStart int64
	totalLen      int64
	buf           []byte
	savedLen      int
}

func (t *slicedHeadTee) Read(p []byte) (int, error) {
	n, err := t.src.Read(p)
	if n > 0 && len(t.buf) < mp3SlicedHeadMaxBytes {
		rem := mp3SlicedHeadMaxBytes - len(t.buf)
		take := n
		if take > rem {
			take = rem
		}
		t.buf = append(t.buf, p[:take]...)
		if len(t.buf) >= 32<<10 && t.savedLen < 32<<10 {
			t.flush()
		}
	}
	if err != nil {
		t.flush()
	}
	return n, err
}

func (t *slicedHeadTee) flush() {
	if len(t.buf) <= t.savedLen {
		return
	}
	t.app.storeSlicedHead(&mp3SlicedHead{
		token:         t.token,
		seekSec:       t.seekSec,
		upstreamStart: t.upstreamStart,
		totalLen:      t.totalLen,
		data:          t.buf,
	})
	t.savedLen = len(t.buf)
}

func (a *App) preopenMP3SeekSlice(playCtx context.Context, token, target string, seekSec, hintDurSec int) error {
	meta, err := a.ensureMP3SeekMeta(playCtx, token, target)
	if err != nil {
		return err
	}
	startByte, method := meta.calcSeekByteOffset(seekSec, hintDurSec)

	streamCtx, streamCancel := context.WithCancel(a.ctx)
	connectDone := make(chan struct{})
	var timedOut atomic.Bool
	connectTimer := time.AfterFunc(12*time.Second, func() {
		timedOut.Store(true)
		streamCancel()
	})
	go func() {
		select {
		case <-playCtx.Done():
			streamCancel()
		case <-connectDone:
		}
	}()

	rangeHdr := ""
	if startByte > 0 {
		rangeHdr = fmt.Sprintf("bytes=%d-", startByte)
	}
	resp, err := a.openUpstream(streamCtx, target, rangeHdr)
	if err != nil {
		connectTimer.Stop()
		close(connectDone)
		streamCancel()
		if playCtx.Err() != nil {
			return playCtx.Err()
		}
		if timedOut.Load() {
			return context.DeadlineExceeded
		}
		return err
	}
	if startByte > 0 && resp.StatusCode != http.StatusPartialContent {
		connectTimer.Stop()
		close(connectDone)
		_ = resp.Body.Close()
		streamCancel()
		return fmt.Errorf("上游不支持字节范围请求 (HTTP %d)", resp.StatusCode)
	}

	br := bufio.NewReaderSize(resp.Body, 32<<10)
	peek, perr := br.Peek(8192)
	connectTimer.Stop()
	close(connectDone)
	if playCtx.Err() != nil {
		_ = resp.Body.Close()
		streamCancel()
		return playCtx.Err()
	}
	if timedOut.Load() {
		_ = resp.Body.Close()
		streamCancel()
		return context.DeadlineExceeded
	}
	if perr != nil && perr != io.EOF {
		_ = resp.Body.Close()
		streamCancel()
		return perr
	}
	if len(peek) == 0 {
		_ = resp.Body.Close()
		streamCancel()
		return errors.New("上游返回空音频流")
	}

	syncSkip := findAudioFrameSync(peek, "audio/mpeg")
	if syncSkip > 0 {
		_, _ = br.Discard(syncSkip)
	}
	upstreamStart := startByte + int64(syncSkip)
	totalLen := parseContentRangeTotal(resp.Header.Get("Content-Range"))
	if totalLen <= 0 {
		totalLen = meta.contentLength
	}
	if bufN := br.Buffered(); bufN > 0 {
		if initData, _ := br.Peek(bufN); len(initData) > 0 {
			a.storeSlicedHead(&mp3SlicedHead{
				token:         token,
				seekSec:       seekSec,
				upstreamStart: upstreamStart,
				totalLen:      totalLen,
				data:          initData,
			})
		}
	}

	ps := &preopenedStream{
		resp:      resp,
		br:        br,
		cancel:    streamCancel,
		finalURL:  resp.Request.URL.String(),
		ct:        "audio/mpeg",
		syncSkip:  syncSkip,
		createdAt: time.Now(),
	}
	sp := &mp3SlicedPreopen{
		ps:            ps,
		token:         token,
		seekSec:       seekSec,
		upstreamStart: upstreamStart,
		totalLen:      totalLen,
	}
	ps.timer = time.AfterFunc(15*time.Second, func() {
		a.slicedPreopenMu.Lock()
		cur := a.slicedPreopen
		if cur == sp {
			a.slicedPreopen = nil
		} else {
			cur = nil
		}
		a.slicedPreopenMu.Unlock()
		if cur != nil && cur.ps != nil {
			a.closePreopened(cur.ps)
		}
	})
	a.storeSlicedPreopen(sp)
	if a.log != nil {
		a.log.Infof("[Native] MP3 断点预连接就绪: token=%s seek=%ds offset=%dB (method=%s sync=%dB buf=%dB)",
			token, seekSec, upstreamStart, method, syncSkip, br.Buffered())
	}
	return nil
}

func (a *App) serveMP3SeekSlice(ctx context.Context, w http.ResponseWriter, r *http.Request, entry *MediaEntry, target string, seekSec, hintDurSec int) error {
	writeHeaders := func(totalLen, upstreamStart int64) {
		h := w.Header()
		h.Set("Content-Type", "audio/mpeg")
		h.Set("Access-Control-Allow-Origin", "*")
		h.Set("Cache-Control", "no-cache, no-store")
		h.Set("Accept-Ranges", "none")
		if totalLen > upstreamStart {
			h.Set("Content-Length", strconv.FormatInt(totalLen-upstreamStart, 10))
		}
		w.WriteHeader(http.StatusOK)
	}

	// Branch 1: preopened seek slice (initial resume from PlayStream)
	if r.Method == http.MethodGet {
		if sp := a.takeSlicedPreopen(entry.Token, seekSec); sp != nil && sp.ps != nil {
			done := make(chan struct{})
			defer close(done)
			go func() {
				select {
				case <-ctx.Done():
					sp.ps.cancel()
				case <-done:
				}
			}()
			defer sp.ps.cancel()
			defer sp.ps.resp.Body.Close()

			writeHeaders(sp.totalLen, sp.upstreamStart)
			if a.log != nil {
				a.log.Infof("[Proxy] MP3 字节直跳(预开命中): %s seek=%ds offset=%dB total=%dB",
					entry.Title, seekSec, sp.upstreamStart, sp.totalLen)
			}
			tee := &slicedHeadTee{
				src:           sp.ps.br,
				app:           a,
				token:         entry.Token,
				seekSec:       seekSec,
				upstreamStart: sp.upstreamStart,
				totalLen:      sp.totalLen,
				buf:           make([]byte, 0, min(mp3SlicedHeadMaxBytes, 32<<10)),
			}
			defer tee.flush()
			return copyAndFlush(ctx, w, tee, false)
		}
	}

	// Branch 2: warm head cache (AudioCodecOpen internal 2nd connection)
	if head := a.getSlicedHead(entry.Token, seekSec); head != nil && len(head.data) > 0 {
		if a.log != nil {
			a.log.Infof("[Proxy] MP3 字节直跳命中头缓存: %s seek=%ds offset=%dB head=%dB",
				entry.Title, seekSec, head.upstreamStart, len(head.data))
		}
		writeHeaders(head.totalLen, head.upstreamStart)
		if r.Method == http.MethodHead {
			return nil
		}
		if _, err := w.Write(head.data); err != nil {
			return err
		}
		if f, ok := w.(http.Flusher); ok {
			f.Flush()
		}
		nextOff := head.upstreamStart + int64(len(head.data))
		if head.totalLen > 0 && nextOff >= head.totalLen {
			return nil
		}
		resp, err := a.openUpstream(ctx, target, fmt.Sprintf("bytes=%d-", nextOff))
		if err != nil {
			return err
		}
		defer resp.Body.Close()
		if resp.StatusCode != http.StatusPartialContent {
			return fmt.Errorf("上游续传未返回 206 (HTTP %d)", resp.StatusCode)
		}
		return copyAndFlush(ctx, w, resp.Body, false)
	}

	// Branch 3: cold live seek (slider / +/-15s,+30s)
	meta, err := a.ensureMP3SeekMeta(ctx, entry.Token, target)
	if err != nil {
		return err
	}
	startByte, method := meta.calcSeekByteOffset(seekSec, hintDurSec)
	rangeHdr := ""
	if startByte > 0 {
		rangeHdr = fmt.Sprintf("bytes=%d-", startByte)
	}
	resp, err := a.openUpstream(ctx, target, rangeHdr)
	if err != nil {
		return err
	}
	defer resp.Body.Close()
	if startByte > 0 && resp.StatusCode != http.StatusPartialContent {
		return fmt.Errorf("上游不支持字节范围跳转 (HTTP %d)", resp.StatusCode)
	}
	br := bufio.NewReaderSize(resp.Body, 32<<10)
	peek, perr := br.Peek(4096)
	if perr != nil && perr != io.EOF {
		return perr
	}
	syncSkip := findAudioFrameSync(peek, "audio/mpeg")
	if syncSkip > 0 {
		_, _ = br.Discard(syncSkip)
	}
	upstreamStart := startByte + int64(syncSkip)
	totalLen := parseContentRangeTotal(resp.Header.Get("Content-Range"))
	if totalLen <= 0 {
		totalLen = meta.contentLength
	}
	if bufN := br.Buffered(); bufN > 0 {
		if initData, _ := br.Peek(bufN); len(initData) > 0 {
			a.storeSlicedHead(&mp3SlicedHead{
				token:         entry.Token,
				seekSec:       seekSec,
				upstreamStart: upstreamStart,
				totalLen:      totalLen,
				data:          initData,
			})
		}
	}
	if a.log != nil {
		a.log.Infof("[Proxy] MP3 字节直跳: %s seek=%ds -> offset=%dB (method=%s sync=%dB total=%dB)",
			entry.Title, seekSec, upstreamStart, method, syncSkip, totalLen)
	}
	writeHeaders(totalLen, upstreamStart)
	if r.Method == http.MethodHead {
		return nil
	}
	tee := &slicedHeadTee{
		src:           br,
		app:           a,
		token:         entry.Token,
		seekSec:       seekSec,
		upstreamStart: upstreamStart,
		totalLen:      totalLen,
		buf:           make([]byte, 0, min(mp3SlicedHeadMaxBytes, 32<<10)),
	}
	defer tee.flush()
	return copyAndFlush(ctx, w, tee, false)
}

type adtsFrameAssembler struct {
	pending      []byte
	droppedBytes int64
}

func (a *adtsFrameAssembler) push(in []byte) []byte {
	if len(in) > 0 {
		a.pending = append(a.pending, in...)
	}
	var out []byte
	off := 0
	for off < len(a.pending) {
		rem := a.pending[off:]
		if len(rem) < 7 {
			break
		}
		if rem[0] == 0xFF && (rem[1]&0xF6) == 0xF0 {
			frameLen := (int(rem[3]&0x03) << 11) | (int(rem[4]) << 3) | int(rem[5]>>5)
			if frameLen >= 7 && frameLen <= 8192 {
				if len(rem) < frameLen {
					break
				}
				out = append(out, rem[:frameLen]...)
				off += frameLen
				continue
			}
		}
		found := -1
		for j := 1; j+6 < len(rem); j++ {
			if rem[j] == 0xFF && (rem[j+1]&0xF6) == 0xF0 {
				frameLen := (int(rem[j+3]&0x03) << 11) | (int(rem[j+4]) << 3) | int(rem[j+5]>>5)
				if frameLen >= 7 && frameLen <= 8192 {
					found = j
					break
				}
			}
		}
		if found >= 0 {
			a.droppedBytes += int64(found)
			off += found
			continue
		}
		if len(rem) > 8192 {
			out = append(out, rem...)
			off = len(a.pending)
		}
		break
	}
	if off > 0 {
		left := copy(a.pending, a.pending[off:])
		a.pending = a.pending[:left]
	}
	return out
}

func parseMPEGFrameLen(b []byte) (int, bool) {
	frameLen, _, _, _, ok := mp3FrameInfo(b)
	return frameLen, ok
}

func detectMP3ByteRate(data []byte) int {
	if len(data) < 4 {
		return 0
	}
	start := findAudioFrameSync(data, "audio/mpeg")
	if start >= len(data) {
		return 0
	}
	_, bitrateBps, _, _, ok := mp3FrameInfo(data[start:])
	if !ok || bitrateBps <= 0 {
		return 0
	}
	return bitrateBps / 8
}

// muteMP3FramesKeepMain zeros only Layer III side_info while preserving
// authentic main_data so FFmpeg's bit reservoir refills silently after a
// keep-alive frame or upstream reconnect splice (zero pop).
func muteMP3FramesKeepMain(buf []byte, maxFrames int) int {
	if maxFrames <= 0 || len(buf) < 4 {
		return 0
	}
	muted := 0
	off := 0
	for muted < maxFrames && off+4 <= len(buf) {
		frameLen, _, sideLen, noCRC, ok := mp3FrameInfo(buf[off:])
		if !ok || off+frameLen > len(buf) {
			break
		}
		if noCRC && sideLen > 0 && 4+sideLen <= frameLen {
			for i := off + 4; i < off+4+sideLen; i++ {
				buf[i] = 0
			}
		}
		muted++
		off += frameLen
	}
	return muted
}

// mp3FrameAssembler buffers raw TCP chunks and emits only complete MPEG audio
// frames so reconnect splices and silent keep-alive frames never cut a frame
// in half (which triggers libfiio_decoder.so AudioCodecRead err=-44).
type mp3FrameAssembler struct {
	pending      []byte
	droppedBytes int64
	muteNext     int
}

func (m *mp3FrameAssembler) reset() {
	m.pending = m.pending[:0]
	m.droppedBytes = 0
	m.muteNext = 4
}

func (m *mp3FrameAssembler) push(in []byte) []byte {
	if len(in) > 0 {
		m.pending = append(m.pending, in...)
	}
	var out []byte
	off := 0
	for off < len(m.pending) {
		rem := m.pending[off:]
		if len(rem) >= 3 && rem[0] == 'I' && rem[1] == 'D' && rem[2] == '3' {
			if len(rem) < 10 {
				break
			}
			tagSize := (int(rem[6]&0x7F) << 21) | (int(rem[7]&0x7F) << 14) |
				(int(rem[8]&0x7F) << 7) | int(rem[9]&0x7F)
			total := 10 + tagSize
			if total > 0 && total < 256<<10 {
				if len(rem) < total {
					break
				}
				off += total
				continue
			}
		}
		if len(rem) < 4 {
			break
		}
		if frameLen, ok := parseMPEGFrameLen(rem); ok {
			if len(rem) < frameLen {
				break
			}
			out = append(out, rem[:frameLen]...)
			if m.muteNext > 0 {
				if muteMP3FramesKeepMain(out[len(out)-frameLen:], 1) > 0 {
					m.muteNext--
				}
			}
			off += frameLen
			continue
		}
		// Scan ahead for the next ID3v2 tag or valid MPEG frame header.
		found := -1
		for j := 1; j < len(rem); j++ {
			if rem[j] == 'I' && j+2 < len(rem) && rem[j+1] == 'D' && rem[j+2] == '3' {
				found = j
				break
			}
			if rem[j] == 0xFF && j+3 < len(rem) {
				if _, ok := parseMPEGFrameLen(rem[j:]); ok {
					found = j
					break
				}
			}
		}
		if found >= 0 {
			m.droppedBytes += int64(found)
			off += found
			continue
		}
		if len(rem) > 4096 {
			// Fallback for mislabeled non-MP3 streams so data is never stalled indefinitely.
			out = append(out, rem...)
			off = len(m.pending)
		}
		break
	}
	if off > 0 {
		left := copy(m.pending, m.pending[off:])
		m.pending = m.pending[:left]
	}
	return out
}

// findAudioFrameSync locates the first verified audio frame boundary so raw
// live radio streams that begin mid-frame do not waste FFmpeg probe budget.
func findAudioFrameSync(data []byte, ct string) int {
	if len(data) < 7 {
		return 0
	}
	if string(data[:3]) == "ID3" {
		return 0
	}
	ct = normalizeContentType(ct)
	if ct == "audio/aac" {
		limit := len(data) - 7
		if limit > 2048 {
			limit = 2048
		}
		for i := 0; i <= limit; i++ {
			if data[i] != 0xFF || (data[i+1]&0xF6) != 0xF0 {
				continue
			}
			frameLen := (int(data[i+3]&0x03) << 11) | (int(data[i+4]) << 3) | int(data[i+5]>>5)
			if frameLen < 7 || i+frameLen+2 > len(data) {
				continue
			}
			if data[i+frameLen] == 0xFF && (data[i+frameLen+1]&0xF6) == 0xF0 {
				return i
			}
		}
		return 0
	}
	if ct == "" || ct == "audio/mpeg" {
		limit := len(data) - 4
		if limit > 2048 {
			limit = 2048
		}
		for i := 0; i <= limit; i++ {
			frameLen, ok := parseMPEGFrameLen(data[i:])
			if !ok || i+frameLen+2 > len(data) {
				continue
			}
			if data[i+frameLen] == 0xFF && (data[i+frameLen+1]&0xFE) == (data[i+1]&0xFE) {
				return i
			}
		}
	}
	return 0
}

// buildSilentMP3Frame constructs a zero-payload MPEG Layer III frame matching
// the stream's sample rate/bitrate/channel mode (falling back to 64kbps/48kHz).
// Sent as a keep-alive during upstream CDN pauses so libfiio_decoder.so's 2s
// socket timeout never tears down a healthy live radio session.
func buildSilentMP3Frame(data []byte) []byte {
	if len(data) >= 4 {
		start := findAudioFrameSync(data, "audio/mpeg")
		if start+4 <= len(data) && data[start] == 0xFF && (data[start+1]&0xE0) == 0xE0 {
			b1 := data[start+1]
			b2 := data[start+2]
			b3 := data[start+3]
			ver := (b1 >> 3) & 0x03
			layer := (b1 >> 1) & 0x03
			brIdx := (b2 >> 4) & 0x0F
			srIdx := (b2 >> 2) & 0x03
			if ver != 1 && layer == 1 && brIdx >= 1 && brIdx <= 14 && srIdx <= 2 {
				sr := mpegSampleRates[ver][srIdx]
				kbps := 0
				if ver == 3 {
					kbps = mpeg1L3Bitrates[brIdx]
				} else {
					kbps = mpeg2L23Bitrates[brIdx]
				}
				if sr > 0 && kbps > 0 {
					bitrate := kbps * 1000
					frameLen := 72 * bitrate / sr
					if ver == 3 {
						frameLen = 144 * bitrate / sr
					}
					if frameLen >= 24 && frameLen <= 1440 {
						frame := make([]byte, frameLen)
						frame[0] = 0xFF
						frame[1] = b1 | 0x01  // no CRC protection
						frame[2] = b2 &^ 0x02 // no padding
						frame[3] = b3
						sideLen := 32
						isMono := ((b3 >> 6) & 0x03) == 3
						if ver == 3 {
							if isMono {
								sideLen = 17
							}
						} else {
							if isMono {
								sideLen = 9
							} else {
								sideLen = 17
							}
						}
						for i := 4 + sideLen; i < len(frame); i++ {
							frame[i] = 0xFF
						}
						return frame
					}
				}
			}
		}
	}
	frame := make([]byte, 192)
	frame[0] = 0xFF
	frame[1] = 0xFB
	frame[2] = 0x54
	frame[3] = 0x64
	for i := 36; i < len(frame); i++ {
		frame[i] = 0xFF
	}
	return frame
}

func (a *App) raceRadioVariantsWithPeek(ctx context.Context, urlA, urlB string, minBytes int) (*http.Response, *bufio.Reader, error) {
	type raceResult struct {
		idx  int
		resp *http.Response
		br   *bufio.Reader
		err  error
	}
	ctxA, cancelA := context.WithCancel(ctx)
	ctxB, cancelB := context.WithCancel(ctx)
	cancels := [2]context.CancelFunc{cancelA, cancelB}
	ch := make(chan raceResult, 2)
	launch := func(idx int, targetCtx context.Context, target string) {
		go func() {
			resp, err := a.openUpstream(targetCtx, target, "")
			if err != nil {
				ch <- raceResult{idx: idx, err: err}
				return
			}
			resp.Body = &cancelOnCloseReadCloser{
				ReadCloser: resp.Body,
				cancel:     cancels[idx],
			}
			br := bufio.NewReaderSize(resp.Body, 32<<10)
			if minBytes > 0 {
				peek, perr := br.Peek(minBytes)
				if (perr != nil && perr != io.EOF) || len(peek) == 0 {
					_ = resp.Body.Close()
					if perr == nil {
						perr = errors.New("上游返回空音频流")
					}
					ch <- raceResult{idx: idx, err: perr}
					return
				}
			}
			ch <- raceResult{idx: idx, resp: resp, br: br}
		}()
	}
	launch(0, ctxA, urlA)
	launch(1, ctxB, urlB)

	var lastErr error
	for i := 0; i < 2; i++ {
		res := <-ch
		if res.err == nil && res.resp != nil {
			cancels[1-res.idx]()
			if i == 0 {
				go func() {
					other := <-ch
					if other.resp != nil && other.resp.Body != nil {
						_ = other.resp.Body.Close()
					}
				}()
			}
			return res.resp, res.br, nil
		}
		cancels[res.idx]()
		lastErr = res.err
	}
	if lastErr == nil {
		lastErr = errors.New("电台连接失败")
	}
	return nil, nil, lastErr
}

func (a *App) raceRadioVariants(ctx context.Context, urlA, urlB string) (*http.Response, error) {
	resp, br, err := a.raceRadioVariantsWithPeek(ctx, urlA, urlB, 4096)
	if err != nil {
		return nil, err
	}
	if br != nil {
		resp.Body = &bufferedReadCloser{
			Reader: br,
			closer: resp.Body,
		}
	}
	return resp, nil
}

func (a *App) openRadioUpstreamFast(ctx context.Context, rawURL string) (*http.Response, *bufio.Reader, error) {
	u, err := url.Parse(strings.TrimSpace(rawURL))
	if err == nil {
		host := strings.ToLower(u.Hostname())
		if host == "lhttp.qtfm.cn" || host == "lhttp.qingting.fm" {
			httpU := *u
			httpU.Scheme = "http"
			httpsU := *u
			httpsU.Scheme = "https"
			return a.raceRadioVariantsWithPeek(ctx, httpU.String(), httpsU.String(), 4096)
		}
	}
	resp, err := a.openUpstream(ctx, rawURL, "")
	if err != nil {
		return nil, nil, err
	}
	return resp, bufio.NewReaderSize(resp.Body, 32<<10), nil
}

func (a *App) preopenDirectStreamOnce(playCtx context.Context, rawURL string, isRadio bool) (*preopenedStream, error) {
	streamCtx, streamCancel := context.WithCancel(a.ctx)
	connectDone := make(chan struct{})
	var timedOut atomic.Bool
	timeout := 12 * time.Second
	if isRadio {
		timeout = radioPreopenTimeout
	}
	connectTimer := time.AfterFunc(timeout, func() {
		timedOut.Store(true)
		streamCancel()
	})
	go func() {
		select {
		case <-playCtx.Done():
			streamCancel()
		case <-connectDone:
		}
	}()

	var resp *http.Response
	var br *bufio.Reader
	var err error
	if isRadio {
		resp, br, err = a.openRadioUpstreamFast(streamCtx, rawURL)
	} else {
		resp, err = a.openUpstream(streamCtx, rawURL, "")
	}
	if err != nil {
		connectTimer.Stop()
		close(connectDone)
		streamCancel()
		if playCtx.Err() != nil {
			return nil, playCtx.Err()
		}
		if timedOut.Load() {
			return nil, context.DeadlineExceeded
		}
		return nil, err
	}

	if br == nil {
		br = bufio.NewReaderSize(resp.Body, 32<<10)
	}
	peekSize := 4096
	if isRadio {
		peekSize = 12288
	}
	peek, perr := br.Peek(peekSize)
	connectTimer.Stop()
	close(connectDone)

	if playCtx.Err() != nil {
		_ = resp.Body.Close()
		streamCancel()
		return nil, playCtx.Err()
	}
	if timedOut.Load() {
		_ = resp.Body.Close()
		streamCancel()
		return nil, context.DeadlineExceeded
	}
	if streamCtx.Err() != nil {
		_ = resp.Body.Close()
		streamCancel()
		return nil, streamCtx.Err()
	}
	if perr != nil && perr != io.EOF {
		_ = resp.Body.Close()
		streamCancel()
		return nil, perr
	}
	if len(peek) == 0 {
		_ = resp.Body.Close()
		streamCancel()
		return nil, errors.New("上游返回空音频流")
	}

	ct := normalizeContentType(resp.Header.Get("Content-Type"))
	if isPlaylistBody(peek, ct) {
		_ = resp.Body.Close()
		streamCancel()
		return nil, nil
	}
	if ct == "" || ct == "application/octet-stream" {
		ct = sniffContentType(peek)
	}
	if ct == "text/html" {
		_ = resp.Body.Close()
		streamCancel()
		return nil, errors.New("源地址返回网页而不是音频")
	}

	syncSkip := 0
	if isRadio {
		syncSkip = findAudioFrameSync(peek, ct)
		if syncSkip > 0 {
			_, _ = br.Discard(syncSkip)
		}
	}

	return &preopenedStream{
		resp:      resp,
		br:        br,
		cancel:    streamCancel,
		finalURL:  resp.Request.URL.String(),
		ct:        ct,
		syncSkip:  syncSkip,
		createdAt: time.Now(),
	}, nil
}

func (a *App) preopenDirectStream(playCtx context.Context, rawURL string, isRadio bool) (*preopenedStream, error) {
	t0 := time.Now()
	ps, err := a.preopenDirectStreamOnce(playCtx, rawURL, isRadio)
	if err == nil || !isRadio || playCtx.Err() != nil || time.Since(t0) >= 10*time.Second {
		return ps, err
	}
	a.log.Warnf("[Native] 电台首连失败，快速重试一次 (%s): %v", rawURL, err)
	return a.preopenDirectStreamOnce(playCtx, rawURL, isRadio)
}

func (a *App) openUpstream(ctx context.Context, rawURL, rangeHeader string) (*http.Response, error) {
	if err := validateHTTPURL(rawURL); err != nil {
		return nil, err
	}
	req, err := http.NewRequestWithContext(ctx, http.MethodGet, rawURL, nil)
	if err != nil {
		return nil, err
	}
	req.Header.Set("User-Agent", userAgent)
	req.Header.Set("Accept", "*/*")
	req.Header.Set("Icy-MetaData", "0")
	if rangeHeader != "" {
		req.Header.Set("Range", rangeHeader)
	}
	resp, err := a.doWithFallback(req)
	if err != nil {
		return nil, err
	}
	if resp.StatusCode < 200 || resp.StatusCode >= 300 {
		err := httpStatusError(resp)
		resp.Body.Close()
		return nil, err
	}
	return resp, nil
}

// --- Media token registry ---

func (a *App) registerMedia(kind, id, rawURL, title, subtitle, cover, ext, contentType, format string) *MediaEntry {
	if id == "" {
		id = rawURL
	}
	token := stableHash(kind+"|"+id, 16)
	ext = normalizeExt(ext)
	if ext == "" {
		ext = "mp3"
	}
	entry := &MediaEntry{
		Token:       token,
		Kind:        kind,
		ID:          id,
		URL:         rawURL,
		Title:       title,
		Subtitle:    subtitle,
		Cover:       cover,
		Ext:         ext,
		ContentType: normalizeContentType(contentType),
		Format:      format,
		Created:     time.Now().Unix(),
	}
	a.mu.Lock()
	changed := true
	if old, ok := a.media[token]; ok {
		if old.Created > 0 {
			entry.Created = old.Created
		}
		entry.PlaceholderPath = old.PlaceholderPath
		entry.ResolvedURL = old.ResolvedURL
		changed = old.Kind != entry.Kind ||
			old.ID != entry.ID ||
			old.URL != entry.URL ||
			old.Title != entry.Title ||
			old.Subtitle != entry.Subtitle ||
			old.Cover != entry.Cover ||
			old.Ext != entry.Ext ||
			old.ContentType != entry.ContentType ||
			old.Format != entry.Format
	}
	a.media[token] = entry
	a.mu.Unlock()
	if changed {
		a.mediaDirty.Store(true)
	}
	return entry
}

func (a *App) lookupMedia(token string) *MediaEntry {
	a.mu.RLock()
	defer a.mu.RUnlock()
	if m, ok := a.media[token]; ok {
		c := *m
		return &c
	}
	return nil
}

func (a *App) mediaProxyURL(entry *MediaEntry) string {
	if entry == nil {
		return ""
	}
	ext := normalizeExt(entry.Ext)
	if ext == "" {
		ext = "mp3"
	}
	return fmt.Sprintf("http://127.0.0.1:%d/audio/%s.%s", a.port, entry.Token, ext)
}

func normalizeExt(ext string) string {
	ext = strings.ToLower(strings.TrimPrefix(strings.TrimSpace(ext), "."))
	switch ext {
	case "mp3", "mp2", "mpeg":
		return "mp3"
	case "aac", "adts", "aacp":
		return "aac"
	case "m4a", "m4b", "mp4":
		return "m4a"
	case "flac":
		return "flac"
	case "ogg", "oga", "opus":
		return "ogg"
	case "wav":
		return "wav"
	case "ape":
		return "ape"
	case "wma":
		return "wma"
	case "m3u8":
		return "aac"
	case "ts":
		return "aac"
	default:
		return ext
	}
}

func extFromURL(raw string) string {
	u, err := url.Parse(raw)
	if err != nil {
		return ""
	}
	ext := strings.TrimPrefix(strings.ToLower(path.Ext(u.Path)), ".")
	if ext == "" {
		return ""
	}
	return normalizeExt(ext)
}

func extFromContentType(ct string) string {
	switch normalizeContentType(ct) {
	case "audio/mpeg":
		return "mp3"
	case "audio/aac":
		return "aac"
	case "audio/mp4":
		return "m4a"
	case "audio/flac":
		return "flac"
	case "audio/ogg":
		return "ogg"
	case "audio/wav":
		return "wav"
	case "audio/ape":
		return "ape"
	case "audio/x-ms-wma":
		return "wma"
	}
	return ""
}

func normalizeContentType(ct string) string {
	if ct == "" {
		return ""
	}
	mt, _, err := mime.ParseMediaType(ct)
	if err != nil {
		mt = strings.TrimSpace(strings.Split(ct, ";")[0])
	}
	switch strings.ToLower(mt) {
	case "audio/mpeg", "audio/mp3", "audio/x-mp3", "audio/mpeg3", "audio/x-mpeg":
		return "audio/mpeg"
	case "audio/aac", "audio/aacp", "audio/x-aac", "audio/x-aacp", "audio/lc-aac", "audio/he-aac v1", "audio/he-aac v2":
		return "audio/aac"
	case "audio/mp4", "audio/m4a", "audio/x-m4a", "video/mp4":
		return "audio/mp4"
	case "audio/ogg", "application/ogg", "audio/x-ogg", "audio/opus":
		return "audio/ogg"
	case "audio/flac", "audio/x-flac":
		return "audio/flac"
	case "audio/wav", "audio/x-wav", "audio/wave":
		return "audio/wav"
	case "audio/ape", "audio/x-ape":
		return "audio/ape"
	case "audio/x-ms-wma", "audio/wma":
		return "audio/x-ms-wma"
	case "video/mp2t", "video/mpegts", "application/mp2t":
		return "video/mp2t"
	case "application/vnd.apple.mpegurl", "application/x-mpegurl", "audio/mpegurl", "audio/x-mpegurl":
		return "application/vnd.apple.mpegurl"
	case "audio/x-scpls", "application/pls+xml":
		return "audio/x-scpls"
	case "text/html", "application/xhtml+xml":
		return "text/html"
	case "application/octet-stream":
		return "application/octet-stream"
	default:
		return strings.ToLower(mt)
	}
}

func mimeForExt(ext string) string {
	switch normalizeExt(ext) {
	case "mp3":
		return "audio/mpeg"
	case "aac":
		return "audio/aac"
	case "m4a":
		return "audio/mp4"
	case "flac":
		return "audio/flac"
	case "ogg":
		return "audio/ogg"
	case "wav":
		return "audio/wav"
	case "ape":
		return "audio/ape"
	case "wma":
		return "audio/x-ms-wma"
	default:
		return "audio/mpeg"
	}
}

func protocolInfoFor(ct string) string {
	ct = normalizeContentType(ct)
	if ct == "" || ct == "application/octet-stream" || ct == "video/mp2t" ||
		ct == "application/vnd.apple.mpegurl" || ct == "text/html" {
		ct = "audio/mpeg"
	}
	return "http-get:*:" + ct + ":*"
}

func albumForType(mediaType string) string {
	if mediaType == "podcast" {
		return "DISC 播客"
	}
	return "DISC 网络电台"
}

func didlMetadata(title, artist, album, cover, mediaURL, contentType string, optionalDuration ...string) string {
	if title == "" {
		if artist != "" {
			title = artist
			artist = album
		} else {
			title = "DISC 流媒体"
		}
	}
	// In FiiO's native DLNA player screen (mq_ui 0x47785c / dlna_player.c):
	// - 0x8de26c (28pt bold top label, main title) is updated with song_artist_name (<upnp:artist>)
	// - 0x8de264 (22pt bottom label, subtitle) is updated with song_name (<dc:title>)
	// To display the specific episode title or radio station name as the prominent main title
	// on screen, and the subscription feed or category as the secondary subtitle:
	// - Put specific program title in <upnp:artist>
	// - Put feed/category subtitle in <dc:title> (falling back to album/title so it's never empty)
	subTitle := artist
	if subTitle == "" {
		if album != "" {
			subTitle = album
		} else {
			subTitle = title
		}
	}

	mime := "audio/mpeg"
	if contentType != "" && contentType != "application/octet-stream" {
		mime = contentType
	}
	dur := "0:00:00"
	if len(optionalDuration) > 0 && optionalDuration[0] != "" {
		dur = optionalDuration[0]
	}
	var b strings.Builder
	b.WriteString(`<DIDL-Lite xmlns="urn:schemas-upnp-org:metadata-1-0/DIDL-Lite/" xmlns:dc="http://purl.org/dc/elements/1.1/" xmlns:upnp="urn:schemas-upnp-org:metadata-1-0/upnp/">`)
	b.WriteString(`<item id="online" parentID="0" restricted="1">`)
	b.WriteString("<dc:title>" + xmlEscape(subTitle) + "</dc:title>")
	b.WriteString("<upnp:artist>" + xmlEscape(title) + "</upnp:artist>")
	if album != "" {
		b.WriteString("<upnp:album>" + xmlEscape(album) + "</upnp:album>")
	}
	b.WriteString("<upnp:class>object.item.audioItem.musicTrack</upnp:class>")
	if cover != "" && (strings.HasPrefix(cover, "http://") || strings.HasPrefix(cover, "https://")) {
		b.WriteString("<upnp:albumArtURI>" + xmlEscape(cover) + "</upnp:albumArtURI>")
	}
	b.WriteString(`<res protocolInfo="http-get:*:` + mime + `:*" duration="` + xmlEscape(dur) + `">` + xmlEscape(mediaURL) + `</res>`)
	b.WriteString(`</item></DIDL-Lite>`)
	return b.String()
}

func (a *App) findPodcastDuration(streamURL, title string) string {
	// The UI ships a hardcoded episode list whose URLs carry a uid= parameter
	// and an expiring jt= signature, while the RSS enclosure may carry a
	// different signature. Compare canonical keys so a signed URL still finds
	// its episode. Title equality is the second chance: the hardcoded list and
	// the feed use the same episode title.
	wantKey := canonicalMediaKey(streamURL)
	wantTitle := strings.ToLower(strings.TrimSpace(title))
	a.mu.RLock()
	defer a.mu.RUnlock()
	for _, feed := range a.podcasts {
		for _, ep := range feed.Episodes {
			match := wantKey != "" && canonicalMediaKey(ep.AudioURL) == wantKey
			if !match && wantTitle != "" {
				match = strings.EqualFold(strings.TrimSpace(ep.Title), strings.TrimSpace(title))
			}
			if !match {
				continue
			}
			d := strings.TrimSpace(ep.Duration)
			if d != "" {
				sec := parseTimeSeconds(d)
				if sec > 0 {
					return formatSeconds(sec)
				}
				return d
			}
		}
	}
	return ""
}

// --- Probing ---

type ProbeResult struct {
	URL         string `json:"url"`
	FinalURL    string `json:"final_url"`
	ContentType string `json:"content_type"`
	Ext         string `json:"ext"`
	Format      string `json:"format"`
	Status      int    `json:"status"`
	Bytes       int64  `json:"bytes"`
	ElapsedMS   int64  `json:"elapsed_ms"`
	Error       string `json:"error,omitempty"`
}

func (a *App) probeStream(ctx context.Context, rawURL string) (*ProbeResult, error) {
	start := time.Now()
	if err := validateHTTPURL(rawURL); err != nil {
		return nil, err
	}
	res := &ProbeResult{URL: rawURL}
	var err error
	if looksLikeHLSURL(rawURL) {
		err = a.probeHLSURL(ctx, rawURL, res, 0)
	} else {
		err = a.probeDirect(ctx, rawURL, res, 0)
	}
	res.ElapsedMS = time.Since(start).Milliseconds()
	if err != nil {
		res.Error = err.Error()
		a.recordProbe(res)
		return nil, err
	}
	if res.Ext == "" {
		res.Ext = extFromContentType(res.ContentType)
	}
	if res.Ext == "" {
		res.Ext = "mp3"
	}
	res.ContentType = normalizeContentType(res.ContentType)
	if res.ContentType == "" || res.ContentType == "application/octet-stream" {
		res.ContentType = mimeForExt(res.Ext)
	}
	a.recordProbe(res)
	return res, nil
}

func (a *App) recordProbe(res *ProbeResult) {
	msg := fmt.Sprintf("%s type=%s ext=%s format=%s bytes=%d elapsed=%dms", res.URL, res.ContentType, res.Ext, res.Format, res.Bytes, res.ElapsedMS)
	if res.Error != "" {
		msg += " error=" + res.Error
	}
	a.mu.Lock()
	a.lastProbe = msg
	a.mu.Unlock()
	if res.Error != "" {
		a.log.Warnf("探测音频失败: %s", msg)
	} else {
		a.log.Infof("探测音频成功: %s", msg)
	}
}

func (a *App) probeDirect(ctx context.Context, rawURL string, res *ProbeResult, depth int) error {
	if depth > 3 {
		return errors.New("播放列表嵌套层级过深")
	}
	req, err := http.NewRequestWithContext(ctx, http.MethodGet, rawURL, nil)
	if err != nil {
		return err
	}
	req.Header.Set("User-Agent", userAgent)
	req.Header.Set("Accept", "*/*")
	req.Header.Set("Icy-MetaData", "0")
	req.Header.Set("Range", "bytes=0-8191")
	resp, err := a.doWithFallback(req)
	if err != nil {
		return err
	}
	defer resp.Body.Close()
	if resp.StatusCode < 200 || resp.StatusCode >= 300 {
		return httpStatusError(resp)
	}
	res.Status = resp.StatusCode
	res.FinalURL = resp.Request.URL.String()
	ct := normalizeContentType(resp.Header.Get("Content-Type"))
	br := bufio.NewReaderSize(resp.Body, 16<<10)
	peek, _ := br.Peek(8192)
	if isPlaylistBody(peek, ct) {
		data := make([]byte, 0, 8192)
		tmp := make([]byte, 8192)
		for len(data) < 512<<10 {
			n, er := br.Read(tmp)
			if n > 0 {
				data = append(data, tmp[:n]...)
			}
			if er != nil {
				break
			}
			if n == 0 {
				break
			}
		}
		res.Bytes = int64(len(data))
		if bytes.Contains(data, []byte("#EXT-X-")) {
			return a.probeHLSURL(ctx, res.FinalURL, res, depth+1)
		}
		next := firstPlaylistURL(string(data), res.FinalURL)
		if next == "" {
			return errors.New("播放列表中没有可用的音频地址")
		}
		return a.probeStreamInto(ctx, next, res, depth+1)
	}

	if ct == "" || ct == "application/octet-stream" {
		ct = sniffContentType(peek)
	}
	if ct == "text/html" {
		return errors.New("地址返回了网页而不是音频")
	}
	if ct == "video/mp2t" {
		d := &tsDemux{}
		var buf bytes.Buffer
		_, _ = d.feed(peek, &buf)
		res.Format = "ts"
		if d.audioFormat == "mp3" {
			res.Ext = "mp3"
			res.ContentType = "audio/mpeg"
		} else {
			res.Ext = "aac"
			res.ContentType = "audio/aac"
		}
		res.Bytes = int64(len(peek))
		return nil
	}
	if ct == "" {
		ct = mimeForExt(extFromURL(rawURL))
	}
	res.ContentType = ct
	res.Ext = extFromContentType(ct)
	if res.Ext == "" {
		res.Ext = extFromURL(rawURL)
	}
	if res.Ext == "" {
		res.Ext = "mp3"
	}
	res.Format = "direct"
	res.Bytes = int64(len(peek))
	return nil
}

func (a *App) probeStreamInto(ctx context.Context, rawURL string, res *ProbeResult, depth int) error {
	if looksLikeHLSURL(rawURL) {
		return a.probeHLSURL(ctx, rawURL, res, depth)
	}
	return a.probeDirect(ctx, rawURL, res, depth)
}

func (a *App) probeHLSURL(ctx context.Context, playlistURL string, res *ProbeResult, depth int) error {
	if depth > 4 {
		return errors.New("HLS 播放列表嵌套层级过深")
	}
	pl, err := a.loadMediaPlaylist(ctx, playlistURL, depth)
	if err != nil {
		return err
	}
	res.FinalURL = pl.URL
	res.Format = "hls"
	res.Status = 200

	start := 0
	if !pl.EndList && len(pl.Segments) > 1 {
		start = len(pl.Segments) - 1
	}
	var lastErr error
	for attempt := 0; attempt < 3; attempt++ {
		idx := start - attempt
		if idx < 0 || idx >= len(pl.Segments) {
			continue
		}
		seg := pl.Segments[idx]
		data, _, err := a.fetchHLSSegment(ctx, seg)
		if err != nil {
			lastErr = err
			continue
		}
		res.Bytes = int64(len(data))
		format := detectSegmentFormat(data)
		switch format {
		case "ts":
			d := &tsDemux{}
			var buf bytes.Buffer
			_, _ = d.feed(data, &buf)
			if d.audioFormat == "mp3" {
				res.Ext = "mp3"
				res.ContentType = "audio/mpeg"
			} else {
				res.Ext = "aac"
				res.ContentType = "audio/aac"
			}
		case "mp4":
			res.Ext = "m4a"
			res.ContentType = "audio/mp4"
		case "mp3":
			res.Ext = "mp3"
			res.ContentType = "audio/mpeg"
		case "aac":
			res.Ext = "aac"
			res.ContentType = "audio/aac"
		default:
			res.Ext = "aac"
			res.ContentType = "audio/aac"
		}
		return nil
	}
	if lastErr != nil {
		return fmt.Errorf("HLS 分片下载失败: %w", lastErr)
	}
	return errors.New("HLS 播放列表没有可播放分片")
}

// --- Playback ---

func (a *App) resolveLocalAudio(rawURL, title, subtitle string) (string, string, string) {
	p := a.findDownloadedEpisodePath(subtitle, title, rawURL)
	if p == "" && rawURL != "" {
		p = a.findDownloadedEpisodePath("", title, rawURL)
	}
	if p == "" {
		return "", "", ""
	}
	ext := strings.TrimPrefix(strings.ToLower(filepath.Ext(p)), ".")
	if ext == "" {
		ext = "mp3"
	}
	ct := mimeForExt(ext)
	if ct == "" {
		ct = "audio/mpeg"
	}
	return p, ext, ct
}

func (a *App) PlayStream(ctx context.Context, streamURL, title, subtitle, cover, mediaType string) error {
	localPath, localExt, localCT := a.resolveLocalAudio(streamURL, title, subtitle)
	if localPath == "" {
		if err := validateHTTPURL(streamURL); err != nil {
			a.setStatusError(err.Error())
			return err
		}
	}
	gen := a.currentPlayGen()
	if title == "" {
		title = "DISC 流媒体"
	}
	if mediaType == "" {
		mediaType = "radio"
	}
	album := "DISC 网络电台"
	if mediaType == "podcast" {
		album = "DISC 播客"
	}

	// Transparently resolve RSS feed URLs to the latest playable audio stream
	if localPath == "" && (strings.HasSuffix(strings.ToLower(streamURL), ".xml") || strings.Contains(streamURL, "feed") || mediaType == "podcast") {
		isFeedURL := strings.HasSuffix(strings.ToLower(streamURL), ".xml")
		if !isFeedURL {
			a.mu.RLock()
			for _, pf := range a.podcasts {
				if pf.URL == streamURL {
					isFeedURL = true
					break
				}
			}
			a.mu.RUnlock()
		}
		if isFeedURL {
			a.log.Infof("检测到播客 RSS 订阅链接: %s，正在自动获取最新单集音频…", streamURL)
			feed, ferr := a.FetchPodcastEpisodes(ctx, streamURL, false)
			if ferr == nil && feed != nil && len(feed.Episodes) > 0 {
				a.log.Infof("成功获取单集: %s (%s)", feed.Episodes[0].Title, feed.Episodes[0].AudioURL)
				streamURL = feed.Episodes[0].AudioURL
				if subtitle == "" || subtitle == "未知单集" || subtitle == "播客" {
					subtitle = feed.Episodes[0].Title
				}
				if feed.Cover != "" {
					cover = feed.Cover
				}
				localPath, localExt, localCT = a.resolveLocalAudio(streamURL, feed.Episodes[0].Title, feed.Title)
			} else {
				a.log.Warnf("从 RSS %s 获取单集失败: %v", streamURL, ferr)
			}
		}
	}

	if localPath == "" && !a.hasNetworkIP() {
		err := errors.New("当前未连接 Wi-Fi，且该单集尚未离线下载")
		a.setStatusError(err.Error())
		return err
	}

	if err := ctx.Err(); err != nil {
		return err
	}

	// Persist the outgoing episode before replacing it. Users normally switch
	// episodes without pressing Stop, so relying on the 15-second poll loses
	// the last few seconds (and often the whole episode if it was short).
	a.captureCurrentBreakpoint("switch")
	a.session.stop()
	if a.isNativeMode() {
		cancelCtx, cancelCancel := context.WithTimeout(a.ctx, 500*time.Millisecond)
		_ = a.nativeCancel(cancelCtx)
		cancelCancel()
	}
	a.stopRadioRelay()
	a.clearSlicedPreopen()
	a.cancelAllActiveStreams()
	a.pcm.reset(0)

	a.mu.Lock()
	a.status.Playing = false
	a.status.Type = mediaType
	a.status.Title = title
	a.status.SubTitle = subtitle
	a.status.Cover = cover
	a.status.StreamURL = streamURL
	a.status.ProxyURL = ""
	a.status.ContentType = ""
	a.status.RendererState = "CONNECTING"
	a.status.Error = ""
	a.status.UpdatedAt = time.Now().Format("2006-01-02 15:04:05")
	a.mu.Unlock()

	ext := "mp3"
	ct := "audio/mpeg"
	format := ""
	resolvedURL := streamURL

	if localPath != "" {
		ext = localExt
		ct = localCT
		resolvedURL = localPath
		if a.log != nil {
			a.log.Infof("命中离线缓存文件直播: %s -> %s (ext=%s ct=%s)", title, localPath, ext, ct)
		}
	} else {
		if unwrapped := unwrapRedirectParamURL(resolvedURL); unwrapped != "" {
			resolvedURL = unwrapped
			a.log.Infof("直连解包重定向地址: %s", resolvedURL)
		}
		directExt := extFromURL(resolvedURL)
		isKnownDirect := (directExt == "mp3" || directExt == "m4a" || directExt == "aac" || directExt == "flac" || directExt == "wav" || directExt == "ogg") && !looksLikeHLSURL(resolvedURL)

		if isKnownDirect {
			ext = directExt
			ct = mimeForExt(ext)
			a.log.Infof("直链音频跳过探测直接推流: %s (ext=%s ct=%s)", resolvedURL, ext, ct)
		} else {
			// Fast probe (3 seconds timeout), fallback to URL ext MIME if timed out or failed
			probeCtx, probeCancel := context.WithTimeout(ctx, 3*time.Second)
			probe, err := a.probeStream(probeCtx, resolvedURL)
			probeCancel()
			if err == nil && probe != nil {
				if probe.Ext != "" {
					ext = probe.Ext
				}
				if probe.ContentType != "" {
					ct = probe.ContentType
				}
				format = probe.Format
				if probe.FinalURL != "" {
					resolvedURL = probe.FinalURL
				}
			} else {
				if uExt := extFromURL(resolvedURL); uExt != "" {
					ext = uExt
					ct = mimeForExt(ext)
				}
			}
		}

		// Secondary check: if probe returned xml/html content-type for a podcast URL
		if strings.Contains(ct, "xml") || strings.Contains(ct, "text/html") {
			a.log.Warnf("探测到非音频 Content-Type: %s (%s)，尝试作为播客 RSS 解析…", ct, streamURL)
			feed, ferr := a.FetchPodcastEpisodes(ctx, streamURL, false)
			if ferr == nil && feed != nil && len(feed.Episodes) > 0 {
				a.log.Infof("成功从 RSS 解析到最新音频: %s -> %s", feed.Episodes[0].Title, feed.Episodes[0].AudioURL)
				streamURL = feed.Episodes[0].AudioURL
				subtitle = feed.Episodes[0].Title
				if feed.Cover != "" {
					cover = feed.Cover
				}
				probeCtx2, probeCancel2 := context.WithTimeout(ctx, 3*time.Second)
				probe2, err2 := a.probeStream(probeCtx2, streamURL)
				probeCancel2()
				if err2 == nil && probe2 != nil {
					if probe2.Ext != "" {
						ext = probe2.Ext
					}
					if probe2.ContentType != "" {
						ct = probe2.ContentType
					}
					format = probe2.Format
					if probe2.FinalURL != "" {
						resolvedURL = probe2.FinalURL
					}
				} else {
					ext = "mp3"
					ct = "audio/mpeg"
				}
			}
		}
	}

	if err := ctx.Err(); err != nil {
		return err
	}
	entry := a.registerMedia(mediaType, stableHash(streamURL, 20), streamURL, title, subtitle, cover, ext, ct, format)
	a.mu.Lock()
	if old, ok := a.media[entry.Token]; ok {
		if old.ResolvedURL != resolvedURL || old.LocalPath != localPath || old.ContentType != ct || old.Ext != ext || old.Format != format {
			old.ResolvedURL = resolvedURL
			old.LocalPath = localPath
			old.ContentType = ct
			old.Ext = ext
			old.Format = format
			a.mediaDirty.Store(true)
		}
		c := *old
		entry = &c
	}
	a.mu.Unlock()

	if err := ctx.Err(); err != nil {
		return err
	}
	proxyURL := a.mediaProxyURL(entry)
	a.mu.Lock()
	a.status.ProxyURL = proxyURL
	a.status.ContentType = ct
	a.mu.Unlock()

	if a.isNativeMode() {
		podcastDur := ""
		initDurSec := 0
		if mediaType == "podcast" {
			podcastDur = a.findPodcastDuration(streamURL, subtitle)
			if podcastDur == "" {
				podcastDur = a.findPodcastDuration(streamURL, title)
			}
			if podcastDur != "" {
				initDurSec = parseTimeSeconds(podcastDur)
			}
		}

		resumeSec := 0
		if mediaType == "podcast" {
			if bp, hasBp := a.getBreakpoint(streamURL, title, subtitle); hasBp {
				initDurSec = sanitizeDuration(initDurSec, bp.Duration)
				if bp.Position >= 5 && !durationReachedEnd(bp.Position, bp.Duration) {
					resumeSec = bp.Position
					a.log.Infof("[Breakpoint] 找到历史播放断点: %s / %s -> %s (%d 秒)", title, subtitle, formatSeconds(resumeSec), resumeSec)
				}
			}
		}

		playTarget := proxyURL
		if localPath != "" {
			playTarget = localPath
		} else if mediaType == "radio" {
			relay, syncSkip, rerr := a.startRadioRelay(ctx, entry.Token, resolvedURL)
			if rerr != nil {
				if ctx.Err() != nil {
					return ctx.Err()
				}
				a.log.Warnf("[Native] 预连接音频流失败 (%s): %v", title, rerr)
				errCtx, errCancel := context.WithTimeout(a.ctx, 1500*time.Millisecond)
				a.nativeReportError(errCtx, "连接电台/音频流超时")
				errCancel()
				msg := "连接音频流失败: " + rerr.Error()
				a.setStatusError(msg)
				a.setLastStreamError(msg)
				return errors.New(msg)
			}
			if relay != nil {
				if relay.finalURL != "" && relay.finalURL != resolvedURL {
					resolvedURL = relay.finalURL
				}
				a.mu.Lock()
				if old, ok := a.media[entry.Token]; ok {
					changed := false
					if relay.finalURL != "" && old.ResolvedURL != relay.finalURL {
						old.ResolvedURL = relay.finalURL
						changed = true
					}
					if relay.ct != "" {
						ct = relay.ct
						if old.ContentType != relay.ct {
							old.ContentType = relay.ct
							changed = true
						}
					}
					if newExt := extFromContentType(relay.ct); newExt != "" && newExt != old.Ext {
						old.Ext = newExt
						ext = newExt
						changed = true
					}
					if relay.isHLS && old.Format != "" {
						old.Format = ""
						changed = true
					}
					if changed {
						a.mediaDirty.Store(true)
					}
					c := *old
					entry = &c
				}
				proxyURL = a.mediaProxyURL(entry)
				playTarget = proxyURL
				a.status.ProxyURL = proxyURL
				a.status.ContentType = ct
				a.mu.Unlock()
				a.log.Infof("[Native] 电台中继预连接就绪: %s -> %s (ct=%s ext=%s buf=%dB skip=%dB)", title, relay.finalURL, relay.ct, entry.Ext, relay.bufferedBytes(), syncSkip)
			}
		} else if format != "hls" && !looksLikeHLSURL(resolvedURL) {
			slicedOK := false
			if ext == "mp3" && resumeSec > 0 {
				if serr := a.preopenMP3SeekSlice(ctx, entry.Token, resolvedURL, resumeSec, initDurSec); serr == nil {
					slicedOK = true
				} else if ctx.Err() != nil {
					return ctx.Err()
				} else {
					a.log.Warnf("[Native] MP3 断点预连接失败，回退常规预连接 (%s): %v", title, serr)
				}
			}
			if !slicedOK {
				ps, perr := a.preopenDirectStream(ctx, resolvedURL, false)
				if perr != nil {
					if ctx.Err() != nil {
						return ctx.Err()
					}
					a.log.Warnf("[Native] 预连接音频流失败 (%s): %v", title, perr)
					errCtx, errCancel := context.WithTimeout(a.ctx, 1500*time.Millisecond)
					a.nativeReportError(errCtx, "连接电台/音频流超时")
					errCancel()
					msg := "连接音频流失败: " + perr.Error()
					a.setStatusError(msg)
					a.setLastStreamError(msg)
					return errors.New(msg)
				}
				if ps != nil {
					if ps.finalURL != "" && ps.finalURL != resolvedURL {
						resolvedURL = ps.finalURL
					}
					a.mu.Lock()
					if old, ok := a.media[entry.Token]; ok {
						changed := false
						if ps.finalURL != "" && old.ResolvedURL != ps.finalURL {
							old.ResolvedURL = ps.finalURL
							changed = true
						}
						if ps.ct != "" && (old.ContentType == "" || old.ContentType == "application/octet-stream") {
							old.ContentType = ps.ct
							ct = ps.ct
							a.status.ContentType = ps.ct
							changed = true
						}
						if changed {
							a.mediaDirty.Store(true)
						}
						c := *old
						entry = &c
					}
					a.mu.Unlock()
					if ext == "mp3" {
						a.cacheMP3MetaFromPreopened(entry.Token, ps)
					}
					a.storePreopened(entry.Token, ps)
					a.log.Infof("[Native] 音频流预连接就绪: %s -> %s (ct=%s buf=%dB skip=%dB)", title, ps.finalURL, ps.ct, ps.br.Buffered(), ps.syncSkip)
				}
			}
		}
		if err := ctx.Err(); err != nil {
			a.stopRadioRelay()
			a.clearSlicedPreopen()
			a.closePreopened(a.takePreopened(entry.Token))
			return err
		}
		if err := a.nativePlay(ctx, playTarget, mediaType, title, subtitle, resumeSec, initDurSec); err != nil {
			a.stopRadioRelay()
			a.clearSlicedPreopen()
			a.closePreopened(a.takePreopened(entry.Token))
			if ctx.Err() != nil {
				return ctx.Err()
			}
			msg := "启动播放失败: " + err.Error()
			a.setStatusError(msg)
			a.setLastStreamError(msg)
			return errors.New(msg)
		}

		a.mu.Lock()
		a.status.Playing = true
		a.status.Error = ""
		a.status.RendererState = "CONNECTING"
		a.status.RendererURI = playTarget
		a.status.Duration = initDurSec
		if initDurSec > 0 {
			a.status.DurationStr = formatDisplayTime(initDurSec)
		} else {
			a.status.DurationStr = "--:--"
		}
		if resumeSec > 0 {
			a.status.Position = resumeSec
			a.status.PositionStr = formatDisplayTime(resumeSec)
		} else {
			a.status.Position = 0
			a.status.PositionStr = "00:00"
		}
		a.status.UpdatedAt = time.Now().Format("2006-01-02 15:04:05")
		a.mu.Unlock()

		a.session.start(mediaType, streamURL, title, subtitle, resumeSec, initDurSec)
		a.broadcastPlaybackState(mediaType, a.status.Position, a.status.Duration, true)
		a.log.Infof("[Native] 开始播放: %s / %s  target=%s resume=%ds dur=%ds", title, subtitle, playTarget, resumeSec, initDurSec)
		return nil
	}

	r, err := a.ensureRenderer(ctx, 8*time.Second)
	if err != nil {
		if ctx.Err() != nil {
			return ctx.Err()
		}
		msg := "未找到播放器: " + err.Error()
		a.setStatusError(msg)
		a.setLastStreamError(msg)
		return errors.New(msg)
	}

	// Do not send Stop before SetAVTransportURI. mq_player tears down and
	// rebinds its UPnP port when it receives Stop, so the following
	// SetAVTransportURI hits the old, already-closed port and waits for its
	// 2-second timeout (the field logs show 12-18 second startup stalls).
	// SetAVTransportURI replaces the current stream atomically.

	// Prepare cover image and cache bytes
	coverBytes := a.prepareCoverImage(ctx, cover, mediaType, title, subtitle)
	a.currentCoverMu.Lock()
	a.currentCoverBytes = coverBytes
	a.currentCoverMu.Unlock()

	// Publish the cover for mq_ui. Writing /usr/data/fiio/net_cover.jpg on the
	// critical path costs 50-200ms on a sync-mounted filesystem, and mq_ui only
	// needs it once the renderer is actually playing, so do it in the background
	// with an atomic rename.
	a.writeNetCoverAsync(coverBytes)

	if err := ctx.Err(); err != nil {
		return err
	}

	localCoverURL := fmt.Sprintf("http://127.0.0.1:%d/cover.jpg", a.port)
	a.mu.Lock()
	a.status.Cover = localCoverURL
	a.mu.Unlock()

	podcastDur := ""
	initDurSec := 0
	if mediaType == "podcast" {
		podcastDur = a.findPodcastDuration(streamURL, subtitle)
		if podcastDur == "" {
			podcastDur = a.findPodcastDuration(streamURL, title)
		}
		if podcastDur != "" {
			initDurSec = parseTimeSeconds(podcastDur)
		}
	}

	resumeSec := 0
	if mediaType == "podcast" {
		if bp, hasBp := a.getBreakpoint(streamURL, title, subtitle); hasBp {
			initDurSec = sanitizeDuration(initDurSec, bp.Duration)
			if bp.Position >= 5 && !durationReachedEnd(bp.Position, bp.Duration) {
				resumeSec = bp.Position
				a.log.Infof("[Breakpoint] 找到历史播放断点: %s / %s -> %s (%d 秒)", title, subtitle, formatSeconds(resumeSec), resumeSec)
			}
		}
	}

	meta := didlMetadata(title, subtitle, album, localCoverURL, proxyURL, ct, podcastDur)
	err = a.setAVTransportWithRetry(ctx, r, proxyURL, meta)
	if err != nil {
		if ctx.Err() != nil {
			return ctx.Err()
		}
		a.log.Warnf("设置播放地址失败 (%v)，播放器可能刚重启或更换端口，立即重新发现…", err)
		a.setRenderer(nil)
		if freshR, ferr := a.ensureRenderer(ctx, 4*time.Second); ferr == nil && freshR != nil {
			r = freshR
			a.log.Infof("已重新发现活跃播放器: %s，立即重新下发播放地址", r.ControlURL)
			err = a.setAVTransportWithRetry(ctx, r, proxyURL, meta)
		}
	}
	if err != nil {
		if ctx.Err() != nil {
			return ctx.Err()
		}
		msg := "设置播放地址失败: " + err.Error()
		a.setStatusError(msg)
		a.setLastStreamError(msg)
		return errors.New(msg)
	}

	err = a.rendererPlayWithRetry(ctx, r)
	if err != nil {
		if ctx.Err() != nil {
			return ctx.Err()
		}
		a.log.Warnf("启动播放失败 (%v)，尝试重新发现播放器并恢复播放…", err)
		a.setRenderer(nil)
		if freshR, ferr := a.ensureRenderer(ctx, 4*time.Second); ferr == nil && freshR != nil {
			r = freshR
			_ = a.setAVTransportWithRetry(ctx, r, proxyURL, meta)
			err = a.rendererPlayWithRetry(ctx, r)
		}
	}
	if err != nil {
		if ctx.Err() != nil {
			return ctx.Err()
		}
		msg := "启动播放失败: " + err.Error()
		a.setStatusError(msg)
		a.setLastStreamError(msg)
		return errors.New(msg)
	}

	a.mu.Lock()
	a.status.Playing = true
	a.status.Error = ""
	a.status.RendererState = "PLAYING"
	a.status.RendererURI = proxyURL
	a.status.Duration = initDurSec
	if initDurSec > 0 {
		a.status.DurationStr = formatDisplayTime(initDurSec)
	}
	if resumeSec > 0 {
		a.status.Position = resumeSec
		a.status.PositionStr = formatDisplayTime(resumeSec)
	} else {
		a.status.Position = 0
		a.status.PositionStr = "00:00"
	}
	a.status.UpdatedAt = time.Now().Format("2006-01-02 15:04:05")
	a.mu.Unlock()

	a.session.start(mediaType, streamURL, title, subtitle, resumeSec, initDurSec)
	a.pcm.reset(resumeSec)

	a.broadcastPlaybackState(mediaType, a.status.Position, a.status.Duration, true)

	// Remove any online-music session files so native DLNA UI and stream audio info are fully visible
	_ = os.Remove("/tmp/disc-online-music/session")
	_ = os.Remove("/tmp/disc-online-music/active")
	_ = os.Remove("/tmp/disc-online-music/nowplaying")

	// 若存在断点且为播客，起播后等待 renderer 真正进入 PLAYING 再恢复断点位置。
	// 只延时 600ms 发一次 Seek 在 mq_player 上几乎必然失败：此时它还在缓冲，
	// 会返回成功但忽略跳转，或者直接返回 TRANSITIONING 错误。
	if resumeSec > 0 {
		go a.resumeAtBreakpoint(r, proxyURL, resumeSec, gen)
	}

	a.log.Infof("开始播放: %s / %s  renderer=%s proxy=%s cover=%s resume=%ds", title, subtitle, r.ControlURL, proxyURL, localCoverURL, resumeSec)
	return nil
}

// resumeAtBreakpoint waits until mq_player reports PLAYING, then retries Seek.
// A Seek sent during TRANSITIONING is frequently accepted but ignored, which is
// why the old fixed 600ms delay never restored the breakpoint.
func (a *App) resumeAtBreakpoint(r *RendererInfo, proxyURL string, targetSec int, gen int64) {
	if r == nil || targetSec <= 0 {
		return
	}
	deadline := time.Now().Add(12 * time.Second)
	// mq_player keeps reporting PLAYING from the previous session for a moment
	// after SetAVTransportURI, so a Seek sent the instant we see PLAYING is
	// silently dropped (field log 1.2.24: attempt 1 restarted at byte 0, attempt
	// 2 two seconds later worked). Require a short settle window before the
	// first attempt so the renderer has actually torn down and reopened.
	settle := time.Now().Add(1500 * time.Millisecond)
	playing := false
	for time.Now().Before(deadline) {
		if !a.playIsCurrent(gen) {
			return
		}
		st := a.getStatus()
		if st.ProxyURL != proxyURL {
			return
		}
		ctx, cancel := context.WithTimeout(a.ctx, 1200*time.Millisecond)
		vals, err := a.getTransportInfo(ctx, r)
		cancel()
		if err == nil && vals["CurrentTransportState"] == "PLAYING" &&
			!time.Now().Before(settle) {
			playing = true
			break
		}
		time.Sleep(250 * time.Millisecond)
	}
	if !playing {
		a.log.Warnf("[Breakpoint] 等待播放器进入 PLAYING 超时，仍尝试恢复断点 %s", formatSeconds(targetSec))
	}

	targetStr := formatRendererSeekTarget(targetSec)
	for attempt := 1; attempt <= 3; attempt++ {
		if !a.playIsCurrent(gen) {
			return
		}
		st := a.getStatus()
		if st.ProxyURL != proxyURL {
			return
		}
		a.log.Infof("[Breakpoint] 正在自动恢复断点播放 (%d/3): %s (%d 秒, UPnP REL_TIME: %s)", attempt, formatDisplayTime(targetSec), targetSec, targetStr)
		a.seekCheck.begin(targetSec)
		ctx, cancel := context.WithTimeout(a.ctx, 3*time.Second)
		err := a.rendererSeek(ctx, r, targetStr)
		cancel()
		if err == nil {
			// A 200 response only means "request received". Verify the byte
			// offset mq_player actually reopens the stream at before claiming
			// the breakpoint was restored.
			ok, _, start := a.seekCheck.verdict()
			if ok {
				a.pcm.setSeekTarget(targetSec)
				a.mu.Lock()
				a.status.Position = targetSec
				a.status.PositionStr = formatDisplayTime(targetSec)
				dur := a.status.Duration
				a.mu.Unlock()
				a.session.update(targetSec, dur, time.Now())
				a.broadcastPlaybackState("podcast", targetSec, dur, true)
				a.log.Infof("[Breakpoint] 已恢复到断点位置: %s", formatDisplayTime(targetSec))
				return
			}
			a.log.Warnf("[Breakpoint] 第 %d 次跳转未生效: 播放器从 %d 字节重播", attempt, start)
		} else {
			a.seekCheck.cancel()
			a.log.Warnf("[Breakpoint] 自动恢复断点播放失败 (%d/3): %v", attempt, err)
		}
		time.Sleep(500 * time.Millisecond)
	}

	// Every attempt was verified against the proxy byte offset: the renderer
	// really is back at the head of the file, so show that instead of the
	// stale target.
	a.pcm.reset(0)
	a.mu.Lock()
	a.status.Position = 0
	a.status.PositionStr = "00:00"
	dur := a.status.Duration
	a.mu.Unlock()
	a.session.update(0, dur, time.Now())
	a.broadcastPlaybackState("podcast", 0, dur, true)
	a.log.Warnf("[Breakpoint] 自动恢复断点失败，已从头播放")
}

func isTransientSOAPError(err error) bool {
	if err == nil {
		return false
	}
	s := strings.ToLower(err.Error())
	if strings.Contains(s, "context deadline exceeded") || strings.Contains(s, "timeout") {
		// The request was accepted but mq_player did not answer before the
		// deadline. Resending it restarts its buffering and makes startup much
		// slower; the caller will rediscover the new port instead.
		return false
	}
	return strings.Contains(s, "connection refused") ||
		strings.Contains(s, "connection reset") ||
		strings.Contains(s, "broken pipe") ||
		errors.Is(err, context.Canceled) ||
		// A keep-alive connection mq_player closed while rotating its UPnP
		// port; Go failed before the request was handled, so retrying is safe.
		strings.Contains(s, "server closed idle connection") ||
		strings.Contains(s, "eof") ||
		strings.Contains(s, "no route to host") ||
		strings.Contains(s, "network is unreachable")
}

func isSOAPTimeout(err error) bool {
	if err == nil {
		return false
	}
	return errors.Is(err, context.DeadlineExceeded) ||
		strings.Contains(strings.ToLower(err.Error()), "context deadline exceeded")
}

// rendererCurrentURIMatches verifies that a SetAVTransportURI that timed out
// was actually accepted. mq_player frequently answers after our deadline but
// still switches to the new stream; treating that as a failure tore down a
// playing radio stream and surfaced "播放失败" on the screen (field log
// 2026-11-16 08:19:50: audio kept flowing at 64 kbps while the UI showed an
// error).
func (a *App) rendererCurrentURIMatches(parent context.Context, r *RendererInfo, proxyURL string) bool {
	if r == nil || proxyURL == "" {
		return false
	}
	ctx, cancel := context.WithTimeout(parent, 2500*time.Millisecond)
	defer cancel()
	vals, err := a.getMediaInfo(ctx, r)
	if err != nil {
		return false
	}
	return strings.TrimSpace(vals["CurrentURI"]) == proxyURL
}

// mq_player answers SetAVTransportURI only after its request handler has opened
// the new stream, and that stream is our local proxy URL: the upstream DNS
// lookup and TLS handshake happen inside the player's own HTTP request. On this
// hardware that round trip takes 3-4 seconds (field log 2026-11-16 11:26/11:27:
// every SetAVTransportURI hit a 2s deadline, then spent another 1.5s verifying
// CurrentURI, rediscovered the same port and sent the request a second time,
// turning a 3-second start into 7-8 seconds). Give the first attempt enough
// room to actually complete; retries stay shorter because a renderer that is
// not answering at all must not stall the UI for long.
const (
	setAVTransportFirstTimeout = 6 * time.Second
	setAVTransportRetryTimeout = 4 * time.Second
)

// setAVTransportWithRetry delivers the stream to a renderer that may be in the
// middle of a restart. Only short connection failures are retried; a timeout is
// verified through GetMediaInfo instead of being resent, because resending
// restarts mq_player's buffering and makes startup slower. The 2nd/3rd attempts
// drop DIDL-Lite metadata because some builds reject it while they are still
// coming up.
func (a *App) setAVTransportWithRetry(ctx context.Context, r *RendererInfo, proxyURL, meta string) error {
	var err error
	for attempt := 0; attempt < 3; attempt++ {
		if attempt > 0 {
			select {
			case <-ctx.Done():
				return ctx.Err()
			case <-time.After(120 * time.Millisecond):
			}
		}
		payload := meta
		attemptTimeout := setAVTransportFirstTimeout
		if attempt > 0 {
			payload = ""
			attemptTimeout = setAVTransportRetryTimeout
		}
		start := time.Now()
		actx, cancel := context.WithTimeout(ctx, attemptTimeout)
		err = a.setAVTransportURI(actx, r, proxyURL, payload)
		cancel()
		if err == nil {
			// Visible proof for future field logs that the player really needed
			// several seconds, so the timeout is not shortened again.
			if elapsed := time.Since(start); elapsed >= 2*time.Second {
				a.log.Infof("设置播放地址完成: 耗时=%s 尝试=%d %s", elapsed.Round(100*time.Millisecond), attempt+1, r.ControlURL)
			}
			return nil
		}
		if isSOAPTimeout(err) {
			if a.rendererCurrentURIMatches(ctx, r, proxyURL) {
				// mq_player switched streams but answered too late. Do not tear
				// the playback down or report a failure; the audio is running.
				a.log.Infof("设置播放地址超时，但播放器已接受该地址，继续播放: %s (等待=%s)", r.ControlURL, time.Since(start).Round(100*time.Millisecond))
				return nil
			}
			// Still not accepted: do not resend to the same wedged handler, let
			// the caller rediscover the (usually rotated) UPnP port.
			return err
		}
		if !isTransientSOAPError(err) {
			return err
		}
	}
	return err
}

// rendererPlayWithRetry absorbs the short "connection refused" window while
// mq_player finishes restarting on the same port.
func (a *App) rendererPlayWithRetry(ctx context.Context, r *RendererInfo) error {
	var err error
	for attempt := 0; attempt < 3; attempt++ {
		if attempt > 0 {
			select {
			case <-ctx.Done():
				return ctx.Err()
			case <-time.After(120 * time.Millisecond):
			}
		}
		pctx, cancel := context.WithTimeout(ctx, 2*time.Second)
		err = a.rendererPlay(pctx, r)
		cancel()
		if err == nil {
			return nil
		}
		if !isTransientSOAPError(err) {
			return err
		}
	}
	return err
}

// waitForPlayback checks if renderer enters PLAYING non-destructively for placeholder or transition checks
func (a *App) waitForPlayback(ctx context.Context, r *RendererInfo, expectedURI string) (string, error) {
	ticker := time.NewTicker(300 * time.Millisecond)
	defer ticker.Stop()
	timeout := time.After(3 * time.Second)
	lastState := "TRANSITIONING"
	for {
		select {
		case <-ctx.Done():
			return lastState, ctx.Err()
		case <-timeout:
			return lastState, nil
		case <-ticker.C:
			qctx, qcancel := context.WithTimeout(ctx, 800*time.Millisecond)
			info, err := a.getTransportInfo(qctx, r)
			qcancel()
			if err == nil && info != nil {
				st := info["CurrentTransportState"]
				if st != "" {
					lastState = st
					if st == "PLAYING" {
						return "PLAYING", nil
					}
				}
			}
		}
	}
}

func (a *App) StopPlay() error {
	a.captureCurrentBreakpointSync("stop")
	a.session.stop()
	a.stopRadioRelay()
	a.clearSlicedPreopen()
	a.cancelAllActiveStreams()
	a.pcm.reset(0)
	a.mu.Lock()
	a.status.Playing = false
	a.status.Error = ""
	a.status.RendererState = "STOPPED"
	a.status.UpdatedAt = time.Now().Format("2006-01-02 15:04:05")
	a.mu.Unlock()

	if a.isNativeMode() {
		ctx, cancel := context.WithTimeout(a.ctx, 3*time.Second)
		defer cancel()
		if err := a.nativeStop(ctx); err != nil {
			a.log.Warnf("停止原生播放失败: %v", err)
			return err
		}
		a.broadcastPlaybackState(a.getStatus().Type, 0, a.getStatus().Duration, false)
		a.log.Infof("原生播放已停止")
		return nil
	}

	_ = os.Remove("/tmp/disc-online-music/active")

	r := a.currentRenderer()
	if r == nil {
		return nil
	}
	ctx, cancel := context.WithTimeout(a.ctx, 4*time.Second)
	defer cancel()
	if err := a.stopRenderer(ctx, r); err != nil {
		a.log.Warnf("停止播放失败: %v", err)
		return err
	}
	a.log.Infof("播放已停止")
	return nil
}

// --- HTTP audio proxy ---

// beginStream registers the handler for a media token. For live/non-Range
// requests it cancels any previous handler for the same token; for podcast
// Range requests (allowConcurrent=true) it allows up to 2 overlapping
// connections so M4A probe/seek requests do not self-cancel.
func (a *App) beginStream(token string, cancel context.CancelFunc, allowConcurrent bool) uint64 {
	a.streamMu.Lock()
	var toCancel []context.CancelFunc
	if a.streamCancels == nil {
		a.streamCancels = make(map[string][]*streamHandle)
	}
	list := a.streamCancels[token]
	if !allowConcurrent {
		for _, old := range list {
			if old != nil && old.cancel != nil {
				toCancel = append(toCancel, old.cancel)
			}
		}
		list = nil
	} else if len(list) >= 2 {
		// Evict oldest connections, keeping at most 2 per token (including the new one).
		evict := len(list) - 1
		for i := 0; i < evict; i++ {
			if list[i] != nil && list[i].cancel != nil {
				toCancel = append(toCancel, list[i].cancel)
			}
		}
		list = append([]*streamHandle(nil), list[evict:]...)
	}
	a.streamSeq++
	seq := a.streamSeq
	a.streamCancels[token] = append(list, &streamHandle{seq: seq, cancel: cancel})
	a.streamMu.Unlock()

	for _, fn := range toCancel {
		fn()
	}
	if len(toCancel) > 0 && a.log != nil {
		a.log.Infof("[Mem] 播放器重开音频，已取消旧连接 (%d 条): %s", len(toCancel), a.memorySummary())
	}
	return seq
}

func (a *App) endStream(token string, seq uint64) {
	a.streamMu.Lock()
	defer a.streamMu.Unlock()
	list := a.streamCancels[token]
	if len(list) == 0 {
		return
	}
	out := list[:0]
	for _, h := range list {
		if h != nil && h.seq != seq {
			out = append(out, h)
		}
	}
	if len(out) == 0 {
		delete(a.streamCancels, token)
	} else {
		a.streamCancels[token] = out
	}
}

func (a *App) cancelAllActiveStreams() {
	a.streamMu.Lock()
	var toCancel []context.CancelFunc
	for k, list := range a.streamCancels {
		for _, h := range list {
			if h != nil && h.cancel != nil {
				toCancel = append(toCancel, h.cancel)
			}
		}
		delete(a.streamCancels, k)
	}
	a.streamMu.Unlock()
	for _, fn := range toCancel {
		fn()
	}
	if len(toCancel) > 0 && a.log != nil {
		a.log.Infof("[Mem] 已取消全部旧音频连接 (%d 条): %s", len(toCancel), a.memorySummary())
	}
}

// keepWriteDeadline gives the response a rolling write deadline. Without it a
// player that stops reading but keeps the socket open blocks copyAndFlush in
// Write forever (WriteTimeout is deliberately 0 for streaming), leaking a
// goroutine, a socket and an upstream connection on every such switch.
func keepWriteDeadline(ctx context.Context, w http.ResponseWriter) func() {
	rc := http.NewResponseController(w)
	var mu sync.Mutex
	stopped := false
	set := func() {
		mu.Lock()
		defer mu.Unlock()
		if stopped {
			return
		}
		_ = rc.SetWriteDeadline(time.Now().Add(30 * time.Second))
	}
	set()
	done := make(chan struct{})
	go func() {
		t := time.NewTicker(10 * time.Second)
		defer t.Stop()
		for {
			select {
			case <-done:
				return
			case <-ctx.Done():
				mu.Lock()
				if !stopped {
					_ = rc.SetWriteDeadline(time.Now())
				}
				mu.Unlock()
				return
			case <-t.C:
				set()
			}
		}
	}()
	return func() {
		mu.Lock()
		stopped = true
		// Clear the deadline so a keep-alive connection reused after this
		// handler is not poisoned by our 30-second budget.
		_ = rc.SetWriteDeadline(time.Time{})
		mu.Unlock()
		close(done)
	}
}

func (a *App) handleAudio(w http.ResponseWriter, r *http.Request) {
	if r.Method != http.MethodGet && r.Method != http.MethodHead {
		http.Error(w, "method not allowed", http.StatusMethodNotAllowed)
		return
	}
	base := strings.TrimPrefix(r.URL.Path, "/audio/")

	token := strings.SplitN(base, ".", 2)[0]
	entry := a.lookupMedia(token)
	if entry == nil {
		a.log.Warnf("音频代理 404: token=%s ua=%q range=%q", token, r.UserAgent(), r.Header.Get("Range"))
		http.Error(w, "media token not found", http.StatusNotFound)
		return
	}
	a.log.Debugf("音频代理开始: %s type=%s ext=%s ua=%q range=%q", entry.Title, entry.ContentType, entry.Ext, r.UserAgent(), r.Header.Get("Range"))
	// Feed the seek verifier: a seek that landed correctly reopens the stream
	// at the target byte offset, a failed one restarts at the mdat header.
	a.seekCheck.note(r.Header.Get("Range"))
	atomic.AddInt32(&a.activeStreams, 1)
	defer atomic.AddInt32(&a.activeStreams, -1)

	// mq_player opens a fresh connection for every seek or retry and lets the
	// old one linger until its own timeout. Cancel the previous handler for the
	// same token so only one upstream download is alive at a time: the field
	// log showed two overlapping copies (5.5 s and 8.4 s) each pulling ~2 MB.
	// HEAD is exempt so a probe cannot abort the GET that is already playing.
	streamCtx := r.Context()
	if r.Method == http.MethodGet {
		var cancelStream context.CancelFunc
		streamCtx, cancelStream = context.WithCancel(r.Context())
		allowConcurrent := entry.Kind == "podcast" && strings.TrimSpace(r.Header.Get("Range")) != ""
		seq := a.beginStream(token, cancelStream, allowConcurrent)
		defer a.endStream(token, seq)
		defer cancelStream()

		// A renderer that stops reading without closing its socket must not pin
		// this goroutine (and its upstream connection) in Write forever.
		stopDeadline := keepWriteDeadline(streamCtx, w)
		defer stopDeadline()
	}

	start := time.Now()
	cw := &countingWriter{ResponseWriter: w}
	streamErr := a.streamEntry(streamCtx, cw, r, entry, 0)
	if r.Method == http.MethodGet && (cw.n < 64*1024 || streamErr != nil) && a.log != nil {
		a.log.Infof("[Proxy] 音频流结束: %s range=%q sent=%dB elapsed=%s err=%v", entry.Title, r.Header.Get("Range"), cw.n, time.Since(start).Round(time.Millisecond), streamErr)
	}
	if streamErr != nil {
		// mq_player resets the connection whenever it restarts the stream after
		// a seek; that is normal and must not look like a playback error.
		if streamCtx.Err() != nil || isClientAbort(streamErr) {
			a.log.Debugf("音频代理中断（播放器已断开或已取消）: %s (%d 字节, %s)", entry.Title, cw.n, time.Since(start).Round(time.Millisecond))
		} else {
			a.log.Warnf("音频代理失败: %s: %v (已发送 %d 字节, %s)", entry.Title, streamErr, cw.n, time.Since(start).Round(time.Millisecond))
			a.setLastStreamError(entry.Title + ": " + streamErr.Error())
		}
		if cw.n == 0 {
			http.Error(w, "音频代理失败: "+streamErr.Error(), http.StatusBadGateway)
		}
		return
	}
	if r.Method == http.MethodGet && cw.n > 0 && entry.Kind == "podcast" {
		// The proxy reached the end of the episode. The renderer may still be
		// draining its buffer, so only mark EOF here; the status loop decides
		// when it is safe to clear the breakpoint.
		a.session.markEOF()
	}
	a.log.Debugf("音频代理结束: %s (%d 字节, %s)", entry.Title, cw.n, time.Since(start).Round(time.Millisecond))
}

// isClientAbort reports the expected end of a proxied response: the renderer
// closes or resets the socket every time it restarts the stream after a seek.
func isClientAbort(err error) bool {
	if err == nil {
		return false
	}
	if errors.Is(err, context.Canceled) {
		return true
	}
	msg := err.Error()
	for _, s := range []string{"broken pipe", "connection reset by peer", "use of closed network connection", "client disconnected"} {
		if strings.Contains(msg, s) {
			return true
		}
	}
	return false
}

type countingWriter struct {
	http.ResponseWriter
	n int64
}

func (c *countingWriter) Write(b []byte) (int, error) {
	n, err := c.ResponseWriter.Write(b)
	c.n += int64(n)
	return n, err
}

func (c *countingWriter) Flush() {
	if f, ok := c.ResponseWriter.(http.Flusher); ok {
		f.Flush()
	}
}

func (c *countingWriter) Unwrap() http.ResponseWriter {
	return c.ResponseWriter
}

func (a *App) serveLocalFile(w http.ResponseWriter, r *http.Request, localPath string, entry *MediaEntry) error {
	f, err := os.Open(localPath)
	if err != nil {
		return err
	}
	defer f.Close()
	st, err := f.Stat()
	if err != nil {
		return err
	}
	if st.IsDir() || st.Size() <= 0 {
		return errors.New("本地离线文件无效")
	}

	ct := normalizeContentType(entry.ContentType)
	if ct == "" || ct == "application/octet-stream" {
		ct = mimeForExt(strings.TrimPrefix(filepath.Ext(localPath), "."))
	}
	if ct == "" {
		ct = "audio/mpeg"
	}

	h := w.Header()
	h.Set("Content-Type", ct)
	h.Set("Access-Control-Allow-Origin", "*")
	h.Set("Cache-Control", "no-cache, no-store")
	http.ServeContent(w, r, filepath.Base(localPath), st.ModTime(), f)
	return nil
}

func (a *App) streamEntry(ctx context.Context, w http.ResponseWriter, r *http.Request, entry *MediaEntry, depth int) error {
	if depth > 3 {
		return errors.New("播放列表嵌套层级过深")
	}
	if entry.LocalPath != "" && a.isAllowedDownloadPath(entry.LocalPath) {
		if st, err := os.Stat(entry.LocalPath); err == nil && !st.IsDir() && st.Size() > 0 {
			return a.serveLocalFile(w, r, entry.LocalPath, entry)
		}
	}
	if lp := a.findDownloadedEpisodePath(entry.Subtitle, entry.Title, entry.URL); lp != "" {
		return a.serveLocalFile(w, r, lp, entry)
	}
	target := entry.ResolvedURL
	if target == "" {
		target = entry.URL
	}
	if a.isAllowedDownloadPath(target) {
		return a.serveLocalFile(w, r, target, entry)
	}
	if !strings.HasPrefix(strings.ToLower(strings.TrimSpace(target)), "http://") &&
		!strings.HasPrefix(strings.ToLower(strings.TrimSpace(target)), "https://") {
		return errors.New("本地离线文件不存在或已删除")
	}
	if relay := a.getRadioRelay(entry.Token); relay != nil {
		return a.serveRadioRelay(ctx, w, r, relay)
	}
	if entry.Kind == "podcast" && (entry.Ext == "mp3" || entry.ContentType == "audio/mpeg") {
		if seekStr := strings.TrimSpace(r.URL.Query().Get("seek")); seekStr != "" {
			if seekSec, serr := strconv.Atoi(seekStr); serr == nil && seekSec > 0 {
				hintDur, _ := strconv.Atoi(strings.TrimSpace(r.URL.Query().Get("dur")))
				return a.serveMP3SeekSlice(ctx, w, r, entry, target, seekSec, hintDur)
			}
		}
	}
	if entry.Format == "hls" || looksLikeHLSURL(target) {
		return a.serveHLS(ctx, w, r, entry, target)
	}

	rangeHeader := r.Header.Get("Range")
	var resp *http.Response
	var br *bufio.Reader
	var ps *preopenedStream
	if r.Method == http.MethodGet && (rangeHeader == "" || rangeHeader == "bytes=0-") {
		ps = a.takePreopened(entry.Token)
	}
	if ps != nil {
		resp = ps.resp
		br = ps.br
		done := make(chan struct{})
		defer close(done)
		go func() {
			select {
			case <-ctx.Done():
				ps.cancel()
			case <-done:
			}
		}()
		defer ps.cancel()
		defer resp.Body.Close()
	} else {
		var err error
		resp, err = a.openUpstream(ctx, target, rangeHeader)
		if err != nil {
			return err
		}
		defer resp.Body.Close()
		br = bufio.NewReaderSize(resp.Body, 32<<10)
	}
	peekSize := 4096
	if ps != nil {
		peekSize = br.Buffered()
		if peekSize > 1024 {
			peekSize = 1024
		}
	} else if entry.Kind == "radio" {
		peekSize = 1024
	}
	var peek []byte
	if peekSize > 0 {
		peek, _ = br.Peek(peekSize)
	}
	ct := normalizeContentType(resp.Header.Get("Content-Type"))
	if isPlaylistBody(peek, ct) {
		data := make([]byte, 0, 8192)
		tmp := make([]byte, 8192)
		for len(data) < 512<<10 {
			n, er := br.Read(tmp)
			if n > 0 {
				data = append(data, tmp[:n]...)
			}
			if er != nil || n == 0 {
				break
			}
		}
		baseURL := resp.Request.URL.String()
		_ = resp.Body.Close()
		if bytes.Contains(data, []byte("#EXT-X-")) {
			return a.serveHLS(ctx, w, r, entry, baseURL)
		}
		next := firstPlaylistURL(string(data), baseURL)
		if next == "" {
			return errors.New("播放列表中没有音频地址")
		}
		entry2 := *entry
		entry2.ResolvedURL = next
		entry2.Format = ""
		return a.streamEntry(ctx, w, r, &entry2, depth+1)
	}
	if ct == "" || ct == "application/octet-stream" {
		ct = sniffContentType(peek)
	}
	if ct == "text/html" {
		return errors.New("源地址返回网页而不是音频")
	}
	if ct == "video/mp2t" {
		return a.serveTSResponse(ctx, w, br, resp, r)
	}
	if ct == "" {
		ct = mimeForExt(entry.Ext)
	}
	if ct == "application/vnd.apple.mpegurl" {
		return a.serveHLS(ctx, w, r, entry, resp.Request.URL.String())
	}

	h := w.Header()
	h.Set("Content-Type", ct)
	h.Set("Access-Control-Allow-Origin", "*")
	h.Set("Cache-Control", "no-cache, no-store")
	if resp.ContentLength >= 0 && resp.Header.Get("Content-Length") != "" {
		h.Set("Content-Length", resp.Header.Get("Content-Length"))
	}
	if cr := resp.Header.Get("Content-Range"); cr != "" {
		h.Set("Content-Range", cr)
	}
	if resp.StatusCode == http.StatusPartialContent || resp.Header.Get("Accept-Ranges") != "" {
		h.Set("Accept-Ranges", "bytes")
	}
	if enc := resp.Header.Get("Content-Encoding"); enc != "" && !resp.Uncompressed {
		h.Set("Content-Encoding", enc)
	}
	statusCode := resp.StatusCode
	if rangeHeader == "bytes=0-" && statusCode == http.StatusOK && resp.ContentLength > 0 {
		h.Set("Content-Range", fmt.Sprintf("bytes 0-%d/%d", resp.ContentLength-1, resp.ContentLength))
		h.Set("Accept-Ranges", "bytes")
		h.Set("Content-Length", strconv.FormatInt(resp.ContentLength, 10))
		statusCode = http.StatusPartialContent
	}
	w.WriteHeader(statusCode)
	if r.Method == http.MethodHead {
		return nil
	}
	live := entry.Kind == "radio"
	return copyAndFlush(ctx, w, br, live)
}

func (a *App) serveTSResponse(ctx context.Context, w http.ResponseWriter, br *bufio.Reader, resp *http.Response, r *http.Request) error {
	d := &tsDemux{}
	var out bytes.Buffer
	buf := make([]byte, 64<<10)
	for out.Len() < 256<<10 {
		n, er := br.Read(buf)
		if n > 0 {
			_, _ = d.feed(buf[:n], &out)
			if d.audioFormat != "" && out.Len() > 0 {
				break
			}
		}
		if er != nil || n == 0 {
			if er != nil && er != io.EOF {
				return er
			}
			break
		}
	}
	if out.Len() == 0 {
		return errors.New("MPEG-TS 流中没有找到音频")
	}
	ct := "audio/aac"
	if d.audioFormat == "mp3" {
		ct = "audio/mpeg"
	}
	w.Header().Set("Content-Type", ct)
	w.Header().Set("Cache-Control", "no-cache, no-store")
	w.Header().Set("Access-Control-Allow-Origin", "*")
	w.WriteHeader(http.StatusOK)
	if r.Method == http.MethodHead {
		return nil
	}
	if _, err := w.Write(out.Bytes()); err != nil {
		return err
	}
	if f, ok := w.(http.Flusher); ok {
		f.Flush()
	}
	var tmp bytes.Buffer
	for {
		n, er := br.Read(buf)
		if n > 0 {
			tmp.Reset()
			_, _ = d.feed(buf[:n], &tmp)
			if tmp.Len() > 0 {
				if _, ew := w.Write(tmp.Bytes()); ew != nil {
					return ew
				}
				if f, ok := w.(http.Flusher); ok {
					f.Flush()
				}
			}
		}
		if er != nil {
			if er == io.EOF {
				return nil
			}
			return er
		}
	}
}

const (
	defaultBurstBytes   = 2 * 1024 * 1024 // 2 MB 初始突发：保证播放器秒开缓冲并解析元数据 (彻底消除 FFmpeg 探测被限速卡死)
	defaultPaceBytesSec = 96 * 1024       // 96 KB/s (~768 kbps) 平滑控速：保证高码率不卡顿并防止环形缓冲溢出
)

func copyAndFlush(ctx context.Context, w http.ResponseWriter, src io.Reader, live bool) error {
	// mq_player keeps its own buffer of whatever we hand it. When the device is
	// already short of memory (last field log ended in a freeze/reboot after a
	// run of reconnects) shrink the initial burst so a handful of retries cannot
	// pile megabytes of audio into the player's heap at once.
	burstBytes := int64(defaultBurstBytes)
	if avail := readMeminfoField("MemAvailable"); avail > 0 && avail < 32*1024 {
		burstBytes = defaultBurstBytes / 4
	}

	buf := make([]byte, 16<<10)
	lastFlush := time.Now()
	var totalSent int64
	var burstOverTime time.Time

	timer := time.NewTimer(0)
	if !timer.Stop() {
		select {
		case <-timer.C:
		default:
		}
	}
	defer timer.Stop()

	for {
		select {
		case <-ctx.Done():
			return ctx.Err()
		default:
		}
		n, err := src.Read(buf)
		if n > 0 {
			if _, ew := w.Write(buf[:n]); ew != nil {
				return ew
			}
			totalSent += int64(n)

			if live {
				if f, ok := w.(http.Flusher); ok {
					f.Flush()
				}
				lastFlush = time.Now()
			} else {
				flushInterval := 250 * time.Millisecond
				if totalSent <= burstBytes {
					flushInterval = 50 * time.Millisecond // 初始突发阶段更频繁flush，降低首帧等待时延
				}
				if time.Since(lastFlush) > flushInterval {
					if f, ok := w.(http.Flusher); ok {
						f.Flush()
					}
					lastFlush = time.Now()
				}
				if totalSent > burstBytes {
					if burstOverTime.IsZero() {
						burstOverTime = time.Now()
					}
					pacedBytes := totalSent - burstBytes
					expectedElapsed := time.Duration(pacedBytes) * time.Second / defaultPaceBytesSec
					actualElapsed := time.Since(burstOverTime)
					if expectedElapsed > actualElapsed {
						sleepDur := expectedElapsed - actualElapsed
						if sleepDur > 250*time.Millisecond {
							sleepDur = 250 * time.Millisecond
						}
						timer.Reset(sleepDur)
						select {
						case <-ctx.Done():
							return ctx.Err()
						case <-timer.C:
						}
					}
				}
			}
		}
		if err != nil {
			if err == io.EOF {
				return nil
			}
			return err
		}
	}
}

func ffmpegBinary() string {
	for _, p := range []string{"/usr/bin/ffmpeg", "/usr/local/bin/ffmpeg"} {
		if fi, err := os.Stat(p); err == nil && !fi.IsDir() {
			return p
		}
	}
	if p, err := exec.LookPath("ffmpeg"); err == nil {
		return p
	}
	return ""
}

// --- Playlist / HLS parsing ---

func looksLikeHLSURL(raw string) bool {
	u, err := url.Parse(raw)
	if err != nil {
		return false
	}
	p := strings.ToLower(u.Path)
	return strings.HasSuffix(p, ".m3u8") || strings.Contains(strings.ToLower(u.RawQuery), "m3u8")
}

func isPlaylistBody(peek []byte, contentType string) bool {
	ct := normalizeContentType(contentType)
	if ct == "application/vnd.apple.mpegurl" || ct == "audio/x-scpls" {
		return true
	}
	t := bytes.TrimSpace(peek)
	return bytes.HasPrefix(t, []byte("#EXTM3U")) || bytes.HasPrefix(t, []byte("#EXTINF")) ||
		bytes.HasPrefix([]byte(strings.ToLower(string(t))), []byte("[playlist]"))
}

func firstPlaylistURL(text, base string) string {
	lines := strings.Split(strings.ReplaceAll(text, "\r", ""), "\n")
	for _, line := range lines {
		line = strings.TrimSpace(line)
		if line == "" || strings.HasPrefix(line, "#") {
			continue
		}
		if strings.HasPrefix(strings.ToLower(line), "file") && strings.Contains(line, "=") {
			line = strings.TrimSpace(strings.SplitN(line, "=", 2)[1])
		}
		if strings.HasPrefix(line, "http://") || strings.HasPrefix(line, "https://") {
			return line
		}
		if base != "" && !strings.Contains(line, "://") {
			return resolveURL(base, line)
		}
	}
	return ""
}

type hlsVariant struct {
	URL       string
	Bandwidth int
}

type hlsSegment struct {
	Seq           int64
	URL           string
	Duration      float64
	ByteRange     string
	Discontinuity bool
}

type hlsPlaylist struct {
	URL            string
	Master         bool
	Variants       []hlsVariant
	MediaSequence  int64
	TargetDuration float64
	EndList        bool
	Segments       []hlsSegment
	MapURL         string
	Encrypted      bool
}

func (a *App) loadMediaPlaylist(ctx context.Context, raw string, depth int) (*hlsPlaylist, error) {
	if depth > 4 {
		return nil, errors.New("HLS 播放列表嵌套过深")
	}
	data, _, err := a.fetchBytes(ctx, raw, maxPlaylistBytes)
	if err != nil {
		return nil, err
	}
	text := strings.TrimPrefix(string(data), "\ufeff")
	if !strings.HasPrefix(strings.TrimSpace(text), "#EXTM3U") {
		return nil, fmt.Errorf("不是有效的 HLS 播放列表: %s", raw)
	}
	pl, err := parseHLSPlaylist(text, raw)
	if err != nil {
		return nil, err
	}
	if pl.Master {
		if len(pl.Variants) == 0 {
			return nil, errors.New("HLS master 播放列表没有清晰度条目")
		}
		best := pl.Variants[0]
		for _, v := range pl.Variants[1:] {
			if v.Bandwidth > best.Bandwidth {
				best = v
			}
		}
		return a.loadMediaPlaylist(ctx, best.URL, depth+1)
	}
	if pl.Encrypted {
		return nil, errors.New("该 HLS 使用了 AES-128 加密，当前版本暂不支持")
	}
	if len(pl.Segments) == 0 {
		return nil, errors.New("HLS 播放列表没有分片")
	}
	return pl, nil
}

func parseHLSPlaylist(text, base string) (*hlsPlaylist, error) {
	pl := &hlsPlaylist{URL: base}
	var pendingDuration float64
	var pendingBandwidth int = -1
	var pendingRange string
	var pendingDisc bool
	for _, rawLine := range strings.Split(strings.ReplaceAll(text, "\r", ""), "\n") {
		line := strings.TrimSpace(rawLine)
		if line == "" {
			continue
		}
		if strings.HasPrefix(line, "#EXT-X-MEDIA-SEQUENCE:") {
			pl.MediaSequence, _ = strconv.ParseInt(strings.TrimSpace(strings.TrimPrefix(line, "#EXT-X-MEDIA-SEQUENCE:")), 10, 64)
			continue
		}
		if strings.HasPrefix(line, "#EXT-X-TARGETDURATION:") {
			pl.TargetDuration, _ = strconv.ParseFloat(strings.TrimSpace(strings.TrimPrefix(line, "#EXT-X-TARGETDURATION:")), 64)
			continue
		}
		if line == "#EXT-X-ENDLIST" {
			pl.EndList = true
			continue
		}
		if strings.HasPrefix(line, "#EXT-X-MAP:") {
			if u := hlsAttr(line, "URI"); u != "" {
				pl.MapURL = resolveURL(base, u)
			}
			continue
		}
		if strings.HasPrefix(line, "#EXT-X-KEY:") {
			method := strings.ToUpper(hlsAttr(line, "METHOD"))
			if method != "" && method != "NONE" {
				pl.Encrypted = true
			}
			continue
		}
		if strings.HasPrefix(line, "#EXT-X-BYTERANGE:") {
			pendingRange = strings.TrimSpace(strings.TrimPrefix(line, "#EXT-X-BYTERANGE:"))
			continue
		}
		if line == "#EXT-X-DISCONTINUITY" {
			pendingDisc = true
			continue
		}
		if strings.HasPrefix(line, "#EXTINF:") {
			v := strings.TrimSpace(strings.TrimPrefix(line, "#EXTINF:"))
			if i := strings.Index(v, ","); i >= 0 {
				v = v[:i]
			}
			pendingDuration, _ = strconv.ParseFloat(strings.TrimSpace(v), 64)
			continue
		}
		if strings.HasPrefix(line, "#EXT-X-STREAM-INF:") {
			pendingBandwidth = 0
			if b := hlsAttr(line, "BANDWIDTH"); b != "" {
				pendingBandwidth, _ = strconv.Atoi(b)
			}
			continue
		}
		if strings.HasPrefix(line, "#") {
			continue
		}
		abs := resolveURL(base, line)
		if pendingBandwidth >= 0 {
			pl.Variants = append(pl.Variants, hlsVariant{URL: abs, Bandwidth: pendingBandwidth})
			pendingBandwidth = -1
			continue
		}
		seg := hlsSegment{
			Seq:           pl.MediaSequence + int64(len(pl.Segments)),
			URL:           abs,
			Duration:      pendingDuration,
			ByteRange:     pendingRange,
			Discontinuity: pendingDisc,
		}
		pl.Segments = append(pl.Segments, seg)
		pendingDuration = 0
		pendingRange = ""
		pendingDisc = false
	}
	pl.Master = len(pl.Variants) > 0 && len(pl.Segments) == 0
	return pl, nil
}

func hlsAttr(line, key string) string {
	// Parse HLS attribute list entries (e.g. #EXT-X-KEY:METHOD=NONE,URI="...") without regexp compilation.
	s := line
	if idx := strings.IndexByte(s, ':'); idx >= 0 {
		s = s[idx+1:]
	}
	for len(s) > 0 {
		s = strings.TrimLeft(s, " \t")
		if s == "" {
			break
		}
		eq := strings.IndexByte(s, '=')
		if eq < 0 {
			break
		}
		k := strings.TrimSpace(s[:eq])
		rest := strings.TrimLeft(s[eq+1:], " \t")
		var val string
		if len(rest) > 0 && rest[0] == '"' {
			endQ := strings.IndexByte(rest[1:], '"')
			if endQ >= 0 {
				val = rest[1 : 1+endQ]
				rest = rest[1+endQ+1:]
				if comma := strings.IndexByte(rest, ','); comma >= 0 {
					s = rest[comma+1:]
				} else {
					s = ""
				}
			} else {
				val = rest[1:]
				s = ""
			}
		} else if comma := strings.IndexByte(rest, ','); comma >= 0 {
			val = strings.TrimSpace(rest[:comma])
			s = rest[comma+1:]
		} else {
			val = strings.TrimSpace(rest)
			s = ""
		}
		if strings.EqualFold(k, key) {
			return val
		}
	}
	return ""
}

func (a *App) fetchHLSSegment(ctx context.Context, seg hlsSegment) ([]byte, string, error) {
	rng := ""
	if seg.ByteRange != "" {
		if i := strings.Index(seg.ByteRange, "@"); i > 0 {
			length, e1 := strconv.ParseInt(seg.ByteRange[:i], 10, 64)
			offset, e2 := strconv.ParseInt(seg.ByteRange[i+1:], 10, 64)
			if e1 == nil && e2 == nil && length > 0 && offset >= 0 {
				rng = fmt.Sprintf("bytes=%d-%d", offset, offset+length-1)
			}
		}
	}
	resp, err := a.openUpstream(ctx, seg.URL, rng)
	if err != nil {
		return nil, "", err
	}
	defer resp.Body.Close()
	data, err := io.ReadAll(io.LimitReader(resp.Body, 24<<20))
	if err != nil {
		return nil, "", err
	}
	if len(data) >= 24<<20 {
		return nil, "", errors.New("HLS 分片超过 24MB 限制")
	}
	return data, normalizeContentType(resp.Header.Get("Content-Type")), nil
}

func detectSegmentFormat(data []byte) string {
	if len(data) >= 188 && data[0] == 0x47 {
		return "ts"
	}
	if len(data) > 12 && (string(data[4:8]) == "ftyp" || string(data[4:8]) == "styp" || string(data[4:8]) == "moof") {
		return "mp4"
	}
	if bytes.HasPrefix(data, []byte("ID3")) {
		return "mp3"
	}
	if len(data) > 2 && data[0] == 0xFF && (data[1]&0xE0) == 0xE0 {
		if data[1]&0x06 == 0x00 {
			return "aac"
		}
		return "mp3"
	}
	return "unknown"
}

func (a *App) serveHLS(ctx context.Context, w http.ResponseWriter, r *http.Request, entry *MediaEntry, playlistURL string) error {
	pl, err := a.loadMediaPlaylist(ctx, playlistURL, 0)
	if err != nil {
		return err
	}
	if r.Method == http.MethodHead {
		w.Header().Set("Content-Type", mimeForExt(entry.Ext))
		w.Header().Set("Cache-Control", "no-cache, no-store")
		w.Header().Set("Access-Control-Allow-Origin", "*")
		w.WriteHeader(http.StatusOK)
		return nil
	}

	start := 0
	if !pl.EndList && len(pl.Segments) > 1 {
		start = len(pl.Segments) - 1
	}
	demux := &tsDemux{}
	var first bytes.Buffer
	var firstFormat string
	var nextSeq int64
	started := false

	for attempt := 0; attempt < 3; attempt++ {
		idx := start - attempt
		if idx < 0 || idx >= len(pl.Segments) {
			continue
		}
		seg := pl.Segments[idx]
		data, _, err := a.fetchHLSSegment(ctx, seg)
		if err != nil {
			a.log.Warnf("HLS 首个分片失败 (%s): %v", seg.URL, err)
			continue
		}
		firstFormat = detectSegmentFormat(data)
		if firstFormat == "ts" {
			_, _ = demux.feed(data, &first)
		} else {
			if pl.MapURL != "" && firstFormat == "mp4" {
				if initData, _, e := a.fetchBytes(ctx, pl.MapURL, 8<<20); e == nil {
					first.Write(initData)
				}
			}
			first.Write(data)
		}
		if first.Len() > 0 {
			nextSeq = seg.Seq + 1
			started = true
			break
		}
	}
	if !started {
		return errors.New("HLS 首个分片没有解析出音频")
	}

	ext := entry.Ext
	ct := normalizeContentType(entry.ContentType)
	if firstFormat == "ts" {
		if demux.audioFormat == "mp3" {
			ext, ct = "mp3", "audio/mpeg"
		} else {
			ext, ct = "aac", "audio/aac"
		}
	} else if firstFormat == "mp4" {
		ext, ct = "m4a", "audio/mp4"
	} else if ct == "" {
		ct = mimeForExt(ext)
	}
	_ = ext
	w.Header().Set("Content-Type", ct)
	w.Header().Set("Cache-Control", "no-cache, no-store")
	w.Header().Set("Access-Control-Allow-Origin", "*")
	w.WriteHeader(http.StatusOK)
	if _, err := w.Write(first.Bytes()); err != nil {
		return err
	}
	if f, ok := w.(http.Flusher); ok {
		f.Flush()
	}
	a.log.Infof("HLS 代理启动: %s 首片 %d 字节 格式=%s 输出=%s", entry.Title, first.Len(), firstFormat, ct)

	consecutiveErrors := 0
	for {
		select {
		case <-ctx.Done():
			return nil
		default:
		}

		if pl.EndList {
			found := false
			for _, seg := range pl.Segments {
				if seg.Seq < nextSeq {
					continue
				}
				found = true
				if err := a.writeHLSSegment(ctx, w, pl, demux, seg); err != nil {
					return err
				}
				nextSeq = seg.Seq + 1
			}
			if !found {
				return nil
			}
			continue
		}

		// Process any newly published segments in this playlist snapshot.
		progress := false
		for _, seg := range pl.Segments {
			if seg.Seq < nextSeq {
				continue
			}
			if err := a.writeHLSSegment(ctx, w, pl, demux, seg); err != nil {
				consecutiveErrors++
				a.log.Warnf("HLS 分片写入失败 (%d): %v", consecutiveErrors, err)
				if consecutiveErrors >= 8 {
					return err
				}
				break
			}
			consecutiveErrors = 0
			nextSeq = seg.Seq + 1
			progress = true
		}
		if progress {
			continue
		}

		wait := time.Duration(pl.TargetDuration * 500 * float64(time.Millisecond))
		if wait < 500*time.Millisecond {
			wait = 500 * time.Millisecond
		}
		if wait > 2500*time.Millisecond {
			wait = 2500 * time.Millisecond
		}
		select {
		case <-ctx.Done():
			return nil
		case <-time.After(wait):
		}

		nextPL, err := a.loadMediaPlaylist(ctx, pl.URL, 0)
		if err != nil {
			consecutiveErrors++
			a.log.Warnf("刷新 HLS 播放列表失败 (%d): %v", consecutiveErrors, err)
			if consecutiveErrors >= 8 {
				return err
			}
			continue
		}
		if nextPL.MapURL == "" {
			nextPL.MapURL = pl.MapURL
		}
		if len(nextPL.Segments) > 0 {
			lastSeq := nextPL.Segments[len(nextPL.Segments)-1].Seq
			if nextSeq > lastSeq+1 {
				a.log.Warnf("HLS 序列回退或跳变，重新对齐: next=%d latest=%d", nextSeq, lastSeq)
				nextSeq = nextPL.Segments[len(nextPL.Segments)-1].Seq
			}
			firstSeq := nextPL.Segments[0].Seq
			if nextSeq < firstSeq {
				a.log.Warnf("HLS 序列落后，跳过 %d 个过期分片", firstSeq-nextSeq)
				nextSeq = firstSeq
			}
		}
		pl = nextPL
	}
}

func (a *App) writeHLSSegment(ctx context.Context, w http.ResponseWriter, pl *hlsPlaylist, demux *tsDemux, seg hlsSegment) error {
	data, _, err := a.fetchHLSSegment(ctx, seg)
	if err != nil {
		return err
	}
	format := detectSegmentFormat(data)
	if format == "ts" {
		var out bytes.Buffer
		if _, err := demux.feed(data, &out); err != nil {
			return err
		}
		if out.Len() > 0 {
			if _, err := w.Write(out.Bytes()); err != nil {
				return err
			}
		}
	} else {
		if _, err := w.Write(data); err != nil {
			return err
		}
	}
	if f, ok := w.(http.Flusher); ok {
		f.Flush()
	}
	return nil
}

// --- MPEG-TS audio demux ---

type tsDemux struct {
	pmtPID      int
	audioPID    int
	audioFormat string
	logged      bool

	pesPending bool
	esActive   bool
	pesHdr     []byte
}

func (d *tsDemux) feed(data []byte, out io.Writer) (int, error) {
	if d.pmtPID == 0 {
		d.pmtPID = -1
	}
	if d.audioPID == 0 {
		d.audioPID = -1
	}
	offset := 0
	if len(data) >= 188 && data[0] != 0x47 {
		for i := 0; i+188 <= len(data) && i < 4096; i++ {
			if data[i] == 0x47 && (i+188 >= len(data) || data[i+188] == 0x47) {
				offset = i
				break
			}
		}
	}
	written := 0
	for i := offset; i+188 <= len(data); i += 188 {
		pkt := data[i : i+188]
		if pkt[0] != 0x47 {
			continue
		}
		pid := int(pkt[1]&0x1F)<<8 | int(pkt[2])
		pusi := pkt[1]&0x40 != 0
		afc := (pkt[3] >> 4) & 0x03
		off := 4
		if afc&0x02 != 0 {
			if off >= len(pkt) {
				continue
			}
			off += 1 + int(pkt[4])
		}
		if afc&0x01 == 0 || off >= len(pkt) {
			continue
		}
		payload := pkt[off:]

		switch {
		case pid == 0 && pusi:
			if p := parsePAT(payload); p > 0 {
				d.pmtPID = p
			}
		case pid == d.pmtPID && pusi:
			audioPID, format := parsePMT(payload)
			if audioPID > 0 {
				if d.audioPID != audioPID {
					d.audioPID = audioPID
					d.pesPending = false
					d.esActive = false
					d.pesHdr = nil
				}
				d.audioFormat = format
				d.logged = true
			}
		case pid == d.audioPID:
			n, err := d.feedPES(payload, pusi, out)
			written += n
			if err != nil {
				return written, err
			}
		}
	}
	return written, nil
}

func (d *tsDemux) feedPES(payload []byte, pusi bool, out io.Writer) (int, error) {
	if pusi {
		d.pesPending = true
		d.esActive = false
		d.pesHdr = d.pesHdr[:0]
	}
	if d.pesPending {
		if len(d.pesHdr) < 128<<10 {
			d.pesHdr = append(d.pesHdr, payload...)
		}
		if len(d.pesHdr) >= 9 && d.pesHdr[0] == 0x00 && d.pesHdr[1] == 0x00 && d.pesHdr[2] == 0x01 {
			total := 9 + int(d.pesHdr[8])
			if len(d.pesHdr) >= total {
				n, err := out.Write(d.pesHdr[total:])
				d.pesHdr = d.pesHdr[:0]
				d.pesPending = false
				d.esActive = true
				return n, err
			}
			return 0, nil
		}
		if len(d.pesHdr) > 256<<10 {
			n, err := out.Write(d.pesHdr)
			d.pesHdr = d.pesHdr[:0]
			d.pesPending = false
			d.esActive = true
			return n, err
		}
		return 0, nil
	}
	if d.esActive {
		return out.Write(payload)
	}
	return 0, nil
}

func parsePAT(payload []byte) int {
	if len(payload) < 8 {
		return 0
	}
	ptr := int(payload[0])
	sec := payload[1+ptr:]
	if len(sec) < 8 || sec[0] != 0x00 {
		return 0
	}
	secLen := int(sec[1]&0x0F)<<8 | int(sec[2])
	end := 3 + secLen - 4
	if end > len(sec) {
		end = len(sec)
	}
	for pos := 8; pos+4 <= end; pos += 4 {
		program := int(sec[pos])<<8 | int(sec[pos+1])
		pid := int(sec[pos+2]&0x1F)<<8 | int(sec[pos+3])
		if program != 0 {
			return pid
		}
	}
	return 0
}

func parsePMT(payload []byte) (int, string) {
	if len(payload) < 12 {
		return 0, ""
	}
	ptr := int(payload[0])
	sec := payload[1+ptr:]
	if len(sec) < 12 || sec[0] != 0x02 {
		return 0, ""
	}
	secLen := int(sec[1]&0x0F)<<8 | int(sec[2])
	infoLen := int(sec[10]&0x0F)<<8 | int(sec[11])
	pos := 12 + infoLen
	end := 3 + secLen - 4
	if end > len(sec) {
		end = len(sec)
	}
	bestPID, bestFormat, bestRank := 0, "", 99
	for pos+5 <= end {
		streamType := sec[pos]
		pid := int(sec[pos+1]&0x1F)<<8 | int(sec[pos+2])
		esLen := int(sec[pos+3]&0x0F)<<8 | int(sec[pos+4])
		format, rank := "", 99
		switch streamType {
		case 0x0F:
			format, rank = "aac", 1
		case 0x03, 0x04:
			format, rank = "mp3", 2
		case 0x11:
			format, rank = "aac-latm", 3
		case 0x81, 0x87:
			format, rank = "ac3", 4
		}
		if format != "" && rank < bestRank {
			bestPID, bestFormat, bestRank = pid, format, rank
		}
		pos += 5 + esLen
	}
	return bestPID, bestFormat
}

// --- Sniffing ---

func sniffContentType(b []byte) string {
	if len(b) == 0 {
		return ""
	}
	if bytes.HasPrefix(b, []byte("ID3")) {
		return "audio/mpeg"
	}
	if len(b) > 2 && b[0] == 0xFF && (b[1]&0xE0) == 0xE0 {
		if b[1]&0x06 == 0x00 {
			return "audio/aac"
		}
		return "audio/mpeg"
	}
	if bytes.HasPrefix(b, []byte("fLaC")) {
		return "audio/flac"
	}
	if bytes.HasPrefix(b, []byte("OggS")) {
		return "audio/ogg"
	}
	if bytes.HasPrefix(b, []byte("RIFF")) {
		return "audio/wav"
	}
	if bytes.HasPrefix(b, []byte("MAC ")) {
		return "audio/ape"
	}
	if len(b) > 12 && (string(b[4:8]) == "ftyp" || string(b[4:8]) == "styp") {
		return "audio/mp4"
	}
	if len(b) > 188 && b[0] == 0x47 && b[188] == 0x47 {
		return "video/mp2t"
	}
	t := bytes.TrimSpace(b)
	if bytes.HasPrefix(t, []byte("#EXTM3U")) {
		return "application/vnd.apple.mpegurl"
	}
	lower := strings.ToLower(string(t))
	if strings.HasPrefix(lower, "<!doctype html") || strings.HasPrefix(lower, "<html") {
		return "text/html"
	}
	return ""
}

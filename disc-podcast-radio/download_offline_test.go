package main

import (
	"bytes"
	"context"
	"errors"
	"net/http"
	"net/http/httptest"
	"os"
	"path/filepath"
	"strings"
	"sync/atomic"
	"testing"
	"time"
)

func newDownloadTestApp(t *testing.T) *App {
	t.Helper()
	dataDir := t.TempDir()
	cmdDir := t.TempDir()
	ctx, cancel := context.WithCancel(context.Background())
	t.Cleanup(cancel)
	a := &App{
		dataDir:     dataDir,
		cmdDir:      cmdDir,
		log:         NewLogger(os.DevNull),
		downloads:   make(map[string]*DownloadTask),
		media:       make(map[string]*MediaEntry),
		feedCache:   make(map[string]cachedFeed),
		feedFetches: make(map[string]*feedFetchCall),
		breakpoints: make(map[string]Breakpoint),
		ctx:         ctx,
		cancel:      cancel,
		start:       time.Now(),
	}
	a.client = http.DefaultClient
	a.insecureClient = http.DefaultClient
	return a
}

func TestCleanupPartFilesRemovesOnlyInactiveParts(t *testing.T) {
	a := newDownloadTestApp(t)
	feedDir := filepath.Join(a.downloadDir(), "测试播客")
	if err := os.MkdirAll(feedDir, 0755); err != nil {
		t.Fatal(err)
	}
	stalePart := filepath.Join(feedDir, "未完成单集.mp3.part")
	activeDest := filepath.Join(feedDir, "正在下载单集.mp3")
	activePart := activeDest + ".part"
	doneFile := filepath.Join(feedDir, "已完成单集.mp3")

	for _, p := range []string{stalePart, activePart, doneFile} {
		if err := os.WriteFile(p, []byte("abc"), 0644); err != nil {
			t.Fatal(err)
		}
	}
	a.downloads["active"] = &DownloadTask{
		EpisodeID: "active",
		Status:    "downloading",
		Path:      activeDest,
	}

	removed := a.cleanupPartFiles()
	if removed != 1 {
		t.Fatalf("cleanupPartFiles removed %d files, want 1", removed)
	}
	if _, err := os.Stat(stalePart); !os.IsNotExist(err) {
		t.Fatalf("expected stale part file removed, err=%v", err)
	}
	if _, err := os.Stat(activePart); err != nil {
		t.Fatalf("active part file should be kept: %v", err)
	}
	if _, err := os.Stat(doneFile); err != nil {
		t.Fatalf("completed audio file should be kept: %v", err)
	}
}

func TestSerialDownloadQueueRetryDeleteAndExports(t *testing.T) {
	a := newDownloadTestApp(t)
	payload := bytes.Repeat([]byte("ID3AUDIO"), 512)
	var attempts int32

	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		n := atomic.AddInt32(&attempts, 1)
		if n == 1 {
			http.Error(w, "temporary error", http.StatusInternalServerError)
			return
		}
		w.Header().Set("Content-Type", "audio/mpeg")
		_, _ = w.Write(payload)
	}))
	defer srv.Close()

	epURL := srv.URL + "/ep1.mp3"
	a.podcasts = []PodcastFeed{{
		ID:    "pod_1",
		Title: "科技播客",
		URL:   srv.URL + "/rss.xml",
		Episodes: []PodcastItem{{
			ID:       "ep_1",
			Title:    "第10期：离线收听",
			AudioURL: epURL,
		}},
	}}

	// 1st attempt fails (HTTP 500).
	a.DownloadEpisode("科技播客", "第10期：离线收听", epURL, "ep_1")
	deadline := time.Now().Add(5 * time.Second)
	for time.Now().Before(deadline) {
		a.mu.RLock()
		st := a.downloads["ep_1"].Status
		a.mu.RUnlock()
		if st == "failed" {
			break
		}
		time.Sleep(20 * time.Millisecond)
	}
	a.mu.RLock()
	if got := a.downloads["ep_1"].Status; got != "failed" {
		a.mu.RUnlock()
		t.Fatalf("first download attempt status = %q, want failed", got)
	}
	a.mu.RUnlock()

	// 2nd attempt (retry on same epID) must be accepted and succeed.
	a.DownloadEpisode("科技播客", "第10期：离线收听", epURL, "ep_1")
	deadline = time.Now().Add(5 * time.Second)
	for time.Now().Before(deadline) {
		a.mu.RLock()
		st := a.downloads["ep_1"].Status
		a.mu.RUnlock()
		if st == "completed" {
			break
		}
		time.Sleep(20 * time.Millisecond)
	}
	a.mu.RLock()
	task := *a.downloads["ep_1"]
	dlFlag := a.podcasts[0].Episodes[0].Downloaded
	a.mu.RUnlock()
	if task.Status != "completed" {
		t.Fatalf("retry status = %q (err=%s), want completed", task.Status, task.Error)
	}
	if !dlFlag || !a.episodeDownloaded("科技播客", "第10期：离线收听", epURL) {
		t.Fatalf("episode should be marked downloaded on both struct and disk")
	}

	epTxt, err := os.ReadFile(filepath.Join(a.cmdDir, "episodes.txt"))
	if err != nil || !strings.Contains(string(epTxt), "第10期：离线收听 | "+epURL+" | 1") {
		t.Fatalf("episodes.txt missing downloaded flag: %q (err=%v)", string(epTxt), err)
	}
	dlTxt, err := os.ReadFile(filepath.Join(a.cmdDir, "downloads.txt"))
	if err != nil || !strings.Contains(string(dlTxt), "第10期：离线收听 | 科技播客 | ") {
		t.Fatalf("downloads.txt missing entry: %q (err=%v)", string(dlTxt), err)
	}
	stTxt, err := os.ReadFile(filepath.Join(a.cmdDir, "download_status"))
	if err != nil || !strings.Contains(string(stTxt), "completed | 100 | 科技播客 | 第10期：离线收听") {
		t.Fatalf("download_status missing completed task: %q (err=%v)", string(stTxt), err)
	}

	// Security check: deleting outside download root must fail.
	outside := filepath.Join(a.dataDir, "outside.mp3")
	_ = os.WriteFile(outside, []byte("keep"), 0644)
	if err := a.DeleteDownloadedEpisode("", "", "", outside); err == nil {
		t.Fatalf("expected error deleting file outside download root")
	}
	if _, err := os.Stat(outside); err != nil {
		t.Fatalf("file outside download root was touched: %v", err)
	}

	// Delete downloaded episode cleanly.
	if err := a.DeleteDownloadedEpisode("科技播客", "第10期：离线收听", epURL, task.Path); err != nil {
		t.Fatalf("DeleteDownloadedEpisode failed: %v", err)
	}
	if _, err := os.Stat(task.Path); !os.IsNotExist(err) {
		t.Fatalf("downloaded file still exists after delete: err=%v", err)
	}
	if a.episodeDownloaded("科技播客", "第10期：离线收听", epURL) {
		t.Fatalf("episodeDownloaded should be false after delete")
	}
	epTxt2, _ := os.ReadFile(filepath.Join(a.cmdDir, "episodes.txt"))
	if !strings.Contains(string(epTxt2), "第10期：离线收听 | "+epURL+" | 0") {
		t.Fatalf("episodes.txt should revert to | 0 after delete: %q", string(epTxt2))
	}
	dlTxt2, _ := os.ReadFile(filepath.Join(a.cmdDir, "downloads.txt"))
	if strings.TrimSpace(string(dlTxt2)) != "" {
		t.Fatalf("downloads.txt should be empty after deleting last download, got: %q", string(dlTxt2))
	}
}

func TestProcessDownloadCommandsBatchAndDelete(t *testing.T) {
	a := newDownloadTestApp(t)
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		w.Header().Set("Content-Type", "audio/mp4")
		_, _ = w.Write([]byte("M4ADATA0123456789"))
	}))
	defer srv.Close()

	u1 := srv.URL + "/a.m4a"
	u2 := srv.URL + "/b.m4a"
	batch := "dl\t日谈公园\t第一期\t" + u1 + "\ndl\t日谈公园\t第二期\t" + u2 + "\n"
	n := a.processDownloadCommands(batch)
	if n != 2 {
		t.Fatalf("processDownloadCommands handled %d, want 2", n)
	}

	deadline := time.Now().Add(5 * time.Second)
	for time.Now().Before(deadline) {
		if a.episodeDownloaded("日谈公园", "第一期", u1) && a.episodeDownloaded("日谈公园", "第二期", u2) {
			break
		}
		time.Sleep(20 * time.Millisecond)
	}
	if !a.episodeDownloaded("日谈公园", "第一期", u1) || !a.episodeDownloaded("日谈公园", "第二期", u2) {
		t.Fatalf("batch download did not complete both items")
	}

	delCmd := "del\t日谈公园\t第一期\t" + u1 + "\t\n"
	if got := a.processDownloadCommands(delCmd); got != 1 {
		t.Fatalf("delete command handled %d, want 1", got)
	}
	if a.episodeDownloaded("日谈公园", "第一期", u1) {
		t.Fatalf("第一期 should be deleted")
	}
	if !a.episodeDownloaded("日谈公园", "第二期", u2) {
		t.Fatalf("第二期 should remain downloaded")
	}
}

func TestLocalOfflinePlaybackAndRangeSeek(t *testing.T) {
	a := newDownloadTestApp(t)
	feedDir := filepath.Join(a.downloadDir(), "机核")
	if err := os.MkdirAll(feedDir, 0755); err != nil {
		t.Fatal(err)
	}
	content := []byte("0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ")
	localFile := filepath.Join(feedDir, "离线电台节目.mp3")
	if err := os.WriteFile(localFile, content, 0644); err != nil {
		t.Fatal(err)
	}

	entry := &MediaEntry{
		Token:       "tokoffline",
		Kind:        "podcast",
		URL:         "http://invalid-offline.example/ep.mp3",
		LocalPath:   localFile,
		Title:       "离线电台节目",
		Subtitle:    "机核",
		ContentType: "audio/mpeg",
	}

	// Range request must return 206 Partial Content strictly from disk with zero upstream access.
	req := httptest.NewRequest(http.MethodGet, "/audio/tokoffline.mp3", nil)
	req.Header.Set("Range", "bytes=10-19")
	rec := httptest.NewRecorder()
	if err := a.streamEntry(context.Background(), rec, req, entry, 0); err != nil {
		t.Fatalf("streamEntry local Range failed: %v", err)
	}
	if rec.Code != http.StatusPartialContent {
		t.Fatalf("HTTP status = %d, want 206 Partial Content", rec.Code)
	}
	if rec.Body.String() != "ABCDEFGHIJ" {
		t.Fatalf("Range body = %q, want %q", rec.Body.String(), "ABCDEFGHIJ")
	}

	// Full GET must return 200 OK with full payload.
	reqFull := httptest.NewRequest(http.MethodGet, "/audio/tokoffline.mp3", nil)
	recFull := httptest.NewRecorder()
	if err := a.streamEntry(context.Background(), recFull, reqFull, entry, 0); err != nil {
		t.Fatalf("streamEntry local GET failed: %v", err)
	}
	if recFull.Code != http.StatusOK || !bytes.Equal(recFull.Body.Bytes(), content) {
		t.Fatalf("full GET mismatch: status=%d len=%d", recFull.Code, recFull.Body.Len())
	}

	// Also verify local path resolution matches via metadata even if LocalPath is omitted.
	lp, ext, ct := a.resolveLocalAudio("http://offline.example/other.m4a", "离线电台节目", "机核")
	if lp != localFile || ext != "mp3" || ct != "audio/mpeg" {
		t.Fatalf("resolveLocalAudio = (%q, %q, %q), want (%q, mp3, audio/mpeg)", lp, ext, ct, localFile)
	}
}

func TestDiscoverControlOnceOfflineDoesNotRequireWiFiError(t *testing.T) {
	a := newDownloadTestApp(t)
	ctx, cancel := context.WithTimeout(context.Background(), 50*time.Millisecond)
	defer cancel()
	_, err := a.discoverControlOnce(ctx)
	if err != nil && strings.Contains(err.Error(), "请先连接 Wi-Fi") {
		t.Fatalf("discoverControlOnce must fall back to 127.0.0.1 instead of failing with %v", err)
	}
	if err != nil && errors.Is(err, context.DeadlineExceeded) {
		return
	}
}

type roundTripFunc func(*http.Request) (*http.Response, error)

func (f roundTripFunc) RoundTrip(r *http.Request) (*http.Response, error) {
	return f(r)
}

func TestXiaoyuzhouFallbackOnXyzfmHTMLBlock(t *testing.T) {
	a := newDownloadTestApp(t)
	a.podcasts = []PodcastFeed{
		{
			ID:       "buhsy",
			Title:    "不合时宜",
			URL:      "https://feed.xyzfm.space/ww7cqnybekty",
			Episodes: []PodcastItem{},
		},
	}

	nextHTML := `<!doctype html><html><head><title>不合时宜</title></head><body><script id="__NEXT_DATA__" type="application/json">{
		"props":{"pageProps":{"podcast":{
			"title":"不合时宜",
			"brief":"跨文化青年讨论",
			"image":{"picUrl":"https://image.xyzcdn.net/cover.png"},
			"podcasters":[{"nickname":"孟常"},{"nickname":"王磬"}],
			"episodes":[
				{"eid":"ep1","title":"第一期测试标题","pubDate":"2026-11-20T08:00:00Z","duration":3605,"enclosure":{"url":"https://media.xyzcdn.net/test1.m4a"}},
				{"eid":"ep2","title":"第二期测试标题","pubDate":"2026-11-15T08:00:00Z","duration":1820,"mediaKey":"5e280fb8/test2.m4a"}
			]
		}}}
	}</script></body></html>`

	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		switch r.URL.Path {
		case "/ww7cqnybekty":
			w.WriteHeader(http.StatusForbidden)
			_, _ = w.Write([]byte("<html><body>denied by IP ACL</body></html>"))
		case "/podcast/5e280fb8418a84a0461fd076":
			w.Header().Set("Content-Type", "text/html; charset=utf-8")
			_, _ = w.Write([]byte(nextHTML))
		default:
			http.NotFound(w, r)
		}
	}))
	defer srv.Close()

	prevBase := xiaoyuzhouWebBase
	xiaoyuzhouWebBase = srv.URL
	t.Cleanup(func() { xiaoyuzhouWebBase = prevBase })

	a.client = &http.Client{
		Transport: roundTripFunc(func(req *http.Request) (*http.Response, error) {
			if req.URL.Host == "feed.xyzfm.space" {
				cloned := req.Clone(req.Context())
				cloned.URL.Scheme = "http"
				cloned.URL.Host = strings.TrimPrefix(srv.URL, "http://")
				return http.DefaultTransport.RoundTrip(cloned)
			}
			return http.DefaultTransport.RoundTrip(req)
		}),
	}
	a.insecureClient = a.client

	feed, err := a.fetchFeedFresh(context.Background(), "https://feed.xyzfm.space/ww7cqnybekty")
	if err != nil {
		t.Fatalf("fetchFeedFresh fallback failed: %v", err)
	}
	if feed.Title != "不合时宜" {
		t.Fatalf("feed.Title = %q, want 不合时宜", feed.Title)
	}
	if len(feed.Episodes) != 2 {
		t.Fatalf("len(Episodes) = %d, want 2", len(feed.Episodes))
	}
	if feed.Episodes[0].AudioURL != "https://media.xyzcdn.net/test1.m4a" || feed.Episodes[0].Duration != "1:00:05" {
		t.Fatalf("ep[0] mismatch: %+v", feed.Episodes[0])
	}
	if feed.Episodes[1].AudioURL != "https://media.xyzcdn.net/5e280fb8/test2.m4a" {
		t.Fatalf("ep[1].AudioURL = %q", feed.Episodes[1].AudioURL)
	}
}

func TestSeedPodcastsFromUISnapshotAndStatusNoQueued(t *testing.T) {
	a := newDownloadTestApp(t)
	a.podcasts = []PodcastFeed{
		{ID: "buhsy", Title: "不合时宜", URL: "https://feed.xyzfm.space/ww7cqnybekty"},
		{ID: "gcores", Title: "机核游戏频道", URL: "https://alioss.gcores.com/feeds/apple_podcast_v1.xml"},
		{ID: "leftright", Title: "忽左忽右", URL: "https://feed.xyzfm.space/cv4bkgpuglwp"},
		{ID: "ritan", Title: "日谈公园", URL: "https://www.ximalaya.com/album/5574153.xml"},
	}

	snapshot := strings.Join([]string{
		"[日谈公园]",
		"日谈第1期 | https://example.com/rt1.m4a",
		"[机核网 GCORES]",
		"机核第1期 | https://example.com/gc1.mp3",
		"[忽左忽右]",
		"忽左忽右第1期 | https://example.com/lr1.m4a",
		"[不合时宜]",
		"不合时宜第1期 | https://example.com/bh1.m4a",
	}, "\n") + "\n"
	if err := os.WriteFile(filepath.Join(a.cmdDir, "episodes.txt"), []byte(snapshot), 0644); err != nil {
		t.Fatal(err)
	}

	a.seedPodcastsFromUISnapshot()
	a.exportEpisodesText()

	epData, err := os.ReadFile(filepath.Join(a.cmdDir, "episodes.txt"))
	if err != nil {
		t.Fatal(err)
	}
	for _, want := range []string{"[不合时宜]", "[机核游戏频道]", "[忽左忽右]", "[日谈公园]"} {
		if !strings.Contains(string(epData), want) {
			t.Fatalf("exported episodes.txt missing %q:\n%s", want, string(epData))
		}
	}

	a.downloads["d1"] = &DownloadTask{
		EpisodeID: "d1",
		FeedTitle: "日谈公园",
		Title:     "正在下载节目",
		Status:    "downloading",
		Progress:  30,
	}
	a.downloads["d2"] = &DownloadTask{
		EpisodeID: "d2",
		FeedTitle: "不合时宜",
		Title:     "排队节目",
		Status:    "queued",
	}
	a.exportDownloadStatus()

	stData, err := os.ReadFile(filepath.Join(a.cmdDir, "download_status"))
	if err != nil {
		t.Fatal(err)
	}
	if !strings.Contains(string(stData), "msg=下载中 30%") {
		t.Fatalf("download_status = %q, want msg=下载中 30%%", string(stData))
	}
	if strings.Contains(string(stData), "queued)") {
		t.Fatalf("download_status must not include '(N queued)': %q", string(stData))
	}
}

func TestQuitCmdStopsDownloadsCleansPartsAndSavesBreakpoints(t *testing.T) {
	a := newDownloadTestApp(t)
	a.quitCh = make(chan struct{}, 1)
	a.podcasts = []PodcastFeed{{ID: "pod_1", Title: "日谈公园"}}

	feedDir := filepath.Join(a.downloadDir(), "日谈公园")
	if err := os.MkdirAll(feedDir, 0755); err != nil {
		t.Fatal(err)
	}
	partPath := filepath.Join(feedDir, "测试未完成.mp3.part")
	if err := os.WriteFile(partPath, []byte("partial-data"), 0644); err != nil {
		t.Fatal(err)
	}
	a.downloads["dl_1"] = &DownloadTask{
		EpisodeID: "dl_1",
		Status:    "downloading",
		Path:      strings.TrimSuffix(partPath, ".part"),
	}

	a.session.start("podcast", "https://example.com/ep1.mp3", "测试断点节目", "日谈公园", 123, 1200)
	for _, fn := range []string{"launch_requested", "ready", "playback_state", "download_status", "quit_cmd"} {
		if err := os.WriteFile(filepath.Join(a.cmdDir, fn), []byte("1\n"), 0644); err != nil {
			t.Fatal(err)
		}
	}

	listenerDone := make(chan struct{})
	go func() {
		a.commandListenerLoop()
		close(listenerDone)
	}()

	select {
	case <-a.quitCh:
	case <-time.After(2 * time.Second):
		t.Fatal("expected quit_cmd to close quitCh")
	}
	select {
	case <-listenerDone:
	case <-time.After(2 * time.Second):
		t.Fatal("expected commandListenerLoop to exit on quit_cmd")
	}

	a.shutdownRuntime()

	if _, err := os.Stat(partPath); !os.IsNotExist(err) {
		t.Fatalf("expected .part cleaned on menu exit shutdown, err=%v", err)
	}
	for _, fn := range []string{"launch_requested", "ready", "quit_cmd", "playback_state", "download_status"} {
		if _, err := os.Stat(filepath.Join(a.cmdDir, fn)); !os.IsNotExist(err) {
			t.Fatalf("expected transient file %s removed, err=%v", fn, err)
		}
	}
	bpData, err := os.ReadFile(filepath.Join(a.dataDir, "breakpoints.json"))
	if err != nil {
		t.Fatalf("expected breakpoints.json saved on shutdown: %v", err)
	}
	if !strings.Contains(string(bpData), "测试断点节目") {
		t.Fatalf("breakpoints.json missing active episode: %s", string(bpData))
	}
}

func TestDownloadPauseResumeDeleteAndMBDetail(t *testing.T) {
	a := newDownloadTestApp(t)
	payload := bytes.Repeat([]byte("0123456789ABCDEF"), 128*1024) // 2.0 MiB
	half := len(payload) / 2
	var gotRange atomic.Value
	gotRange.Store("")
	firstStarted := make(chan struct{}, 1)
	releaseFirst := make(chan struct{})

	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		rng := r.Header.Get("Range")
		if strings.HasPrefix(rng, "bytes=") {
			gotRange.Store(rng)
			var start int
			for _, ch := range strings.TrimSuffix(strings.TrimPrefix(rng, "bytes="), "-") {
				if ch >= '0' && ch <= '9' {
					start = start*10 + int(ch-'0')
				}
			}
			if start < 0 || start >= len(payload) {
				http.Error(w, "bad range", http.StatusRequestedRangeNotSatisfiable)
				return
			}
			w.Header().Set("Content-Type", "audio/mpeg")
			w.WriteHeader(http.StatusPartialContent)
			_, _ = w.Write(payload[start:])
			return
		}
		w.Header().Set("Content-Type", "audio/mpeg")
		w.Header().Set("Content-Length", "2097152")
		w.WriteHeader(http.StatusOK)
		_, _ = w.Write(payload[:half])
		if fl, ok := w.(http.Flusher); ok {
			fl.Flush()
		}
		select {
		case firstStarted <- struct{}{}:
		default:
		}
		select {
		case <-releaseFirst:
			_, _ = w.Write(payload[half:])
		case <-r.Context().Done():
		}
	}))
	defer srv.Close()
	defer close(releaseFirst)

	epURL := srv.URL + "/long.mp3"
	a.DownloadEpisode("测试播客", "可暂停单集", epURL, "ep_pause")

	select {
	case <-firstStarted:
	case <-time.After(3 * time.Second):
		t.Fatal("download did not start in time")
	}

	// Wait until partial progress is flushed into download_status with MB/MB format.
	deadline := time.Now().Add(3 * time.Second)
	var statusBytes []byte
	for time.Now().Before(deadline) {
		statusBytes, _ = os.ReadFile(filepath.Join(a.cmdDir, "download_status"))
		if strings.Contains(string(statusBytes), "MB/2.0MB") {
			break
		}
		time.Sleep(30 * time.Millisecond)
	}
	if !strings.Contains(string(statusBytes), "MB/2.0MB") {
		t.Fatalf("download_status missing downloaded/total MB detail: %q", string(statusBytes))
	}

	// Pause active task and verify .part file is retained.
	a.PauseDownloadTask("测试播客", "可暂停单集")
	deadline = time.Now().Add(3 * time.Second)
	for time.Now().Before(deadline) {
		a.mu.RLock()
		tObj := a.downloads["ep_pause"]
		st := ""
		if tObj != nil {
			st = tObj.Status
		}
		a.mu.RUnlock()
		if st == "paused" {
			break
		}
		time.Sleep(20 * time.Millisecond)
	}
	a.mu.RLock()
	partPath := a.downloads["ep_pause"].Path + ".part"
	stPaused := a.downloads["ep_pause"].Status
	a.mu.RUnlock()
	if stPaused != "paused" {
		t.Fatalf("expected status paused, got %q", stPaused)
	}
	pInfo, err := os.Stat(partPath)
	if err != nil || pInfo.Size() == 0 {
		t.Fatalf("expected non-empty .part retained after pause, info=%v err=%v", pInfo, err)
	}

	// Resume task and verify HTTP Range 206 completion matches full payload.
	a.ResumeDownloadTask("测试播客", "可暂停单集")
	deadline = time.Now().Add(5 * time.Second)
	for time.Now().Before(deadline) {
		a.mu.RLock()
		st := a.downloads["ep_pause"].Status
		a.mu.RUnlock()
		if st == "completed" {
			break
		}
		time.Sleep(20 * time.Millisecond)
	}
	a.mu.RLock()
	doneTask := *a.downloads["ep_pause"]
	a.mu.RUnlock()
	if doneTask.Status != "completed" {
		t.Fatalf("expected resumed task completed, got %q (err=%s)", doneTask.Status, doneTask.Error)
	}
	if rng := gotRange.Load().(string); !strings.HasPrefix(rng, "bytes=") {
		t.Fatalf("expected HTTP Range header on resume, got %q", rng)
	}
	fullBytes, err := os.ReadFile(doneTask.Path)
	if err != nil || !bytes.Equal(fullBytes, payload) {
		t.Fatalf("resumed file content mismatch: len=%d want=%d err=%v", len(fullBytes), len(payload), err)
	}

	// Create a second paused task with a .part file and delete it via DeleteDownloadTask.
	delPath := filepath.Join(a.downloadDir(), "测试播客", "待删任务.mp3")
	if err := os.MkdirAll(filepath.Dir(delPath), 0755); err != nil {
		t.Fatal(err)
	}
	delPart := delPath + ".part"
	if err := os.WriteFile(delPart, []byte("partial"), 0644); err != nil {
		t.Fatal(err)
	}
	a.mu.Lock()
	a.downloads["ep_del"] = &DownloadTask{
		EpisodeID: "ep_del",
		FeedTitle: "测试播客",
		Title:     "待删任务",
		AudioURL:  srv.URL + "/del.mp3",
		Status:    "paused",
		Path:      delPath,
	}
	a.mu.Unlock()
	a.DeleteDownloadTask("测试播客", "待删任务")
	if _, err := os.Stat(delPart); !os.IsNotExist(err) {
		t.Fatalf("expected .part removed by DeleteDownloadTask, err=%v", err)
	}
	stData, _ := os.ReadFile(filepath.Join(a.cmdDir, "download_status"))
	if strings.Contains(string(stData), "待删任务") {
		t.Fatalf("deleted task still present in download_status: %q", string(stData))
	}
}

func TestPauseAllDownloads(t *testing.T) {
	a := newDownloadTestApp(t)
	a.mu.Lock()
	a.downloads = map[string]*DownloadTask{
		"ep1": {EpisodeID: "ep1", FeedTitle: "F", Title: "T1", Status: "downloading"},
		"ep2": {EpisodeID: "ep2", FeedTitle: "F", Title: "T2", Status: "queued"},
		"ep3": {EpisodeID: "ep3", FeedTitle: "F", Title: "T3", Status: "completed"},
	}
	a.mu.Unlock()

	var cancelled atomic.Bool
	a.dlActiveMu.Lock()
	a.dlActiveID = "ep1"
	a.dlActiveCancel = func() { cancelled.Store(true) }
	a.dlActiveMu.Unlock()

	n := a.PauseAllDownloads()
	if n != 2 {
		t.Fatalf("expected 2 paused tasks, got %d", n)
	}
	if !cancelled.Load() {
		t.Fatalf("expected active download cancel invoked")
	}
	a.mu.RLock()
	defer a.mu.RUnlock()
	if a.downloads["ep1"].Status != "paused" || a.downloads["ep2"].Status != "paused" {
		t.Fatalf("expected ep1/ep2 paused, got %q / %q", a.downloads["ep1"].Status, a.downloads["ep2"].Status)
	}
	if a.downloads["ep3"].Status != "completed" {
		t.Fatalf("expected ep3 completed, got %q", a.downloads["ep3"].Status)
	}
	if !a.dlPausedIDs["ep1"] || !a.dlPausedIDs["ep2"] {
		t.Fatalf("expected ep1/ep2 marked in dlPausedIDs")
	}
}

func TestPlayDownloadLimitPersistenceAndIPC(t *testing.T) {
	a := newDownloadTestApp(t)
	if got := a.getPlayDownloadLimitKBps(); got != defaultPlayDownloadLimitKBps {
		t.Fatalf("expected default limit %d, got %d", defaultPlayDownloadLimitKBps, got)
	}
	if err := a.setPlayDownloadLimitKBps(2048); err != nil {
		t.Fatalf("setPlayDownloadLimitKBps(2048) failed: %v", err)
	}
	if got := a.getPlayDownloadLimitKBps(); got != 2048 {
		t.Fatalf("expected limit 2048, got %d", got)
	}
	b, err := os.ReadFile(filepath.Join(a.cmdDir, "dl_limit"))
	if err != nil || strings.TrimSpace(string(b)) != "2048" {
		t.Fatalf("expected dl_limit=2048, got %q err=%v", string(b), err)
	}

	// Reload from settings.json with 0 (unlimited) and verify pointer distinguishes 0 from unset.
	if err := a.setPlayDownloadLimitKBps(0); err != nil {
		t.Fatalf("setPlayDownloadLimitKBps(0) failed: %v", err)
	}
	a2 := &App{dataDir: a.dataDir, cmdDir: a.cmdDir, log: NewLogger(os.DevNull)}
	a2.loadSettings()
	if got := a2.getPlayDownloadLimitKBps(); got != 0 {
		t.Fatalf("expected reloaded unlimited limit 0, got %d", got)
	}

	// Verify IPC setlimit command updates setting and exports dl_limit.
	if got := a2.processDownloadCommands("setlimit\t1024\n"); got != 1 {
		t.Fatalf("expected processDownloadCommands to handle 1 command, got %d", got)
	}
	if got := a2.getPlayDownloadLimitKBps(); got != 1024 {
		t.Fatalf("expected limit 1024 after IPC setlimit, got %d", got)
	}
	b, err = os.ReadFile(filepath.Join(a2.cmdDir, "dl_limit"))
	if err != nil || strings.TrimSpace(string(b)) != "1024" {
		t.Fatalf("expected dl_limit=1024 after IPC, got %q err=%v", string(b), err)
	}
}

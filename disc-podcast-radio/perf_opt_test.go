package main

import (
	"context"
	"image"
	"image/color"
	"net/http"
	"net/http/httptest"
	"os"
	"path/filepath"
	"strings"
	"sync/atomic"
	"testing"
	"time"
)

func TestDownloadMemoryIndexLifecycle(t *testing.T) {
	a := newDownloadTestApp(t)
	feedDir := filepath.Join(a.downloadDir(), "日谈公园")
	if err := os.MkdirAll(feedDir, 0755); err != nil {
		t.Fatal(err)
	}
	epFile := filepath.Join(feedDir, "测试离线单集.m4a")
	if err := os.WriteFile(epFile, []byte("AUDIO12345"), 0644); err != nil {
		t.Fatal(err)
	}
	a.podcasts = []PodcastFeed{{
		ID:    "ritan",
		Title: "日谈公园",
		Episodes: []PodcastItem{
			{ID: "ep1", Title: "测试离线单集", AudioURL: "https://example.com/1.m4a"},
			{ID: "ep2", Title: "未下载单集", AudioURL: "https://example.com/2.m4a"},
		},
	}}

	a.syncDownloadedState()
	if !a.podcasts[0].Episodes[0].Downloaded || a.podcasts[0].Episodes[0].FileSize != 10 {
		t.Fatalf("episode 0 should be marked downloaded with size 10, got %+v", a.podcasts[0].Episodes[0])
	}
	if a.podcasts[0].Episodes[1].Downloaded {
		t.Fatalf("episode 1 should not be marked downloaded")
	}

	gotPath := a.findDownloadedEpisodePath("日谈公园", "测试离线单集", "https://example.com/1.m4a")
	if gotPath != filepath.Clean(epFile) {
		t.Fatalf("findDownloadedEpisodePath = %q, want %q", gotPath, epFile)
	}

	items := a.scanDownloadedEpisodes()
	if len(items) != 1 || items[0].Title != "测试离线单集" {
		t.Fatalf("scanDownloadedEpisodes = %+v", items)
	}

	if err := a.DeleteDownloadedEpisode("日谈公园", "测试离线单集", "https://example.com/1.m4a", epFile); err != nil {
		t.Fatalf("DeleteDownloadedEpisode failed: %v", err)
	}
	if a.findDownloadedEpisodePath("日谈公园", "测试离线单集", "https://example.com/1.m4a") != "" {
		t.Fatalf("expected empty path after deletion")
	}
}

func TestPersistUIMenuSnapshotSkipsUnchanged(t *testing.T) {
	dir := t.TempDir()
	a := &App{dataDir: dir}
	payload := []byte("[播客]\n第1期 | https://example.com/1.mp3 | 0\n")

	a.persistUIMenuSnapshot("episodes.txt", payload)
	dst := filepath.Join(dir, "episodes.txt")
	past := time.Now().Add(-2 * time.Hour).Truncate(time.Second)
	if err := os.Chtimes(dst, past, past); err != nil {
		t.Fatal(err)
	}

	// Same app instance: in-memory hash skips write.
	a.persistUIMenuSnapshot("episodes.txt", payload)
	st, err := os.Stat(dst)
	if err != nil {
		t.Fatal(err)
	}
	if !st.ModTime().Equal(past) {
		t.Fatalf("expected snapshot write skipped via memory hash; mtime=%v want=%v", st.ModTime(), past)
	}

	// Fresh app instance (cold restart): disk comparison skips rewrite.
	a2 := &App{dataDir: dir}
	a2.persistUIMenuSnapshot("episodes.txt", payload)
	st2, err := os.Stat(dst)
	if err != nil {
		t.Fatal(err)
	}
	if !st2.ModTime().Equal(past) {
		t.Fatalf("expected snapshot write skipped via disk diff; mtime=%v want=%v", st2.ModTime(), past)
	}

	// Changed content must write.
	a2.persistUIMenuSnapshot("episodes.txt", []byte("[播客]\n第2期 | https://example.com/2.mp3 | 0\n"))
	st3, err := os.Stat(dst)
	if err != nil {
		t.Fatal(err)
	}
	if st3.ModTime().Equal(past) {
		t.Fatalf("expected modified snapshot to be written")
	}
}

func TestSetBreakpointAndBroadcastDedup(t *testing.T) {
	a := newDownloadTestApp(t)
	a.setBreakpoint("https://example.com/1.mp3", "单集1", 120, 1800, "播客A")
	if !a.bpDirty {
		t.Fatal("expected bpDirty=true on initial setBreakpoint")
	}
	if err := a.saveBreakpoints(); err != nil {
		t.Fatal(err)
	}
	if a.bpDirty {
		t.Fatal("expected bpDirty=false after saveBreakpoints")
	}

	a.setBreakpoint("https://example.com/1.mp3", "单集1", 120, 1800, "播客A")
	if a.bpDirty {
		t.Fatal("expected bpDirty=false when breakpoint values are unchanged")
	}

	a.setBreakpoint("https://example.com/1.mp3", "单集1", 121, 1800, "播客A")
	if !a.bpDirty {
		t.Fatal("expected bpDirty=true when position changed")
	}

	a.broadcastPlaybackState("podcast", 121, 1800, true)
	statePath := filepath.Join(a.uiCmdDir(), "playback_state")
	past := time.Now().Add(-time.Hour).Truncate(time.Second)
	if err := os.Chtimes(statePath, past, past); err != nil {
		t.Fatal(err)
	}
	a.broadcastPlaybackState("podcast", 121, 1800, true)
	st, err := os.Stat(statePath)
	if err != nil {
		t.Fatal(err)
	}
	if !st.ModTime().Equal(past) {
		t.Fatalf("expected identical broadcastPlaybackState to be skipped")
	}
	a.broadcastPlaybackState("podcast", 122, 1800, true)
	st2, err := os.Stat(statePath)
	if err != nil {
		t.Fatal(err)
	}
	if st2.ModTime().Equal(past) {
		t.Fatalf("expected changed broadcastPlaybackState to rewrite file")
	}
}

func TestHLSAttrParser(t *testing.T) {
	line := `#EXT-X-KEY:METHOD=AES-128,URI="https://example.com/k,ey?a=1",IV=0x1234`
	if got := hlsAttr(line, "method"); got != "AES-128" {
		t.Fatalf("method = %q, want AES-128", got)
	}
	if got := hlsAttr(line, "URI"); got != "https://example.com/k,ey?a=1" {
		t.Fatalf("URI = %q", got)
	}
	if got := hlsAttr(line, "iv"); got != "0x1234" {
		t.Fatalf("iv = %q, want 0x1234", got)
	}
	if got := hlsAttr(line, "missing"); got != "" {
		t.Fatalf("missing = %q, want empty", got)
	}
	streamInf := `#EXT-X-STREAM-INF:BANDWIDTH=128000,CODECS="mp4a.40.2"`
	if got := hlsAttr(streamInf, "BANDWIDTH"); got != "128000" {
		t.Fatalf("BANDWIDTH = %q, want 128000", got)
	}
}

func TestResizeImageFastPaths(t *testing.T) {
	rgba := image.NewRGBA(image.Rect(0, 0, 800, 600))
	rgba.SetRGBA(400, 300, color.RGBA{10, 20, 30, 255})
	out1 := resizeImage(rgba, 360)
	if b := out1.Bounds(); b.Dx() != 360 || b.Dy() != 270 {
		t.Fatalf("RGBA resized = %dx%d, want 360x270", b.Dx(), b.Dy())
	}

	nrgba := image.NewNRGBA(image.Rect(0, 0, 800, 600))
	nrgba.SetNRGBA(400, 300, color.NRGBA{200, 100, 50, 128})
	out2 := resizeImage(nrgba, 360)
	if b := out2.Bounds(); b.Dx() != 360 || b.Dy() != 270 {
		t.Fatalf("NRGBA resized = %dx%d, want 360x270", b.Dx(), b.Dy())
	}

	ycbcr := image.NewYCbCr(image.Rect(0, 0, 800, 600), image.YCbCrSubsampleRatio420)
	out3 := resizeImage(ycbcr, 360)
	if b := out3.Bounds(); b.Dx() != 360 || b.Dy() != 270 {
		t.Fatalf("YCbCr resized = %dx%d, want 360x270", b.Dx(), b.Dy())
	}
}

func TestCoverFetchCandidatesAndNegativeCache(t *testing.T) {
	cands := coverFetchCandidates("https://alioss.gcores.com/download/podcast/gadio.png?v=1")
	if len(cands) != 2 || !strings.Contains(cands[0], "&x-oss-process=image/resize,m_lfit,w_360,h_360/format,jpg") {
		t.Fatalf("unexpected candidates: %v", cands)
	}
	cands2 := coverFetchCandidates("https://example.com/cover.jpg")
	if len(cands2) != 1 || cands2[0] != "https://example.com/cover.jpg" {
		t.Fatalf("unexpected non-oss candidates: %v", cands2)
	}

	a := newDownloadTestApp(t)
	a.markCoverSkipped("https://example.com/huge.png")
	if !a.isCoverSkipped("https://example.com/huge.png") {
		t.Fatal("expected huge cover to be marked skipped")
	}
}

func TestFeedETagPersistedAcrossRestart(t *testing.T) {
	var hits, condHits int32
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		atomic.AddInt32(&hits, 1)
		if r.Header.Get("If-None-Match") == `"persist-etag-1"` {
			atomic.AddInt32(&condHits, 1)
			w.WriteHeader(http.StatusNotModified)
			return
		}
		w.Header().Set("ETag", `"persist-etag-1"`)
		w.Header().Set("Content-Type", "application/rss+xml")
		_, _ = w.Write([]byte(feedFetchTestXML))
	}))
	defer srv.Close()

	dataDir := t.TempDir()
	feedURL := srv.URL + "/feed.xml"

	// First run: fetch and persist feed + ETag.
	a1 := NewApp(dataDir, 0, NewLogger(os.DevNull))
	a1.cmdDir = t.TempDir()
	a1.podcasts = []PodcastFeed{{ID: "p1", Title: "持久化测试", URL: feedURL}}
	if err := a1.savePodcasts(); err != nil {
		t.Fatal(err)
	}
	if _, err := a1.FetchPodcastEpisodes(context.Background(), feedURL, true); err != nil {
		t.Fatalf("initial fetch failed: %v", err)
	}
	a1.cancel()

	// Second run: new App loads podcasts.json and seeds feedCache ETag.
	a2 := NewApp(dataDir, 0, NewLogger(os.DevNull))
	a2.cmdDir = t.TempDir()
	if err := a2.Init(); err != nil {
		t.Fatalf("Init failed: %v", err)
	}
	defer a2.Close()

	// Age feedCache past cooldown to force revalidation while keeping ETag.
	a2.feedMu.Lock()
	c := a2.feedCache[feedURL]
	c.at = time.Now().Add(-time.Minute)
	a2.feedCache[feedURL] = c
	a2.feedMu.Unlock()

	feed, err := a2.FetchPodcastEpisodes(context.Background(), feedURL, true)
	if err != nil {
		t.Fatalf("second run fetch failed: %v", err)
	}
	if len(feed.Episodes) != 1 {
		t.Fatalf("expected 1 cached episode after 304, got %d", len(feed.Episodes))
	}
	if gotHits, gotCond := atomic.LoadInt32(&hits), atomic.LoadInt32(&condHits); gotHits != 2 || gotCond != 1 {
		t.Fatalf("hits=%d condHits=%d, want 2 and 1", gotHits, gotCond)
	}
}

func TestXyzfmHTMLSkipsDuplicateFetchAndCachesBlock(t *testing.T) {
	a := newDownloadTestApp(t)
	a.podcasts = []PodcastFeed{{
		ID:    "buhsy",
		Title: "不合时宜",
		URL:   "https://feed.xyzfm.space/ww7cqnybekty",
	}}

	nextHTML := `<!doctype html><html><body><script id="__NEXT_DATA__" type="application/json">{
		"props":{"pageProps":{"podcast":{
			"title":"不合时宜",
			"episodes":[{"eid":"e1","title":"单集1","duration":100,"enclosure":{"url":"https://media.xyzcdn.net/e1.m4a"}}]
		}}}
	}</script></body></html>`

	var xyzfmHits int32
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		switch r.URL.Path {
		case "/ww7cqnybekty":
			atomic.AddInt32(&xyzfmHits, 1)
			w.Header().Set("Content-Type", "text/html")
			_, _ = w.Write([]byte("<!doctype html><html><body>blocked</body></html>"))
		case "/podcast/5e280fb8418a84a0461fd076":
			w.Header().Set("Content-Type", "text/html")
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

	if _, err := a.fetchFeedFresh(context.Background(), "https://feed.xyzfm.space/ww7cqnybekty"); err != nil {
		t.Fatalf("first fetchFeedFresh failed: %v", err)
	}
	if got := atomic.LoadInt32(&xyzfmHits); got != 1 {
		t.Fatalf("xyzfmHits = %d, want 1 (must not re-download HTML)", got)
	}

	// Second call in the same session should bypass feed.xyzfm.space completely.
	if _, err := a.fetchFeedFresh(context.Background(), "https://feed.xyzfm.space/ww7cqnybekty"); err != nil {
		t.Fatalf("second fetchFeedFresh failed: %v", err)
	}
	if got := atomic.LoadInt32(&xyzfmHits); got != 1 {
		t.Fatalf("xyzfmHits = %d after cached block, want 1", got)
	}
}

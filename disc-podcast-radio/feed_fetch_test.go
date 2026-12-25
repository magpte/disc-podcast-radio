package main

import (
	"context"
	"net/http"
	"net/http/httptest"
	"sync"
	"testing"
	"time"
)

const feedFetchTestXML = `<?xml version="1.0" encoding="UTF-8"?>
<rss version="2.0">
  <channel>
    <title>抓取去重测试</title>
    <item>
      <title>第1集</title>
      <enclosure url="http://example.com/1.mp3" type="audio/mpeg"/>
    </item>
  </channel>
</rss>`

func newFeedTestApp(t *testing.T) *App {
	t.Helper()
	dir := t.TempDir()
	log := NewLogger(dir)
	t.Cleanup(log.Close)
	a := NewApp(dir, 0, log)
	a.client, a.insecureClient = newHTTPClients()
	return a
}

// TestFeedFetchCooldown covers the startup burst: three independent paths ask
// for the same feed seconds apart and the second/third call must not download
// it again.
func TestFeedFetchCooldown(t *testing.T) {
	var mu sync.Mutex
	requests := 0
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		mu.Lock()
		requests++
		mu.Unlock()
		w.Header().Set("Content-Type", "application/rss+xml")
		_, _ = w.Write([]byte(feedFetchTestXML))
	}))
	defer srv.Close()

	a := newFeedTestApp(t)
	ctx := context.Background()

	if _, err := a.FetchPodcastEpisodes(ctx, srv.URL+"/feed.xml", true); err != nil {
		t.Fatalf("first fetch failed: %v", err)
	}
	if _, err := a.FetchPodcastEpisodes(ctx, srv.URL+"/feed.xml", true); err != nil {
		t.Fatalf("second fetch failed: %v", err)
	}

	mu.Lock()
	got := requests
	mu.Unlock()
	if got != 1 {
		t.Fatalf("requests = %d, want 1 (cooldown must reuse the cached feed)", got)
	}
}

// TestFeedFetchConditionalGet verifies the 20-minute refresh can be answered
// with a 304 instead of downloading the whole feed again.
func TestFeedFetchConditionalGet(t *testing.T) {
	var mu sync.Mutex
	requests, conditional := 0, 0
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		mu.Lock()
		requests++
		isConditional := r.Header.Get("If-None-Match") == `"v1"`
		if isConditional {
			conditional++
		}
		mu.Unlock()
		if isConditional {
			w.WriteHeader(http.StatusNotModified)
			return
		}
		w.Header().Set("ETag", `"v1"`)
		w.Header().Set("Content-Type", "application/rss+xml")
		_, _ = w.Write([]byte(feedFetchTestXML))
	}))
	defer srv.Close()

	a := newFeedTestApp(t)
	ctx := context.Background()
	feedURL := srv.URL + "/feed.xml"

	if _, err := a.FetchPodcastEpisodes(ctx, feedURL, true); err != nil {
		t.Fatalf("first fetch failed: %v", err)
	}

	// Age the entry past the cooldown so the next force call really revalidates.
	a.feedMu.Lock()
	c := a.feedCache[feedURL]
	c.at = time.Now().Add(-time.Minute)
	a.feedCache[feedURL] = c
	a.feedMu.Unlock()

	feed, err := a.FetchPodcastEpisodes(ctx, feedURL, true)
	if err != nil {
		t.Fatalf("revalidating fetch failed: %v", err)
	}
	if feed == nil || len(feed.Episodes) != 1 {
		t.Fatalf("304 must reuse the cached episodes, got %+v", feed)
	}

	mu.Lock()
	got, cond := requests, conditional
	mu.Unlock()
	if got != 2 || cond != 1 {
		t.Fatalf("requests = %d, conditional = %d; want 2 and 1", got, cond)
	}
}

// TestFeedFetchTLSFallback covers the field case where the device clock is far
// in the future (2033) and every HTTPS certificate looks expired. The feed
// client must retry in compatibility mode like the cover/audio paths do,
// otherwise the screen falls back to its built-in demo episode list.
func TestFeedFetchTLSFallback(t *testing.T) {
	srv := httptest.NewTLSServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		w.Header().Set("Content-Type", "application/rss+xml")
		_, _ = w.Write([]byte(feedFetchTestXML))
	}))
	defer srv.Close()

	a := newFeedTestApp(t)
	feed, err := a.FetchPodcastEpisodes(context.Background(), srv.URL+"/feed.xml", true)
	if err != nil {
		t.Fatalf("fetch over self-signed TLS failed: %v", err)
	}
	if feed == nil || len(feed.Episodes) != 1 {
		t.Fatalf("unexpected feed: %+v", feed)
	}
}

// TestFeedFetchSingleFlight makes sure concurrent callers (screen refresh and
// the blank-feed fill) share one download.
func TestFeedFetchSingleFlight(t *testing.T) {
	var mu sync.Mutex
	requests := 0
	started := make(chan struct{})
	release := make(chan struct{})
	var once sync.Once
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		mu.Lock()
		requests++
		mu.Unlock()
		once.Do(func() { close(started) })
		// Hold the response until the second caller has joined.
		<-release
		w.Header().Set("Content-Type", "application/rss+xml")
		_, _ = w.Write([]byte(feedFetchTestXML))
	}))
	defer srv.Close()

	a := newFeedTestApp(t)
	ctx := context.Background()

	var wg sync.WaitGroup
	errs := make(chan error, 2)
	fetch := func() {
		defer wg.Done()
		_, err := a.FetchPodcastEpisodes(ctx, srv.URL+"/feed.xml", true)
		errs <- err
	}
	wg.Add(2)
	go fetch()
	<-started
	go fetch()
	time.Sleep(50 * time.Millisecond)
	close(release)
	wg.Wait()
	close(errs)
	for err := range errs {
		if err != nil {
			t.Fatalf("concurrent fetch failed: %v", err)
		}
	}

	mu.Lock()
	got := requests
	mu.Unlock()
	if got != 1 {
		t.Fatalf("requests = %d, want 1 (concurrent fetches must be shared)", got)
	}
}

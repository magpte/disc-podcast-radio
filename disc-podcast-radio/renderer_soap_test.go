package main

import (
	"context"
	"io"
	"net/http"
	"net/http/httptest"
	"os"
	"strings"
	"sync"
	"testing"
	"time"
)

// A slow SetAVTransportURI must be waited for instead of being cancelled early
// and resent: mq_player only answers after it has opened the proxy URL, and that
// round trip takes 3-4 seconds on the device. Field log 2026-11-16 11:26:18
// showed the old 2s deadline turning a 3-second start into ~7 seconds.
func TestSetAVTransportWaitsForSlowRenderer(t *testing.T) {
	const proxyURL = "http://127.0.0.1:8888/audio/abc.m4a"

	var mu sync.Mutex
	setCalls := 0
	var acceptedAt time.Time

	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		_, _ = io.Copy(io.Discard, r.Body)
		action := r.Header.Get("SOAPACTION")
		currentURI := ""
		if strings.Contains(action, "SetAVTransportURI") {
			mu.Lock()
			setCalls++
			mu.Unlock()
			time.Sleep(2500 * time.Millisecond)
			mu.Lock()
			acceptedAt = time.Now()
			mu.Unlock()
		} else {
			// mq_player only reports the new CurrentURI once it has finished
			// opening the stream; before that it still reports the old one.
			mu.Lock()
			ready := !acceptedAt.IsZero() && time.Now().After(acceptedAt)
			mu.Unlock()
			if ready {
				currentURI = proxyURL
			}
		}
		w.Header().Set("Content-Type", `text/xml; charset="utf-8"`)
		_, _ = io.WriteString(w, `<?xml version="1.0"?><s:Envelope xmlns:s="http://schemas.xmlsoap.org/soap/envelope/"><s:Body><u:Response xmlns:u="urn:schemas-upnp-org:service:AVTransport:1"><CurrentURI>`+currentURI+`</CurrentURI></u:Response></s:Body></s:Envelope>`)
	}))
	defer srv.Close()

	a := &App{log: NewLogger(os.DevNull), soapClient: srv.Client()}
	r := &RendererInfo{ControlURL: srv.URL}

	start := time.Now()
	err := a.setAVTransportWithRetry(context.Background(), r, proxyURL, "<DIDL-Lite></DIDL-Lite>")
	if err != nil {
		t.Fatalf("setAVTransportWithRetry returned error: %v", err)
	}
	if elapsed := time.Since(start); elapsed < 2*time.Second {
		t.Fatalf("expected the slow renderer to be waited for, returned after %s", elapsed)
	}
	mu.Lock()
	got := setCalls
	mu.Unlock()
	if got != 1 {
		t.Fatalf("expected exactly 1 SetAVTransportURI request, got %d", got)
	}
}

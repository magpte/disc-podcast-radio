package main

import (
	"context"
	"encoding/json"
	"fmt"
	"io"
	"net/http"
	"runtime"
	"strconv"
	"strings"
	"sync/atomic"
	"time"
)

type statusResponse struct {
	PlayerStatus
	RendererFound bool          `json:"renderer_found"`
	RendererError string        `json:"renderer_error,omitempty"`
	Renderer      *RendererInfo `json:"renderer,omitempty"`
}

func (a *App) RegisterRoutes(mux *http.ServeMux) {
	mux.HandleFunc("/audio/", a.handleAudio)
	mux.HandleFunc("/api/health", a.handleHealth)
	if !a.isNativeMode() {
		mux.HandleFunc("/cover.jpg", a.handleCover)
	}
}

// --- Helpers ---

func writeJSON(w http.ResponseWriter, code int, v interface{}) {
	w.Header().Set("Content-Type", "application/json; charset=utf-8")
	w.Header().Set("Cache-Control", "no-store")
	w.WriteHeader(code)
	enc := json.NewEncoder(w)
	enc.SetEscapeHTML(false)
	_ = enc.Encode(v)
}

func readJSON(r *http.Request, dst interface{}) error {
	dec := json.NewDecoder(io.LimitReader(r.Body, 2<<20))
	return dec.Decode(dst)
}

func onlyMethods(w http.ResponseWriter, r *http.Request, methods ...string) bool {
	for _, m := range methods {
		if r.Method == m {
			return true
		}
	}
	w.Header().Set("Allow", strings.Join(methods, ", "))
	writeJSON(w, http.StatusMethodNotAllowed, map[string]interface{}{"success": false, "error": "不支持的请求方法"})
	return false
}

// --- Status / player ---

func (a *App) handleStatus(w http.ResponseWriter, r *http.Request) {
	if !onlyMethods(w, r, http.MethodGet) {
		return
	}
	st := a.getStatus()
	rd, rerr, _ := a.rendererSnapshot()
	writeJSON(w, http.StatusOK, statusResponse{
		PlayerStatus:  st,
		RendererFound: a.isNativeMode() || rd != nil,
		RendererError: rerr,
		Renderer:      rd,
	})
}

func (a *App) handlePlay(w http.ResponseWriter, r *http.Request) {
	if !onlyMethods(w, r, http.MethodPost) {
		return
	}
	var body struct {
		URL       string `json:"url"`
		StreamURL string `json:"stream_url"`
		Title     string `json:"title"`
		Subtitle  string `json:"subtitle"`
		Cover     string `json:"cover"`
		Type      string `json:"type"`
	}
	if err := readJSON(r, &body); err != nil {
		writeJSON(w, http.StatusBadRequest, map[string]interface{}{"success": false, "error": "请求 JSON 无效: " + err.Error()})
		return
	}
	streamURL := strings.TrimSpace(body.URL)
	if streamURL == "" {
		streamURL = strings.TrimSpace(body.StreamURL)
	}
	if streamURL == "" {
		writeJSON(w, http.StatusBadRequest, map[string]interface{}{"success": false, "error": "缺少音频地址 url"})
		return
	}

	a.mu.Lock()
	a.status.Playing = false
	a.status.Type = body.Type
	a.status.Title = body.Title
	a.status.SubTitle = body.Subtitle
	a.status.Cover = body.Cover
	a.status.StreamURL = streamURL
	a.status.RendererState = "CONNECTING"
	a.status.Error = ""
	a.status.UpdatedAt = time.Now().Format("2006-01-02 15:04:05")
	st := a.status
	a.mu.Unlock()

	a.playInBackground(streamURL, body.Title, body.Subtitle, body.Cover, body.Type, "api-play")
	writeJSON(w, http.StatusOK, map[string]interface{}{"success": true, "status": st})
}

func (a *App) handlePause(w http.ResponseWriter, r *http.Request) {
	if !onlyMethods(w, r, http.MethodPost) {
		return
	}
	if err := a.PausePlay(); err != nil {
		writeJSON(w, http.StatusBadGateway, map[string]interface{}{"success": false, "error": err.Error()})
		return
	}
	writeJSON(w, http.StatusOK, map[string]interface{}{"success": true, "status": a.getStatus()})
}

func (a *App) handleResume(w http.ResponseWriter, r *http.Request) {
	if !onlyMethods(w, r, http.MethodPost) {
		return
	}
	if err := a.ResumePlay(); err != nil {
		writeJSON(w, http.StatusBadGateway, map[string]interface{}{"success": false, "error": err.Error()})
		return
	}
	writeJSON(w, http.StatusOK, map[string]interface{}{"success": true, "status": a.getStatus()})
}

func (a *App) handleStop(w http.ResponseWriter, r *http.Request) {
	if !onlyMethods(w, r, http.MethodPost) {
		return
	}
	a.playMu.Lock()
	defer a.playMu.Unlock()
	if err := a.StopPlay(); err != nil {
		writeJSON(w, http.StatusBadGateway, map[string]interface{}{"success": false, "error": err.Error()})
		return
	}
	writeJSON(w, http.StatusOK, map[string]interface{}{"success": true, "status": a.getStatus()})
}

func (a *App) handleVolume(w http.ResponseWriter, r *http.Request) {
	if !onlyMethods(w, r, http.MethodPost) {
		return
	}
	var body struct {
		Volume int `json:"volume"`
	}
	if err := readJSON(r, &body); err != nil {
		writeJSON(w, http.StatusBadRequest, map[string]interface{}{"success": false, "error": "请求 JSON 无效"})
		return
	}
	if err := a.SetVolume(body.Volume); err != nil {
		writeJSON(w, http.StatusBadGateway, map[string]interface{}{"success": false, "error": err.Error()})
		return
	}
	writeJSON(w, http.StatusOK, map[string]interface{}{"success": true, "volume": body.Volume})
}

func (a *App) handleSeek(w http.ResponseWriter, r *http.Request) {
	if r.Method == http.MethodGet {
		posStr := r.URL.Query().Get("position")
		if posStr == "" {
			writeJSON(w, http.StatusBadRequest, map[string]interface{}{"success": false, "error": "缺少 position 参数"})
			return
		}
		sec := parseTimeSeconds(posStr)
		if err := a.Seek(sec); err != nil {
			writeJSON(w, http.StatusBadGateway, map[string]interface{}{"success": false, "error": err.Error()})
			return
		}
		writeJSON(w, http.StatusOK, map[string]interface{}{"success": true, "position": sec})
		return
	}
	if !onlyMethods(w, r, http.MethodPost) {
		return
	}
	var body struct {
		Position int    `json:"position"`
		Target   string `json:"target"`
	}
	if err := readJSON(r, &body); err != nil {
		writeJSON(w, http.StatusBadRequest, map[string]interface{}{"success": false, "error": "请求 JSON 无效"})
		return
	}
	sec := body.Position
	if sec <= 0 && body.Target != "" {
		sec = parseTimeSeconds(body.Target)
	}
	if err := a.Seek(sec); err != nil {
		writeJSON(w, http.StatusBadGateway, map[string]interface{}{"success": false, "error": err.Error()})
		return
	}
	writeJSON(w, http.StatusOK, map[string]interface{}{"success": true, "position": sec})
}

// --- Radio ---

func (a *App) handleRadioList(w http.ResponseWriter, r *http.Request) {
	if !onlyMethods(w, r, http.MethodGet) {
		return
	}
	a.mu.RLock()
	out := append([]RadioStation(nil), a.stations...)
	a.mu.RUnlock()
	if out == nil {
		out = []RadioStation{}
	}
	writeJSON(w, http.StatusOK, out)
}

func (a *App) handleRadioAdd(w http.ResponseWriter, r *http.Request) {
	if !onlyMethods(w, r, http.MethodPost) {
		return
	}
	var body struct {
		Name     string `json:"name"`
		URL      string `json:"url"`
		Category string `json:"category"`
	}
	if err := readJSON(r, &body); err != nil {
		writeJSON(w, http.StatusBadRequest, map[string]interface{}{"success": false, "error": "请求 JSON 无效"})
		return
	}
	body.URL = strings.TrimSpace(body.URL)
	body.Name = strings.TrimSpace(body.Name)
	body.Category = strings.TrimSpace(body.Category)
	if err := validateHTTPURL(body.URL); err != nil {
		writeJSON(w, http.StatusBadRequest, map[string]interface{}{"success": false, "error": err.Error()})
		return
	}
	if body.Name == "" {
		body.Name = "自定义电台"
	}
	if body.Category == "" {
		body.Category = "自定义"
	}

	var station RadioStation
	a.mu.Lock()
	for i := range a.stations {
		if a.stations[i].URL == body.URL {
			a.stations[i].Name = body.Name
			a.stations[i].Category = body.Category
			station = a.stations[i]
			_ = a.persistStationsLocked()
			a.mu.Unlock()
			a.syncRadiosToTF()
			writeJSON(w, http.StatusOK, map[string]interface{}{"success": true, "station": station, "updated": true})
			return
		}
	}
	station = RadioStation{
		ID:       "radio_" + stableHash(body.URL, 12),
		Name:     body.Name,
		URL:      body.URL,
		Category: body.Category,
	}
	a.stations = append(a.stations, station)
	_ = a.persistStationsLocked()
	a.mu.Unlock()
	a.syncRadiosToTF()
	a.log.Infof("添加电台: %s (%s) %s", station.Name, station.Category, station.URL)
	writeJSON(w, http.StatusOK, map[string]interface{}{"success": true, "station": station, "updated": false})
}

func (a *App) handleRadioDelete(w http.ResponseWriter, r *http.Request) {
	if !onlyMethods(w, r, http.MethodPost) {
		return
	}
	var body struct {
		ID  string `json:"id"`
		URL string `json:"url"`
	}
	if err := readJSON(r, &body); err != nil {
		writeJSON(w, http.StatusBadRequest, map[string]interface{}{"success": false, "error": "请求 JSON 无效"})
		return
	}
	removed := false
	a.mu.Lock()
	out := a.stations[:0]
	for _, st := range a.stations {
		if (body.ID != "" && st.ID == body.ID) || (body.URL != "" && st.URL == body.URL) {
			removed = true
			continue
		}
		out = append(out, st)
	}
	a.stations = out
	if removed {
		_ = a.persistStationsLocked()
	}
	a.mu.Unlock()
	if !removed {
		writeJSON(w, http.StatusNotFound, map[string]interface{}{"success": false, "error": "没有找到该电台"})
		return
	}
	a.syncRadiosToTF()
	writeJSON(w, http.StatusOK, map[string]interface{}{"success": true})
}

func (a *App) handleRadioSearch(w http.ResponseWriter, r *http.Request) {
	if !onlyMethods(w, r, http.MethodGet) {
		return
	}
	q := strings.TrimSpace(r.URL.Query().Get("q"))
	if q == "" {
		writeJSON(w, http.StatusOK, []RadioStation{})
		return
	}
	ctx, cancel := context.WithTimeout(r.Context(), 25*time.Second)
	defer cancel()
	stations, err := a.SearchRadioBrowser(ctx, q)
	if err != nil {
		writeJSON(w, http.StatusBadGateway, map[string]interface{}{"success": false, "error": err.Error(), "results": []RadioStation{}})
		return
	}
	if stations == nil {
		stations = []RadioStation{}
	}
	writeJSON(w, http.StatusOK, stations)
}

// --- Podcasts ---

func (a *App) handlePodcastList(w http.ResponseWriter, r *http.Request) {
	if !onlyMethods(w, r, http.MethodGet) {
		return
	}
	if r.URL.Query().Get("full") == "1" {
		a.mu.RLock()
		out := clonePodcasts(a.podcasts)
		a.mu.RUnlock()
		writeJSON(w, http.StatusOK, out)
		return
	}
	out := a.podcastSummaries()
	if out == nil {
		out = []PodcastSummary{}
	}
	writeJSON(w, http.StatusOK, out)
}

func (a *App) handlePodcastSubscribe(w http.ResponseWriter, r *http.Request) {
	if !onlyMethods(w, r, http.MethodPost) {
		return
	}
	var body struct {
		URL string `json:"url"`
	}
	if err := readJSON(r, &body); err != nil {
		writeJSON(w, http.StatusBadRequest, map[string]interface{}{"success": false, "error": "请求 JSON 无效"})
		return
	}
	body.URL = strings.TrimSpace(body.URL)
	if err := validateHTTPURL(body.URL); err != nil {
		writeJSON(w, http.StatusBadRequest, map[string]interface{}{"success": false, "error": err.Error()})
		return
	}
	ctx, cancel := context.WithTimeout(context.Background(), 55*time.Second)
	defer cancel()
	feed, err := a.FetchPodcastEpisodes(ctx, body.URL, true)
	if err != nil {
		writeJSON(w, http.StatusBadGateway, map[string]interface{}{"success": false, "error": err.Error()})
		return
	}
	if feed.ID == "" {
		feed.ID = "pod_" + stableHash(feed.URL, 12)
	}
	a.mu.Lock()
	found := false
	for i := range a.podcasts {
		if a.podcasts[i].URL == body.URL {
			feed.ID = a.podcasts[i].ID
			if feed.ID == "" {
				feed.ID = "pod_" + stableHash(body.URL, 12)
			}
			a.podcasts[i] = *feed
			found = true
			break
		}
	}
	if !found {
		a.podcasts = append(a.podcasts, *feed)
	}
	_ = a.persistPodcastsLocked()
	a.mu.Unlock()
	a.syncPodcastsToTF()
	a.log.Infof("订阅播客: 《%s》 %s (%d 集)", feed.Title, feed.URL, len(feed.Episodes))
	writeJSON(w, http.StatusOK, map[string]interface{}{
		"success": true,
		"podcast": PodcastSummary{
			ID: feed.ID, Title: feed.Title, URL: feed.URL, Description: feed.Description,
			Cover: feed.Cover, Author: feed.Author, EpisodeCount: len(feed.Episodes), LastUpdated: feed.LastUpdated,
		},
	})
}

func (a *App) handlePodcastEpisodes(w http.ResponseWriter, r *http.Request) {
	if !onlyMethods(w, r, http.MethodGet) {
		return
	}
	feedURL := strings.TrimSpace(r.URL.Query().Get("url"))
	if feedURL == "" {
		writeJSON(w, http.StatusBadRequest, map[string]interface{}{"success": false, "error": "缺少订阅地址 url", "episodes": []PodcastItem{}})
		return
	}
	force := r.URL.Query().Get("refresh") == "1"
	ctx, cancel := context.WithTimeout(r.Context(), 50*time.Second)
	defer cancel()
	feed, err := a.FetchPodcastEpisodes(ctx, feedURL, force)
	if err != nil {
		a.log.Warnf("读取播客单集失败 %s: %v", feedURL, err)
		writeJSON(w, http.StatusBadGateway, map[string]interface{}{
			"success":  false,
			"error":    err.Error(),
			"episodes": []PodcastItem{},
		})
		return
	}
	if feed.Episodes == nil {
		feed.Episodes = []PodcastItem{}
	}
	for i := range feed.Episodes {
		feed.Episodes[i].Downloaded = a.episodeDownloaded(feed.Title, feed.Episodes[i].Title, feed.Episodes[i].AudioURL)
	}
	writeJSON(w, http.StatusOK, feed)
}

func (a *App) handlePodcastDelete(w http.ResponseWriter, r *http.Request) {
	if !onlyMethods(w, r, http.MethodPost) {
		return
	}
	var body struct {
		ID  string `json:"id"`
		URL string `json:"url"`
	}
	if err := readJSON(r, &body); err != nil {
		writeJSON(w, http.StatusBadRequest, map[string]interface{}{"success": false, "error": "请求 JSON 无效"})
		return
	}
	removed := false
	a.mu.Lock()
	out := a.podcasts[:0]
	for _, p := range a.podcasts {
		if (body.ID != "" && p.ID == body.ID) || (body.URL != "" && p.URL == body.URL) {
			removed = true
			continue
		}
		out = append(out, p)
	}
	a.podcasts = out
	if removed {
		_ = a.persistPodcastsLocked()
	}
	a.mu.Unlock()
	if !removed {
		writeJSON(w, http.StatusNotFound, map[string]interface{}{"success": false, "error": "没有找到该订阅"})
		return
	}
	a.syncPodcastsToTF()
	writeJSON(w, http.StatusOK, map[string]interface{}{"success": true})
}

func (a *App) handleDownload(w http.ResponseWriter, r *http.Request) {
	if !onlyMethods(w, r, http.MethodPost) {
		return
	}
	var body struct {
		EpisodeID    string `json:"episode_id"`
		Title        string `json:"title"`
		AudioURL     string `json:"audio_url"`
		PodcastTitle string `json:"podcast_title"`
	}
	if err := readJSON(r, &body); err != nil {
		writeJSON(w, http.StatusBadRequest, map[string]interface{}{"success": false, "error": "请求 JSON 无效"})
		return
	}
	if err := validateHTTPURL(body.AudioURL); err != nil {
		writeJSON(w, http.StatusBadRequest, map[string]interface{}{"success": false, "error": err.Error()})
		return
	}
	if body.PodcastTitle == "" {
		body.PodcastTitle = "未命名播客"
	}
	if body.Title == "" {
		body.Title = "未命名单集"
	}
	a.DownloadEpisode(body.PodcastTitle, body.Title, body.AudioURL, body.EpisodeID)
	writeJSON(w, http.StatusOK, map[string]interface{}{"success": true})
}

func (a *App) handleDownloads(w http.ResponseWriter, r *http.Request) {
	if !onlyMethods(w, r, http.MethodGet) {
		return
	}
	a.mu.RLock()
	out := make(map[string]DownloadTask, len(a.downloads))
	for k, v := range a.downloads {
		out[k] = *v
	}
	a.mu.RUnlock()
	writeJSON(w, http.StatusOK, out)
}

func (a *App) handleDownloadBatch(w http.ResponseWriter, r *http.Request) {
	if !onlyMethods(w, r, http.MethodPost) {
		return
	}
	var body struct {
		PodcastTitle string `json:"podcast_title"`
		Items        []struct {
			EpisodeID    string `json:"episode_id"`
			Title        string `json:"title"`
			AudioURL     string `json:"audio_url"`
			PodcastTitle string `json:"podcast_title"`
		} `json:"items"`
	}
	if err := readJSON(r, &body); err != nil {
		writeJSON(w, http.StatusBadRequest, map[string]interface{}{"success": false, "error": "请求 JSON 无效"})
		return
	}
	queued := 0
	for _, item := range body.Items {
		if err := validateHTTPURL(item.AudioURL); err != nil || looksLikeHLSURL(item.AudioURL) {
			continue
		}
		feedTitle := item.PodcastTitle
		if feedTitle == "" {
			feedTitle = body.PodcastTitle
		}
		if feedTitle == "" {
			feedTitle = "未命名播客"
		}
		epTitle := item.Title
		if epTitle == "" {
			epTitle = "未命名单集"
		}
		a.DownloadEpisode(feedTitle, epTitle, item.AudioURL, item.EpisodeID)
		queued++
	}
	writeJSON(w, http.StatusOK, map[string]interface{}{"success": true, "queued": queued})
}

func (a *App) handleDownloadDelete(w http.ResponseWriter, r *http.Request) {
	if !onlyMethods(w, r, http.MethodPost) {
		return
	}
	var body struct {
		PodcastTitle string `json:"podcast_title"`
		Title        string `json:"title"`
		AudioURL     string `json:"audio_url"`
		LocalPath    string `json:"local_path"`
	}
	if err := readJSON(r, &body); err != nil {
		writeJSON(w, http.StatusBadRequest, map[string]interface{}{"success": false, "error": "请求 JSON 无效"})
		return
	}
	if err := a.DeleteDownloadedEpisode(body.PodcastTitle, body.Title, body.AudioURL, body.LocalPath); err != nil {
		writeJSON(w, http.StatusBadRequest, map[string]interface{}{"success": false, "error": err.Error()})
		return
	}
	writeJSON(w, http.StatusOK, map[string]interface{}{"success": true})
}

func (a *App) handleOfflineDownloads(w http.ResponseWriter, r *http.Request) {
	if !onlyMethods(w, r, http.MethodGet) {
		return
	}
	items := a.scanDownloadedEpisodes()
	if items == nil {
		items = []DownloadedEpisode{}
	}
	writeJSON(w, http.StatusOK, map[string]interface{}{
		"items":        items,
		"count":        len(items),
		"download_dir": a.downloadDir(),
	})
}

// --- Logs / debug ---

func (a *App) handleLogs(w http.ResponseWriter, r *http.Request) {
	if !onlyMethods(w, r, http.MethodGet) {
		return
	}
	limit := 300
	if v := r.URL.Query().Get("limit"); v != "" {
		if n, err := parseInt(v); err == nil && n > 0 && n <= 2000 {
			limit = n
		}
	}
	level := r.URL.Query().Get("level")
	entries := a.log.Entries(limit, level)
	writeJSON(w, http.StatusOK, map[string]interface{}{
		"entries":    entries,
		"count":      len(entries),
		"file":       a.log.File(),
		"tf_dropped": a.log.DroppedTFLines(),
	})
}

func (a *App) handleLogsClear(w http.ResponseWriter, r *http.Request) {
	if !onlyMethods(w, r, http.MethodPost) {
		return
	}
	a.log.Clear()
	a.log.Infof("日志缓冲区已清空")
	writeJSON(w, http.StatusOK, map[string]interface{}{"success": true})
}

func (a *App) handleDebug(w http.ResponseWriter, r *http.Request) {
	if !onlyMethods(w, r, http.MethodGet) {
		return
	}
	st := a.getStatus()
	renderer, rerr, _ := a.rendererSnapshot()
	a.mu.RLock()
	stationCount := len(a.stations)
	mediaCount := len(a.media)
	downloadCount := len(a.downloads)
	lastStreamError := a.lastStreamError
	a.mu.RUnlock()

	feedCache := make(map[string]interface{})
	a.feedMu.Lock()
	for k, v := range a.feedCache {
		feedCache[k] = map[string]interface{}{
			"title":     v.feed.Title,
			"episodes":  len(v.feed.Episodes),
			"cached_at": v.at.Format("2006-01-02 15:04:05"),
		}
	}
	a.feedMu.Unlock()

	playerMode := "upnp"
	if a.isNativeMode() {
		playerMode = "native"
	}
	out := map[string]interface{}{
		"version":           appVersion,
		"go_version":        runtime.Version(),
		"player_mode":       playerMode,
		"started_at":        a.start.Format("2006-01-02 15:04:05"),
		"uptime_seconds":    int64(time.Since(a.start).Seconds()),
		"data_dir":          a.dataDir,
		"port":              a.port,
		"log_file":          a.log.File(),
		"goroutines":        runtime.NumGoroutine(),
		"status":            st,
		"renderer_found":    a.isNativeMode() || renderer != nil,
		"renderer":          renderer,
		"renderer_error":    rerr,
		"stations":          stationCount,
		"podcasts":          a.podcastSummaries(),
		"feed_cache":        feedCache,
		"media_tokens":      mediaCount,
		"downloads":         downloadCount,
		"active_streams":    atomic.LoadInt32(&a.activeStreams),
		"last_stream_error": lastStreamError,
	}
	if a.isNativeMode() {
		out["native_sock"] = a.nativeSockPath()
	}
	writeJSON(w, http.StatusOK, out)
}

func (a *App) rebuildPlaylistsSafe(reason string) {
	// 已切换为原生播放模式，避免向 FAT32 TF 卡写入占位符与播放列表
}

func (a *App) handleHealth(w http.ResponseWriter, r *http.Request) {
	writeJSON(w, http.StatusOK, map[string]interface{}{"ok": true, "version": appVersion, "uptime_seconds": int64(time.Since(a.start).Seconds())})
}

func (a *App) handleVersion(w http.ResponseWriter, r *http.Request) {
	writeJSON(w, http.StatusOK, map[string]interface{}{"name": appName, "version": appVersion, "go": runtime.Version()})
}

func parseInt(s string) (int, error) {
	var n int
	_, err := fmt.Sscanf(strings.TrimSpace(s), "%d", &n)
	return n, err
}

// --- Local cover fallback ---

func (a *App) handleCover(w http.ResponseWriter, r *http.Request) {
	a.currentCoverMu.RLock()
	data := a.currentCoverBytes
	a.currentCoverMu.RUnlock()

	if len(data) == 0 {
		a.mu.RLock()
		mediaType := a.status.Type
		a.mu.RUnlock()
		data = cachedDefaultCover(mediaType)
	}

	w.Header().Set("Content-Type", "image/jpeg")
	w.Header().Set("Cache-Control", "no-cache, no-store, must-revalidate")
	w.Header().Set("Content-Length", strconv.Itoa(len(data)))
	w.WriteHeader(http.StatusOK)
	_, _ = w.Write(data)
}

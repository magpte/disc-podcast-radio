package main

import (
	"bytes"
	"context"
	"crypto/sha1"
	"encoding/hex"
	"encoding/json"
	"errors"
	"flag"
	"fmt"
	"io"
	"net"
	"net/http"
	"os"
	"os/signal"
	"path/filepath"
	"runtime"
	"runtime/debug"
	"sort"
	"strconv"
	"strings"
	"sync"
	"sync/atomic"
	"syscall"
	"time"
)

const (
	appVersion                     = "2.1.0"
	appName                        = "DISC Podcast & Radio"
	userAgent                      = "Mozilla/5.0 (Linux; FiiO DISC) DISC-Podcast-Radio/" + appVersion
	defaultPlayDownloadLimitKBps   = 512
	maxPlayDownloadLimitKBps       = 8192
)

// errPlaySuperseded is returned when a newer play request arrived before this
// one could reach the renderer. Callers treat it as "silently dropped".
var errPlaySuperseded = errors.New("播放请求已被更新的指令取代")

// --- Data Models ---

type RadioStation struct {
	ID       string `json:"id"`
	Name     string `json:"name"`
	URL      string `json:"url"`
	Category string `json:"category"`
	Favicon  string `json:"favicon,omitempty"`
	Bitrate  int    `json:"bitrate,omitempty"`
	Codec    string `json:"codec,omitempty"`
}

type PodcastFeed struct {
	ID           string        `json:"id"`
	Title        string        `json:"title"`
	URL          string        `json:"url"`
	Description  string        `json:"description"`
	Cover        string        `json:"cover"`
	Author       string        `json:"author,omitempty"`
	Episodes     []PodcastItem `json:"episodes"`
	LastUpdated  string        `json:"last_updated"`
	ETag         string        `json:"etag,omitempty"`
	LastModified string        `json:"last_modified,omitempty"`
	RefreshedAt  int64         `json:"refreshed_at,omitempty"`
}

type PodcastSummary struct {
	ID           string `json:"id"`
	Title        string `json:"title"`
	URL          string `json:"url"`
	Description  string `json:"description"`
	Cover        string `json:"cover"`
	Author       string `json:"author,omitempty"`
	EpisodeCount int    `json:"episode_count"`
	LastUpdated  string `json:"last_updated"`
}

type PodcastItem struct {
	ID          string `json:"id"`
	Title       string `json:"title"`
	AudioURL    string `json:"audio_url"`
	PubDate     string `json:"pub_date"`
	Duration    string `json:"duration"`
	Description string `json:"description"`
	Downloaded  bool   `json:"downloaded"`
	FileSize    int64  `json:"file_size,omitempty"`
}

type PlayerStatus struct {
	Playing       bool   `json:"playing"`
	Type          string `json:"type"`
	Title         string `json:"title"`
	SubTitle      string `json:"subtitle"`
	Cover         string `json:"cover"`
	StreamURL     string `json:"stream_url"`
	ProxyURL      string `json:"proxy_url,omitempty"`
	ContentType   string `json:"content_type,omitempty"`
	Volume        int    `json:"volume"`
	UPnPPort      int    `json:"upnp_port"`
	RendererState string `json:"renderer_state,omitempty"`
	RendererURI   string `json:"renderer_uri,omitempty"`
	Position      int    `json:"position"`
	Duration      int    `json:"duration"`
	PositionStr   string `json:"position_str,omitempty"`
	DurationStr   string `json:"duration_str,omitempty"`
	Error         string `json:"error,omitempty"`
	UpdatedAt     string `json:"updated_at,omitempty"`
}

type Breakpoint struct {
	Key       string    `json:"key,omitempty"`
	StreamURL string    `json:"stream_url"`
	Title     string    `json:"title"`
	Subtitle  string    `json:"subtitle,omitempty"`
	Position  int       `json:"position"` // 秒数
	Duration  int       `json:"duration"` // 秒数
	UpdatedAt time.Time `json:"updated_at"`
}

type DownloadTask struct {
	EpisodeID  string  `json:"episode_id"`
	FeedTitle  string  `json:"feed_title,omitempty"`
	Title      string  `json:"title"`
	AudioURL   string  `json:"audio_url,omitempty"`
	Progress   float64 `json:"progress"`
	TotalBytes int64   `json:"total_bytes"`
	Written    int64   `json:"written"`
	Status     string  `json:"status"`
	Error      string  `json:"error,omitempty"`
	Path       string  `json:"path,omitempty"`
	UpdatedAt  int64   `json:"updated_at,omitempty"`
}

type MediaEntry struct {
	Token           string `json:"token"`
	Kind            string `json:"kind"`
	ID              string `json:"id"`
	URL             string `json:"url"`
	ResolvedURL     string `json:"resolved_url,omitempty"`
	LocalPath       string `json:"local_path,omitempty"`
	Title           string `json:"title"`
	Subtitle        string `json:"subtitle,omitempty"`
	Cover           string `json:"cover,omitempty"`
	Ext             string `json:"ext"`
	ContentType     string `json:"content_type,omitempty"`
	Format          string `json:"format,omitempty"`
	PlaceholderPath string `json:"placeholder_path,omitempty"`
	Created         int64  `json:"created"`
}

type cachedFeed struct {
	feed *PodcastFeed
	at   time.Time
	// Validators let the periodic refresh send a conditional GET. A 304 keeps
	// the 20-minute refresh at a few hundred bytes instead of re-downloading
	// every feed over Wi-Fi.
	etag    string
	lastMod string
}

// feedFetchCall is one in-flight subscription download shared by every caller
// that asks for the same URL while it runs.
type feedFetchCall struct {
	done chan struct{}
	feed *PodcastFeed
	err  error
}

// streamHandle identifies one proxy response for a media token. When the player
// reopens the same episode (seek, retry, next switch) the previous handler is
// cancelled so two upstream downloads cannot overlap for several seconds on a
// device with very little RAM.
type streamHandle struct {
	seq    uint64
	cancel context.CancelFunc
}

type playlistManifest struct {
	Built string   `json:"built"`
	Root  string   `json:"root"`
	Files []string `json:"files"`
}

// --- App State ---

type App struct {
	mu      sync.RWMutex
	dataDir    string
	port       int
	playerMode string
	nativeSock string
	log        *Logger

	stations  []RadioStation
	podcasts  []PodcastFeed
	downloads map[string]*DownloadTask
	status    PlayerStatus

	media map[string]*MediaEntry

	feedMu        sync.Mutex
	feedCache     map[string]cachedFeed
	xyzfmFallback map[string]bool

	// feedFetches deduplicates concurrent downloads of the same subscription;
	// feedRefreshMu serialises whole-feed refreshes.
	feedFetches   map[string]*feedFetchCall
	feedFetchMu   sync.Mutex
	feedRefreshMu sync.Mutex

	rendererMu      sync.RWMutex
	renderer        *RendererInfo
	rendererErr     string
	rendererChecked time.Time
	rendererPorts   []int
	discoverMu      sync.Mutex
	settings        appSettings

	dlQueue        chan downloadRequest
	dlQueueOnce    sync.Once
	dlActiveMu     sync.Mutex
	dlActiveID     string
	dlActiveCancel context.CancelFunc
	dlPausedIDs    map[string]bool
	dlOfflineCount atomic.Int32
	dlIndexMu      sync.RWMutex
	dlIndexReady   bool
	dlIndexByKey   map[string]string
	dlIndexFiles   map[string]DownloadedEpisode
	cmdDir         string

	placeholderSwitching int32
	placeholderLastMu    sync.Mutex
	placeholderLastPath  string
	placeholderLastAt    time.Time
	playerPIDMu          sync.Mutex
	playerPIDs           []int
	playerPIDsAt         time.Time
	memPlayerPIDMu       sync.Mutex
	memPlayerPIDs        []int
	memPlayerPIDsAt      time.Time

	playMu          sync.Mutex
	playCancel      context.CancelFunc
	playCancelMu    sync.Mutex
	playSeq         int64
	playlistMu      sync.Mutex
	playlistRoot    string
	playlistFiles   []string
	playlistsBuilt  string
	playlistLastErr string

	client         *http.Client
	insecureClient *http.Client
	soapClient     *http.Client

	lastProbe         string
	lastStreamError   string
	activeStreams     int32
	playInFlight      int32
	mediaSaveMu       sync.Mutex
	mediaDirty        atomic.Bool
	currentCoverBytes []byte
	currentCoverMu    sync.RWMutex
	coverMu           sync.Mutex
	coverSkip         map[string]time.Time
	coverInFlight     map[string]bool

	snapshotMu        sync.Mutex
	snapshotHashes    map[string]string
	playbackStateMu   sync.Mutex
	lastPlaybackState string

	streamMu      sync.Mutex
	streamSeq     uint64
	streamCancels map[string][]*streamHandle

	preopenMu       sync.Mutex
	preopened       map[string]*preopenedStream
	radioRelayMu    sync.Mutex
	radioRelay      *radioRelay
	mp3MetaMu       sync.Mutex
	mp3Meta         map[string]*mp3SeekMeta
	slicedHeadMu    sync.Mutex
	slicedHead      *mp3SlicedHead
	slicedPreopenMu sync.Mutex
	slicedPreopen   *mp3SlicedPreopen

	breakpointMu sync.RWMutex
	breakpoints  map[string]Breakpoint
	bpDirty      bool

	seekMu          sync.Mutex
	lastSeekSec     int
	lastSeekAt      time.Time
	lastFeedRefresh atomic.Int64 // unix nanos of the last completed refresh

	session playbackSession
	pcm     pcmClock

	seekCheck seekCheckState

	ctx      context.Context
	cancel   context.CancelFunc
	start    time.Time
	quitOnce sync.Once
	quitCh   chan struct{}
	dlWg     sync.WaitGroup
}

// Default radio presets. These are deliberately direct MP3 streams where
// possible: they start instantly and avoid HLS edge cases on the player.
const defaultsVersion = 3

// 1.0.0 shipped several feeds/streams that later disappeared. These URL maps
// let an upgrade replace only the old built-ins while keeping user-added
// stations and subscriptions untouched.
var legacyStationDefaults = map[string]string{
	"http://ngcdn001.cnr.cn/live/zgzs/index.m3u8":             "cnr1",
	"http://ngcdn002.cnr.cn/live/jjzs/index.m3u8":             "cnr2",
	"http://ngcdn003.cnr.cn/live/yyzs/index.m3u8":             "cnr3",
	"http://stream.live.vc.bbcmedia.co.uk/bbc_world_service":  "bbcworld",
	"https://stream.live.vc.bbcmedia.co.uk/bbc_world_service": "bbcworld",
	"http://stream.zeno.fm/f3wvbbqmdg8uv":                     "oldies",
	"https://stream.zeno.fm/f3wvbbqmdg8uv":                    "oldies",
}

var legacyPodcastURLs = map[string]bool{
	"https://feeds.fireside.fm/storyfm/rss": true,
	"https://feeds.storyfm.cn/storyfm.xml":  true,
	"https://feed.xyzfm.space/42y25528z392": true,
	"https://feed.xyzfm.space/8y7m5n04y8w9": true,
	"https://feed.xyzfm.space/6q9x5z4y1m89": true,
}

var legacyPodcastURLDefaults = map[string]string{
	"https://feeds.fireside.fm/storyfm/rss": "buhsy",
	"https://feeds.storyfm.cn/storyfm.xml":  "buhsy",
	"https://feed.xyzfm.space/42y25528z392": "leftright",
	"https://feed.xyzfm.space/8y7m5n04y8w9": "gcores",
	"https://feed.xyzfm.space/6q9x5z4y1m89": "ritan",
}

var podcastTitleAliases = map[string]string{
	"故事fm":       "buhsy",
	"不合时宜":       "buhsy",
	"机核游戏频道":     "gcores",
	"机核网 gcores": "gcores",
	"忽左忽右":       "leftright",
	"日谈公园":       "ritan",
}

type installState struct {
	Version         string `json:"version"`
	DefaultsVersion int    `json:"defaults_version"`
	UpdatedAt       string `json:"updated_at"`
}

type appSettings struct {
	RendererLocation      string `json:"renderer_location,omitempty"`
	PlayDownloadLimitKBps *int   `json:"play_download_limit_kbps,omitempty"`
}

var defaultStations = []RadioStation{
	{ID: "cnr1", Name: "中国之声 CNR-1", URL: "https://lhttp.qtfm.cn/live/15318317/64k.mp3", Category: "国家台", Bitrate: 64, Codec: "MP3"},
	{ID: "cnr2", Name: "经济之声 CNR-2", URL: "http://ngcdn002.cnr.cn/live/jjzs/index.m3u8", Category: "国家台", Codec: "HLS/AAC"},
	{ID: "cnr3", Name: "音乐之声 CNR-3", URL: "http://ngcdn003.cnr.cn/live/yyzs/index.m3u8", Category: "国家台", Codec: "HLS/AAC"},
	{ID: "gdmusic", Name: "广东音乐之声", URL: "https://lhttp.qtfm.cn/live/1260/64k.mp3", Category: "流行音乐", Bitrate: 64, Codec: "MP3"},
	{ID: "gdnews", Name: "广东新闻广播", URL: "https://lhttp.qtfm.cn/live/1254/64k.mp3", Category: "新闻资讯", Bitrate: 64, Codec: "MP3"},
	{ID: "gdprd", Name: "广东珠江经济台", URL: "https://lhttp.qtfm.cn/live/1259/64k.mp3", Category: "新闻资讯", Bitrate: 64, Codec: "MP3"},
	{ID: "bjnews", Name: "北京新闻广播", URL: "https://lhttp.qtfm.cn/live/339/64k.mp3", Category: "新闻资讯", Bitrate: 64, Codec: "MP3"},
	{ID: "shnews", Name: "上海新闻广播", URL: "http://lhttp.qingting.fm/live/270/64k.mp3", Category: "新闻资讯", Bitrate: 64, Codec: "MP3"},
	{ID: "finance1", Name: "第一财经广播", URL: "http://lhttp.qingting.fm/live/276/64k.mp3", Category: "财经", Bitrate: 64, Codec: "MP3"},
	{ID: "morning", Name: "清晨音乐台", URL: "http://lhttp.qingting.fm/live/4915/64k.mp3", Category: "轻音乐/爵士", Bitrate: 64, Codec: "MP3"},
	{ID: "oldies", Name: "怀旧金曲", URL: "http://lhttp.qingting.fm/live/4917/64k.mp3", Category: "轻音乐/爵士", Bitrate: 64, Codec: "MP3"},
	{ID: "radioparadise", Name: "Radio Paradise", URL: "https://stream.radioparadise.com/mp3-128", Category: "轻音乐/爵士", Bitrate: 128, Codec: "MP3"},
	{ID: "somafm", Name: "SomaFM Groove Salad", URL: "https://ice1.somafm.com/groovesalad-128-mp3", Category: "轻音乐/爵士", Bitrate: 128, Codec: "MP3"},
	{ID: "radio4", Name: "NPO Radio 4 古典", URL: "https://icecast.omroep.nl/radio4-bb-mp3", Category: "古典世界", Codec: "MP3"},
	{ID: "bbcworld", Name: "BBC World Service", URL: "https://stream.live.vc.bbcmedia.co.uk/bbc_world_service", Category: "国际新闻", Codec: "MP3"},
	{ID: "cri", Name: "CRI 中文环球广播", URL: "http://sk.cri.cn/hyhq.m3u8", Category: "国际新闻", Codec: "HLS/AAC"},
}

// Default podcasts use current, tested feed URLs. The previous 1.0.0 defaults
// all returned HTTP 404, which is why the episode screen crashed.
var defaultPodcasts = []PodcastFeed{
	{
		ID:          "buhsy",
		Title:       "不合时宜",
		URL:         "https://feed.xyzfm.space/ww7cqnybekty",
		Cover:       "https://image.xyzcdn.net/Fq-ccfNzhgTqQNzlG-1qA_jOow7l.png",
		Description: "以跨文化视野与敏锐触角，探讨当下青年关注的生活叙事与公共议题。",
		Author:      "若含 & 孟常 & 王磬",
	},
	{
		ID:          "gcores",
		Title:       "机核网 GCORES",
		URL:         "https://alioss.gcores.com/feeds/apple_podcast_v1.xml",
		Cover:       "https://alioss.gcores.com/download/podcast/gadio.png?v=1",
		Description: "机核 GCORES 游戏与流行文化电台节目。",
		Author:      "机核网",
	},
	{
		ID:          "leftright",
		Title:       "忽左忽右",
		URL:         "https://feed.xyzfm.space/cv4bkgpuglwp",
		Cover:       "https://image.xyzcdn.net/FrYMqb37Wg_LA8aenDJJ8SFGsjea",
		Description: "忽左忽右，沙龙与知识播客，文化、政治、商业与历史。",
		Author:      "JustPod",
	},
	{
		ID:          "ritan",
		Title:       "日谈公园",
		URL:         "https://www.ximalaya.com/album/5574153.xml",
		Cover:       "https://fdfs.xmcdn.com/group53/M08/04/7F/wKgLfFxFi1DyK_sOAAIVVH_yP2g776.jpg",
		Description: "畅聊电影、音乐、生活与八卦的知名脱口秀播客。",
		Author:      "李叔 & 小伙子",
	},
}

func NewApp(dataDir string, port int, logger *Logger) *App {
	ctx, cancel := context.WithCancel(context.Background())
	a := &App{
		dataDir:        dataDir,
		port:           port,
		log:            logger,
		downloads:      make(map[string]*DownloadTask),
		media:          make(map[string]*MediaEntry),
		feedCache:      make(map[string]cachedFeed),
		xyzfmFallback:  make(map[string]bool),
		feedFetches:    make(map[string]*feedFetchCall),
		breakpoints:    make(map[string]Breakpoint),
		coverSkip:      make(map[string]time.Time),
		coverInFlight:  make(map[string]bool),
		snapshotHashes: make(map[string]string),
		preopened:      make(map[string]*preopenedStream),
		ctx:            ctx,
		cancel:         cancel,
		start:          time.Now(),
		quitCh:         make(chan struct{}, 1),
	}
	a.status.Volume = 100
	a.client, a.insecureClient = newHTTPClients()
	a.soapClient = &http.Client{
		Timeout: 7 * time.Second,
		Transport: &http.Transport{
			DialContext:           dialIPv4First,
			MaxIdleConns:          4,
			IdleConnTimeout:       30 * time.Second,
			TLSHandshakeTimeout:   7 * time.Second,
			ResponseHeaderTimeout: 7 * time.Second,
		},
	}
	return a
}

func (a *App) Init() error {
	if err := os.MkdirAll(a.dataDir, 0755); err != nil {
		return err
	}

	// Stations
	if err := loadJSON(filepath.Join(a.dataDir, "stations.json"), &a.stations); err != nil {
		// A fresh install has no file yet; the built-in list below is the
		// normal path, not an error worth a warning on every boot.
		a.log.Debugf("读取电台列表失败，将使用内置列表: %v", err)
	}
	if len(a.stations) == 0 {
		a.stations = cloneStations(defaultStations)
		if err := a.saveStations(); err != nil {
			a.log.Errorf("保存内置电台失败: %v", err)
		}
	}
	for i := range a.stations {
		if a.stations[i].ID == "" {
			a.stations[i].ID = "radio_" + stableHash(a.stations[i].URL, 12)
		}
		if a.stations[i].Category == "" {
			a.stations[i].Category = "未分类"
		}
	}

	// Podcasts. Remember whether this is a fresh install before the defaults
	// file is created: on a fresh install a TF-card list is authoritative,
	// while on an upgrade the already-persisted online list must win.
	podcastsPath := filepath.Join(a.dataDir, "podcasts.json")
	_, podcastsStatErr := os.Stat(podcastsPath)
	firstRun := os.IsNotExist(podcastsStatErr)
	if err := loadJSON(podcastsPath, &a.podcasts); err != nil {
		a.log.Debugf("读取播客列表失败，将使用内置列表: %v", err)
	}
	if len(a.podcasts) == 0 {
		a.podcasts = clonePodcasts(defaultPodcasts)
		if err := a.savePodcasts(); err != nil {
			a.log.Errorf("保存内置播客失败: %v", err)
		}
	}
	for i := range a.podcasts {
		if a.podcasts[i].ID == "" {
			a.podcasts[i].ID = "pod_" + stableHash(a.podcasts[i].URL, 12)
		}
		if a.podcasts[i].Episodes == nil {
			a.podcasts[i].Episodes = []PodcastItem{}
		}
	}
	a.initDownloadWorker()
	a.cleanupPartFiles()
	a.seedPodcastsFromUISnapshot()
	a.syncDownloadedState()
	a.exportDownloadsText()
	a.exportDownloadStatus()

	// Seed feed validator cache (ETag/Last-Modified) from persisted podcasts
	// so cold restarts still take the fast HTTP 304 path.
	a.feedMu.Lock()
	for i := range a.podcasts {
		f := &a.podcasts[i]
		if len(f.Episodes) > 0 && (f.ETag != "" || f.LastModified != "" || f.RefreshedAt > 0) {
			var at time.Time
			if f.RefreshedAt > 0 {
				at = time.Unix(f.RefreshedAt, 0)
			}
			a.feedCache[f.URL] = cachedFeed{
				feed:    cloneFeed(f),
				at:      at,
				etag:    f.ETag,
				lastMod: f.LastModified,
			}
		}
	}
	a.feedMu.Unlock()

	// One-time replacement of dead 1.0.0 defaults. It only touches known old
	// built-in URLs, so user-added stations and feeds survive the upgrade.
	a.migrateDefaults()

	// Media token registry
	var stored []*MediaEntry
	if err := loadJSON(filepath.Join(a.dataDir, "media.json"), &stored); err == nil {
		for _, m := range stored {
			if m != nil && validToken(m.Token) {
				a.media[m.Token] = m
			}
		}
	}

	a.loadSettings()
	a.exportDownloadLimit()
	a.loadBreakpoints()
	a.log.Infof("%s %s 启动，端口 %d，数据目录 %s", appName, appVersion, a.port, a.dataDir)
	if a.isNativeMode() {
		a.log.Infof("运行模式: v2.73 原生 SDK 播放模式 (socket=%s)，媒体登记 %d 条，电台 %d 个，播客 %d 个", a.nativeSockPath(), len(a.media), len(a.stations), len(a.podcasts))
		a.setRenderer(&RendererInfo{
			FriendlyName: "SNOWSKY DISC (v2.73 原生播放)",
			ModelName:    "SNOWSKY DISC",
			Source:       "native-sdk",
			ControlURL:   "unix://" + a.nativeSockPath(),
		})
	} else {
		a.log.Infof("运行模式: 原生流媒体屏幕UI交互模式 (免TF卡占位符I/O)，媒体登记 %d 条，电台 %d 个，播客 %d 个", len(a.media), len(a.stations), len(a.podcasts))
	}

	// 异步安全清理历史版本可能残留在 TF 卡上的 .disc-placeholders 和历史 .m3u
	go a.cleanupLegacyPlaceholders()

	// 初始化 TF 卡订阅及电台文件同步 (podcasts.txt / radios.txt)
	a.initTFCardSync(firstRun)
	go a.tfCardWatcherLoop()

	if a.isNativeMode() {
		go a.nativeStatusLoop()
	} else {
		go a.discoveryLoop()
		go a.statusPollLoop()
		// 已改用流媒体屏幕UI原生点播，不再需要高频扫描fd寻找打开的静音占位符
		// go a.localPlaybackLoop()
		if os.Getenv("DISC_ENABLE_ONLINE_IPC") == "1" {
			go a.startOnlineIPC()
		}
	}
	go a.maintenanceLoop()
	go a.startupTasks()
	go a.commandListenerLoop()
	return nil
}

func (a *App) migrateDefaults() {
	statePath := filepath.Join(a.dataDir, "install.json")
	var state installState
	if err := loadJSON(statePath, &state); err == nil && state.DefaultsVersion >= defaultsVersion {
		return
	}

	stationsChanged := a.mergeDefaultStations()
	podcastsChanged := a.mergeDefaultPodcasts()
	if stationsChanged {
		if err := a.saveStations(); err != nil {
			a.log.Warnf("保存升级后的电台列表失败: %v", err)
		}
	}
	if podcastsChanged {
		if err := a.savePodcasts(); err != nil {
			a.log.Warnf("保存升级后的播客列表失败: %v", err)
		}
	}
	if stationsChanged || podcastsChanged {
		a.log.Infof("已更新内置电台/播客默认源（保留自定义订阅）")
	}

	state.Version = appVersion
	state.DefaultsVersion = defaultsVersion
	state.UpdatedAt = time.Now().Format(time.RFC3339)
	b, err := json.MarshalIndent(state, "", "  ")
	if err != nil {
		return
	}
	if err := writeFileAtomic(statePath, b, 0644); err != nil {
		a.log.Warnf("保存升级标记失败: %v", err)
	}
}

func (a *App) mergeDefaultStations() bool {
	byID := make(map[string]RadioStation, len(defaultStations))
	byURL := make(map[string]RadioStation, len(defaultStations))
	for _, def := range defaultStations {
		byID[def.ID] = def
		byURL[def.URL] = def
	}

	out := make([]RadioStation, 0, len(a.stations)+len(defaultStations))
	used := make(map[string]bool, len(defaultStations))
	changed := false
	for _, cur := range a.stations {
		key := strings.TrimSpace(cur.URL)
		def, ok := byID[cur.ID]
		if !ok {
			def, ok = byURL[key]
		}
		if !ok {
			if id, legacy := legacyStationDefaults[key]; legacy {
				def, ok = byID[id]
			}
		}
		if !ok && cur.ID == "lofi" {
			def, ok = byID["oldies"]
		}
		if !ok {
			out = append(out, cur)
			used[cur.ID] = true
			continue
		}
		if cur.ID == def.ID && key == def.URL {
			out = append(out, cur)
			used[def.ID] = true
			continue
		}
		// A built-in ID with a custom URL is a user override; keep it.
		if _, isLegacy := legacyStationDefaults[key]; cur.ID == def.ID && key != "" && key != def.URL && !isLegacy {
			out = append(out, cur)
			used[cur.ID] = true
			continue
		}
		if used[def.ID] {
			changed = true
			continue
		}
		out = append(out, def)
		used[def.ID] = true
		changed = true
	}
	for _, def := range defaultStations {
		if !used[def.ID] {
			out = append(out, def)
			used[def.ID] = true
			changed = true
		}
	}
	a.stations = out
	return changed
}

func (a *App) mergeDefaultPodcasts() bool {
	byID := make(map[string]PodcastFeed, len(defaultPodcasts))
	byURL := make(map[string]PodcastFeed, len(defaultPodcasts))
	for _, def := range defaultPodcasts {
		byID[def.ID] = def
		byURL[def.URL] = def
	}

	out := make([]PodcastFeed, 0, len(a.podcasts)+len(defaultPodcasts))
	used := make(map[string]bool, len(defaultPodcasts))
	changed := false
	for _, cur := range a.podcasts {
		key := strings.TrimSpace(cur.URL)
		def, ok := byID[cur.ID]
		if !ok {
			def, ok = byURL[key]
		}
		if !ok {
			if id, legacy := legacyPodcastURLDefaults[key]; legacy {
				def, ok = byID[id]
			}
		}
		if !ok && cur.ID == "storyfm" {
			def, ok = byID["buhsy"]
		}
		if ok {
			// Keep current feed data, but only replace a known old built-in or
			// an empty URL. A custom URL under a built-in ID is preserved.
			if cur.ID == def.ID && key == def.URL {
				out = append(out, cur)
				used[def.ID] = true
				continue
			}
			if cur.ID == def.ID && key != "" && !legacyPodcastURLs[key] {
				out = append(out, cur)
				used[cur.ID] = true
				continue
			}
			if used[def.ID] {
				changed = true
				continue
			}
			def.Episodes = []PodcastItem{}
			out = append(out, def)
			used[def.ID] = true
			changed = true
			continue
		}
		if legacyPodcastURLs[key] {
			alias := strings.ToLower(strings.TrimSpace(cur.Title))
			if id, found := podcastTitleAliases[alias]; found {
				if def, found = byID[id]; found {
					if !used[def.ID] {
						def.Episodes = []PodcastItem{}
						out = append(out, def)
						used[def.ID] = true
						changed = true
						continue
					}
					changed = true
					continue
				}
			}
		}
		out = append(out, cur)
		used[cur.ID] = true
	}
	for _, def := range defaultPodcasts {
		if !used[def.ID] {
			out = append(out, def)
			used[def.ID] = true
			changed = true
		}
	}
	a.podcasts = out
	return changed
}

func (a *App) hasNetworkIP() bool {
	for _, ip := range a.localIPv4List() {
		if ip != "127.0.0.1" && !strings.HasPrefix(ip, "127.") {
			return true
		}
	}
	return false
}

func (a *App) startupTasks() {
	// Leave a memory breadcrumb every minute; the log captured after a freeze
	// is the only evidence of how close the device was to the OOM killer.
	go a.memoryWatchLoop()

	select {
	case <-a.ctx.Done():
		return
	case <-time.After(3 * time.Second):
	}

	go a.logStartupDiagnostics()

	// 阶段一：保底填充无单集的空白订阅（如首次启动或通过 TF 卡新添加但未拉取的播客）
	for attempt := 0; attempt < 3; attempt++ {
		a.mu.RLock()
		feeds := append([]PodcastFeed(nil), a.podcasts...)
		a.mu.RUnlock()

		hasMissing := false
		for _, f := range feeds {
			if len(f.Episodes) > 0 {
				continue
			}
			hasMissing = true
			select {
			case <-a.ctx.Done():
				return
			case <-time.After(500 * time.Millisecond):
			}
			ctx, cancel := context.WithTimeout(a.ctx, 30*time.Second)
			// force=false: if the startup refresh already downloaded this feed
			// seconds ago, reuse that result instead of fetching it again.
			feed, err := a.FetchPodcastEpisodes(ctx, f.URL, false)
			cancel()
			if err != nil {
				a.log.Warnf("[Startup] 补充拉取空白播客《%s》失败: %v", f.Title, err)
				continue
			}
			a.log.Infof("[Startup] 补充拉取空白播客《%s》完成，共 %d 集", feed.Title, len(feed.Episodes))
		}
		if hasMissing {
			a.syncDownloadedState()
			a.exportEpisodesText()
			a.exportDownloadsText()
			a.exportDownloadStatus()
			a.syncPodcastsToTF()
			a.log.Infof("[Startup] 空白播客单集补充完毕，已实时导出屏幕选单与持久化快照")
		}
		if !hasMissing {
			break
		}
		select {
		case <-a.ctx.Done():
			return
		case <-time.After(10 * time.Second):
		}
	}

	// 阶段二：后台网络监控与常驻增量同步
	// 无论开机初期网络是否就绪，持续后台监测，在 Wi-Fi 建立连接后立即拉取，随后每20分钟定时增量同步
	go func() {
		for {
			if a.hasNetworkIP() {
				break
			}
			select {
			case <-a.ctx.Done():
				return
			case <-time.After(4 * time.Second):
			}
		}
		// The screen can request a refresh within the first seconds of boot, so
		// skip the "first" sync when one already happened. If a podcast is
		// playing, wait for a pause: fetching four feeds over a weak Wi-Fi link
		// while the player buffers causes audible stutter.
		for {
			if time.Since(a.lastFeedRefreshAt()) <= 2*time.Minute {
				a.log.Debugf("[StartupRefresh] 启动阶段已完成播客刷新，跳过首次更新")
				break
			}
			if !a.playbackBusy() {
				a.log.Infof("[StartupRefresh] 检测到 Wi-Fi 网络已连接，执行首次播客更新...")
				a.refreshSubscribedFeeds(false)
				break
			}
			a.log.Debugf("[StartupRefresh] 正在播放，推迟首次播客更新")
			select {
			case <-a.ctx.Done():
				return
			case <-time.After(30 * time.Second):
			}
		}

		// Tick every minute but only refresh when the 20-minute window has
		// elapsed, so a refresh deferred by playback happens shortly after the
		// pause instead of waiting for the next 20-minute slot.
		ticker := time.NewTicker(time.Minute)
		defer ticker.Stop()
		for {
			select {
			case <-a.ctx.Done():
				return
			case <-ticker.C:
				if a.hasNetworkIP() && time.Since(a.lastFeedRefreshAt()) >= 20*time.Minute {
					a.refreshSubscribedFeeds(false)
				}
			}
		}
	}()
}

// playbackBusy reports whether audio is flowing right now. A background feed
// refresh shares the same Wi-Fi link and CPU, so it waits for a pause.
func (a *App) playbackBusy() bool {
	if atomic.LoadInt32(&a.activeStreams) > 0 {
		return true
	}
	a.mu.RLock()
	playing := a.status.Playing
	a.mu.RUnlock()
	if !playing {
		return false
	}
	// mq_player can crash while status.Playing is still true; without this the
	// refresh would be deferred forever. Only an actively updated session
	// counts as busy.
	return a.session.activeWithin(time.Now(), 2*time.Minute)
}

func (a *App) lastFeedRefreshAt() time.Time {
	ns := a.lastFeedRefresh.Load()
	if ns == 0 {
		return time.Time{}
	}
	return time.Unix(0, ns)
}

// refreshSubscribedFeeds runs the incremental sync. manual=true means the user
// pressed refresh on the screen: that request must not be dropped just because
// audio is playing, and it may run sooner than the 90-second background guard.
func (a *App) refreshSubscribedFeeds(manual bool) {
	if !a.hasNetworkIP() {
		return
	}
	// A screen tap and the 20-minute ticker can fire together; a second full
	// refresh would only duplicate the same four downloads.
	if !a.feedRefreshMu.TryLock() {
		a.log.Debugf("[FeedSync] 已有刷新任务在执行，跳过本次请求")
		return
	}
	defer a.feedRefreshMu.Unlock()
	if !manual && time.Since(a.lastFeedRefreshAt()) < 90*time.Second {
		a.log.Debugf("[FeedSync] 距上次刷新不足 90 秒，跳过本次请求")
		return
	}
	if !manual && a.playbackBusy() {
		a.log.Infof("[FeedSync] 正在播放，推迟播客增量刷新")
		return
	}
	a.lastFeedRefresh.Store(time.Now().UnixNano())

	a.mu.RLock()
	feeds := append([]PodcastFeed(nil), a.podcasts...)
	a.mu.RUnlock()

	if len(feeds) == 0 {
		return
	}

	a.log.Infof("[FeedSync] 开始执行播客增量刷新（共 %d 个订阅源）...", len(feeds))
	var updatedCount, failedCount, okCount int

	for _, f := range feeds {
		if strings.HasPrefix(f.URL, "http://127.0.0.1") {
			continue
		}
		// Skip feeds already refreshed within the last 15 minutes (survives cold
		// restarts via persisted RefreshedAt), avoiding redundant HTTPS downloads
		// every time the user re-enters the Podcast menu.
		if len(f.Episodes) > 0 && f.RefreshedAt > 0 && time.Since(time.Unix(f.RefreshedAt, 0)) < 15*time.Minute {
			okCount++
			continue
		}
		// A screen redraw asks for a refresh every time the user re-enters the
		// podcast list, which in the field meant four full HTTPS downloads while
		// audio was playing (10:04:12 and 10:05:17 in the last log). If this
		// feed is already populated and its cached copy is fresh, replay the
		// cached result instead of competing with the audio for RAM and Wi-Fi.
		if manual && len(f.Episodes) > 0 && a.playbackBusy() {
			if cp, fresh := a.cachedFeedCopy(f.URL, 10*time.Minute); fresh && cp != nil {
				okCount++
				continue
			}
		}
		select {
		case <-a.ctx.Done():
			return
		case <-time.After(1000 * time.Millisecond): // 节奏控制：每个订阅间隔 1 秒
		}

		oldLen := len(f.Episodes)
		var oldTopTitle string
		if oldLen > 0 {
			oldTopTitle = f.Episodes[0].Title
		}

		ctx, cancel := context.WithTimeout(a.ctx, 25*time.Second)
		feed, err := a.FetchPodcastEpisodes(ctx, f.URL, true)
		cancel()

		if err != nil {
			failedCount++
			a.log.Warnf("[FeedSync] 播客《%s》增量刷新失败 (保留本地旧数据): %v", f.Title, err)
			continue
		}
		okCount++

		newLen := len(feed.Episodes)
		var newTopTitle string
		if newLen > 0 {
			newTopTitle = feed.Episodes[0].Title
		}

		if newLen != oldLen || newTopTitle != oldTopTitle {
			a.log.Infof("[FeedSync] 播客《%s》发现新节目更新: %s (原 %d 集 -> 现 %d 集)", feed.Title, newTopTitle, oldLen, newLen)
			updatedCount++
		} else {
			a.log.Infof("[FeedSync] 播客《%s》已是最新内容 (%d 集)", feed.Title, newLen)
		}
	}

	a.lastFeedRefresh.Store(time.Now().UnixNano())
	if updatedCount > 0 {
		a.log.Infof("[FeedSync] 播客增量更新完毕: %d 个订阅发现新节目，屏幕选单已同步更新。", updatedCount)

		// if the screen is currently showing a podcast list via IPC,
		// push fresh data immediately so the user sees up-to-date content
		if ipcMgr.app != nil {
			ipcMgr.mu.Lock()
			activeSource := ipcMgr.activeSource
			activeView := ipcMgr.activeView
			activeFeedID := ipcMgr.activeFeedID
			ipcMgr.mu.Unlock()

			switch {
			case activeSource == "podcast" && activeView == "feeds":
				go ipcMgr.handlePodcastAccount("refresh")
			case activeSource == "podcast" && activeView == "episodes" && activeFeedID != "":
				go ipcMgr.handlePodcastTracks("refresh", activeFeedID)
			}
		}
	} else if failedCount > 0 && okCount == 0 {
		// The old message claimed everything was up to date even when every
		// download had failed, which hid the expired-certificate problem in the
		// field log (2033 clock).
		a.log.Warnf("[FeedSync] 播客增量刷新结束: %d 个订阅全部失败，屏幕继续使用本地已有单集", failedCount)
	} else {
		a.log.Infof("[FeedSync] 播客增量更新完毕: %d 个订阅已是最新状态，%d 个失败。", okCount, failedCount)
	}

	// The XML parse can add several MB of transient heap on a 64 MB device.
	// Give it back immediately when no audio is flowing; during playback the
	// normal GC schedule is less disruptive than a forced collection.
	if !a.playbackBusy() {
		debug.FreeOSMemory()
		a.log.Debugf("[Mem] 刷新后回收: %s", a.memorySummary())
	}
}

func (a *App) seedPodcastsFromUISnapshot() {
	candidates := []string{
		filepath.Join(a.uiCmdDir(), "episodes.txt"),
	}
	if a.dataDir != "" {
		candidates = append([]string{filepath.Join(a.dataDir, "episodes.txt")}, candidates...)
	}
	parsedByTitle := make(map[string][]PodcastItem)
	parsedByID := make(map[string][]PodcastItem)
	for _, p := range candidates {
		data, err := os.ReadFile(p)
		if err != nil || len(data) == 0 {
			continue
		}
		var curTitle string
		for _, raw := range strings.Split(string(data), "\n") {
			line := strings.TrimSpace(raw)
			if line == "" {
				continue
			}
			if strings.HasPrefix(line, "[") && strings.HasSuffix(line, "]") {
				curTitle = strings.TrimSpace(line[1 : len(line)-1])
				continue
			}
			if curTitle == "" {
				continue
			}
			parts := strings.Split(line, " | ")
			if len(parts) < 2 {
				continue
			}
			epTitle := strings.TrimSpace(parts[0])
			epURL := strings.TrimSpace(parts[1])
			if epTitle == "" || epURL == "" {
				continue
			}
			item := PodcastItem{
				ID:       "ep_" + stableHash(epURL, 16),
				Title:    epTitle,
				AudioURL: epURL,
			}
			// Merge across all snapshot files so an older 2-feed NAND snapshot still picks up missing feeds from runtime snapshots.
			parsedByTitle[curTitle] = append(parsedByTitle[curTitle], item)
			if aliasID, ok := podcastTitleAliases[strings.ToLower(curTitle)]; ok {
				parsedByID[aliasID] = append(parsedByID[aliasID], item)
			}
		}
	}
	if len(parsedByTitle) == 0 {
		return
	}
	a.mu.Lock()
	seeded := 0
	for i := range a.podcasts {
		if len(a.podcasts[i].Episodes) > 0 {
			continue
		}
		items := parsedByTitle[strings.TrimSpace(a.podcasts[i].Title)]
		if len(items) == 0 && a.podcasts[i].ID != "" {
			items = parsedByID[a.podcasts[i].ID]
		}
		if len(items) == 0 {
			if aliasID, ok := podcastTitleAliases[strings.ToLower(strings.TrimSpace(a.podcasts[i].Title))]; ok {
				items = parsedByID[aliasID]
			}
		}
		if len(items) > 0 {
			a.podcasts[i].Episodes = append([]PodcastItem(nil), items...)
			seeded++
		}
	}
	a.mu.Unlock()
	if seeded > 0 && a.log != nil {
		a.log.Infof("[Startup] 已从本地选单快照兜底恢复 %d 个订阅的缓存单集", seeded)
	}
}

func (a *App) uiCmdDir() string {
	if a.cmdDir != "" {
		return a.cmdDir
	}
	return "/tmp/disc-podcast-radio"
}

func (a *App) RequestQuit() {
	a.quitOnce.Do(func() {
		if a.quitCh != nil {
			close(a.quitCh)
		}
	})
}

func (a *App) commandListenerLoop() {
	cmdDir := a.uiCmdDir()
	cmdFile := filepath.Join(cmdDir, "play_cmd")
	seekFile := filepath.Join(cmdDir, "seek_cmd")
	dlCmdFile := filepath.Join(cmdDir, "download_cmd")
	quitFile := filepath.Join(cmdDir, "quit_cmd")
	_ = os.MkdirAll(cmdDir, 0755)

	checkQuit := func() bool {
		if _, qerr := os.Stat(quitFile); qerr == nil {
			_ = os.Remove(quitFile)
			_ = os.Remove(filepath.Join(cmdDir, "launch_requested"))
			_ = os.Remove(filepath.Join(cmdDir, "ready"))
			if a.log != nil {
				a.log.Infof("[ScreenUI] 收到退出菜单关闭指令，正在保存断点并安全退出…")
			}
			a.RequestQuit()
			return true
		}
		return false
	}
	if checkQuit() {
		return
	}

	// 250ms keeps tap latency imperceptible while cutting the stat() rate by
	// 40% versus the old 150ms loop. A partially written command is still
	// retried (maxParseRetries * 250ms = 2s) before it is dropped.
	tickInterval := 250 * time.Millisecond
	if a.isNativeMode() {
		tickInterval = 100 * time.Millisecond
	}
	ticker := time.NewTicker(tickInterval)
	defer ticker.Stop()

	// The UI signals every tap by writing this file, including a second tap on
	// the same episode, so there is deliberately no "same content twice" filter
	// here: the file itself is the event. A partially written command is retried
	// for a few ticks before it is dropped.
	const maxParseRetries = 8
	retries := 0
	dlRetries := 0

	for {
		select {
		case <-a.ctx.Done():
			return
		case <-ticker.C:
			if checkQuit() {
				return
			}
			// 检查屏幕 UI 触发的主动刷新播客单集指令
			refreshFile := filepath.Join(cmdDir, "refresh_requested")
			if _, rerr := os.Stat(refreshFile); rerr == nil {
				_ = os.Remove(refreshFile)
				a.log.Infof("[ScreenUI] 收到屏幕主动刷新请求")
				if a.hasNetworkIP() && time.Since(a.lastFeedRefreshAt()) > 30*time.Second {
					// manual=true: a user request still runs while audio plays.
					go a.refreshSubscribedFeeds(true)
				}
			}

			// 检查屏幕 UI 触发的单集下载/批量下载/删除指令
			if dlData, derr := os.ReadFile(dlCmdFile); derr == nil && len(dlData) > 0 {
				rawText := string(dlData)
				if !strings.HasSuffix(rawText, "\n") && dlRetries < maxParseRetries {
					dlRetries++
				} else {
					dlRetries = 0
					_ = os.Remove(dlCmdFile)
					a.processDownloadCommands(rawText)
				}
			} else {
				dlRetries = 0
			}

			// 优先检查屏幕 UI 点击跳转进度指令
			if seekData, serr := os.ReadFile(seekFile); serr == nil && len(seekData) > 0 {
				_ = os.Remove(seekFile)
				seekText := strings.TrimSpace(string(seekData))
				if seekText != "" {
					sec := parseTimeSeconds(seekText)
					if sec >= 0 {
						a.log.Infof("[ScreenUI] 收到进度跳转指令: %s (%d 秒)", seekText, sec)
						go func(targetSec int) {
							if err := a.Seek(targetSec); err != nil {
								a.log.Warnf("[ScreenUI] 执行跳转失败: %v", err)
							}
						}(sec)
					}
				}
			}

			data, err := os.ReadFile(cmdFile)
			if err != nil || len(data) == 0 {
				retries = 0
				continue
			}
			text := strings.TrimSpace(string(data))
			if text == "" {
				continue
			}
			parts := strings.Split(text, "\t")
			if len(parts) < 3 {
				retries++
				if retries < maxParseRetries {
					continue
				}
				a.log.Warnf("[ScreenUI] 播放指令格式无效，已丢弃: %q", text)
				_ = os.Remove(cmdFile)
				retries = 0
				continue
			}
			retries = 0
			if err := os.Remove(cmdFile); err != nil && !os.IsNotExist(err) {
				a.log.Debugf("[ScreenUI] 删除播放指令文件失败: %v", err)
			}

			playType := parts[0]
			title := parts[1]
			url := parts[2]
			artist := ""
			if len(parts) >= 4 {
				artist = parts[3]
			}
			if artist == "" {
				if playType == "podcast" {
					artist = "播客"
				} else {
					artist = "网络电台"
				}
			}
			cover := a.findCoverForPlay(playType, title, artist, url)
			a.log.Infof("[ScreenUI] 收到屏幕播放指令: type=%s title=%s artist=%s url=%s cover=%s", playType, title, artist, url, cover)

			ctx, cancel, gen := a.beginPlay(25 * time.Second)
			go func(ctx context.Context, gen int64, pType, pTitle, pArtist, pURL, pCover string, cancel context.CancelFunc) {
				defer cancel()
				err := a.playNow(ctx, gen, pURL, pTitle, pArtist, pCover, pType)
				if err == nil {
					return
				}
				if errors.Is(err, errPlaySuperseded) {
					a.log.Infof("[ScreenUI] 播放已由后续新指令取消: %s", pTitle)
					return
				}
				if ctx.Err() == nil {
					a.log.Errorf("[ScreenUI] 播放失败: %v", err)
				} else {
					a.log.Infof("[ScreenUI] 播放已由后续新指令取消: %s", pTitle)
				}
			}(ctx, gen, playType, title, artist, url, cover, cancel)
		}
	}
}

// beginPlay registers a new playback generation. Any in-flight playback is
// cancelled and the returned context is cancelled as soon as a newer request
// arrives, so a slow discovery cannot keep running after the user moved on.
func (a *App) beginPlay(timeout time.Duration) (context.Context, context.CancelFunc, int64) {
	a.playCancelMu.Lock()
	if a.playCancel != nil {
		a.playCancel()
	}
	ctx, cancel := context.WithTimeout(a.ctx, timeout)
	a.playSeq++
	gen := a.playSeq
	a.playCancel = cancel
	a.playCancelMu.Unlock()
	return ctx, cancel, gen
}

func (a *App) playIsCurrent(gen int64) bool {
	a.playCancelMu.Lock()
	defer a.playCancelMu.Unlock()
	return a.playSeq == gen
}

func (a *App) currentPlayGen() int64 {
	a.playCancelMu.Lock()
	defer a.playCancelMu.Unlock()
	return a.playSeq
}

// playNow serialises PlayStream behind playMu and drops the request when a
// newer command superseded it while it was queued.
func (a *App) playNow(ctx context.Context, gen int64, streamURL, title, subtitle, cover, mediaType string) error {
	a.playMu.Lock()
	defer a.playMu.Unlock()
	if !a.playIsCurrent(gen) {
		return errPlaySuperseded
	}
	if err := ctx.Err(); err != nil {
		return errPlaySuperseded
	}
	atomic.StoreInt32(&a.playInFlight, 1)
	defer atomic.StoreInt32(&a.playInFlight, 0)
	return a.PlayStream(ctx, streamURL, title, subtitle, cover, mediaType)
}

// playInBackground starts a playback request that participates in the same
// cancel/preempt chain as screen taps and HTTP calls, so two callers can never
// mutate renderer state at the same time.
func (a *App) playInBackground(streamURL, title, subtitle, cover, mediaType, tag string) {
	ctx, cancel, gen := a.beginPlay(30 * time.Second)
	go func() {
		defer cancel()
		err := a.playNow(ctx, gen, streamURL, title, subtitle, cover, mediaType)
		switch {
		case err == nil:
		case errors.Is(err, errPlaySuperseded):
			a.log.Infof("[%s] 播放已由更新的指令取代: %s", tag, title)
		default:
			a.log.Errorf("[%s] 播放失败: %s (%v)", tag, title, err)
		}
	}()
}

func (a *App) findCoverForPlay(playType, title, artist, streamURL string) string {
	a.mu.RLock()
	defer a.mu.RUnlock()

	if playType == "podcast" {
		lowerArtist := strings.ToLower(strings.TrimSpace(artist))
		for _, p := range a.podcasts {
			if strings.EqualFold(p.Title, artist) || strings.EqualFold(p.ID, artist) {
				if p.Cover != "" {
					return p.Cover
				}
			}
		}
		if id, ok := podcastTitleAliases[lowerArtist]; ok {
			for _, p := range a.podcasts {
				if p.ID == id && p.Cover != "" {
					return p.Cover
				}
			}
		}
		for _, p := range a.podcasts {
			if strings.Contains(strings.ToLower(p.Title), lowerArtist) || strings.Contains(lowerArtist, strings.ToLower(p.Title)) {
				if p.Cover != "" {
					return p.Cover
				}
			}
		}
		for _, p := range defaultPodcasts {
			if strings.Contains(strings.ToLower(p.Title), lowerArtist) || strings.Contains(lowerArtist, strings.ToLower(p.Title)) {
				if p.Cover != "" {
					return p.Cover
				}
			}
		}
	} else {
		for _, s := range a.stations {
			if strings.EqualFold(s.Name, title) || s.URL == streamURL {
				if s.Favicon != "" {
					return s.Favicon
				}
			}
		}
	}
	return ""
}

func (a *App) processDownloadCommands(rawText string) int {
	handled := 0
	for _, line := range strings.Split(rawText, "\n") {
		line = strings.TrimSpace(strings.TrimSuffix(line, "\r"))
		if line == "" {
			continue
		}
		parts := strings.Split(line, "\t")
		op := strings.ToLower(strings.TrimSpace(parts[0]))
		switch op {
		case "dl":
			if len(parts) < 4 {
				if a.log != nil {
					a.log.Warnf("[ScreenUI] 下载指令格式无效，已忽略: %q", line)
				}
				continue
			}
			feedTitle := strings.TrimSpace(parts[1])
			epTitle := strings.TrimSpace(parts[2])
			audioURL := strings.TrimSpace(parts[3])
			if feedTitle == "" {
				feedTitle = "未命名播客"
			}
			if epTitle == "" {
				epTitle = "未命名单集"
			}
			if a.log != nil {
				a.log.Infof("[ScreenUI] 收到下载指令: feed=%s title=%s", feedTitle, epTitle)
			}
			a.DownloadEpisode(feedTitle, epTitle, audioURL, "")
			handled++
		case "del":
			if len(parts) < 3 {
				if a.log != nil {
					a.log.Warnf("[ScreenUI] 删除指令格式无效，已忽略: %q", line)
				}
				continue
			}
			feedTitle := strings.TrimSpace(parts[1])
			epTitle := strings.TrimSpace(parts[2])
			audioURL := ""
			localPath := ""
			if len(parts) >= 4 {
				audioURL = strings.TrimSpace(parts[3])
			}
			if len(parts) >= 5 {
				localPath = strings.TrimSpace(parts[4])
			}
			if a.log != nil {
				a.log.Infof("[ScreenUI] 收到删除离线单集指令: feed=%s title=%s path=%s", feedTitle, epTitle, localPath)
			}
			if err := a.DeleteDownloadedEpisode(feedTitle, epTitle, audioURL, localPath); err != nil {
				if a.log != nil {
					a.log.Warnf("[ScreenUI] 删除离线单集失败: %v", err)
				}
			} else {
				handled++
			}
		case "pause":
			if len(parts) < 3 {
				if a.log != nil {
					a.log.Warnf("[ScreenUI] 暂停下载指令格式无效，已忽略: %q", line)
				}
				continue
			}
			feedTitle := strings.TrimSpace(parts[1])
			epTitle := strings.TrimSpace(parts[2])
			if a.log != nil {
				a.log.Infof("[ScreenUI] 收到暂停下载指令: feed=%s title=%s", feedTitle, epTitle)
			}
			a.PauseDownloadTask(feedTitle, epTitle)
			handled++
		case "resume":
			if len(parts) < 3 {
				if a.log != nil {
					a.log.Warnf("[ScreenUI] 继续下载指令格式无效，已忽略: %q", line)
				}
				continue
			}
			feedTitle := strings.TrimSpace(parts[1])
			epTitle := strings.TrimSpace(parts[2])
			if a.log != nil {
				a.log.Infof("[ScreenUI] 收到继续下载指令: feed=%s title=%s", feedTitle, epTitle)
			}
			a.ResumeDownloadTask(feedTitle, epTitle)
			handled++
		case "pauseall":
			if a.log != nil {
				a.log.Infof("[ScreenUI] 收到全部暂停下载指令")
			}
			a.PauseAllDownloads()
			handled++
		case "setlimit":
			if len(parts) < 2 {
				if a.log != nil {
					a.log.Warnf("[ScreenUI] 限速指令格式无效，已忽略: %q", line)
				}
				continue
			}
			kbps, perr := strconv.Atoi(strings.TrimSpace(parts[1]))
			if perr != nil {
				if a.log != nil {
					a.log.Warnf("[ScreenUI] 限速数值无效，已忽略: %q", line)
				}
				continue
			}
			if err := a.setPlayDownloadLimitKBps(kbps); err != nil && a.log != nil {
				a.log.Warnf("[Settings] 保存播放时下载限速失败: %v", err)
			}
			handled++
		case "rmtask":
			if len(parts) < 3 {
				if a.log != nil {
					a.log.Warnf("[ScreenUI] 删除下载任务指令格式无效，已忽略: %q", line)
				}
				continue
			}
			feedTitle := strings.TrimSpace(parts[1])
			epTitle := strings.TrimSpace(parts[2])
			if a.log != nil {
				a.log.Infof("[ScreenUI] 收到删除下载任务指令: feed=%s title=%s", feedTitle, epTitle)
			}
			a.DeleteDownloadTask(feedTitle, epTitle)
			handled++
		default:
			if a.log != nil {
				a.log.Warnf("[ScreenUI] 未知下载指令 %q", line)
			}
		}
	}
	return handled
}

func (a *App) exportEpisodesText() {
	cmdDir := a.uiCmdDir()
	_ = os.MkdirAll(cmdDir, 0755)
	txtFile := filepath.Join(cmdDir, "episodes.txt")

	a.mu.RLock()
	podcasts := append([]PodcastFeed(nil), a.podcasts...)
	a.mu.RUnlock()

	var sb strings.Builder
	for _, f := range podcasts {
		feedTitle := strings.TrimSpace(f.Title)
		if feedTitle == "" {
			continue
		}
		// Build the feed block first: a feed whose refresh failed has no
		// episodes and must not replace the list the screen already has.
		var block strings.Builder
		for i, ep := range f.Episodes {
			if i >= maxPodcastEpisodes {
				break
			}
			cleanTitle := strings.ReplaceAll(ep.Title, "|", "-")
			cleanTitle = strings.ReplaceAll(cleanTitle, "\t", " ")
			cleanTitle = strings.ReplaceAll(cleanTitle, "\n", " ")
			cleanTitle = strings.TrimSpace(cleanTitle)
			cleanURL := strings.TrimSpace(ep.AudioURL)
			if cleanTitle != "" && cleanURL != "" {
				dlFlag := 0
				if ep.Downloaded || a.episodeDownloaded(feedTitle, ep.Title, ep.AudioURL) {
					dlFlag = 1
				}
				block.WriteString(fmt.Sprintf("%s | %s | %d\n", cleanTitle, cleanURL, dlFlag))
			}
		}
		if block.Len() == 0 {
			continue
		}
		sb.WriteString(fmt.Sprintf("[%s]\n", feedTitle))
		sb.WriteString(block.String())
	}

	if sb.Len() == 0 {
		// Nothing fetched yet (first boot after a wipe, or every feed failed).
		// Writing an empty file would erase the NAND snapshot the guard module
		// restores at boot, dropping the screen back to the built-in demo list.
		if a.log != nil {
			a.log.Debugf("[ScreenUI] 暂无可导出单集，保留屏幕现有选单")
		}
		return
	}

	_ = os.WriteFile(txtFile+".next", []byte(sb.String()), 0644)
	_ = os.Rename(txtFile+".next", txtFile)
	a.persistUIMenuSnapshot("episodes.txt", []byte(sb.String()))
}

func (a *App) exportDownloadsText() {
	cmdDir := a.uiCmdDir()
	_ = os.MkdirAll(cmdDir, 0755)
	txtFile := filepath.Join(cmdDir, "downloads.txt")

	items := a.scanDownloadedEpisodes()
	a.dlOfflineCount.Store(int32(len(items)))
	var sb strings.Builder
	for _, item := range items {
		title := cleanPipeField(item.Title)
		feed := cleanPipeField(item.FeedTitle)
		playTarget := strings.TrimSpace(item.AudioURL)
		if playTarget == "" {
			playTarget = item.LocalPath
		}
		sizeStr := fmt.Sprintf("%.1fMB", float64(item.FileSize)/(1024*1024))
		sb.WriteString(fmt.Sprintf("%s | %s | %s | %s | %s\n",
			title, feed, playTarget, item.LocalPath, sizeStr))
	}

	data := []byte(sb.String())
	_ = os.WriteFile(txtFile+".next", data, 0644)
	_ = os.Rename(txtFile+".next", txtFile)
	a.persistUIMenuSnapshot("downloads.txt", data)
}

// persistUIMenuSnapshot stores a copy of a screen-UI text menu on NAND.
//
// /tmp is a tmpfs: every reboot wipes /tmp/disc-podcast-radio/episodes.txt and
// radios.txt. Until the on-demand daemon writes them again, module-ui.so falls
// back to the demo list compiled into it (忽左忽右 505-510, 客栈里的武林…),
// which users see as "the old list came back after a reboot". The guard module
// copies this snapshot back into /tmp at boot, before the first menu render.
func (a *App) persistUIMenuSnapshot(name string, data []byte) {
	if a.dataDir == "" {
		return
	}
	h := stableHash(string(data), 16)
	a.snapshotMu.Lock()
	if a.snapshotHashes == nil {
		a.snapshotHashes = make(map[string]string)
	}
	if a.snapshotHashes[name] == h {
		a.snapshotMu.Unlock()
		return
	}
	a.snapshotMu.Unlock()

	dst := filepath.Join(a.dataDir, name)
	if existing, err := os.ReadFile(dst); err == nil && bytes.Equal(existing, data) {
		a.snapshotMu.Lock()
		a.snapshotHashes[name] = h
		a.snapshotMu.Unlock()
		return
	}

	if err := writeFileAtomic(dst, data, 0644); err != nil {
		if a.log != nil {
			a.log.Warnf("保存屏幕选单快照 %s 失败: %v", name, err)
		}
		return
	}
	a.snapshotMu.Lock()
	a.snapshotHashes[name] = h
	a.snapshotMu.Unlock()
}

// shutdownRuntime saves breakpoints synchronously, stops active playback and
// downloads, cleans up unfinished .part files, and removes transient IPC files.
// Safe to invoke repeatedly; Close() also closes the logger afterwards.
func (a *App) shutdownRuntime() {
	cmdDir := a.uiCmdDir()
	_ = os.Remove(filepath.Join(cmdDir, "launch_requested"))
	_ = os.Remove(filepath.Join(cmdDir, "ready"))
	_ = os.Remove(filepath.Join(cmdDir, "quit_cmd"))

	a.captureCurrentBreakpointSync("shutdown")
	wasPlaying := a.session.snapshot().Active || a.getStatus().Playing
	r := a.currentRenderer()
	a.session.stop()
	a.pcm.reset(0)

	a.mu.Lock()
	a.status.Playing = false
	a.status.Error = ""
	a.status.RendererState = "STOPPED"
	a.status.UpdatedAt = time.Now().Format("2006-01-02 15:04:05")
	a.mu.Unlock()
	if !a.isNativeMode() {
		_ = os.Remove("/tmp/disc-online-music/active")
	}

	if wasPlaying {
		if a.isNativeMode() {
			if _, err := os.Stat(a.nativeSockPath()); err == nil {
				stopCtx, stopCancel := context.WithTimeout(context.Background(), 400*time.Millisecond)
				_ = a.nativeStop(stopCtx)
				stopCancel()
			}
		} else if r != nil {
			stopCtx, stopCancel := context.WithTimeout(context.Background(), 1200*time.Millisecond)
			_ = a.stopRenderer(stopCtx, r)
			stopCancel()
		}
	}

	if a.cancel != nil {
		a.cancel()
	}
	a.closeAllPreopened()
	a.cancelAllActiveStreams()

	done := make(chan struct{})
	go func() {
		a.dlWg.Wait()
		close(done)
	}()
	select {
	case <-done:
	case <-time.After(800 * time.Millisecond):
	}

	a.mu.Lock()
	for _, t := range a.downloads {
		if t.Status == "downloading" || t.Status == "queued" {
			t.Status = "cancelled"
			t.Error = "退出菜单已取消"
			t.UpdatedAt = time.Now().Unix()
		}
	}
	a.mu.Unlock()
	a.cleanupPartFiles()

	_ = a.saveMedia()
	_ = a.saveBreakpoints()
	_ = os.Remove(filepath.Join(cmdDir, "playback_state"))
	_ = os.Remove(filepath.Join(cmdDir, "download_status"))
	a.playbackStateMu.Lock()
	a.lastPlaybackState = ""
	a.playbackStateMu.Unlock()
}

func (a *App) Close() {
	a.shutdownRuntime()
	if a.log != nil {
		a.log.Close()
	}
}

// --- Persistence ---

func (a *App) loadSettings() {
	var s appSettings
	if err := loadJSON(filepath.Join(a.dataDir, "settings.json"), &s); err != nil {
		if !os.IsNotExist(err) {
			a.log.Warnf("读取设置失败，将使用自动发现: %v", err)
		}
		return
	}
	s.RendererLocation = strings.TrimSpace(s.RendererLocation)
	a.mu.Lock()
	a.settings = s
	a.mu.Unlock()
	if s.RendererLocation != "" {
		a.log.Infof("已加载手动播放器地址: %s", s.RendererLocation)
	}
}

func (a *App) saveSettings() error {
	a.mu.RLock()
	s := a.settings
	a.mu.RUnlock()
	b, err := json.MarshalIndent(s, "", "  ")
	if err != nil {
		return err
	}
	return writeFileAtomic(filepath.Join(a.dataDir, "settings.json"), b, 0644)
}

func (a *App) rendererOverride() string {
	a.mu.RLock()
	defer a.mu.RUnlock()
	return strings.TrimSpace(a.settings.RendererLocation)
}

func (a *App) setRendererOverride(location string) error {
	location = strings.TrimSpace(location)
	a.mu.Lock()
	a.settings.RendererLocation = location
	b, err := json.MarshalIndent(a.settings, "", "  ")
	a.mu.Unlock()
	if err != nil {
		return err
	}
	return writeFileAtomic(filepath.Join(a.dataDir, "settings.json"), b, 0644)
}

func (a *App) getPlayDownloadLimitKBps() int {
	a.mu.RLock()
	defer a.mu.RUnlock()
	if a.settings.PlayDownloadLimitKBps == nil {
		return defaultPlayDownloadLimitKBps
	}
	v := *a.settings.PlayDownloadLimitKBps
	if v < 0 {
		return 0
	}
	if v > maxPlayDownloadLimitKBps {
		return maxPlayDownloadLimitKBps
	}
	return v
}

func (a *App) exportDownloadLimit() {
	cmdDir := a.uiCmdDir()
	_ = os.MkdirAll(cmdDir, 0755)
	_ = writeFileAtomic(filepath.Join(cmdDir, "dl_limit"),
		[]byte(fmt.Sprintf("%d\n", a.getPlayDownloadLimitKBps())), 0644)
}

func (a *App) setPlayDownloadLimitKBps(kbps int) error {
	if kbps < 0 {
		kbps = 0
	}
	if kbps > maxPlayDownloadLimitKBps {
		kbps = maxPlayDownloadLimitKBps
	}
	v := kbps
	a.mu.Lock()
	a.settings.PlayDownloadLimitKBps = &v
	a.mu.Unlock()
	err := a.saveSettings()
	a.exportDownloadLimit()
	if a.log != nil {
		if kbps == 0 {
			a.log.Infof("[Settings] 播放时下载限速已设为 不限速")
		} else {
			a.log.Infof("[Settings] 播放时下载限速已设为 %d KB/s", kbps)
		}
	}
	return err
}

func (a *App) saveStations() error {
	a.mu.RLock()
	b, err := json.MarshalIndent(a.stations, "", "  ")
	a.mu.RUnlock()
	if err != nil {
		return err
	}
	return writeFileAtomic(filepath.Join(a.dataDir, "stations.json"), b, 0644)
}

func (a *App) persistStationsLocked() error {
	b, err := json.MarshalIndent(a.stations, "", "  ")
	if err != nil {
		return err
	}
	return writeFileAtomic(filepath.Join(a.dataDir, "stations.json"), b, 0644)
}

func (a *App) savePodcasts() error {
	a.mu.RLock()
	b, err := json.MarshalIndent(a.podcasts, "", "  ")
	a.mu.RUnlock()
	if err != nil {
		return err
	}
	return writeFileAtomic(filepath.Join(a.dataDir, "podcasts.json"), b, 0644)
}

func (a *App) persistPodcastsLocked() error {
	b, err := json.MarshalIndent(a.podcasts, "", "  ")
	if err != nil {
		return err
	}
	return writeFileAtomic(filepath.Join(a.dataDir, "podcasts.json"), b, 0644)
}

func (a *App) saveMedia() error {
	if !a.mediaDirty.Swap(false) {
		return nil
	}
	a.mediaSaveMu.Lock()
	defer a.mediaSaveMu.Unlock()

	a.mu.RLock()
	list := make([]*MediaEntry, 0, len(a.media))
	for _, m := range a.media {
		list = append(list, m)
	}
	a.mu.RUnlock()
	sort.Slice(list, func(i, j int) bool { return list[i].Created > list[j].Created })
	if len(list) > 5000 {
		list = list[:5000]
	}
	b, err := json.Marshal(list)
	if err != nil {
		a.mediaDirty.Store(true)
		return err
	}
	if err := writeFileAtomic(filepath.Join(a.dataDir, "media.json"), b, 0644); err != nil {
		a.mediaDirty.Store(true)
		return err
	}
	return nil
}

func (a *App) maintenanceLoop() {
	ticker := time.NewTicker(10 * time.Minute)
	defer ticker.Stop()
	for {
		select {
		case <-a.ctx.Done():
			return
		case <-ticker.C:
			if err := a.saveMedia(); err != nil {
				a.log.Warnf("保存媒体登记失败: %v", err)
			}
			if err := a.saveBreakpoints(); err != nil {
				a.log.Warnf("保存播客断点记忆失败: %v", err)
			}
		}
	}
}

// --- Breakpoints & Playback Progress ---

func (a *App) loadBreakpoints() {
	var m map[string]Breakpoint
	path := filepath.Join(a.dataDir, "breakpoints.json")
	if err := loadJSON(path, &m); err != nil {
		if !os.IsNotExist(err) {
			a.log.Warnf("读取断点记录失败: %v", err)
		} else {
			a.log.Debugf("未找到播客断点文件，将在首次播放后创建: %s", path)
		}
		return
	}
	if m == nil {
		m = make(map[string]Breakpoint)
	}
	a.breakpointMu.Lock()
	a.breakpoints = m
	a.bpDirty = false
	a.breakpointMu.Unlock()
	a.log.Infof("已载入 %d 条播客断点记忆", len(m))
}

func (a *App) saveBreakpoints() error {
	a.breakpointMu.Lock()
	if !a.bpDirty {
		a.breakpointMu.Unlock()
		return nil
	}
	copyMap := make(map[string]Breakpoint, len(a.breakpoints))
	for k, v := range a.breakpoints {
		copyMap[k] = v
	}
	a.bpDirty = false
	a.breakpointMu.Unlock()

	b, err := json.MarshalIndent(copyMap, "", "  ")
	if err != nil {
		return err
	}
	return writeFileAtomic(filepath.Join(a.dataDir, "breakpoints.json"), b, 0644)
}

// getBreakpoint accepts optional title/subtitle hints. Old files were keyed by
// the exact stream URL; new files also carry a stable episode key and a
// canonical URL without expiring CDN signature parameters.
func (a *App) getBreakpoint(streamURL string, hints ...string) (Breakpoint, bool) {
	title, subtitle := "", ""
	if len(hints) > 0 {
		title = hints[0]
	}
	if len(hints) > 1 {
		subtitle = hints[1]
	}
	canonical := canonicalMediaKey(streamURL)
	episode := episodeBreakpointKey(title, subtitle)

	a.breakpointMu.RLock()
	defer a.breakpointMu.RUnlock()
	for _, key := range []string{streamURL, canonical, episode} {
		if key == "" {
			continue
		}
		if bp, ok := a.breakpoints[key]; ok {
			return bp, true
		}
	}
	for _, bp := range a.breakpoints {
		if canonical != "" && canonicalMediaKey(bp.StreamURL) == canonical {
			return bp, true
		}
		if episode != "" && episodeBreakpointKey(bp.Title, bp.Subtitle) == episode {
			return bp, true
		}
	}
	return Breakpoint{}, false
}

func (a *App) setBreakpoint(streamURL, title string, pos, dur int, hints ...string) {
	if streamURL == "" || pos < 5 {
		return
	}
	subtitle := ""
	if len(hints) > 0 {
		subtitle = hints[0]
	}
	key := episodeBreakpointKey(title, subtitle)
	if key == "" {
		key = canonicalMediaKey(streamURL)
	}
	if key == "" {
		return
	}
	bp := Breakpoint{
		Key:       key,
		StreamURL: streamURL,
		Title:     title,
		Subtitle:  subtitle,
		Position:  pos,
		Duration:  dur,
		UpdatedAt: time.Now(),
	}
	a.breakpointMu.Lock()
	if old, ok := a.breakpoints[key]; ok && old.Position == pos && old.Duration == dur && old.StreamURL == streamURL {
		a.breakpointMu.Unlock()
		return
	}
	a.breakpoints[key] = bp
	if canonical := canonicalMediaKey(streamURL); canonical != "" && canonical != key {
		a.breakpoints[canonical] = bp
	}
	a.bpDirty = true
	a.breakpointMu.Unlock()
}

func (a *App) clearBreakpoint(streamURL string, hints ...string) {
	title, subtitle := "", ""
	if len(hints) > 0 {
		title = hints[0]
	}
	if len(hints) > 1 {
		subtitle = hints[1]
	}
	canonical := canonicalMediaKey(streamURL)
	episode := episodeBreakpointKey(title, subtitle)

	a.breakpointMu.Lock()
	changed := false
	for key, bp := range a.breakpoints {
		if key == streamURL || key == canonical || key == episode ||
			(canonical != "" && canonicalMediaKey(bp.StreamURL) == canonical) ||
			(episode != "" && episodeBreakpointKey(bp.Title, bp.Subtitle) == episode) {
			delete(a.breakpoints, key)
			changed = true
		}
	}
	if changed {
		a.bpDirty = true
	}
	a.breakpointMu.Unlock()
}

// captureCurrentBreakpoint persists the in-memory position before a stream is
// replaced, stopped, or the process exits. Without this, switching episodes
// loses everything recorded since the last 15-second poll.
func (a *App) storeCurrentBreakpoint(reason string) bool {
	sess := a.session.snapshot()
	if !sess.Active || sess.MediaType != "podcast" || sess.StreamURL == "" {
		return false
	}
	pos := a.session.estimate(time.Now(), !sess.Paused)
	if pos < 5 {
		return false
	}
	if durationReachedEnd(pos, sess.Duration) {
		a.clearBreakpoint(sess.StreamURL, sess.Title, sess.Subtitle)
		return true
	}
	a.setBreakpoint(sess.StreamURL, sess.Title, pos, sess.Duration, sess.Subtitle)
	a.log.Infof("[Breakpoint] 保存断点 (%s): %s / %s -> %s", reason, sess.Title, sess.Subtitle, formatSeconds(pos))
	return true
}

func (a *App) captureCurrentBreakpoint(reason string) {
	if a.storeCurrentBreakpoint(reason) {
		go func() {
			if err := a.saveBreakpoints(); err != nil {
				a.log.Warnf("保存播客断点记忆失败: %v", err)
			}
		}()
	}
}

func (a *App) captureCurrentBreakpointSync(reason string) {
	if a.storeCurrentBreakpoint(reason) {
		if err := a.saveBreakpoints(); err != nil {
			a.log.Warnf("保存播客断点记忆失败: %v", err)
		}
	}
}

func parseTimeSeconds(s string) int {
	s = strings.TrimSpace(s)
	if s == "" {
		return 0
	}
	if n, err := strconv.Atoi(s); err == nil {
		return n
	}
	parts := strings.Split(s, ":")
	if len(parts) == 3 {
		h, _ := strconv.Atoi(parts[0])
		m, _ := strconv.Atoi(parts[1])
		sec, _ := strconv.Atoi(strings.Split(parts[2], ".")[0])
		return h*3600 + m*60 + sec
	}
	if len(parts) == 2 {
		m, _ := strconv.Atoi(parts[0])
		sec, _ := strconv.Atoi(strings.Split(parts[1], ".")[0])
		return m*60 + sec
	}
	return 0
}

func formatSeconds(sec int) string {
	if sec < 0 {
		sec = 0
	}
	h := sec / 3600
	m := (sec % 3600) / 60
	s := sec % 60
	return fmt.Sprintf("%02d:%02d:%02d", h, m, s)
}

// formatRendererSeekTarget formats seconds into a Target string for mq_player's UPnP Seek.
// mq_player's UPnP Seek handler parses "%d:%02d:%02d" into total_sec = (h*3600 + m*60 + s),
// and its internal seek thread (0x5e1f14) ALREADY multiplies total_sec by 1000
// (sll 5, subu, sll 2, addu, sll 3 == * 125 * 8 == * 1000) before passing milliseconds
// to AudioCodecSeek in libfiio_decoder.so.
// Therefore, standard UPnP REL_TIME "HH:MM:SS" (in seconds) must be sent!
func formatRendererSeekTarget(sec int) string {
	if sec <= 0 {
		return "00:00:00"
	}
	h := sec / 3600
	m := (sec % 3600) / 60
	s := sec % 60
	return fmt.Sprintf("%02d:%02d:%02d", h, m, s)
}

func formatDisplayTime(sec int) string {
	if sec <= 0 {
		return "00:00"
	}
	h := sec / 3600
	m := (sec % 3600) / 60
	s := sec % 60
	if h > 0 {
		return fmt.Sprintf("%02d:%02d:%02d", h, m, s)
	}
	return fmt.Sprintf("%02d:%02d", m, s)
}

func (a *App) broadcastPlaybackState(pType string, pos, dur int, playing bool) {
	posStr := formatDisplayTime(pos)
	durStr := formatDisplayTime(dur)
	if dur <= 0 {
		durStr = "--:--"
	}
	playFlag := 0
	if playing {
		playFlag = 1
	}

	line := fmt.Sprintf("%s\t%d\t%d\t%s\t%s\t%d\n", pType, pos, dur, posStr, durStr, playFlag)
	a.playbackStateMu.Lock()
	if line == a.lastPlaybackState {
		a.playbackStateMu.Unlock()
		return
	}
	a.playbackStateMu.Unlock()

	dir := a.uiCmdDir()
	_ = os.MkdirAll(dir, 0755)
	stateFile := filepath.Join(dir, "playback_state")
	tmpFile := stateFile + ".tmp"
	if err := os.WriteFile(tmpFile, []byte(line), 0644); err == nil {
		if os.Rename(tmpFile, stateFile) == nil {
			a.playbackStateMu.Lock()
			a.lastPlaybackState = line
			a.playbackStateMu.Unlock()
		}
	}
}

func (a *App) Seek(targetSeconds int) error {
	if targetSeconds < 0 {
		targetSeconds = 0
	}
	a.seekMu.Lock()
	defer a.seekMu.Unlock()

	now := time.Now()
	if a.lastSeekSec == targetSeconds && now.Sub(a.lastSeekAt) < 400*time.Millisecond {
		a.log.Debugf("[Seek] 忽略 400ms 内重复跳转目标: %d 秒", targetSeconds)
		return nil
	}
	a.lastSeekSec = targetSeconds
	a.lastSeekAt = now

	if a.isNativeMode() {
		ctx, cancel := context.WithTimeout(a.ctx, 3*time.Second)
		defer cancel()
		a.log.Infof("执行原生播放进度跳转: %s (%d 秒)", formatDisplayTime(targetSeconds), targetSeconds)
		if err := a.nativeSeek(ctx, targetSeconds); err != nil {
			return fmt.Errorf("跳转进度失败: %w", err)
		}
		a.mu.Lock()
		a.status.Position = targetSeconds
		a.status.PositionStr = formatDisplayTime(targetSeconds)
		pType := a.status.Type
		dur := a.status.Duration
		playing := a.status.Playing
		a.mu.Unlock()
		a.session.update(targetSeconds, dur, time.Now())
		a.broadcastPlaybackState(pType, targetSeconds, dur, playing)
		return nil
	}

	r := a.currentRenderer()
	if r == nil {
		ctx, cancel := context.WithTimeout(a.ctx, 4*time.Second)
		defer cancel()
		var err error
		r, err = a.ensureRenderer(ctx, 3*time.Second)
		if err != nil {
			return fmt.Errorf("播放器未就绪: %w", err)
		}
	}
	targetStr := formatRendererSeekTarget(targetSeconds)
	ctx, cancel := context.WithTimeout(a.ctx, 5*time.Second)
	defer cancel()
	a.log.Infof("执行播放进度跳转: %s (%d 秒, UPnP REL_TIME: %s) -> %s", formatDisplayTime(targetSeconds), targetSeconds, targetStr, r.ControlURL)
	// Arm the byte-offset verifier before the SOAP call: mq_player reopens the
	// proxied stream about 0.5s after a seek, and that Range start is the only
	// reliable proof of where it actually landed.
	a.seekCheck.begin(targetSeconds)
	if err := a.rendererSeek(ctx, r, targetStr); err != nil {
		a.seekCheck.cancel()
		return fmt.Errorf("跳转进度失败: %w", err)
	}
	a.pcm.setSeekTarget(targetSeconds)
	a.mu.Lock()
	a.status.Position = targetSeconds
	a.status.PositionStr = formatDisplayTime(targetSeconds)
	pType := a.status.Type
	dur := a.status.Duration
	playing := a.status.Playing
	a.mu.Unlock()
	a.session.update(targetSeconds, dur, time.Now())
	a.broadcastPlaybackState(pType, targetSeconds, dur, playing)
	go a.confirmSeek()
	return nil
}

// --- Helpers ---

var (
	tfMountMu     sync.Mutex
	tfMountCached bool
	tfMountAt     time.Time
)

func invalidateTFCardMountCache() {
	tfMountMu.Lock()
	tfMountAt = time.Time{}
	tfMountMu.Unlock()
}

func tfCardMounted() bool {
	tfMountMu.Lock()
	if !tfMountAt.IsZero() && time.Since(tfMountAt) < 2*time.Second {
		cached := tfMountCached
		tfMountMu.Unlock()
		return cached
	}
	tfMountMu.Unlock()

	mounted := false
	if b, err := os.ReadFile("/proc/mounts"); err == nil {
		for _, line := range strings.Split(string(b), "\n") {
			fields := strings.Fields(line)
			if len(fields) >= 2 && fields[1] == "/tmp/sdcard" {
				mounted = true
				break
			}
		}
	}

	tfMountMu.Lock()
	tfMountCached = mounted
	tfMountAt = time.Now()
	tfMountMu.Unlock()
	return mounted
}

func loadJSON(path string, dst interface{}) error {
	b, err := os.ReadFile(path)
	if err != nil {
		return err
	}
	if len(strings.TrimSpace(string(b))) == 0 {
		return io.EOF
	}
	return json.Unmarshal(b, dst)
}

func writeFileAtomic(path string, data []byte, mode os.FileMode) error {
	if err := os.MkdirAll(filepath.Dir(path), 0755); err != nil {
		return err
	}
	tmp := path + ".tmp"
	if err := os.WriteFile(tmp, data, mode); err != nil {
		return err
	}
	if err := os.Rename(tmp, path); err != nil {
		_ = os.Remove(tmp)
		return err
	}
	return nil
}

func stableHash(s string, n int) string {
	sum := sha1.Sum([]byte(s))
	h := hex.EncodeToString(sum[:])
	if n > len(h) {
		n = len(h)
	}
	return h[:n]
}

func validToken(s string) bool {
	if len(s) < 8 || len(s) > 32 {
		return false
	}
	for _, c := range s {
		if !((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')) {
			return false
		}
	}
	return true
}

func cloneStations(in []RadioStation) []RadioStation {
	out := make([]RadioStation, len(in))
	copy(out, in)
	return out
}

func clonePodcasts(in []PodcastFeed) []PodcastFeed {
	out := make([]PodcastFeed, len(in))
	for i := range in {
		out[i] = in[i]
		out[i].Episodes = append([]PodcastItem(nil), in[i].Episodes...)
		if out[i].Episodes == nil {
			out[i].Episodes = []PodcastItem{}
		}
	}
	return out
}

func cloneFeed(in *PodcastFeed) *PodcastFeed {
	if in == nil {
		return nil
	}
	out := *in
	out.Episodes = append([]PodcastItem(nil), in.Episodes...)
	if out.Episodes == nil {
		out.Episodes = []PodcastItem{}
	}
	return &out
}

func (a *App) podcastSummaries() []PodcastSummary {
	a.mu.RLock()
	defer a.mu.RUnlock()
	out := make([]PodcastSummary, 0, len(a.podcasts))
	for _, p := range a.podcasts {
		out = append(out, PodcastSummary{
			ID:           p.ID,
			Title:        p.Title,
			URL:          p.URL,
			Description:  p.Description,
			Cover:        p.Cover,
			Author:       p.Author,
			EpisodeCount: len(p.Episodes),
			LastUpdated:  p.LastUpdated,
		})
	}
	return out
}

func (a *App) setStatusError(msg string) {
	a.mu.Lock()
	a.status.Playing = false
	a.status.Error = msg
	a.status.RendererState = "ERROR"
	a.status.UpdatedAt = time.Now().Format("2006-01-02 15:04:05")
	a.mu.Unlock()
}

func (a *App) setLastStreamError(msg string) {
	a.mu.Lock()
	a.lastStreamError = msg
	a.mu.Unlock()
}

func (a *App) getStatus() PlayerStatus {
	a.mu.RLock()
	defer a.mu.RUnlock()
	return a.status
}

// --- HTTP server ---

type statusRecorder struct {
	http.ResponseWriter
	status int
	bytes  int64
}

func (s *statusRecorder) WriteHeader(code int) {
	if s.status == 0 {
		s.status = code
	}
	s.ResponseWriter.WriteHeader(code)
}

func (s *statusRecorder) Write(b []byte) (int, error) {
	if s.status == 0 {
		s.status = http.StatusOK
	}
	n, err := s.ResponseWriter.Write(b)
	s.bytes += int64(n)
	return n, err
}

func (s *statusRecorder) Flush() {
	if f, ok := s.ResponseWriter.(http.Flusher); ok {
		f.Flush()
	}
}

// Unwrap lets http.NewResponseController reach the real connection through
// this middleware wrapper, which the audio proxy needs to set write deadlines.
func (s *statusRecorder) Unwrap() http.ResponseWriter {
	return s.ResponseWriter
}

func (a *App) middleware(next http.Handler) http.Handler {
	return http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		start := time.Now()
		if strings.HasPrefix(r.URL.Path, "/api/") {
			w.Header().Set("Access-Control-Allow-Origin", "*")
			w.Header().Set("Access-Control-Allow-Headers", "Content-Type")
			w.Header().Set("Access-Control-Allow-Methods", "GET, POST, OPTIONS")
			if r.Method == http.MethodOptions {
				w.WriteHeader(http.StatusNoContent)
				return
			}
		}
		rec := &statusRecorder{ResponseWriter: w}
		defer func() {
			if v := recover(); v != nil {
				a.log.Errorf("HTTP panic %s %s: %v", r.Method, r.URL.Path, v)
				if rec.status == 0 {
					writeJSON(rec, http.StatusInternalServerError, map[string]interface{}{"success": false, "error": "服务器内部错误"})
				}
			}
			if !strings.HasPrefix(r.URL.Path, "/audio/") {
				a.log.Debugf("HTTP %s %s -> %d (%d bytes, %s)", r.Method, r.URL.Path, rec.status, rec.bytes, time.Since(start).Round(time.Millisecond))
			}
		}()
		next.ServeHTTP(rec, r)
	})
}

func main() {
	port := flag.Int("port", 8888, "Local loopback HTTP audio proxy port")
	dataDir := flag.String("data", "/usr/data/disc-runtime/module-data/disc-podcast-radio", "Data directory")
	playerMode := flag.String("player-mode", "upnp", "Playback backend mode: upnp or native")
	nativeSock := flag.String("native-sock", "/tmp/disc-podcast-radio/player.sock", "Unix socket path for native v2.73 player")
	showVersion := flag.Bool("version", false, "Print version and exit")
	flag.Parse()

	if *showVersion {
		fmt.Printf("%s %s (%s/%s)\n", appName, appVersion, runtime.GOOS, runtime.GOARCH)
		return
	}

	// The DISC shares ~64 MB of RAM with mq_ui and mq_player. Go's default
	// GOGC=100 lets the heap double before collecting, which is more than this
	// device can spare while audio buffers are live. A tighter target plus a
	// soft limit keeps this module from being the one that triggers the OOM
	// killer; the limit is advisory, so a large feed parse still completes.
	debug.SetGCPercent(50)
	debug.SetMemoryLimit(40 << 20)

	if err := os.MkdirAll(*dataDir, 0755); err != nil {
		fmt.Fprintf(os.Stderr, "创建数据目录失败: %v\n", err)
		os.Exit(1)
	}
	logger := NewLogger(*dataDir)
	app := NewApp(*dataDir, *port, logger)
	app.playerMode = *playerMode
	app.nativeSock = *nativeSock
	if err := app.Init(); err != nil {
		logger.Errorf("初始化失败: %v", err)
		os.Exit(1)
	}
	defer app.Close()

	readyFile := "/tmp/disc-podcast-radio/ready"
	_ = os.WriteFile(readyFile, []byte(fmt.Sprintf("%d\n", os.Getpid())), 0644)
	defer os.Remove(readyFile)

	mux := http.NewServeMux()
	app.RegisterRoutes(mux)

	server := &http.Server{
		Addr:              fmt.Sprintf("127.0.0.1:%d", *port),
		Handler:           app.middleware(mux),
		ReadHeaderTimeout: 10 * time.Second,
		ReadTimeout:       30 * time.Second,
		// Streaming responses must never be cut off by a write timeout.
		WriteTimeout: 0,
		IdleTimeout:  120 * time.Second,
	}

	errCh := make(chan error, 1)
	go func() {
		logger.Infof("%s 本地音频代理已就绪: http://127.0.0.1:%d", appName, *port)
		errCh <- server.ListenAndServe()
	}()

	sigCh := make(chan os.Signal, 1)
	signal.Notify(sigCh, syscall.SIGINT, syscall.SIGTERM)
	select {
	case sig := <-sigCh:
		logger.Infof("收到信号 %v，正在退出…", sig)
	case <-app.quitCh:
		logger.Infof("收到界面退出指令，正在关闭服务…")
	case err := <-errCh:
		if err != nil && err != http.ErrServerClosed {
			logger.Errorf("HTTP 服务失败: %v", err)
			os.Exit(1)
		}
	}
	// Cancel streams and save state BEFORE server.Shutdown so active audio proxy
	// connections do not stall HTTP server teardown for the full shutdown timeout.
	app.shutdownRuntime()
	ctx, cancel := context.WithTimeout(context.Background(), 1500*time.Millisecond)
	defer cancel()
	_ = server.Shutdown(ctx)
}

func init() {
	// Embedded Linux on FiiO DISC has IPv6 completely disabled in the kernel.
	// Force Go resolver to query over IPv4, and fallback to 223.5.5.5:53 / 119.29.29.29:53 directly
	// when local dnsmasq ([::1]:53 or 127.0.0.1:53) is not yet forwarding upstream DNS.
	net.DefaultResolver = &net.Resolver{
		PreferGo: true,
		Dial: func(ctx context.Context, network, address string) (net.Conn, error) {
			d := net.Dialer{Timeout: 4 * time.Second}
			if strings.HasPrefix(address, "[::1]") || strings.Contains(address, "::") || strings.HasPrefix(address, "127.0.0.1") {
				conn, err := d.DialContext(ctx, "udp4", "223.5.5.5:53")
				if err == nil {
					return conn, nil
				}
				conn, err = d.DialContext(ctx, "udp4", "119.29.29.29:53")
				if err == nil {
					return conn, nil
				}
				address = "127.0.0.1:53"
			}
			host, _, err := net.SplitHostPort(address)
			if err == nil {
				if ip := net.ParseIP(host); ip != nil && ip.To4() == nil {
					address = "223.5.5.5:53"
				}
			}
			return d.DialContext(ctx, "udp4", address)
		},
	}
}

// dialIPv4First strictly forces IPv4 connections on the embedded system and
// caches resolved IPv4 addresses briefly so repeated proxy/cover/feed requests
// skip redundant UDP DNS round trips over Wi-Fi.
var v4Dialer = &net.Dialer{Timeout: 4 * time.Second, KeepAlive: 30 * time.Second}

type dnsCacheEntry struct {
	ip  string
	exp time.Time
}

var (
	dnsCacheMu sync.RWMutex
	dnsCache   = make(map[string]dnsCacheEntry)
)

const (
	dnsCacheTTL        = 5 * time.Minute
	dnsCacheMaxEntries = 128
)

func lookupCachedIPv4(host string) (string, bool) {
	dnsCacheMu.RLock()
	e, ok := dnsCache[host]
	dnsCacheMu.RUnlock()
	if !ok || time.Now().After(e.exp) {
		return "", false
	}
	return e.ip, true
}

func storeCachedIPv4(host, ip string) {
	now := time.Now()
	dnsCacheMu.Lock()
	if len(dnsCache) >= dnsCacheMaxEntries {
		for k, v := range dnsCache {
			if now.After(v.exp) {
				delete(dnsCache, k)
			}
		}
		if len(dnsCache) >= dnsCacheMaxEntries {
			for k := range dnsCache {
				delete(dnsCache, k)
				break
			}
		}
	}
	dnsCache[host] = dnsCacheEntry{ip: ip, exp: now.Add(dnsCacheTTL)}
	dnsCacheMu.Unlock()
}

func deleteCachedIPv4(host string) {
	dnsCacheMu.Lock()
	delete(dnsCache, host)
	dnsCacheMu.Unlock()
}

func dialIPv4First(ctx context.Context, network, addr string) (net.Conn, error) {
	host, port, err := net.SplitHostPort(addr)
	if err != nil || host == "" || strings.EqualFold(host, "localhost") || net.ParseIP(host) != nil {
		return v4Dialer.DialContext(ctx, "tcp4", addr)
	}

	if ip, ok := lookupCachedIPv4(host); ok {
		conn, derr := v4Dialer.DialContext(ctx, "tcp4", net.JoinHostPort(ip, port))
		if derr == nil {
			return conn, nil
		}
		if ctx.Err() != nil {
			return nil, derr
		}
		deleteCachedIPv4(host)
	}

	ips, rerr := net.DefaultResolver.LookupIP(ctx, "ip4", host)
	if rerr == nil {
		for _, ip := range ips {
			if ip4 := ip.To4(); ip4 != nil {
				ipStr := ip4.String()
				storeCachedIPv4(host, ipStr)
				return v4Dialer.DialContext(ctx, "tcp4", net.JoinHostPort(ipStr, port))
			}
		}
	}
	return v4Dialer.DialContext(ctx, "tcp4", addr)
}

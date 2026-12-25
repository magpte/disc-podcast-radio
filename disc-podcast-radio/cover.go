package main

import (
	"bytes"
	"context"
	"image"
	"image/color"
	_ "image/gif"
	"image/jpeg"
	_ "image/png"
	"math"
	"net/url"
	"os"
	"path/filepath"
	"strings"
	"sync"
	"time"
)

// writeNetCoverAsync publishes the current cover for mq_ui without blocking the
// playback path. Identical artwork is skipped: the UI only needs the file to
// change, and every write is a synchronous flash commit on this device.
func (a *App) writeNetCoverAsync(data []byte) {
	if len(data) == 0 {
		return
	}
	key := stableHash(string(data), 16)
	netCoverMu.Lock()
	if key == netCoverKey {
		netCoverMu.Unlock()
		return
	}
	netCoverKey = key
	netCoverMu.Unlock()

	go func() {
		const dir = "/usr/data/fiio"
		if err := os.MkdirAll(dir, 0755); err != nil {
			return
		}
		f, err := os.CreateTemp(dir, ".net_cover-*.jpg")
		if err != nil {
			return
		}
		tmp := f.Name()
		if _, err := f.Write(data); err != nil {
			_ = f.Close()
			_ = os.Remove(tmp)
			return
		}
		_ = f.Close()
		_ = os.Chmod(tmp, 0644)
		if err := os.Rename(tmp, filepath.Join(dir, "net_cover.jpg")); err != nil {
			_ = os.Remove(tmp)
		}
	}()
}

var (
	netCoverMu  sync.Mutex
	netCoverKey string
)

// resizeImage downscales an image to fit within maxDim x maxDim while preserving aspect ratio.
func resizeImage(src image.Image, maxDim int) image.Image {
	b := src.Bounds()
	w, h := b.Dx(), b.Dy()
	if w <= maxDim && h <= maxDim {
		return src
	}
	var nw, nh int
	if w > h {
		nw = maxDim
		nh = (h * maxDim) / w
	} else {
		nh = maxDim
		nw = (w * maxDim) / h
	}
	if nw < 1 {
		nw = 1
	}
	if nh < 1 {
		nh = 1
	}
	dst := image.NewRGBA(image.Rect(0, 0, nw, nh))
	switch s := src.(type) {
	case *image.RGBA:
		for y := 0; y < nh; y++ {
			sy := b.Min.Y + (y*h)/nh
			rowOff := (sy - s.Rect.Min.Y) * s.Stride
			dstRow := y * dst.Stride
			for x := 0; x < nw; x++ {
				sx := b.Min.X + (x*w)/nw
				si := rowOff + (sx-s.Rect.Min.X)*4
				di := dstRow + x*4
				dst.Pix[di] = s.Pix[si]
				dst.Pix[di+1] = s.Pix[si+1]
				dst.Pix[di+2] = s.Pix[si+2]
				dst.Pix[di+3] = s.Pix[si+3]
			}
		}
	case *image.NRGBA:
		for y := 0; y < nh; y++ {
			sy := b.Min.Y + (y*h)/nh
			rowOff := (sy - s.Rect.Min.Y) * s.Stride
			dstRow := y * dst.Stride
			for x := 0; x < nw; x++ {
				sx := b.Min.X + (x*w)/nw
				si := rowOff + (sx-s.Rect.Min.X)*4
				di := dstRow + x*4
				a := uint16(s.Pix[si+3])
				if a == 255 {
					dst.Pix[di] = s.Pix[si]
					dst.Pix[di+1] = s.Pix[si+1]
					dst.Pix[di+2] = s.Pix[si+2]
					dst.Pix[di+3] = 255
				} else if a == 0 {
					dst.Pix[di], dst.Pix[di+1], dst.Pix[di+2], dst.Pix[di+3] = 0, 0, 0, 0
				} else {
					dst.Pix[di] = uint8((uint16(s.Pix[si]) * a) / 255)
					dst.Pix[di+1] = uint8((uint16(s.Pix[si+1]) * a) / 255)
					dst.Pix[di+2] = uint8((uint16(s.Pix[si+2]) * a) / 255)
					dst.Pix[di+3] = uint8(a)
				}
			}
		}
	case *image.YCbCr:
		for y := 0; y < nh; y++ {
			sy := b.Min.Y + (y*h)/nh
			dstRow := y * dst.Stride
			for x := 0; x < nw; x++ {
				sx := b.Min.X + (x*w)/nw
				yi := s.YOffset(sx, sy)
				ci := s.COffset(sx, sy)
				r, g, bl := color.YCbCrToRGB(s.Y[yi], s.Cb[ci], s.Cr[ci])
				di := dstRow + x*4
				dst.Pix[di] = r
				dst.Pix[di+1] = g
				dst.Pix[di+2] = bl
				dst.Pix[di+3] = 255
			}
		}
	default:
		for y := 0; y < nh; y++ {
			sy := b.Min.Y + (y*h)/nh
			for x := 0; x < nw; x++ {
				sx := b.Min.X + (x*w)/nw
				dst.Set(x, y, src.At(sx, sy))
			}
		}
	}
	return dst
}

// defaultCoverJPEG generates a stylish 320x320 vinyl disc cover art for podcast/radio.
//
// The two full-frame passes used to call math.Hypot per pixel (~200k software
// float calls) and image.RGBA.Set (~400k interface calls). On the X2000 that
// took several seconds and ran on the playback critical path (field log
// 2026-11-16: ~5.8 s between "renderer found" and the stream opening when the
// cover was not cached, versus 0.04 s with a cached cover). The loop now uses
// squared distances, writes the pixel buffer directly and limits the label
// pass to its own bounding box.
func defaultCoverJPEG(mediaType, title, subtitle string) []byte {
	const size = 320
	const cx, cy = 160, 160
	img := image.NewRGBA(image.Rect(0, 0, size, size))

	bgColor := color.RGBA{18, 19, 22, 255}
	discColor := color.RGBA{24, 26, 30, 255}
	grooveColor := color.RGBA{38, 41, 48, 255}
	grooveLight := color.RGBA{48, 52, 60, 255}

	set := func(x, y int, c color.RGBA) {
		i := img.PixOffset(x, y)
		img.Pix[i] = c.R
		img.Pix[i+1] = c.G
		img.Pix[i+2] = c.B
		img.Pix[i+3] = c.A
	}

	// Background
	for y := 0; y < size; y++ {
		for x := 0; x < size; x++ {
			set(x, y, bgColor)
		}
	}

	// Vinyl disc body: compare squared distances, take the square root only
	// for pixels that actually fall inside the disc.
	const discR2 = 154 * 154
	const rimR2 = 151 * 151
	for y := 0; y < size; y++ {
		dy := float64(y - cy)
		dy2 := dy * dy
		for x := 0; x < size; x++ {
			dx := float64(x - cx)
			r2 := dx*dx + dy2
			if r2 > discR2 {
				continue
			}
			if r2 > rimR2 {
				set(x, y, grooveLight)
				continue
			}
			grooveBand := int(math.Sqrt(r2)) % 14
			if grooveBand == 0 || grooveBand == 1 {
				set(x, y, grooveColor)
			} else {
				set(x, y, discColor)
			}
		}
	}

	// Center record label
	var labelColor, labelAccent color.RGBA
	if mediaType == "podcast" {
		labelColor = color.RGBA{14, 165, 233, 255} // Cyan/Sky blue
		labelAccent = color.RGBA{2, 132, 199, 255}
	} else {
		labelColor = color.RGBA{245, 158, 11, 255} // Amber
		labelAccent = color.RGBA{217, 119, 6, 255}
	}

	const labelR2 = 55 * 55
	const labelRingR2 = 51 * 51
	const whiteR2 = 18 * 18
	const spindleR2 = 14 * 14
	white := color.RGBA{240, 240, 240, 255}
	for y := cy - 56; y <= cy+56; y++ {
		dy := float64(y - cy)
		dy2 := dy * dy
		for x := cx - 56; x <= cx+56; x++ {
			dx := float64(x - cx)
			r2 := dx*dx + dy2
			switch {
			case r2 > labelR2:
				continue
			case r2 > labelRingR2:
				set(x, y, labelAccent)
			case r2 > whiteR2:
				set(x, y, labelColor)
			case r2 > spindleR2:
				set(x, y, white)
			default:
				set(x, y, bgColor) // spindle hole
			}
		}
	}

	var buf bytes.Buffer
	_ = jpeg.Encode(&buf, img, &jpeg.Options{Quality: 90})
	return buf.Bytes()
}

func (a *App) persistentCoverDir() string {
	if a.dataDir == "" {
		return ""
	}
	return filepath.Join(a.dataDir, "covers")
}

func (a *App) persistCoverCopy(cacheKey string, data []byte) {
	pdir := a.persistentCoverDir()
	if pdir == "" || len(data) == 0 || len(data) > 512<<10 {
		return
	}
	_ = os.MkdirAll(pdir, 0755)
	if err := writeFileAtomic(filepath.Join(pdir, cacheKey), data, 0644); err != nil && a.log != nil {
		a.log.Debugf("[Cover] 持久化封面失败 (%s): %v", cacheKey, err)
	}
}

func (a *App) cacheFeedCoverForOffline(podcastTitle string) {
	var coverURL string
	a.mu.RLock()
	for _, f := range a.podcasts {
		if strings.EqualFold(f.Title, podcastTitle) && f.Cover != "" {
			coverURL = f.Cover
			break
		}
	}
	a.mu.RUnlock()
	coverURL = strings.TrimSpace(coverURL)
	if coverURL == "" || a.dataDir == "" || !a.hasNetworkIP() {
		return
	}
	cacheKey := stableHash(coverURL, 16) + ".jpg"
	pPath := filepath.Join(a.persistentCoverDir(), cacheKey)
	if st, err := os.Stat(pPath); err == nil && st.Size() > 0 {
		return
	}
	_ = os.MkdirAll(coverCacheDir, 0755)
	cachePath := filepath.Join(coverCacheDir, cacheKey)
	if data, err := os.ReadFile(cachePath); err == nil && len(data) > 0 {
		a.persistCoverCopy(cacheKey, data)
		return
	}
	go a.asyncFetchCover(coverURL, cachePath)
}

var (
	defaultCoverMu    sync.Mutex
	defaultCoverCache = make(map[string][]byte)
)

func cachedDefaultCover(mediaType string) []byte {
	key := mediaType
	if key != "podcast" {
		key = "radio"
	}
	defaultCoverMu.Lock()
	data, ok := defaultCoverCache[key]
	defaultCoverMu.Unlock()
	if ok && len(data) > 0 {
		return data
	}
	data = defaultCoverJPEG(key, "", "")
	defaultCoverMu.Lock()
	defaultCoverCache[key] = data
	defaultCoverMu.Unlock()
	return data
}

func coverFetchCandidates(coverURL string) []string {
	u, err := url.Parse(strings.TrimSpace(coverURL))
	if err == nil && strings.EqualFold(u.Hostname(), "alioss.gcores.com") && !strings.Contains(u.RawQuery, "x-oss-process=") {
		sep := "?"
		if u.RawQuery != "" {
			sep = "&"
		}
		return []string{coverURL + sep + "x-oss-process=image/resize,m_lfit,w_360,h_360/format,jpg", coverURL}
	}
	return []string{coverURL}
}

const coverSkipTTL = 30 * time.Minute

func (a *App) isCoverSkipped(coverURL string) bool {
	a.coverMu.Lock()
	defer a.coverMu.Unlock()
	if a.coverSkip == nil {
		return false
	}
	exp, ok := a.coverSkip[coverURL]
	if !ok {
		return false
	}
	if time.Now().After(exp) {
		delete(a.coverSkip, coverURL)
		return false
	}
	return true
}

func (a *App) markCoverSkipped(coverURL string) {
	a.coverMu.Lock()
	if a.coverSkip == nil {
		a.coverSkip = make(map[string]time.Time)
	}
	a.coverSkip[coverURL] = time.Now().Add(coverSkipTTL)
	a.coverMu.Unlock()
}

func (a *App) acquireCoverFetch(coverURL string) bool {
	a.coverMu.Lock()
	defer a.coverMu.Unlock()
	if a.coverInFlight == nil {
		a.coverInFlight = make(map[string]bool)
	}
	if a.coverInFlight[coverURL] {
		return false
	}
	a.coverInFlight[coverURL] = true
	return true
}

func (a *App) releaseCoverFetch(coverURL string) {
	a.coverMu.Lock()
	delete(a.coverInFlight, coverURL)
	a.coverMu.Unlock()
}

// prepareCoverImage downloads and normalizes the cover image, or falls back to generated vinyl art.
func (a *App) prepareCoverImage(ctx context.Context, coverURL, mediaType, title, subtitle string) []byte {
	coverURL = strings.TrimSpace(coverURL)
	cacheDir := coverCacheDir
	_ = os.MkdirAll(cacheDir, 0755)

	if coverURL != "" {
		cacheKey := stableHash(coverURL, 16) + ".jpg"
		cachePath := filepath.Join(cacheDir, cacheKey)

		// Check if already cached in tmpfs
		if data, err := os.ReadFile(cachePath); err == nil && len(data) > 0 {
			a.log.Infof("[Cover] 使用本地缓存封面: %s (%d bytes)", cacheKey, len(data))
			return data
		}
		// Check persistent NAND cover store (survives reboots when offline)
		if pdir := a.persistentCoverDir(); pdir != "" {
			if data, err := os.ReadFile(filepath.Join(pdir, cacheKey)); err == nil && len(data) > 0 {
				_ = writeFileAtomic(cachePath, data, 0644)
				a.log.Infof("[Cover] 使用持久化离线封面: %s (%d bytes)", cacheKey, len(data))
				return data
			}
		}

		// Asynchronous fetch and decode to prevent blocking playback initiation
		if a.hasNetworkIP() && !a.isCoverSkipped(coverURL) {
			a.log.Infof("[Cover] 封面未命中缓存，启动后台异步抓取与缩放: %s", coverURL)
			go a.asyncFetchCover(coverURL, cachePath)
		}
	}

	return cachedDefaultCover(mediaType)
}

const coverCacheDir = "/tmp/disc-podcast-radio/covers"

// maxCoverPixels caps decoded cover artwork at 2000x2000 (16 MB RGBA). Larger
// images fall back to the generated vinyl art instead of risking an OOM.
const maxCoverPixels = 2000 * 2000

func (a *App) asyncFetchCover(coverURL, cachePath string) {
	if !a.acquireCoverFetch(coverURL) {
		return
	}
	defer a.releaseCoverFetch(coverURL)

	candidates := coverFetchCandidates(coverURL)
	for _, fetchURL := range candidates {
		fetchCtx, cancel := context.WithTimeout(a.ctx, 15*time.Second)
		data, _, err := a.fetchBytes(fetchCtx, fetchURL, 8<<20)
		cancel()
		if err != nil || len(data) == 0 {
			if err != nil {
				a.log.Warnf("[Cover] 异步下载封面失败 (%s): %v", fetchURL, err)
			}
			continue
		}
		// A 4000x4000 JPEG decodes to ~64 MB of RGBA. That alone can OOM the
		// device while mq_ui/mq_player are also resident, so reject oversized
		// artwork before image.Decode allocates the pixel buffer.
		if cfg, _, cfgErr := image.DecodeConfig(bytes.NewReader(data)); cfgErr == nil && cfg.Width > 0 && cfg.Height > 0 {
			if pixels := int64(cfg.Width) * int64(cfg.Height); pixels > maxCoverPixels {
				a.log.Warnf("[Cover] 封面分辨率过大 %dx%d，跳过解码以节省内存: %s", cfg.Width, cfg.Height, fetchURL)
				continue
			}
		}
		img, _, decErr := image.Decode(bytes.NewReader(data))
		if decErr != nil || img == nil {
			a.log.Warnf("[Cover] 异步封面图像解码失败 (%s): %v", fetchURL, decErr)
			continue
		}
		scaled := resizeImage(img, 360)
		var buf bytes.Buffer
		if encErr := jpeg.Encode(&buf, scaled, &jpeg.Options{Quality: 88}); encErr == nil {
			res := buf.Bytes()
			_ = writeFileAtomic(cachePath, res, 0644)
			a.persistCoverCopy(filepath.Base(cachePath), res)
			// Same atomic, de-duplicated publisher the playback path uses.
			a.writeNetCoverAsync(res)
			a.currentCoverMu.Lock()
			a.currentCoverBytes = res
			a.currentCoverMu.Unlock()
			a.log.Infof("[Cover] 异步下载并缓存封面成功 (%s -> %d bytes)", fetchURL, len(res))
			return
		}
	}
	a.markCoverSkipped(coverURL)
}

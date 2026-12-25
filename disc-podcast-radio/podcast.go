package main

import (
	"bufio"
	"bytes"
	"context"
	"encoding/json"
	"encoding/xml"
	"errors"
	"fmt"
	"html"
	"io"
	"net/http"
	"net/url"
	"os"
	"path/filepath"
	"regexp"
	"sort"
	"strconv"
	"strings"
	"time"
)

// --- RSS / Atom models ---

type rssFeed struct {
	XMLName xml.Name   `xml:"rss"`
	Channel rssChannel `xml:"channel"`
}

type rssChannel struct {
	Title        string     `xml:"title"`
	Description  string     `xml:"description"`
	Link         string     `xml:"link"`
	Language     string     `xml:"language"`
	Author       string     `xml:"author"`
	ItunesAuthor string     `xml:"http://www.itunes.com/dtds/podcast-1.0.dtd author"`
	Images       []rssImage `xml:"image"`
	Items        []rssItem  `xml:"item"`
}

type rssImage struct {
	URL  string `xml:"url"`
	Href string `xml:"href,attr"`
}

type rssLink struct {
	Href string `xml:"href,attr"`
	Rel  string `xml:"rel,attr"`
	Type string `xml:"type,attr"`
	Text string `xml:",chardata"`
}

type rssMedia struct {
	URL      string `xml:"url,attr"`
	Type     string `xml:"type,attr"`
	Medium   string `xml:"medium,attr"`
	FileSize int64  `xml:"fileSize,attr"`
}

type rssEnclosure struct {
	URL    string `xml:"url,attr"`
	Length int64  `xml:"length,attr"`
	Type   string `xml:"type,attr"`
}

type rssItem struct {
	Title       string
	Link        string
	Links       []rssLink
	GUID        string
	Description string
	Summary     string
	Encoded     string
	PubDate     string
	Duration    string
	Enclosure   rssEnclosure
	Media       []rssMedia
	Images      []rssImage
}

func (it *rssItem) UnmarshalXML(d *xml.Decoder, start xml.StartElement) error {
	for {
		tok, err := d.Token()
		if err != nil {
			return err
		}
		switch t := tok.(type) {
		case xml.StartElement:
			switch t.Name.Local {
			case "title":
				_ = d.DecodeElement(&it.Title, &t)
			case "link":
				var l rssLink
				if err := d.DecodeElement(&l, &t); err == nil {
					if strings.TrimSpace(l.Text) != "" {
						it.Link = strings.TrimSpace(l.Text)
					}
					if l.Href != "" {
						it.Links = append(it.Links, l)
					}
				}
			case "guid", "id":
				_ = d.DecodeElement(&it.GUID, &t)
			case "description":
				_ = d.DecodeElement(&it.Description, &t)
			case "summary":
				_ = d.DecodeElement(&it.Summary, &t)
			case "encoded":
				_ = d.Skip()
			case "pubDate", "published", "updated":
				var v string
				if err := d.DecodeElement(&v, &t); err == nil {
					it.PubDate = v
				}
			case "duration":
				_ = d.DecodeElement(&it.Duration, &t)
			case "enclosure":
				_ = d.DecodeElement(&it.Enclosure, &t)
			case "content":
				var m rssMedia
				if err := d.DecodeElement(&m, &t); err == nil && m.URL != "" {
					it.Media = append(it.Media, m)
				}
			case "group":
				var g struct {
					Media      []rssMedia `xml:"content"`
					Thumbnails []rssImage `xml:"thumbnail"`
				}
				if err := d.DecodeElement(&g, &t); err == nil {
					it.Media = append(it.Media, g.Media...)
					it.Images = append(it.Images, g.Thumbnails...)
				}
			case "thumbnail", "image":
				var img rssImage
				if err := d.DecodeElement(&img, &t); err == nil {
					it.Images = append(it.Images, img)
				}
			default:
				_ = d.Skip()
			}
		case xml.EndElement:
			if t.Name.Local == start.Name.Local {
				return nil
			}
		}
	}
}

type atomFeed struct {
	XMLName  xml.Name    `xml:"feed"`
	Title    string      `xml:"title"`
	Subtitle string      `xml:"subtitle"`
	Icon     string      `xml:"icon"`
	Logo     string      `xml:"logo"`
	Author   atomAuthor  `xml:"author"`
	Entries  []atomEntry `xml:"entry"`
}

type atomAuthor struct {
	Name string `xml:"name"`
}

type atomEntry struct {
	Title     string     `xml:"title"`
	ID        string     `xml:"id"`
	Summary   string     `xml:"summary"`
	Content   string     `xml:"content"`
	Published string     `xml:"published"`
	Updated   string     `xml:"updated"`
	Links     []rssLink  `xml:"link"`
	Image     []rssImage `xml:"image"`
}

// --- Feed parsing ---

const maxPodcastEpisodes = 200

func parseFeedStream(r io.Reader, feedURL string, maxItems int) (*PodcastFeed, error) {
	if maxItems <= 0 {
		maxItems = maxPodcastEpisodes
	}
	br := bufio.NewReaderSize(r, 64<<10)
	peek, _ := br.Peek(512)
	lowerPeek := strings.ToLower(string(peek))
	if strings.Contains(lowerPeek, "<!doctype html") || strings.Contains(lowerPeek, "<html") {
		return nil, errors.New("订阅地址返回网页而不是 XML 播客源")
	}

	dec := xml.NewDecoder(br)
	dec.Strict = false
	dec.CharsetReader = prCharsetReader

	feed := &PodcastFeed{
		Episodes:    make([]PodcastItem, 0, maxItems),
		LastUpdated: time.Now().Format("2006-01-02 15:04"),
	}

	inChannel := false
	inFeed := false

	for {
		tok, err := dec.Token()
		if err != nil {
			if errors.Is(err, io.EOF) || len(feed.Episodes) > 0 {
				break
			}
			return nil, err
		}
		switch t := tok.(type) {
		case xml.StartElement:
			switch t.Name.Local {
			case "channel":
				inChannel = true
			case "feed":
				inFeed = true
			case "title":
				if (inChannel || inFeed) && feed.Title == "" {
					_ = dec.DecodeElement(&feed.Title, &t)
					feed.Title = strings.TrimSpace(feed.Title)
				}
			case "description", "subtitle":
				if (inChannel || inFeed) && feed.Description == "" {
					var desc string
					_ = dec.DecodeElement(&desc, &t)
					feed.Description = cleanHTML(desc)
				}
			case "image", "logo", "icon":
				if (inChannel || inFeed) && feed.Cover == "" {
					for _, attr := range t.Attr {
						if attr.Name.Local == "href" && attr.Value != "" {
							feed.Cover = strings.TrimSpace(attr.Value)
						}
					}
					if feed.Cover == "" {
						var img struct {
							URL  string `xml:"url"`
							Href string `xml:"href,attr"`
						}
						if err := dec.DecodeElement(&img, &t); err == nil {
							if img.Href != "" {
								feed.Cover = strings.TrimSpace(img.Href)
							} else {
								feed.Cover = strings.TrimSpace(img.URL)
							}
						}
					}
				}
			case "author":
				if (inChannel || inFeed) && feed.Author == "" {
					var aut string
					_ = dec.DecodeElement(&aut, &t)
					feed.Author = strings.TrimSpace(aut)
				}
			case "item":
				var it rssItem
				if err := dec.DecodeElement(&it, &t); err == nil {
					audio := itemAudioURL(it)
					if audio != "" {
						guid := strings.TrimSpace(it.GUID)
						if guid == "" {
							guid = audio
						}
						desc := it.Description
						if strings.TrimSpace(desc) == "" {
							desc = it.Summary
						}
						if feed.Cover == "" {
							for _, img := range it.Images {
								if img.Href != "" {
									feed.Cover = img.Href
									break
								}
								if img.URL != "" {
									feed.Cover = img.URL
									break
								}
							}
						}
						feed.Episodes = append(feed.Episodes, PodcastItem{
							ID:          "ep_" + stableHash(guid, 16),
							Title:       strings.TrimSpace(it.Title),
							AudioURL:    resolveURL(feedURL, audio),
							PubDate:     formatDate(it.PubDate),
							Duration:    formatDuration(it.Duration),
							Description: cleanHTML(desc),
							FileSize:    it.Enclosure.Length,
						})
						if len(feed.Episodes) >= maxItems {
							goto done
						}
					}
				}
			case "entry":
				var ent atomEntry
				if err := dec.DecodeElement(&ent, &t); err == nil {
					var audio string
					for _, l := range ent.Links {
						if strings.EqualFold(l.Rel, "enclosure") && looksAudioURL(l.Href, l.Type) {
							audio = strings.TrimSpace(l.Href)
							break
						}
					}
					if audio != "" {
						guid := strings.TrimSpace(ent.ID)
						if guid == "" {
							guid = audio
						}
						desc := ent.Summary
						if strings.TrimSpace(desc) == "" {
							desc = ent.Content
						}
						feed.Episodes = append(feed.Episodes, PodcastItem{
							ID:          "ep_" + stableHash(guid, 16),
							Title:       strings.TrimSpace(ent.Title),
							AudioURL:    resolveURL(feedURL, audio),
							PubDate:     formatDate(ent.Published),
							Description: cleanHTML(desc),
						})
						if len(feed.Episodes) >= maxItems {
							goto done
						}
					}
				}
			}
		}
	}
done:
	if feed.Title == "" && len(feed.Episodes) == 0 {
		return nil, errors.New("未能从流中解析到频道信息或单集")
	}
	if feed.Title == "" {
		feed.Title = "未命名播客"
	}
	return feed, nil
}

func parseFeedDocument(body []byte) (*PodcastFeed, error) {
	body = bytes.TrimPrefix(body, []byte{0xEF, 0xBB, 0xBF})
	trimmed := bytes.TrimSpace(body)
	if len(trimmed) == 0 {
		return nil, errors.New("订阅地址返回了空内容")
	}
	lower := strings.ToLower(string(trimmed[:minInt(len(trimmed), 512)]))
	if strings.HasPrefix(lower, "<!doctype html") || strings.HasPrefix(lower, "<html") {
		if feed, err := parseXiaoyuzhouHTML(trimmed); err == nil && feed != nil {
			return feed, nil
		}
		return nil, errors.New("订阅地址返回网页而不是 RSS/Atom，请填写播客 XML 订阅链接")
	}

	dec := xml.NewDecoder(bytes.NewReader(trimmed))
	dec.Strict = false
	dec.CharsetReader = prCharsetReader

	var rss rssFeed
	if err := dec.Decode(&rss); err == nil && rss.XMLName.Local == "rss" {
		return convertRSS(&rss)
	}

	// Retry as Atom. Some feeds start with processing instructions, which is
	// why the decoder is recreated instead of rewinding a half-read decoder.
	dec2 := xml.NewDecoder(bytes.NewReader(trimmed))
	dec2.Strict = false
	dec2.CharsetReader = dec.CharsetReader
	var atom atomFeed
	if err := dec2.Decode(&atom); err == nil && (atom.XMLName.Local == "feed" || len(atom.Entries) > 0) {
		return convertAtom(&atom)
	}

	sample := strings.TrimSpace(string(trimmed))
	if len(sample) > 160 {
		sample = sample[:160] + "…"
	}
	return nil, fmt.Errorf("不是有效的 RSS/Atom 订阅源（内容开头: %s）", sample)
}

func convertRSS(rss *rssFeed) (*PodcastFeed, error) {
	ch := rss.Channel
	if strings.TrimSpace(ch.Title) == "" && len(ch.Items) == 0 {
		return nil, errors.New("RSS 中没有 channel/title 或 item")
	}
	cover := ""
	for _, img := range ch.Images {
		if img.Href != "" {
			cover = img.Href
			break
		}
		if img.URL != "" {
			cover = img.URL
			break
		}
	}
	author := strings.TrimSpace(ch.Author)
	if author == "" {
		author = strings.TrimSpace(ch.ItunesAuthor)
	}
	feed := &PodcastFeed{
		Title:       strings.TrimSpace(ch.Title),
		Description: cleanHTML(ch.Description),
		Cover:       cover,
		Author:      author,
		Episodes:    []PodcastItem{},
		LastUpdated: time.Now().Format("2006-01-02 15:04"),
	}
	if feed.Title == "" {
		feed.Title = "未命名播客"
	}
	for _, item := range ch.Items {
		audio := itemAudioURL(item)
		if audio == "" {
			continue
		}
		guid := strings.TrimSpace(item.GUID)
		if guid == "" {
			guid = audio
		}
		desc := item.Description
		if strings.TrimSpace(desc) == "" {
			desc = item.Summary
		}
		if strings.TrimSpace(desc) == "" {
			desc = item.Encoded
		}
		if feed.Cover == "" {
			for _, img := range item.Images {
				if img.Href != "" {
					feed.Cover = img.Href
					break
				}
				if img.URL != "" {
					feed.Cover = img.URL
					break
				}
			}
		}
		feed.Episodes = append(feed.Episodes, PodcastItem{
			ID:          "ep_" + stableHash(guid, 16),
			Title:       strings.TrimSpace(item.Title),
			AudioURL:    audio,
			PubDate:     formatDate(item.PubDate),
			Duration:    formatDuration(item.Duration),
			Description: cleanHTML(desc),
			FileSize:    item.Enclosure.Length,
		})
		if len(feed.Episodes) >= maxPodcastEpisodes {
			break
		}
	}
	if len(feed.Episodes) == 0 {
		return nil, errors.New("订阅源中没有找到音频单集（enclosure/media:content）")
	}
	return feed, nil
}

func convertAtom(atom *atomFeed) (*PodcastFeed, error) {
	feed := &PodcastFeed{
		Title:       strings.TrimSpace(atom.Title),
		Description: cleanHTML(atom.Subtitle),
		Cover:       strings.TrimSpace(atom.Logo),
		Author:      strings.TrimSpace(atom.Author.Name),
		Episodes:    []PodcastItem{},
		LastUpdated: time.Now().Format("2006-01-02 15:04"),
	}
	if feed.Title == "" {
		feed.Title = "未命名播客"
	}
	if feed.Cover == "" {
		feed.Cover = strings.TrimSpace(atom.Icon)
	}
	for _, item := range atom.Entries {
		var audio string
		for _, l := range item.Links {
			if strings.EqualFold(l.Rel, "enclosure") && looksAudioURL(l.Href, l.Type) {
				audio = strings.TrimSpace(l.Href)
				break
			}
		}
		if audio == "" {
			for _, l := range item.Links {
				if looksAudioURL(l.Href, l.Type) {
					audio = strings.TrimSpace(l.Href)
					break
				}
			}
		}
		if audio == "" {
			continue
		}
		desc := item.Content
		if strings.TrimSpace(desc) == "" {
			desc = item.Summary
		}
		id := item.ID
		if id == "" {
			id = audio
		}
		pub := item.Published
		if pub == "" {
			pub = item.Updated
		}
		feed.Episodes = append(feed.Episodes, PodcastItem{
			ID:          "ep_" + stableHash(id, 16),
			Title:       strings.TrimSpace(item.Title),
			AudioURL:    audio,
			PubDate:     formatDate(pub),
			Description: cleanHTML(desc),
		})
		if feed.Cover == "" && len(item.Image) > 0 {
			feed.Cover = item.Image[0].Href
			if feed.Cover == "" {
				feed.Cover = item.Image[0].URL
			}
		}
		if len(feed.Episodes) >= maxPodcastEpisodes {
			break
		}
	}
	if len(feed.Episodes) == 0 {
		return nil, errors.New("Atom 订阅源中没有找到音频 enclosure")
	}
	return feed, nil
}

func itemAudioURL(item rssItem) string {
	if item.Enclosure.URL != "" && looksAudioURL(item.Enclosure.URL, item.Enclosure.Type) {
		return strings.TrimSpace(item.Enclosure.URL)
	}
	for _, m := range item.Media {
		if m.URL == "" {
			continue
		}
		if strings.EqualFold(m.Medium, "audio") || looksAudioURL(m.URL, m.Type) {
			return strings.TrimSpace(m.URL)
		}
	}
	for _, l := range item.Links {
		if strings.EqualFold(l.Rel, "enclosure") && looksAudioURL(l.Href, l.Type) {
			return strings.TrimSpace(l.Href)
		}
	}
	if looksAudioURL(item.Link, "") {
		return strings.TrimSpace(item.Link)
	}
	// Last resort: some feeds omit type but put the only media URL in
	// media:content; accept it if it is not obviously an image.
	for _, m := range item.Media {
		if m.URL != "" && !strings.HasPrefix(strings.ToLower(m.Type), "image/") {
			return strings.TrimSpace(m.URL)
		}
	}
	return ""
}

func looksAudioURL(raw, contentType string) bool {
	if raw == "" {
		return false
	}
	ct := normalizeContentType(contentType)
	if strings.HasPrefix(ct, "audio/") {
		return true
	}
	if ct == "video/mp4" || ct == "application/ogg" {
		return true
	}
	u, err := url.Parse(raw)
	if err != nil {
		return false
	}
	switch extFromURL(u.Path) {
	case "mp3", "aac", "m4a", "flac", "ogg", "wav", "ape", "wma":
		return true
	}
	return false
}

// --- Fetching / cache ---

// feedFetchCooldown absorbs the startup burst: the screen refresh request, the
// blank-feed fill and the "Wi-Fi is up" first sync all ask for the same
// subscriptions within ~20 seconds. Without it every startup downloaded each
// feed two or three times.
const feedFetchCooldown = 15 * time.Second

var xiaoyuzhouWebBase = "https://www.xiaoyuzhoufm.com"
var itunesSearchBase = "https://itunes.apple.com"

var xyzfmSlugToPodcastID = map[string]string{
	"ww7cqnybekty": "5e280fb8418a84a0461fd076", // 不合时宜
	"cv4bkgpuglwp": "5e4ee557418a84a0466737b7", // 忽左忽右
}

func isXiaoyuzhouPodcastPageURL(raw string) bool {
	u, err := url.Parse(strings.TrimSpace(raw))
	if err != nil {
		return false
	}
	host := strings.ToLower(u.Hostname())
	return strings.Contains(host, "xiaoyuzhoufm.com") && strings.Contains(strings.ToLower(u.Path), "/podcast/")
}

func xiaoyuzhouPageURLForFeed(raw string) string {
	u, err := url.Parse(strings.TrimSpace(raw))
	if err != nil {
		return ""
	}
	host := strings.ToLower(u.Hostname())
	slug := strings.Trim(strings.TrimSpace(u.Path), "/")
	if host == "feed.xyzfm.space" && slug != "" {
		if pid, ok := xyzfmSlugToPodcastID[slug]; ok && pid != "" {
			return strings.TrimRight(xiaoyuzhouWebBase, "/") + "/podcast/" + pid
		}
	}
	return ""
}

type xiaoyuzhouNextData struct {
	Props struct {
		PageProps struct {
			Podcast struct {
				Title       string `json:"title"`
				Description string `json:"description"`
				Brief       string `json:"brief"`
				Image       struct {
					PicURL string `json:"picUrl"`
				} `json:"image"`
				Podcasters []struct {
					Nickname string `json:"nickname"`
				} `json:"podcasters"`
				Episodes []struct {
					Eid         string `json:"eid"`
					Title       string `json:"title"`
					PubDate     string `json:"pubDate"`
					Duration    int    `json:"duration"`
					Description string `json:"description"`
					Shownotes   string `json:"shownotes"`
					MediaKey    string `json:"mediaKey"`
					Enclosure   struct {
						URL string `json:"url"`
					} `json:"enclosure"`
					Media struct {
						Source struct {
							URL string `json:"url"`
						} `json:"source"`
					} `json:"media"`
				} `json:"episodes"`
			} `json:"podcast"`
		} `json:"pageProps"`
	} `json:"props"`
}

var nextDataScriptRE = regexp.MustCompile(`(?is)<script[^>]+id=["']__NEXT_DATA__["'][^>]*>(.*?)</script>`)

func parseXiaoyuzhouHTML(body []byte) (*PodcastFeed, error) {
	m := nextDataScriptRE.FindSubmatch(body)
	if len(m) < 2 {
		return nil, errors.New("网页中未找到小宇宙 __NEXT_DATA__ 数据")
	}
	var data xiaoyuzhouNextData
	if err := json.Unmarshal(m[1], &data); err != nil {
		return nil, fmt.Errorf("解析小宇宙页面数据失败: %w", err)
	}
	pod := data.Props.PageProps.Podcast
	if strings.TrimSpace(pod.Title) == "" && len(pod.Episodes) == 0 {
		return nil, errors.New("小宇宙页面中未包含播客单集")
	}
	var authors []string
	for _, p := range pod.Podcasters {
		if name := strings.TrimSpace(p.Nickname); name != "" {
			authors = append(authors, name)
		}
	}
	desc := strings.TrimSpace(pod.Brief)
	if desc == "" {
		desc = cleanHTML(pod.Description)
	}
	feed := &PodcastFeed{
		Title:       strings.TrimSpace(pod.Title),
		Description: desc,
		Cover:       strings.TrimSpace(pod.Image.PicURL),
		Author:      strings.Join(authors, " / "),
		Episodes:    make([]PodcastItem, 0, len(pod.Episodes)),
		LastUpdated: time.Now().Format("2006-01-02 15:04"),
	}
	if feed.Title == "" {
		feed.Title = "未命名播客"
	}
	for _, ep := range pod.Episodes {
		audio := strings.TrimSpace(ep.Enclosure.URL)
		if audio == "" {
			audio = strings.TrimSpace(ep.Media.Source.URL)
		}
		if audio == "" && strings.TrimSpace(ep.MediaKey) != "" {
			audio = "https://media.xyzcdn.net/" + strings.TrimLeft(strings.TrimSpace(ep.MediaKey), "/")
		}
		if audio == "" {
			continue
		}
		epID := strings.TrimSpace(ep.Eid)
		if epID == "" {
			epID = audio
		}
		epDesc := ep.Description
		if strings.TrimSpace(epDesc) == "" {
			epDesc = ep.Shownotes
		}
		durStr := ""
		if ep.Duration > 0 {
			durStr = formatDuration(strconv.Itoa(ep.Duration))
		}
		feed.Episodes = append(feed.Episodes, PodcastItem{
			ID:          "ep_" + stableHash(epID, 16),
			Title:       strings.TrimSpace(ep.Title),
			AudioURL:    audio,
			PubDate:     formatDate(ep.PubDate),
			Duration:    durStr,
			Description: cleanHTML(epDesc),
		})
		if len(feed.Episodes) >= 60 {
			break
		}
	}
	if len(feed.Episodes) == 0 {
		return nil, errors.New("小宇宙页面中没有找到可用音频单集")
	}
	return feed, nil
}

func (a *App) fetchXiaoyuzhouFeed(ctx context.Context, pageURL string) (*PodcastFeed, error) {
	req, err := http.NewRequestWithContext(ctx, http.MethodGet, pageURL, nil)
	if err != nil {
		return nil, err
	}
	req.Header.Set("User-Agent", "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/126.0.0.0 Safari/537.36")
	req.Header.Set("Accept", "text/html,application/xhtml+xml,application/xml;q=0.9,*/*;q=0.8")
	resp, err := a.doWithFallback(req)
	if err != nil {
		return nil, err
	}
	defer resp.Body.Close()
	if resp.StatusCode < 200 || resp.StatusCode >= 300 {
		return nil, fmt.Errorf("小宇宙页面返回 HTTP %d", resp.StatusCode)
	}
	body, err := io.ReadAll(io.LimitReader(resp.Body, 8<<20))
	if err != nil {
		return nil, err
	}
	return parseXiaoyuzhouHTML(body)
}

func (a *App) searchAlternateFeedURL(ctx context.Context, feedURL string) string {
	var title string
	a.mu.RLock()
	for _, f := range a.podcasts {
		if f.URL == feedURL {
			title = strings.TrimSpace(f.Title)
			break
		}
	}
	a.mu.RUnlock()
	if title == "" {
		return ""
	}
	q := strings.TrimRight(itunesSearchBase, "/") + "/search?media=podcast&entity=podcast&limit=5&term=" + url.QueryEscape(title)
	req, err := http.NewRequestWithContext(ctx, http.MethodGet, q, nil)
	if err != nil {
		return ""
	}
	req.Header.Set("User-Agent", userAgent)
	resp, err := a.doWithFallback(req)
	if err != nil {
		return ""
	}
	defer resp.Body.Close()
	if resp.StatusCode != http.StatusOK {
		return ""
	}
	var res struct {
		Results []struct {
			CollectionName string `json:"collectionName"`
			FeedURL        string `json:"feedUrl"`
		} `json:"results"`
	}
	if err := json.NewDecoder(io.LimitReader(resp.Body, 256<<10)).Decode(&res); err != nil {
		return ""
	}
	for _, r := range res.Results {
		alt := strings.TrimSpace(r.FeedURL)
		if alt == "" || alt == feedURL || strings.Contains(strings.ToLower(alt), "feed.xyzfm.space/") {
			continue
		}
		if strings.EqualFold(strings.TrimSpace(r.CollectionName), title) {
			return alt
		}
	}
	return ""
}

func (a *App) FetchPodcastEpisodes(ctx context.Context, feedURL string, force bool) (*PodcastFeed, error) {
	feedURL = strings.TrimSpace(feedURL)
	if err := validateHTTPURL(feedURL); err != nil {
		return nil, err
	}

	maxAge := time.Hour
	if force {
		maxAge = feedFetchCooldown
	}
	if cp, ok := a.cachedFeedCopy(feedURL, maxAge); ok {
		return cp, nil
	}
	if !force {
		a.mu.RLock()
		for i := range a.podcasts {
			if a.podcasts[i].URL == feedURL && len(a.podcasts[i].Episodes) > 0 {
				cp := cloneFeed(&a.podcasts[i])
				a.mu.RUnlock()
				a.feedMu.Lock()
				a.feedCache[feedURL] = cachedFeed{feed: cloneFeed(cp), at: time.Now()}
				a.feedMu.Unlock()
				return cp, nil
			}
		}
		a.mu.RUnlock()
	}

	// Single-flight: whoever gets here first downloads once, and every caller
	// asking for the same URL meanwhile waits for that result instead of
	// opening a second connection to the same CDN.
	a.feedFetchMu.Lock()
	if call, ok := a.feedFetches[feedURL]; ok {
		a.feedFetchMu.Unlock()
		select {
		case <-call.done:
			if call.feed != nil {
				return cloneFeed(call.feed), nil
			}
			return nil, call.err
		case <-ctx.Done():
			return nil, ctx.Err()
		}
	}
	call := &feedFetchCall{done: make(chan struct{})}
	a.feedFetches[feedURL] = call
	a.feedFetchMu.Unlock()

	feed, err := a.fetchFeedFresh(ctx, feedURL)

	a.feedFetchMu.Lock()
	delete(a.feedFetches, feedURL)
	a.feedFetchMu.Unlock()
	call.feed, call.err = feed, err
	close(call.done)

	if err != nil {
		return nil, err
	}
	return cloneFeed(feed), nil
}

func (a *App) cachedFeedCopy(feedURL string, maxAge time.Duration) (*PodcastFeed, bool) {
	a.feedMu.Lock()
	defer a.feedMu.Unlock()
	c, ok := a.feedCache[feedURL]
	if !ok || c.feed == nil || time.Since(c.at) > maxAge {
		return nil, false
	}
	return cloneFeed(c.feed), true
}

func (a *App) isXyzfmBlocked(feedURL string) bool {
	a.feedMu.Lock()
	defer a.feedMu.Unlock()
	return a.xyzfmFallback != nil && a.xyzfmFallback[feedURL]
}

func (a *App) markXyzfmBlocked(feedURL string) {
	a.feedMu.Lock()
	if a.xyzfmFallback == nil {
		a.xyzfmFallback = make(map[string]bool)
	}
	a.xyzfmFallback[feedURL] = true
	a.feedMu.Unlock()
}

func (a *App) fetchFeedFresh(ctx context.Context, feedURL string) (*PodcastFeed, error) {
	a.log.Infof("开始解析播客订阅: %s", feedURL)
	start := time.Now()

	a.feedMu.Lock()
	prev, hasPrev := a.feedCache[feedURL]
	var prevFeed *PodcastFeed
	if hasPrev && prev.feed != nil {
		prevFeed = cloneFeed(prev.feed)
	}
	a.feedMu.Unlock()

	var feed *PodcastFeed
	var etag, lastMod string
	if isXiaoyuzhouPodcastPageURL(feedURL) {
		var err error
		feed, err = a.fetchXiaoyuzhouFeed(ctx, feedURL)
		if err != nil {
			return nil, err
		}
	} else if xyzURL := xiaoyuzhouPageURLForFeed(feedURL); xyzURL != "" && a.isXyzfmBlocked(feedURL) {
		var err error
		feed, err = a.fetchXiaoyuzhouFeed(ctx, xyzURL)
		if err != nil {
			return nil, err
		}
	} else {
		req, err := http.NewRequestWithContext(ctx, http.MethodGet, feedURL, nil)
		if err != nil {
			return nil, err
		}
		req.Header.Set("User-Agent", userAgent)
		req.Header.Set("Accept", "application/rss+xml, application/xml, text/xml, application/atom+xml, */*")
		// Conditional GET: an unchanged feed answers 304 and the periodic refresh
		// costs a few hundred bytes instead of the whole XML over Wi-Fi.
		// Bypass HTTP 304 once if the cached feed hit the old 60-episode cap so
		// upgrading to maxPodcastEpisodes (200) fetches older episodes immediately.
		allow304 := hasPrev && (prevFeed == nil || len(prevFeed.Episodes) != 60)
		if allow304 {
			if prev.etag != "" {
				req.Header.Set("If-None-Match", prev.etag)
			}
			if prev.lastMod != "" {
				req.Header.Set("If-Modified-Since", prev.lastMod)
			}
		}

		var parseErr error
		resp, err := a.doWithFallback(req)
		if err != nil {
			if ctx.Err() != nil {
				return nil, ctx.Err()
			}
			parseErr = fmt.Errorf("下载订阅源失败: %w", err)
		} else if resp.StatusCode == http.StatusNotModified {
			resp.Body.Close()
			if prevFeed == nil {
				return nil, errors.New("订阅源返回 304 但没有本地缓存")
			}
			nowUnix := time.Now().Unix()
			prevFeed.ETag = prev.etag
			prevFeed.LastModified = prev.lastMod
			prevFeed.RefreshedAt = nowUnix
			a.feedMu.Lock()
			a.feedCache[feedURL] = cachedFeed{feed: cloneFeed(prevFeed), at: time.Now(), etag: prev.etag, lastMod: prev.lastMod}
			a.feedMu.Unlock()
			a.mu.Lock()
			for i := range a.podcasts {
				if a.podcasts[i].URL == feedURL {
					a.podcasts[i].RefreshedAt = nowUnix
					break
				}
			}
			a.mu.Unlock()
			a.log.Infof("播客订阅未变化 (HTTP 304)，沿用本地缓存: %s 耗时 %s", feedURL, time.Since(start).Round(time.Millisecond))
			return prevFeed, nil
		} else if resp.StatusCode < 200 || resp.StatusCode >= 300 {
			resp.Body.Close()
			parseErr = fmt.Errorf("订阅源返回 HTTP %d", resp.StatusCode)
		} else {
			etag = resp.Header.Get("ETag")
			lastMod = resp.Header.Get("Last-Modified")
			feed, parseErr = parseFeedStream(resp.Body, feedURL, maxPodcastEpisodes)
			resp.Body.Close()
			if parseErr != nil || feed == nil || len(feed.Episodes) == 0 {
				if parseErr != nil && strings.Contains(parseErr.Error(), "返回网页") {
					// Skip re-downloading the same HTML page a second time; proceed directly to fallbacks.
				} else {
					a.log.Warnf("流式解析未获取到单集，尝试全量解析: %v", parseErr)
					body, _, err2 := a.fetchBytes(ctx, feedURL, 16<<20)
					if err2 != nil {
						parseErr = fmt.Errorf("全量下载失败: %w", err2)
					} else {
						feed, parseErr = parseFeedDocument(body)
					}
				}
			}
		}

		if parseErr != nil {
			if xyzURL := xiaoyuzhouPageURLForFeed(feedURL); xyzURL != "" {
				a.log.Infof("RSS 源受限，回退小宇宙网页解析: %s -> %s", feedURL, xyzURL)
				if xyzFeed, xerr := a.fetchXiaoyuzhouFeed(ctx, xyzURL); xerr == nil && xyzFeed != nil {
					feed = xyzFeed
					parseErr = nil
					a.markXyzfmBlocked(feedURL)
				} else if xerr != nil {
					a.log.Warnf("小宇宙网页解析回退失败 (%s): %v", xyzURL, xerr)
				}
			}
		}
		if parseErr != nil {
			if altURL := a.searchAlternateFeedURL(ctx, feedURL); altURL != "" {
				a.log.Infof("尝试备用 RSS 订阅地址: %s -> %s", feedURL, altURL)
				if body, _, err2 := a.fetchBytes(ctx, altURL, 16<<20); err2 == nil {
					if altFeed, perr := parseFeedDocument(body); perr == nil && altFeed != nil {
						feed = altFeed
						parseErr = nil
					}
				}
			}
		}
		if parseErr != nil {
			return nil, parseErr
		}
	}

	// Preserve existing subscribed display title if the user/TF list customized it.
	a.mu.RLock()
	for _, f := range a.podcasts {
		if f.URL == feedURL && strings.TrimSpace(f.Title) != "" {
			feed.Title = strings.TrimSpace(f.Title)
			break
		}
	}
	a.mu.RUnlock()

	feed.URL = feedURL
	feed.ID = "pod_" + stableHash(feedURL, 12)
	feed.Title = strings.TrimSpace(feed.Title)
	if feed.Title == "" {
		feed.Title = "未命名播客"
	}
	if feed.Cover != "" {
		feed.Cover = resolveURL(feedURL, feed.Cover)
		if !strings.HasPrefix(feed.Cover, "http://") && !strings.HasPrefix(feed.Cover, "https://") {
			feed.Cover = ""
		}
	}
	for i := range feed.Episodes {
		feed.Episodes[i].AudioURL = resolveURL(feedURL, feed.Episodes[i].AudioURL)
		if feed.Episodes[i].Title == "" {
			feed.Episodes[i].Title = "未命名单集"
		}
		feed.Episodes[i].Downloaded = a.episodeDownloaded(feed.Title, feed.Episodes[i].Title, feed.Episodes[i].AudioURL)
	}
	feed.ETag = etag
	feed.LastModified = lastMod
	feed.RefreshedAt = time.Now().Unix()
	a.log.Infof("播客解析成功: 《%s》 %d 集，耗时 %s，封面=%q", feed.Title, len(feed.Episodes), time.Since(start).Round(time.Millisecond), feed.Cover)

	a.feedMu.Lock()
	a.feedCache[feedURL] = cachedFeed{feed: cloneFeed(feed), at: time.Now(), etag: etag, lastMod: lastMod}
	a.feedMu.Unlock()

	// If this feed is subscribed, persist the new episode list and rebuild
	// the on-device M3U playlists.
	updated := false
	a.mu.Lock()
	for i := range a.podcasts {
		if a.podcasts[i].URL == feedURL {
			feed.ID = a.podcasts[i].ID
			if feed.ID == "" {
				feed.ID = "pod_" + stableHash(feedURL, 12)
			}
			changed := !feedEpisodesEqual(a.podcasts[i].Episodes, feed.Episodes) ||
				a.podcasts[i].Title != feed.Title ||
				a.podcasts[i].Cover != feed.Cover
			validatorChanged := a.podcasts[i].ETag != feed.ETag ||
				a.podcasts[i].LastModified != feed.LastModified ||
				a.podcasts[i].RefreshedAt == 0

			a.podcasts[i] = *feed
			if changed {
				updated = true
			}
			if changed || validatorChanged {
				if err := a.persistPodcastsLocked(); err != nil {
					a.log.Warnf("保存播客缓存失败: %v", err)
				}
			}
			break
		}
	}
	a.mu.Unlock()

	if updated {
		a.exportEpisodesText()
	}

	return cloneFeed(feed), nil
}

func feedEpisodesEqual(a, b []PodcastItem) bool {
	if len(a) != len(b) {
		return false
	}
	for i := range a {
		if a[i].AudioURL != b[i].AudioURL || a[i].Title != b[i].Title || a[i].Duration != b[i].Duration || a[i].Downloaded != b[i].Downloaded {
			return false
		}
	}
	return true
}

var supportedDownloadExts = []string{"mp3", "m4a", "aac", "flac", "ogg", "opus", "wav"}

type DownloadedEpisode struct {
	FeedTitle string `json:"feed_title"`
	Title     string `json:"title"`
	AudioURL  string `json:"audio_url"`
	Duration  string `json:"duration,omitempty"`
	LocalPath string `json:"local_path"`
	FileSize  int64  `json:"file_size"`
	ModTime   int64  `json:"mod_time,omitempty"`
}

type downloadRequest struct {
	podcastTitle string
	epTitle      string
	audioURL     string
	epID         string
}

func (a *App) allowedDownloadDirs() []string {
	seen := make(map[string]bool)
	var dirs []string
	add := func(d string) {
		d = strings.TrimSpace(d)
		if d == "" {
			return
		}
		d = filepath.Clean(d)
		if d == "." || seen[d] {
			return
		}
		seen[d] = true
		dirs = append(dirs, d)
	}
	if a.dataDir != "" || tfCardMounted() {
		add(a.downloadDir())
	}
	if tfCardMounted() {
		if st, err := os.Stat("/tmp/sdcard"); err == nil && st.IsDir() {
			add("/tmp/sdcard/流媒体下载/播客")
		}
	}
	if a.dataDir != "" {
		add(filepath.Join(a.dataDir, "downloads", "播客"))
	}
	return dirs
}

func (a *App) isAllowedDownloadPath(p string) bool {
	p = strings.TrimSpace(p)
	if p == "" {
		return false
	}
	cleanP := filepath.Clean(p)
	if !filepath.IsAbs(cleanP) {
		return false
	}
	for _, root := range a.allowedDownloadDirs() {
		rel, err := filepath.Rel(root, cleanP)
		if err == nil && rel != "." && rel != ".." && !strings.HasPrefix(rel, ".."+string(filepath.Separator)) {
			return true
		}
	}
	return false
}

func (a *App) refreshDownloadIndex() {
	byKey := make(map[string]string)
	files := make(map[string]DownloadedEpisode)
	for _, root := range a.allowedDownloadDirs() {
		if _, err := os.Stat(root); err != nil {
			continue
		}
		_ = filepath.WalkDir(root, func(p string, d os.DirEntry, err error) error {
			if err != nil || d == nil {
				return nil
			}
			if d.IsDir() {
				rel, relErr := filepath.Rel(root, p)
				if relErr == nil && strings.Count(rel, string(filepath.Separator)) >= 2 {
					return filepath.SkipDir
				}
				return nil
			}
			name := d.Name()
			if strings.HasSuffix(strings.ToLower(name), ".part") || !isAudioFilename(name) {
				return nil
			}
			info, statErr := d.Info()
			if statErr != nil || info.Size() <= 0 {
				return nil
			}
			clean := filepath.Clean(p)
			if _, exists := files[clean]; exists {
				return nil
			}
			rawStem := strings.TrimSuffix(name, filepath.Ext(name))
			sanitizedStem := sanitizeFilename(rawStem)

			rel, relErr := filepath.Rel(root, clean)
			parts := strings.Split(rel, string(filepath.Separator))
			feedDir := ""
			feedTitle := "离线单集"
			if relErr == nil && len(parts) >= 2 {
				feedDir = parts[0]
				feedTitle = parts[0]
			}
			files[clean] = DownloadedEpisode{
				FeedTitle: feedTitle,
				Title:     rawStem,
				AudioURL:  clean,
				LocalPath: clean,
				FileSize:  info.Size(),
				ModTime:   info.ModTime().Unix(),
			}
			if feedDir != "" {
				if _, ok := byKey[feedDir+"\x00"+rawStem]; !ok {
					byKey[feedDir+"\x00"+rawStem] = clean
				}
				if sanitizedStem != rawStem {
					if _, ok := byKey[feedDir+"\x00"+sanitizedStem]; !ok {
						byKey[feedDir+"\x00"+sanitizedStem] = clean
					}
				}
			}
			if _, ok := byKey["\x00"+rawStem]; !ok {
				byKey["\x00"+rawStem] = clean
			}
			if sanitizedStem != rawStem {
				if _, ok := byKey["\x00"+sanitizedStem]; !ok {
					byKey["\x00"+sanitizedStem] = clean
				}
			}
			return nil
		})
	}

	a.dlIndexMu.Lock()
	a.dlIndexByKey = byKey
	a.dlIndexFiles = files
	a.dlIndexReady = true
	a.dlIndexMu.Unlock()
}

func (a *App) ensureDownloadIndex() {
	a.dlIndexMu.RLock()
	ready := a.dlIndexReady
	a.dlIndexMu.RUnlock()
	if !ready {
		a.refreshDownloadIndex()
	}
}

func (a *App) lookupDownloadIndex(feedDirName, stem string) (string, int64, bool) {
	if stem == "" {
		return "", 0, false
	}
	a.ensureDownloadIndex()
	a.dlIndexMu.RLock()
	defer a.dlIndexMu.RUnlock()
	var p string
	var ok bool
	if feedDirName != "" {
		p, ok = a.dlIndexByKey[feedDirName+"\x00"+stem]
	}
	if !ok {
		p, ok = a.dlIndexByKey["\x00"+stem]
	}
	if !ok || p == "" {
		return "", 0, false
	}
	if item, exists := a.dlIndexFiles[p]; exists {
		return p, item.FileSize, true
	}
	return p, 0, true
}

func (a *App) findDownloadedEpisodePath(podcastTitle, episodeTitle, audioURL string) string {
	trimmedURL := strings.TrimSpace(audioURL)
	if a.isAllowedDownloadPath(trimmedURL) {
		clean := filepath.Clean(trimmedURL)
		a.ensureDownloadIndex()
		a.dlIndexMu.RLock()
		_, ok := a.dlIndexFiles[clean]
		a.dlIndexMu.RUnlock()
		if ok {
			return clean
		}
		if st, err := os.Stat(clean); err == nil && !st.IsDir() && st.Size() > 0 {
			return clean
		}
	}
	stem := sanitizeFilename(episodeTitle)
	if stem == "" {
		return ""
	}
	feedDirName := sanitizeFilename(podcastTitle)
	if p, _, ok := a.lookupDownloadIndex(feedDirName, stem); ok {
		return p
	}
	return ""
}

func (a *App) episodeDownloaded(podcastTitle, episodeTitle, audioURL string) bool {
	return a.findDownloadedEpisodePath(podcastTitle, episodeTitle, audioURL) != ""
}

func (a *App) downloadDir() string {
	if tfCardMounted() {
		if st, err := os.Stat("/tmp/sdcard"); err == nil && st.IsDir() {
			return "/tmp/sdcard/流媒体下载/播客"
		}
	}
	return filepath.Join(a.dataDir, "downloads", "播客")
}

func (a *App) ensureDownloadWorker() {
	a.dlQueueOnce.Do(func() {
		a.dlQueue = make(chan downloadRequest, 256)
		go a.downloadWorkerLoop()
	})
}

func (a *App) initDownloadWorker() {
	a.ensureDownloadWorker()
}

func (a *App) downloadWorkerLoop() {
	for {
		select {
		case <-a.ctx.Done():
			return
		case req := <-a.dlQueue:
			a.runDownloadTask(req)
			a.mu.RLock()
			st := ""
			if t, ok := a.downloads[req.epID]; ok && t != nil {
				st = t.Status
			}
			a.mu.RUnlock()
			if st == "" || st == "paused" || st == "cancelled" {
				timer := time.NewTimer(350 * time.Millisecond)
				select {
				case <-a.ctx.Done():
					timer.Stop()
					return
				case <-timer.C:
				}
			}
		}
	}
}

func (a *App) isDownloadPartActive(partPath string) bool {
	cleanPart := filepath.Clean(partPath)
	a.mu.RLock()
	defer a.mu.RUnlock()
	for _, t := range a.downloads {
		if (t.Status == "downloading" || t.Status == "queued" || t.Status == "paused") && t.Path != "" && filepath.Clean(t.Path+".part") == cleanPart {
			return true
		}
	}
	return false
}

// cleanupPartFiles removes unfinished .part download remnants left by reboots or crashes.
func (a *App) cleanupPartFiles() int {
	removed := 0
	for _, root := range a.allowedDownloadDirs() {
		if _, err := os.Stat(root); err != nil {
			continue
		}
		_ = filepath.WalkDir(root, func(p string, d os.DirEntry, err error) error {
			if err != nil || d == nil {
				return nil
			}
			if d.IsDir() {
				rel, relErr := filepath.Rel(root, p)
				if relErr == nil && strings.Count(rel, string(filepath.Separator)) >= 2 {
					return filepath.SkipDir
				}
				return nil
			}
			if strings.HasSuffix(strings.ToLower(d.Name()), ".part") {
				if a.isDownloadPartActive(p) {
					return nil
				}
				if rmErr := os.Remove(p); rmErr == nil {
					removed++
					if a.log != nil {
						a.log.Infof("[Download] 清理未完成残留文件: %s", p)
					}
				}
			}
			return nil
		})
	}
	return removed
}

func (a *App) syncDownloadedState() {
	a.refreshDownloadIndex()

	a.dlIndexMu.RLock()
	byKey := a.dlIndexByKey
	files := a.dlIndexFiles
	a.dlIndexMu.RUnlock()

	a.mu.Lock()
	changed := false
	for i := range a.podcasts {
		feedTitle := a.podcasts[i].Title
		feedDirName := sanitizeFilename(feedTitle)
		for j := range a.podcasts[i].Episodes {
			ep := &a.podcasts[i].Episodes[j]
			var p string
			var size int64
			trimmedURL := strings.TrimSpace(ep.AudioURL)
			if trimmedURL != "" && filepath.IsAbs(trimmedURL) {
				clean := filepath.Clean(trimmedURL)
				if item, ok := files[clean]; ok {
					p = clean
					size = item.FileSize
				}
			}
			if p == "" {
				stem := sanitizeFilename(ep.Title)
				if stem != "" {
					if feedDirName != "" {
						p = byKey[feedDirName+"\x00"+stem]
					}
					if p == "" {
						p = byKey["\x00"+stem]
					}
					if p != "" {
						if item, ok := files[p]; ok {
							size = item.FileSize
						}
					}
				}
			}
			dl := p != ""
			if ep.Downloaded != dl || (dl && ep.FileSize != size) || (!dl && ep.FileSize != 0) {
				ep.Downloaded = dl
				ep.FileSize = size
				changed = true
			}
		}
	}
	if changed {
		_ = a.persistPodcastsLocked()
	}
	a.mu.Unlock()
}

func isAudioFilename(name string) bool {
	ext := strings.TrimPrefix(strings.ToLower(filepath.Ext(name)), ".")
	for _, okExt := range supportedDownloadExts {
		if ext == okExt {
			return true
		}
	}
	return false
}

func (a *App) scanDownloadedEpisodes() []DownloadedEpisode {
	type subMeta struct {
		feedTitle string
		epTitle   string
		audioURL  string
		duration  string
	}
	a.refreshDownloadIndex()
	byPath := make(map[string]subMeta)

	a.mu.RLock()
	podcasts := append([]PodcastFeed(nil), a.podcasts...)
	a.mu.RUnlock()

	for _, f := range podcasts {
		for _, ep := range f.Episodes {
			if p := a.findDownloadedEpisodePath(f.Title, ep.Title, ep.AudioURL); p != "" {
				clean := filepath.Clean(p)
				if _, exists := byPath[clean]; !exists {
					byPath[clean] = subMeta{
						feedTitle: f.Title,
						epTitle:   ep.Title,
						audioURL:  ep.AudioURL,
						duration:  ep.Duration,
					}
				}
			}
		}
	}

	a.dlIndexMu.RLock()
	out := make([]DownloadedEpisode, 0, len(a.dlIndexFiles))
	for clean, item := range a.dlIndexFiles {
		if meta, ok := byPath[clean]; ok {
			item.FeedTitle = meta.feedTitle
			item.Title = meta.epTitle
			item.AudioURL = meta.audioURL
			item.Duration = meta.duration
		}
		out = append(out, item)
	}
	a.dlIndexMu.RUnlock()

	sort.Slice(out, func(i, j int) bool {
		if out[i].ModTime != out[j].ModTime {
			return out[i].ModTime > out[j].ModTime
		}
		if out[i].FeedTitle != out[j].FeedTitle {
			return out[i].FeedTitle < out[j].FeedTitle
		}
		return out[i].Title < out[j].Title
	})
	return out
}

func (a *App) exportDownloadStatus() {
	cmdDir := a.uiCmdDir()
	_ = os.MkdirAll(cmdDir, 0755)
	statusPath := filepath.Join(cmdDir, "download_status")

	a.mu.RLock()
	tasks := make([]DownloadTask, 0, len(a.downloads))
	var activeCount, pausedCount, doneCount, failedCount int
	var curTask *DownloadTask
	for _, t := range a.downloads {
		cp := *t
		tasks = append(tasks, cp)
		switch cp.Status {
		case "downloading", "queued":
			activeCount++
			if cp.Status == "downloading" || curTask == nil {
				c := cp
				curTask = &c
			}
		case "paused":
			pausedCount++
		case "completed":
			doneCount++
		case "failed":
			failedCount++
		}
	}
	a.mu.RUnlock()

	sort.Slice(tasks, func(i, j int) bool {
		prio := func(s string) int {
			switch s {
			case "downloading":
				return 0
			case "queued":
				return 1
			case "paused":
				return 2
			case "failed":
				return 3
			case "completed":
				return 4
			default:
				return 5
			}
		}
		pi, pj := prio(tasks[i].Status), prio(tasks[j].Status)
		if pi != pj {
			return pi < pj
		}
		if tasks[i].UpdatedAt != tasks[j].UpdatedAt {
			return tasks[i].UpdatedAt > tasks[j].UpdatedAt
		}
		return tasks[i].Title < tasks[j].Title
	})

	state := "idle"
	pct := 0
	curFeed := ""
	curTitle := ""
	msg := "空闲"
	if curTask != nil {
		state = curTask.Status
		pct = int(curTask.Progress + 0.5)
		if pct < 0 {
			pct = 0
		}
		if pct > 100 {
			pct = 100
		}
		curFeed = cleanPipeField(curTask.FeedTitle)
		curTitle = cleanPipeField(curTask.Title)
		if curTask.Status == "downloading" {
			msg = fmt.Sprintf("下载中 %d%%", pct)
		} else {
			msg = "等待下载"
		}
	} else if pausedCount > 0 && failedCount == 0 && doneCount == 0 {
		state = "paused"
		msg = fmt.Sprintf("已暂停 %d 个", pausedCount)
	} else if failedCount > 0 && doneCount == 0 {
		state = "error"
		msg = fmt.Sprintf("%d 个下载失败", failedCount)
	} else if doneCount > 0 {
		state = "done"
		pct = 100
		msg = fmt.Sprintf("已完成 %d 个", doneCount)
	}

	var sb strings.Builder
	sb.WriteString(fmt.Sprintf("active=%d|done=%d|failed=%d|offline=%d|state=%s|pct=%d|feed=%s|title=%s|msg=%s\n",
		activeCount, doneCount, failedCount, a.dlOfflineCount.Load(), state, pct, curFeed, curTitle, cleanPipeField(msg)))
	for i, t := range tasks {
		if i >= 24 {
			break
		}
		p := int(t.Progress + 0.5)
		if p < 0 {
			p = 0
		}
		if p > 100 {
			p = 100
		}
		detail := ""
		if t.Status == "failed" && t.Error != "" {
			detail = cleanPipeField(t.Error)
		} else if t.Status == "completed" {
			sz := t.TotalBytes
			if sz <= 0 {
				sz = t.Written
			}
			if sz > 0 {
				detail = fmt.Sprintf("%.1fMB", float64(sz)/(1024*1024))
			}
		} else if t.TotalBytes > 0 {
			detail = fmt.Sprintf("%.1fMB/%.1fMB", float64(t.Written)/(1024*1024), float64(t.TotalBytes)/(1024*1024))
		} else if t.Written > 0 {
			detail = fmt.Sprintf("%.1fMB", float64(t.Written)/(1024*1024))
		}
		sb.WriteString(fmt.Sprintf("%s | %d | %s | %s | %s\n",
			t.Status, p, cleanPipeField(t.FeedTitle), cleanPipeField(t.Title), detail))
	}

	_ = os.WriteFile(statusPath+".next", []byte(sb.String()), 0644)
	_ = os.Rename(statusPath+".next", statusPath)
}

func cleanPipeField(s string) string {
	s = strings.ReplaceAll(s, "|", "-")
	s = strings.ReplaceAll(s, "\t", " ")
	s = strings.ReplaceAll(s, "\r", " ")
	s = strings.ReplaceAll(s, "\n", " ")
	return strings.TrimSpace(s)
}

func (a *App) DeleteDownloadedEpisode(podcastTitle, epTitle, audioURL, localPath string) error {
	target := strings.TrimSpace(localPath)
	if target != "" {
		if !a.isAllowedDownloadPath(target) {
			return errors.New("禁止删除下载目录以外的文件")
		}
		target = filepath.Clean(target)
	} else {
		target = a.findDownloadedEpisodePath(podcastTitle, epTitle, audioURL)
	}
	if target == "" {
		return errors.New("未找到对应的离线单集文件")
	}

	if err := os.Remove(target); err != nil && !os.IsNotExist(err) {
		return err
	}
	_ = os.Remove(target + ".part")
	// Remove parent feed directory if it became empty.
	parent := filepath.Dir(target)
	for _, root := range a.allowedDownloadDirs() {
		if filepath.Dir(parent) == root {
			_ = os.Remove(parent)
			break
		}
	}

	if a.log != nil {
		a.log.Infof("[Download] 已删除离线单集: %s (%s)", epTitle, target)
	}
	a.refreshDownloadIndex()

	cleanTarget := filepath.Clean(target)
	a.mu.Lock()
	for id, t := range a.downloads {
		if (t.Path != "" && filepath.Clean(t.Path) == cleanTarget) ||
			(audioURL != "" && t.AudioURL == audioURL) ||
			(epTitle != "" && t.Title == epTitle && (podcastTitle == "" || t.FeedTitle == podcastTitle)) {
			delete(a.downloads, id)
		}
	}
	changed := false
	for i := range a.podcasts {
		if podcastTitle != "" && a.podcasts[i].Title != podcastTitle {
			continue
		}
		for j := range a.podcasts[i].Episodes {
			ep := &a.podcasts[i].Episodes[j]
			if (audioURL != "" && ep.AudioURL == audioURL) ||
				(epTitle != "" && ep.Title == epTitle) {
				stillExists := a.findDownloadedEpisodePath(a.podcasts[i].Title, ep.Title, ep.AudioURL) != ""
				if !stillExists && (ep.Downloaded || ep.FileSize != 0) {
					ep.Downloaded = false
					ep.FileSize = 0
					changed = true
				}
			}
		}
	}
	if changed {
		_ = a.persistPodcastsLocked()
	}
	a.mu.Unlock()

	a.exportEpisodesText()
	a.exportDownloadsText()
	a.exportDownloadStatus()
	return nil
}

// --- Download ---

func downloadExt(raw string) string {
	ext := extFromURL(raw)
	if ext == "" {
		ext = "mp3"
	}
	return ext
}

func (a *App) matchPodcastEpisodeIDLocked(podcastTitle, epTitle, audioURL string) string {
	for _, f := range a.podcasts {
		if podcastTitle != "" && f.Title != podcastTitle {
			continue
		}
		for _, ep := range f.Episodes {
			if (audioURL != "" && ep.AudioURL == audioURL) || (epTitle != "" && ep.Title == epTitle) {
				if ep.ID != "" {
					return ep.ID
				}
			}
		}
	}
	return ""
}

func (a *App) findDownloadTaskIDLocked(feedTitle, epTitle string) string {
	wantFeed := cleanPipeField(feedTitle)
	wantTitle := cleanPipeField(epTitle)
	if wantTitle == "" {
		return ""
	}
	for id, t := range a.downloads {
		if cleanPipeField(t.Title) == wantTitle &&
			(wantFeed == "" || cleanPipeField(t.FeedTitle) == wantFeed) {
			return id
		}
	}
	for id, t := range a.downloads {
		if strings.HasPrefix(cleanPipeField(t.Title), wantTitle) &&
			(wantFeed == "" || cleanPipeField(t.FeedTitle) == wantFeed) {
			return id
		}
	}
	return ""
}

func (a *App) cancelActiveDownloadIfMatch(epID string) {
	a.dlActiveMu.Lock()
	cancel := a.dlActiveCancel
	match := a.dlActiveID == epID && cancel != nil
	a.dlActiveMu.Unlock()
	if match {
		cancel()
	}
}

func (a *App) PauseDownloadTask(feedTitle, epTitle string) {
	a.mu.Lock()
	epID := a.findDownloadTaskIDLocked(feedTitle, epTitle)
	if epID == "" {
		a.mu.Unlock()
		return
	}
	t := a.downloads[epID]
	if t.Status != "downloading" && t.Status != "queued" {
		a.mu.Unlock()
		return
	}
	if a.dlPausedIDs == nil {
		a.dlPausedIDs = make(map[string]bool)
	}
	a.dlPausedIDs[epID] = true
	t.Status = "paused"
	t.Error = ""
	t.UpdatedAt = time.Now().Unix()
	title := t.Title
	a.mu.Unlock()

	a.cancelActiveDownloadIfMatch(epID)
	if a.log != nil {
		a.log.Infof("[Download] 已暂停下载: %s", title)
	}
	a.exportDownloadStatus()
}

func (a *App) PauseAllDownloads() int {
	a.mu.Lock()
	if a.dlPausedIDs == nil {
		a.dlPausedIDs = make(map[string]bool)
	}
	var pausedIDs []string
	now := time.Now().Unix()
	for id, t := range a.downloads {
		if t == nil {
			continue
		}
		if t.Status == "downloading" || t.Status == "queued" {
			a.dlPausedIDs[id] = true
			t.Status = "paused"
			t.Error = ""
			t.UpdatedAt = now
			pausedIDs = append(pausedIDs, id)
		}
	}
	a.mu.Unlock()

	if len(pausedIDs) == 0 {
		return 0
	}
	a.dlActiveMu.Lock()
	cancel := a.dlActiveCancel
	activeID := a.dlActiveID
	a.dlActiveMu.Unlock()
	if cancel != nil {
		for _, id := range pausedIDs {
			if id == activeID {
				cancel()
				break
			}
		}
	}
	if a.log != nil {
		a.log.Infof("[Download] 已全部暂停下载 (%d 项)", len(pausedIDs))
	}
	a.exportDownloadStatus()
	return len(pausedIDs)
}

func (a *App) ResumeDownloadTask(feedTitle, epTitle string) {
	a.mu.Lock()
	epID := a.findDownloadTaskIDLocked(feedTitle, epTitle)
	if epID == "" {
		a.mu.Unlock()
		return
	}
	t := a.downloads[epID]
	if t.Status != "paused" && t.Status != "failed" && t.Status != "cancelled" {
		a.mu.Unlock()
		return
	}
	if a.dlPausedIDs != nil {
		delete(a.dlPausedIDs, epID)
	}
	t.Status = "queued"
	t.Error = ""
	t.UpdatedAt = time.Now().Unix()
	req := downloadRequest{
		podcastTitle: t.FeedTitle,
		epTitle:      t.Title,
		audioURL:     t.AudioURL,
		epID:         epID,
	}
	a.mu.Unlock()

	a.ensureDownloadWorker()
	a.exportDownloadStatus()
	select {
	case a.dlQueue <- req:
		if a.log != nil {
			a.log.Infof("[Download] 继续下载: %s", req.epTitle)
		}
	default:
		a.failDownload(epID, errors.New("下载队列已满，请稍后再试"))
	}
}

func (a *App) DeleteDownloadTask(feedTitle, epTitle string) {
	a.mu.Lock()
	epID := a.findDownloadTaskIDLocked(feedTitle, epTitle)
	if epID == "" {
		a.mu.Unlock()
		return
	}
	cp := *a.downloads[epID]
	delete(a.downloads, epID)
	if a.dlPausedIDs != nil {
		delete(a.dlPausedIDs, epID)
	}
	a.mu.Unlock()

	a.cancelActiveDownloadIfMatch(epID)
	if cp.Status != "completed" && cp.Path != "" {
		partPath := cp.Path + ".part"
		if a.isAllowedDownloadPath(partPath) {
			_ = os.Remove(partPath)
			parent := filepath.Dir(cp.Path)
			for _, root := range a.allowedDownloadDirs() {
				if filepath.Dir(parent) == root {
					_ = os.Remove(parent)
					break
				}
			}
		}
	}
	if a.log != nil {
		a.log.Infof("[Download] 已删除下载任务: %s", cp.Title)
	}
	a.exportDownloadStatus()
}

func (a *App) DownloadEpisode(podcastTitle, epTitle, audioURL, epID string) {
	if err := validateHTTPURL(audioURL); err != nil {
		if a.log != nil {
			a.log.Warnf("拒绝下载非法地址: %v", err)
		}
		return
	}
	if looksLikeHLSURL(audioURL) {
		if a.log != nil {
			a.log.Warnf("暂不支持直接下载 HLS 单集: %s", epTitle)
		}
		return
	}
	a.ensureDownloadWorker()

	a.mu.Lock()
	if epID == "" {
		epID = a.matchPodcastEpisodeIDLocked(podcastTitle, epTitle, audioURL)
	}
	if epID == "" {
		epID = "ep_" + stableHash(audioURL, 16)
	}
	if a.dlPausedIDs != nil {
		delete(a.dlPausedIDs, epID)
	}
	var prevWritten, prevTotal int64
	var prevProgress float64
	if existing, exists := a.downloads[epID]; exists {
		if existing.Status == "queued" || existing.Status == "downloading" {
			a.mu.Unlock()
			return
		}
		if existing.Status == "paused" {
			prevWritten = existing.Written
			prevTotal = existing.TotalBytes
			prevProgress = existing.Progress
		}
	}
	targetDir := filepath.Join(a.downloadDir(), sanitizeFilename(podcastTitle))
	destFile := filepath.Join(targetDir, sanitizeFilename(epTitle)+"."+downloadExt(audioURL))
	task := &DownloadTask{
		EpisodeID:  epID,
		FeedTitle:  podcastTitle,
		Title:      epTitle,
		AudioURL:   audioURL,
		Progress:   prevProgress,
		Written:    prevWritten,
		TotalBytes: prevTotal,
		Status:     "queued",
		Path:       destFile,
		UpdatedAt:  time.Now().Unix(),
	}
	a.downloads[epID] = task
	a.mu.Unlock()

	a.exportDownloadStatus()
	select {
	case a.dlQueue <- downloadRequest{
		podcastTitle: podcastTitle,
		epTitle:      epTitle,
		audioURL:     audioURL,
		epID:         epID,
	}:
	default:
		a.failDownload(epID, errors.New("下载队列已满，请稍后再试"))
	}
}

func (a *App) runDownloadTask(req downloadRequest) {
	a.dlWg.Add(1)
	defer a.dlWg.Done()

	podcastTitle := req.podcastTitle
	epTitle := req.epTitle
	audioURL := req.audioURL
	epID := req.epID

	defer func() {
		if r := recover(); r != nil {
			a.updateDownload(epID, func(t *DownloadTask) {
				t.Status = "failed"
				t.Error = fmt.Sprintf("panic: %v", r)
				t.UpdatedAt = time.Now().Unix()
			})
			a.exportDownloadStatus()
			if a.log != nil {
				a.log.Errorf("下载 panic: %v", r)
			}
		}
	}()

	a.mu.RLock()
	taskNow, exists := a.downloads[epID]
	pausedBeforeStart := !exists || (a.dlPausedIDs != nil && a.dlPausedIDs[epID]) || taskNow.Status == "paused"
	a.mu.RUnlock()
	if pausedBeforeStart {
		return
	}

	targetDir := filepath.Join(a.downloadDir(), sanitizeFilename(podcastTitle))
	if err := os.MkdirAll(targetDir, 0755); err != nil {
		a.failDownload(epID, err)
		return
	}
	ext := downloadExt(audioURL)
	destFile := filepath.Join(targetDir, sanitizeFilename(epTitle)+"."+ext)
	if existingPath := a.findDownloadedEpisodePath(podcastTitle, epTitle, audioURL); existingPath != "" {
		destFile = existingPath
	}

	if st, err := os.Stat(destFile); err == nil && st.Size() > 0 {
		if a.log != nil {
			a.log.Infof("[Download] 已存在跳过: %s -> %s (%d 字节)", epTitle, destFile, st.Size())
		}
		a.updateDownload(epID, func(t *DownloadTask) {
			t.Status = "completed"
			t.Progress = 100
			t.Written = st.Size()
			t.TotalBytes = st.Size()
			t.Path = destFile
			t.Error = ""
			t.UpdatedAt = time.Now().Unix()
		})
		a.markEpisodeDownloaded(podcastTitle, epTitle, audioURL, epID, st.Size())
		a.exportEpisodesText()
		a.exportDownloadsText()
		a.exportDownloadStatus()
		return
	}

	const minFreeReserve = uint64(64 << 20)
	if freeBytes, known, ferr := freeSpaceBytes(targetDir); ferr == nil && known && freeBytes < minFreeReserve {
		a.failDownload(epID, fmt.Errorf("存储空间不足（剩余 %.1fMB，至少需 64MB）", float64(freeBytes)/(1024*1024)))
		return
	}

	a.updateDownload(epID, func(t *DownloadTask) {
		t.Status = "downloading"
		t.Error = ""
		t.Path = destFile
		t.UpdatedAt = time.Now().Unix()
	})
	a.exportDownloadStatus()

	tempFile := destFile + ".part"
	ctx, cancel := context.WithTimeout(a.ctx, 30*time.Minute)
	a.dlActiveMu.Lock()
	a.dlActiveID = epID
	a.dlActiveCancel = cancel
	a.dlActiveMu.Unlock()
	defer func() {
		a.dlActiveMu.Lock()
		if a.dlActiveID == epID {
			a.dlActiveID = ""
			a.dlActiveCancel = nil
		}
		a.dlActiveMu.Unlock()
		cancel()
	}()

	var resumeOffset int64
	if st, serr := os.Stat(tempFile); serr == nil && st.Size() > 0 {
		resumeOffset = st.Size()
	}

	var resp *http.Response
	var err error
	var written int64
	var out *os.File

	if resumeOffset > 0 {
		if a.log != nil {
			a.log.Infof("[Download] 断点续传: %s (已下载 %.1fMB)", epTitle, float64(resumeOffset)/(1024*1024))
		}
		resp, err = a.openUpstream(ctx, audioURL, fmt.Sprintf("bytes=%d-", resumeOffset))
		if err == nil && resp.StatusCode == http.StatusPartialContent {
			written = resumeOffset
			out, err = os.OpenFile(tempFile, os.O_WRONLY|os.O_APPEND, 0644)
			if err != nil {
				resp.Body.Close()
				a.failDownload(epID, err)
				return
			}
		} else if err == nil {
			written = 0
			out, err = os.Create(tempFile)
			if err != nil {
				resp.Body.Close()
				a.failDownload(epID, err)
				return
			}
		} else if ctx.Err() == nil {
			_ = os.Remove(tempFile)
			resumeOffset = 0
			if a.log != nil {
				a.log.Infof("[Download] 开始下载: %s -> %s", epTitle, destFile)
			}
			resp, err = a.openUpstream(ctx, audioURL, "")
		}
	} else {
		if a.log != nil {
			a.log.Infof("[Download] 开始下载: %s -> %s", epTitle, destFile)
		}
		resp, err = a.openUpstream(ctx, audioURL, "")
	}

	if err != nil {
		a.mu.RLock()
		_, stillExists := a.downloads[epID]
		isPaused := a.dlPausedIDs != nil && a.dlPausedIDs[epID]
		a.mu.RUnlock()
		if !stillExists || isPaused {
			return
		}
		a.failDownload(epID, err)
		return
	}
	defer resp.Body.Close()
	ct := normalizeContentType(resp.Header.Get("Content-Type"))
	if ct == "text/html" {
		if out != nil {
			_ = out.Close()
		}
		a.failDownload(epID, errors.New("下载地址返回网页而不是音频"))
		return
	}
	total := resp.ContentLength
	if written > 0 && total > 0 {
		total += written
	}
	remaining := total - written
	if remaining > 0 {
		if freeBytes, known, ferr := freeSpaceBytes(targetDir); ferr == nil && known && uint64(remaining)+(32<<20) > freeBytes {
			if out != nil {
				_ = out.Close()
			}
			a.failDownload(epID, fmt.Errorf("存储空间不足（需 %.1fMB，剩余 %.1fMB）",
				float64(remaining)/(1024*1024), float64(freeBytes)/(1024*1024)))
			return
		}
	}
	if out == nil {
		out, err = os.Create(tempFile)
		if err != nil {
			a.failDownload(epID, err)
			return
		}
	}
	a.updateDownload(epID, func(t *DownloadTask) {
		t.TotalBytes = total
		t.Written = written
		if total > 0 {
			t.Progress = float64(written) / float64(total) * 100
		}
		t.UpdatedAt = time.Now().Unix()
	})
	a.exportDownloadStatus()

	bw := bufio.NewWriterSize(out, 128<<10)
	buf := make([]byte, 64<<10)
	lastUpdate := time.Now()
	for {
		chunkStart := time.Now()
		n, er := resp.Body.Read(buf)
		if n > 0 {
			nw, ew := bw.Write(buf[:n])
			written += int64(nw)
			if ew != nil {
				err = ew
				break
			}
			if time.Since(lastUpdate) > 500*time.Millisecond {
				a.updateDownload(epID, func(t *DownloadTask) {
					t.Written = written
					if total > 0 {
						t.Progress = float64(written) / float64(total) * 100
					}
					t.UpdatedAt = time.Now().Unix()
				})
				a.exportDownloadStatus()
				lastUpdate = time.Now()
			}
			if limitKBps := a.getPlayDownloadLimitKBps(); limitKBps > 0 {
				if snap := a.session.snapshot(); snap.Active && !snap.Paused && nw > 0 {
					targetDur := time.Duration(nw) * time.Second / time.Duration(limitKBps*1024)
					if elapsed := time.Since(chunkStart); elapsed < targetDur {
						timer := time.NewTimer(targetDur - elapsed)
						select {
						case <-ctx.Done():
							timer.Stop()
							err = ctx.Err()
						case <-timer.C:
						}
						if err != nil {
							break
						}
					}
				}
			}
		}
		if er != nil {
			if er != io.EOF {
				err = er
			}
			break
		}
	}
	flushErr := bw.Flush()
	if err == nil {
		err = flushErr
	}
	closeErr := out.Close()
	if err == nil {
		err = closeErr
	}
	if err != nil {
		a.mu.RLock()
		_, stillExists := a.downloads[epID]
		isPaused := a.dlPausedIDs != nil && a.dlPausedIDs[epID]
		a.mu.RUnlock()
		if !stillExists {
			_ = os.Remove(tempFile)
			return
		}
		if isPaused {
			a.updateDownload(epID, func(t *DownloadTask) {
				t.Status = "paused"
				t.Written = written
				if total > 0 {
					t.Progress = float64(written) / float64(total) * 100
				}
				t.Error = ""
				t.UpdatedAt = time.Now().Unix()
			})
			a.exportDownloadStatus()
			return
		}
		_ = os.Remove(tempFile)
		if ctx.Err() != nil && a.ctx != nil && a.ctx.Err() != nil {
			a.updateDownload(epID, func(t *DownloadTask) {
				t.Status = "cancelled"
				t.Error = "退出菜单已取消"
				t.UpdatedAt = time.Now().Unix()
			})
			return
		}
		a.failDownload(epID, err)
		return
	}
	if err := os.Rename(tempFile, destFile); err != nil {
		_ = os.Remove(tempFile)
		a.failDownload(epID, err)
		return
	}
	a.refreshDownloadIndex()
	a.updateDownload(epID, func(t *DownloadTask) {
		t.Progress = 100
		t.Written = written
		t.Status = "completed"
		t.Error = ""
		t.Path = destFile
		if t.TotalBytes <= 0 {
			t.TotalBytes = written
		}
		t.UpdatedAt = time.Now().Unix()
	})
	if a.log != nil {
		a.log.Infof("下载完成: %s -> %s (%d 字节)", epTitle, destFile, written)
	}

	a.markEpisodeDownloaded(podcastTitle, epTitle, audioURL, epID, written)
	a.cacheFeedCoverForOffline(podcastTitle)
	a.exportEpisodesText()
	a.exportDownloadsText()
	a.exportDownloadStatus()
}

func (a *App) markEpisodeDownloaded(podcastTitle, epTitle, audioURL, epID string, size int64) {
	a.mu.Lock()
	changed := false
	for i := range a.podcasts {
		if podcastTitle != "" && a.podcasts[i].Title != podcastTitle {
			continue
		}
		for j := range a.podcasts[i].Episodes {
			ep := &a.podcasts[i].Episodes[j]
			matched := ep.ID == epID || (audioURL != "" && ep.AudioURL == audioURL)
			if !matched && podcastTitle != "" && a.podcasts[i].Title == podcastTitle && epTitle != "" && ep.Title == epTitle {
				matched = true
			}
			if matched {
				if !ep.Downloaded || ep.FileSize != size {
					ep.Downloaded = true
					ep.FileSize = size
					changed = true
				}
			}
		}
	}
	if changed {
		_ = a.persistPodcastsLocked()
	}
	a.mu.Unlock()
}

func (a *App) updateDownload(id string, fn func(*DownloadTask)) {
	a.mu.Lock()
	defer a.mu.Unlock()
	if t, ok := a.downloads[id]; ok {
		fn(t)
	}
}

func (a *App) failDownload(id string, err error) {
	a.updateDownload(id, func(t *DownloadTask) {
		t.Status = "failed"
		t.Error = err.Error()
		t.UpdatedAt = time.Now().Unix()
	})
	a.exportDownloadStatus()
	if a.log != nil {
		a.log.Warnf("下载失败: %v", err)
	}
}

// --- Radio Browser search ---

func (a *App) SearchRadioBrowser(ctx context.Context, query string) ([]RadioStation, error) {
	query = strings.TrimSpace(query)
	if query == "" {
		return []RadioStation{}, nil
	}
	servers := []string{
		"https://de1.api.radio-browser.info",
		"https://de2.api.radio-browser.info",
	}
	var lastErr error
	for _, server := range servers {
		u := fmt.Sprintf("%s/json/stations/search?name=%s&limit=30&hidebroken=true&order=votes&reverse=true", server, url.QueryEscape(query))
		req, err := http.NewRequestWithContext(ctx, http.MethodGet, u, nil)
		if err != nil {
			lastErr = err
			continue
		}
		req.Header.Set("User-Agent", userAgent)
		req.Header.Set("Accept", "application/json")
		resp, err := a.doWithFallback(req)
		if err != nil {
			lastErr = err
			continue
		}
		data, rerr := io.ReadAll(io.LimitReader(resp.Body, 4<<20))
		resp.Body.Close()
		if rerr != nil {
			lastErr = rerr
			continue
		}
		if resp.StatusCode < 200 || resp.StatusCode >= 300 {
			lastErr = fmt.Errorf("%s 返回 HTTP %d", server, resp.StatusCode)
			continue
		}
		var raw []struct {
			StationUUID string `json:"stationuuid"`
			Name        string `json:"name"`
			URL         string `json:"url"`
			URLResolved string `json:"url_resolved"`
			Favicon     string `json:"favicon"`
			CountryCode string `json:"countrycode"`
			Bitrate     int    `json:"bitrate"`
			Codec       string `json:"codec"`
			Tags        string `json:"tags"`
		}
		if err := json.Unmarshal(data, &raw); err != nil {
			lastErr = err
			continue
		}
		seen := make(map[string]bool)
		out := make([]RadioStation, 0, len(raw))
		for _, r := range raw {
			rawURL := strings.TrimSpace(r.URLResolved)
			if rawURL == "" {
				rawURL = strings.TrimSpace(r.URL)
			}
			if rawURL == "" || seen[rawURL] {
				continue
			}
			seen[rawURL] = true
			cat := "搜索结果"
			if tags := strings.Split(r.Tags, ","); len(tags) > 0 && strings.TrimSpace(tags[0]) != "" {
				cat = strings.TrimSpace(tags[0])
			} else if r.CountryCode != "" {
				cat = strings.ToUpper(r.CountryCode)
			}
			out = append(out, RadioStation{
				ID:       "rb_" + stableHash(r.StationUUID+rawURL, 12),
				Name:     strings.TrimSpace(r.Name),
				URL:      rawURL,
				Category: cat,
				Favicon:  r.Favicon,
				Bitrate:  r.Bitrate,
				Codec:    r.Codec,
			})
		}
		a.log.Infof("Radio Browser 搜索 %q 返回 %d 个结果", query, len(out))
		return out, nil
	}
	if lastErr == nil {
		lastErr = errors.New("没有可用的 Radio Browser 服务器")
	}
	return nil, lastErr
}

// --- Utilities ---

var (
	htmlScriptRE = regexp.MustCompile(`(?is)<(script|style)[^>]*>.*?</(script|style)>`)
	htmlTagRE    = regexp.MustCompile(`(?s)<[^>]*>`)
	spaceRE      = regexp.MustCompile(`\s+`)
)

func cleanHTML(s string) string {
	if strings.TrimSpace(s) == "" {
		return ""
	}
	s = htmlScriptRE.ReplaceAllString(s, " ")
	s = htmlTagRE.ReplaceAllString(s, " ")
	s = html.UnescapeString(s)
	s = strings.ReplaceAll(s, "\u00a0", " ")
	s = spaceRE.ReplaceAllString(s, " ")
	s = strings.TrimSpace(s)
	if len([]rune(s)) > 400 {
		r := []rune(s)
		s = string(r[:400]) + "…"
	}
	return s
}

func sanitizeFilename(name string) string {
	name = strings.TrimSpace(name)
	name = strings.Map(func(r rune) rune {
		if r < 0x20 || r == 0x7f {
			return '_'
		}
		return r
	}, name)
	r := strings.NewReplacer("/", "_", "\\", "_", ":", "_", "*", "_", "?", "_", "\"", "_", "<", "_", ">", "_", "|", "_", "#", "_", "%", "_", "\x00", "_")
	name = r.Replace(name)
	name = strings.Trim(name, " .")
	if name == "" {
		name = "未命名"
	}
	// Keep filenames comfortably below ext4's 255-byte component limit.
	for len([]byte(name)) > 150 {
		r := []rune(name)
		if len(r) <= 1 {
			break
		}
		name = string(r[:len(r)-1])
	}
	return name
}

func formatDate(d string) string {
	d = strings.TrimSpace(d)
	if d == "" {
		return ""
	}
	formats := []string{
		time.RFC1123Z, time.RFC1123, time.RFC822Z, time.RFC822,
		time.RFC3339, "2006-01-02T15:04:05Z07:00", "2006-01-02 15:04:05",
		"Mon, 2 Jan 2006 15:04:05 -0700", "Mon, 2 Jan 2006 15:04:05 MST",
	}
	for _, f := range formats {
		if t, err := time.Parse(f, d); err == nil {
			return t.Format("2006-01-02")
		}
	}
	if len([]rune(d)) > 30 {
		r := []rune(d)
		return string(r[:30])
	}
	return d
}

func formatDuration(d string) string {
	d = strings.TrimSpace(d)
	if d == "" {
		return ""
	}
	if strings.Contains(d, ":") {
		return d
	}
	if f, err := strconv.ParseFloat(d, 64); err == nil && f >= 0 {
		sec := int(f)
		h := sec / 3600
		m := (sec % 3600) / 60
		s := sec % 60
		if h > 0 {
			return fmt.Sprintf("%d:%02d:%02d", h, m, s)
		}
		return fmt.Sprintf("%d:%02d", m, s)
	}
	return d
}

func minInt(a, b int) int {
	if a < b {
		return a
	}
	return b
}

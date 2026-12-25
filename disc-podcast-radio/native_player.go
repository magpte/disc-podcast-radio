package main

import (
	"bufio"
	"context"
	"errors"
	"fmt"
	"net"
	"strconv"
	"strings"
	"time"
)

type nativeStatus struct {
	State    string
	PosSec   int
	DurSec   int
	Volume   int
	BTActive bool
	ErrMsg   string
}

func sanitizeIPCField(s string) string {
	s = strings.ReplaceAll(s, "\t", " ")
	s = strings.ReplaceAll(s, "\r", " ")
	s = strings.ReplaceAll(s, "\n", " ")
	return strings.TrimSpace(s)
}

func (a *App) isNativeMode() bool {
	return strings.EqualFold(strings.TrimSpace(a.playerMode), "native")
}

func (a *App) nativeSockPath() string {
	if strings.TrimSpace(a.nativeSock) != "" {
		return strings.TrimSpace(a.nativeSock)
	}
	return "/tmp/disc-podcast-radio/player.sock"
}

func (a *App) nativeSend(ctx context.Context, line string) (string, error) {
	if ctx == nil {
		ctx = context.Background()
	}
	sock := a.nativeSockPath()
	d := net.Dialer{Timeout: 2 * time.Second}
	conn, err := d.DialContext(ctx, "unix", sock)
	if err != nil {
		return "", fmt.Errorf("连接原生播放器失败 (%s): %w", sock, err)
	}
	defer conn.Close()

	if dl, ok := ctx.Deadline(); ok {
		_ = conn.SetDeadline(dl)
	} else {
		_ = conn.SetDeadline(time.Now().Add(3 * time.Second))
	}

	if _, err := conn.Write([]byte(line + "\n")); err != nil {
		return "", fmt.Errorf("发送原生播放指令失败: %w", err)
	}

	reader := bufio.NewReaderSize(conn, 4096)
	resp, err := reader.ReadString('\n')
	if err != nil && resp == "" {
		return "", fmt.Errorf("读取原生播放响应失败: %w", err)
	}
	resp = strings.TrimSpace(resp)
	if strings.HasPrefix(resp, "ERR\t") {
		return "", errors.New(strings.TrimPrefix(resp, "ERR\t"))
	}
	if resp == "ERR" {
		return "", errors.New("原生播放器返回错误")
	}
	return resp, nil
}

func (a *App) nativePlay(ctx context.Context, playTarget, mediaType, title, subtitle string, resumeSec, durationSec int) error {
	if resumeSec < 0 {
		resumeSec = 0
	}
	if durationSec < 0 {
		durationSec = 0
	}
	cmd := fmt.Sprintf("PLAY\t%s\t%s\t%s\t%s\t%d\t%d",
		sanitizeIPCField(playTarget),
		sanitizeIPCField(mediaType),
		sanitizeIPCField(title),
		sanitizeIPCField(subtitle),
		resumeSec,
		durationSec,
	)
	_, err := a.nativeSend(ctx, cmd)
	return err
}

func (a *App) nativePause(ctx context.Context) error {
	_, err := a.nativeSend(ctx, "PAUSE")
	return err
}

func (a *App) nativeResume(ctx context.Context) error {
	_, err := a.nativeSend(ctx, "RESUME")
	return err
}

func (a *App) nativeStop(ctx context.Context) error {
	_, err := a.nativeSend(ctx, "STOP")
	return err
}

func (a *App) nativeCancel(ctx context.Context) error {
	_, err := a.nativeSend(ctx, "CANCEL")
	return err
}

func (a *App) nativeSeek(ctx context.Context, sec int) error {
	if sec < 0 {
		sec = 0
	}
	_, err := a.nativeSend(ctx, fmt.Sprintf("SEEK\t%d", sec))
	return err
}

func (a *App) nativeSetVolume(ctx context.Context, vol int) error {
	if vol < 0 {
		vol = 0
	}
	if vol > 100 {
		vol = 100
	}
	_, err := a.nativeSend(ctx, fmt.Sprintf("VOLUME\t%d", vol))
	return err
}

func (a *App) nativeReportError(ctx context.Context, msg string) {
	msg = sanitizeIPCField(msg)
	if msg == "" {
		msg = "播放失败"
	}
	_, _ = a.nativeSend(ctx, "ERROR\t"+msg)
}

func parseNativeStatus(line string) (nativeStatus, error) {
	parts := strings.Split(strings.TrimSpace(line), "\t")
	if len(parts) < 6 || parts[0] != "STATE" {
		return nativeStatus{}, fmt.Errorf("无效的原生播放器状态响应: %q", line)
	}
	pos, _ := strconv.Atoi(parts[2])
	dur, _ := strconv.Atoi(parts[3])
	vol, _ := strconv.Atoi(parts[4])
	bt := parts[5] == "1" || strings.EqualFold(parts[5], "true")
	errMsg := ""
	if len(parts) >= 7 {
		errMsg = strings.Join(parts[6:], " ")
	}
	return nativeStatus{
		State:    strings.ToUpper(strings.TrimSpace(parts[1])),
		PosSec:   pos,
		DurSec:   dur,
		Volume:   vol,
		BTActive: bt,
		ErrMsg:   errMsg,
	}, nil
}

func (a *App) nativeGetStatus(ctx context.Context) (nativeStatus, error) {
	line, err := a.nativeSend(ctx, "STATUS")
	if err != nil {
		return nativeStatus{}, err
	}
	return parseNativeStatus(line)
}

func (a *App) PausePlay() error {
	if !a.isNativeMode() {
		r := a.currentRenderer()
		if r == nil {
			return errors.New("播放器未就绪")
		}
		ctx, cancel := context.WithTimeout(a.ctx, 4*time.Second)
		defer cancel()
		if err := a.pauseRenderer(ctx, r); err != nil {
			return err
		}
		a.session.setPaused(true)
		a.mu.Lock()
		a.status.Playing = false
		a.status.RendererState = "PAUSED_PLAYBACK"
		a.status.UpdatedAt = time.Now().Format("2006-01-02 15:04:05")
		a.mu.Unlock()
		return nil
	}
	ctx, cancel := context.WithTimeout(a.ctx, 3*time.Second)
	defer cancel()
	if err := a.nativePause(ctx); err != nil {
		return err
	}
	a.session.setPaused(true)
	a.captureCurrentBreakpoint("pause")
	a.mu.Lock()
	a.status.Playing = false
	a.status.RendererState = "PAUSED_PLAYBACK"
	a.status.UpdatedAt = time.Now().Format("2006-01-02 15:04:05")
	pType := a.status.Type
	pos := a.status.Position
	dur := a.status.Duration
	a.mu.Unlock()
	a.broadcastPlaybackState(pType, pos, dur, false)
	return nil
}

func (a *App) ResumePlay() error {
	if !a.isNativeMode() {
		r := a.currentRenderer()
		if r == nil {
			return errors.New("播放器未就绪")
		}
		ctx, cancel := context.WithTimeout(a.ctx, 4*time.Second)
		defer cancel()
		if err := a.rendererPlay(ctx, r); err != nil {
			return err
		}
		a.session.setPaused(false)
		a.mu.Lock()
		a.status.Playing = true
		a.status.RendererState = "PLAYING"
		a.status.UpdatedAt = time.Now().Format("2006-01-02 15:04:05")
		a.mu.Unlock()
		return nil
	}
	ctx, cancel := context.WithTimeout(a.ctx, 3*time.Second)
	defer cancel()
	if err := a.nativeResume(ctx); err != nil {
		return err
	}
	a.session.setPaused(false)
	a.mu.Lock()
	a.status.Playing = true
	a.status.RendererState = "PLAYING"
	a.status.UpdatedAt = time.Now().Format("2006-01-02 15:04:05")
	pType := a.status.Type
	pos := a.status.Position
	dur := a.status.Duration
	a.mu.Unlock()
	a.broadcastPlaybackState(pType, pos, dur, true)
	return nil
}

func (a *App) nativeStatusLoop() {
	ticker := time.NewTicker(1 * time.Second)
	defer ticker.Stop()

	var lastBreakpointSave time.Time
	var lastState string

	for {
		select {
		case <-a.ctx.Done():
			return
		case <-ticker.C:
		}

		ctx, cancel := context.WithTimeout(a.ctx, 1200*time.Millisecond)
		ns, err := a.nativeGetStatus(ctx)
		cancel()
		if err != nil {
			continue
		}

		now := time.Now()
		a.pollNativeTick(ns, now, &lastState, &lastBreakpointSave)
	}
}

func (a *App) pollNativeTick(ns nativeStatus, now time.Time, lastState *string, lastBreakpointSave *time.Time) {
	sess := a.session.snapshot()

	mappedState := ns.State
	playing := false
	switch ns.State {
	case "PLAYING":
		playing = true
		mappedState = "PLAYING"
	case "PAUSED":
		mappedState = "PAUSED_PLAYBACK"
	case "CONNECTING":
		mappedState = "CONNECTING"
	case "FINISHED":
		mappedState = "STOPPED"
	case "ERROR":
		mappedState = "ERROR"
	default:
		mappedState = "STOPPED"
	}

	pos := ns.PosSec
	if pos < 0 {
		pos = 0
	}
	dur := ns.DurSec
	if dur <= 0 {
		dur = sess.Duration
	} else if sess.Duration > 0 {
		dur = sanitizeDuration(sess.Duration, dur)
	}

	a.mu.Lock()
	a.status.Playing = playing
	a.status.RendererState = mappedState
	if ns.Volume >= 0 && ns.Volume <= 100 {
		a.status.Volume = ns.Volume
	}
	if ns.State == "PLAYING" || ns.State == "PAUSED" {
		a.status.Position = pos
		a.status.PositionStr = formatDisplayTime(pos)
	}
	if dur > 0 {
		a.status.Duration = dur
		a.status.DurationStr = formatDisplayTime(dur)
	}
	if ns.State == "ERROR" {
		if *lastState != "ERROR" && a.log != nil {
			a.log.Warnf("[Native] 播放器报错: %s (title=%s)", ns.ErrMsg, sess.Title)
		}
		a.status.Error = ns.ErrMsg
	} else if ns.State == "PLAYING" || ns.State == "CONNECTING" {
		a.status.Error = ""
	}
	a.status.UpdatedAt = now.Format("2006-01-02 15:04:05")
	pType := a.status.Type
	stPos := a.status.Position
	stDur := a.status.Duration
	a.mu.Unlock()

	if sess.Active {
		switch ns.State {
		case "PLAYING":
			a.session.markPlaying(now)
			a.session.markAudioStarted(now)
			a.session.setPaused(false)
			a.session.update(pos, dur, now)
			if sess.MediaType == "podcast" && pos >= 5 && !durationReachedEnd(pos, dur) {
				a.setBreakpoint(sess.StreamURL, sess.Title, pos, dur, sess.Subtitle)
				if lastBreakpointSave.IsZero() || now.Sub(*lastBreakpointSave) >= 15*time.Second {
					*lastBreakpointSave = now
					go func() {
						if err := a.saveBreakpoints(); err != nil && a.log != nil {
							a.log.Warnf("保存播客断点记忆失败: %v", err)
						}
					}()
				}
			}
		case "PAUSED":
			a.session.setPaused(true)
			a.session.update(pos, dur, now)
			if sess.MediaType == "podcast" && *lastState != "PAUSED" && pos >= 5 && !durationReachedEnd(pos, dur) {
				a.setBreakpoint(sess.StreamURL, sess.Title, pos, dur, sess.Subtitle)
				*lastBreakpointSave = now
				_ = a.saveBreakpoints()
			}
		case "FINISHED":
			if sess.MediaType == "podcast" && *lastState != "FINISHED" {
				a.clearBreakpoint(sess.StreamURL, sess.Title, sess.Subtitle)
				_ = a.saveBreakpoints()
				if a.log != nil {
					a.log.Infof("[Breakpoint] 播客单集已播完，已清除断点: %s / %s", sess.Title, sess.Subtitle)
				}
			}
			a.session.stop()
		case "STOPPED":
			if *lastState == "PLAYING" || *lastState == "PAUSED" {
				a.captureCurrentBreakpointSync("native-stopped")
				a.session.stop()
			}
		}
	}

	*lastState = ns.State
	a.broadcastPlaybackState(pType, stPos, stDur, playing)
}

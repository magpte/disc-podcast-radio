# DISC Podcast & Radio (播客与网络收音机 v4.1.5)

SNOWSKY / 飞傲 DISC 官方 **V2.73** 固件第三方应用（纯 C 单进程架构，免刷机 TF 卡安装；已于 v3.0.0 弃用 DISI-02 V2.57 官改固件版及 Go 后端）。

---

## ⚡ 开发者与 AI 接力必读

如果你是接力开发的大模型 (AI) 或开发者，**在修改代码前请务必先查阅核心档案**：
- **[系统架构与 AI 接力全景技术手册](../docs/AI_HANDOVER.md)**：包含君正 X2000 MIPS 架构规范、Flash 自动擦除致命陷阱解析、LVGL 逆向内存地址映射及接力守则。
- **[全版本详细技术更新历史 (CHANGELOG)](../docs/CHANGELOG.md)**：包含从 v1.0.0 到最新版本（含 v3.0.0 纯 C 单进程重构）的所有功能演进、致命 Bug 逆向排查与底层修复原理。

---

## 架构与目录结构

- `disc-v273-app/`：V2.73 纯 C 单进程完整应用（LVGL 8.4 原生 UI + `stream_io` HTTP/HTTPS 非阻塞流 + `ff_dec` / `libfiio_decoder.so` 48kHz 解码 + 运行时 `dlopen` 复用固件自带 `libcurl.so.4` / `libssl.so.1.1` / `libexpat.so.1` / `libsqlite3.so.0` / 懒加载 `libicuuc.so.65` + SQLite WAL 持久化 + RSS/Atom/小宇宙解析 + 机内播客发现（12 个热门榜单 + Apple iTunes 搜索 + 圆形拼音/英文输入法 + 流式 Expat 早停解析） + 长按拖动调整订阅顺序 + TF 卡同步 + 断点续播 + 可限速离线下载 + 蜻蜓 HLS/MPEG-TS 中继 + 真熄屏省电与圆形关机动画 + 独立 Wi-Fi / 蓝牙 A2DP 管理及蓝牙连接时 CS43131 DAC 自动下电、断连自动切回有线输出（`hcitool con` 内核态检测））。
- `disc-v273-app/tests/`：宿主机 x86_64 ASan/UBSan 单元测试套件（`test_stream_io`、`test_store_rss`、`test_mp3_hls`、`test_downloader`、`test_discover_pinyin`）。

> 旧版 **v2.1.0**（含 Go 后端与 V2.57 源码）已完整备份至 `../backups/v2.1.0-backup-20261225/`，并保留本地 Git 分支 `backup/v2.1.0` 与标签 `v2.1.0-backup`。

---

## 构建与发版

在工作区根目录运行 `build_v273_app.bat`：

```powershell
e:\DISC\build_v273_app.bat
```

脚本将依次执行：
1. 在 WSL 中校验脚本（纯 LF / `sh -n`）、`app.json` 与 `icon.png`；
2. 编译并运行 5 组 host x86_64 ASan/UBSan 单元测试（`-Wall -Wextra -Werror`）；
3. 使用系统 `mipsel-linux-gnu-gcc` + 官方 SDK glibc 2.28 sysroot 交叉编译 `podcast_radio`；
4. 严格执行 `GLIBC <= 2.29` 与 `DT_NEEDED` 门禁，输出 `mipsel-linux-gnu-size` 并打包 `out/v273_tfcard/apps/podcast_radio/` 与 `out/disc-podcast-radio-v273-app.zip`。

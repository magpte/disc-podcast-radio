# DISC Podcast & Radio (播客与网络收音机)

SNOWSKY / 飞傲 DISC 便携式 Linux 音乐播放器扩展组件（支持官方 V2.73 第三方应用版与 DISI-02 V2.57 官改固件版）。

---

## ⚡ 开发者与 AI 接力必读

如果你是接力开发的大模型 (AI) 或开发者，**在修改代码前请务必先查阅核心档案**：
- **[系统架构与 AI 接力全景技术手册](../docs/AI_HANDOVER.md)**：包含君正 X2000 MIPS 架构规范、Flash 自动擦除致命陷阱解析、LVGL 逆向内存地址映射及接力守则。
- **[全版本详细技术更新历史 (CHANGELOG)](../docs/CHANGELOG.md)**：包含从 v1.0.0 到最新版本的所有功能演进、致命 Bug 逆向排查与底层修复原理。

---

## 目录结构

- `disc-podcast-radio/`：Go 编写的核心服务后台，包含 Web 前端控制面板 (`web/`)、流媒体解析代理、播放列表管理、IPC 通信与开机启动脚本 (`entry.sh`)。
- `disc-v273-app/`：官方 V2.73 第三方应用版 LVGL 8.4 原生前端（免刷机 TF 卡安装）。

---

## 构建与发版

### 官方 V2.73 第三方应用版（推荐，免刷机）

在工作区根目录运行 `build_v273_app.bat`：

```powershell
e:\DISC\build_v273_app.bat
```

### DISI-02（V2.57）官改固件版

```powershell
# 一键编译 Go 后端 + disc-settings.so 并打包 userdata.ubifs
e:\DISC\编译并打包固件.bat

# 或使用自动化发版脚本（如纯后端 TF 热更新）
python e:\DISC\build_tools\build_release.py --tf-hotfix
```

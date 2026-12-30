# DSEE HX 实时音频增强与升频移植实施方案

> **分支**：`feat/dsee-hx`（基于 `main` 提交 `88bc4cb`，v4.1.5）
> **状态**：阶段 0 X2000 实机基准测试 **PASS**；阶段 1（F76 同率增强，有线 + 蓝牙）与阶段 2（F80 `2×` 升频，仅有线 CS43131 DAC）代码已一步到位合入 `disc-v273-app`，6/6 宿主机 ASan/UBSan 测试与 MIPS32r2 双门禁全部通过；待拷入 TF 卡实机试听与 1 小时 XRUN 稳定性验证
> **适用范围**：纯个人自用，不对外分发（跳过自研算法替代阶段）
> **上游参考**：`https://github.com/x1aoqv/DSEE_HX_RE.git`（纯 C DSP 内核：`native/kern/` + `native/config/`）

---

## 1. 背景、目标与约束

### 1.1 问题与决策前提

播客与网络收音机普遍为中低码率 MP3 / AAC 有损流，高频细节丢失明显。`DSEE_HX_RE` 提供了从 Sony Music Center 逆向复现的纯 C11 流式 DSP 内核（HEQ + F76 + F80），数据格式（立体声 `int32_t` / `S32_LE`）与基础处理块（128 帧 hop ≈ 2.7 ms）与本项目现有管线高度契合。

由于本项目**纯自用、不会公开发布**，可直接复用 `DSEE_HX_RE` 的 C 内核与系数表（`tables.c`、`codebook_tab.c`、`dsee_seed`），无需另行设计自研高频扩展替代方案。

> **注**：该仓库无独立 `LICENSE` 文件，README 声明仅限研究与互操作学习用途。若未来计划对外分发或开源构建产物，需重新评估版权合规或替换为自研算法。

### 1.2 核心方案修正（为何主打 F76 而非 F80 2×）

结合两轮技术分析与 WSL 实测，对初版方案的核心方向作出如下修正：

- **真正改善播客/电台可闻音质的是 F76（同采样率带内高频重建）**：补回 10–20 kHz 被有损编码截断的高频泛音，不改变输出采样率，有线 DAC 与蓝牙 A2DP 全链路通用。
- **F80（`2×` 上采样 + 超声频段镜像扩展）仅作为阶段 2 的有线实验性可选档位**：其新增内容主要位于 22 kHz 以上超声频段，对播客与网络电台没有直接可闻听感收益，且在蓝牙 SBC/AAC（上限 48 kHz）下会被降采样白白消耗算力。
- **明确不做 F80 `4×`（176.4 / 192 kHz）**：虽然实测 `4×` 仅比 `2×` 多出约 1.1 个百分点（x86 单核）DSP 耗时，但对播客/电台无额外听感收益，还会成倍推高 DAC 时钟与缓冲开销。

### 1.3 硬件与软件基线

| 维度 | 基线规格 | 对应文件 / 依据 |
| :--- | :--- | :--- |
| 应用版本与架构 | `disc-v273-app` v4.1.5，纯 C 单进程（LVGL 8.4 + `ff_dec` + `audio_out`） | `disc-v273-app/version.h` |
| SoC / CPU | 君正 Ingenic X2000（双核 MIPS XBurst2 @ 800 MHz，MIPS32r2 小端，64-bit 硬件 FPU） | `../docs/AI_HANDOVER.md` |
| 内存 / 系统 | 128 MiB LPDDR3 DRAM；Linux 4.4.94；V2.73 固件 glibc 2.29 | `build_tools/build_v273_app.sh` |
| 有线输出 | CS43131 DAC，支持 `44100 / 48000 / 88200 / 96000 / 176400 / 192000 Hz` | `disc-v273-app/audio_out.c:139`、`app.c:510` |
| 蓝牙输出 | A2DP（当前 UI 仅提供 SBC / AAC，上限 48 kHz） | `disc-v273-app/ui.c:2043-2055`、`audio_out.c:157` |
| 解码输入格式 | `ff_dec` 运行时 `dlopen` 固件 FFmpeg 4.2.2，`libswresample` 固定输出立体声 `S32_LE` | `disc-v273-app/ff_dec.c:618-619` |
| 播放块大小 | `BLOCK_FRAMES = 512`（恰为 DSEE 基础 hop 128 帧的 4 倍） | `disc-v273-app/player.c:36` |

---

## 2. 前期实测数据与核心发现（WSL 验证）

在 WSL（Ubuntu 24.04，gcc 13.3、`mipsel-linux-gnu-gcc`、`qemu-mipsel-static`）下搭建最小 C 驱动复现 `crates/dsee-kern/src/process.rs` 的会话流程，完成基线与改造版对比实测。

### 2.1 x86 单核性能对比（合成噪声 + 440 Hz 正弦，20 s 立体声）

改造项（共两项）：
1. **移除 80-bit 软浮点 `Ext80` 与 `unsigned __int128`**：将 `ext80.c` 的 `dsee_biquad_df1_section()` 替换为原生 IEEE-754 `double` 计算（系数与状态直接转 `double`）。
2. **替换热循环 `fmaf()`**：通过 `dsee_fmaf(a, b, c)` 改为 `(float)((double)a * (double)b + (double)c)`，规避 MIPS32r2 下 `fmaf()` 退化为 libm 软件舍入调用。

| 配置 | 原版（`Ext80` 软浮点） | 改造版（原生 `double`） | 实时倍率（改造版） | 相对原版提速 |
| :--- | :---: | :---: | :---: | :---: |
| 仅 F76（MP3 128k，44.1k → 44.1k） | 17.0%（5.9× RT） | **2.1%** | 48.1× RT | **~8.1×** |
| F76 + F80 2×（MP3 128k，44.1k → 88.2k） | 20.7%（4.8× RT） | **3.8%** | 26.6× RT | **~5.4×** |
| F76 + F80 4×（MP3 128k，44.1k → 176.4k） | 22.9%（4.4× RT） | **4.9%** | 20.4× RT | **~4.7×** |
| 仅 F76（AAC 64k，48k → 48k） | 19.6%（5.1× RT） | **2.3%** | 44.1× RT | **~8.5×** |

> **关键勘误**：初版分析中估算的“提速 50~100 倍”、“4× 算力翻倍”与“精度损失约 −110 dB”均已被本次实测修正；在原版中，真正拖慢 CPU 的大头是 `Ext80` 双二阶滤波（占 MP3 128k 17%），而非 F80 升频。

### 2.2 编译、精度、安全性与内存验证

- **MIPS 原版编译阻塞属实**：使用 `mipsel-linux-gnu-gcc` 编译原版 `ext80.c` 直接报错：
  `error: '__int128' is not supported on this target`（`bitlen_u128` / `norm_u128`）。
- **数值一致性**：在合成测试信号上，改造版与原版 `Ext80` 参考输出**逐字节完全一致**（`maxabs_diff = 0.000e+00`，SNR > 3030 dB）；`qemu-mipsel-static` 跑出的 4 s `2×` MIPS 输出也与 x86 改造版**逐字节完全一致**（`IDENTICAL bytes`）。
- **UBSan / ASan 与编译器优化验证**：
  - 在 `2×` 与 `F76-only` 两种配置下运行 3 s，**零 UB / ASan 错误**（仅测试驱动本身未释放 `malloc`）。
  - `-O3`、`-O2`、`-O2 -fno-strict-aliasing` 三组编译输出完全一致，未触发严格别名问题。
- **内存占用核算**：
  - `dsee_mem_size()` = **144,768 字节**（≈ 141.4 KiB）；
  - HEQ 双声道环形缓冲：`ring0`/`ring1` 各 `1589 × 2` floats = **25,424 字节**（≈ 24.8 KiB）；
  - HEQ 历史缓冲：`hist0`/`hist1` 各 `42` floats = **336 字节**；
  - 结转与输出 hop 缓冲：数 KB。
  - **合计约 170 KiB**，对 X2000 的 128 MiB DRAM 无压力。
- **X2000 实机算力估算（待阶段 0 验证）**：
  - 暂按 x86 → X2000（800 MHz 单发射/双发射 MIPS）经验系数 `8–15×` 粗估：**仅 F76 约占单核 17%–30%**，**F76 + F80 2× 约占单核 30%–55%**。该换算无实机数据支撑，必须通过阶段 0 上板基准测试确认（`qemu` 计时不反映真实 MIPS 性能）。

### 2.3 编解码器 / 采样率 / 码率激活矩阵（实测）

| 内容采样率 | 目标输出 | 编解码器 | 码率 (kbps) | `mode` | `f76` | `f80` | `upmode` | `level` | 备注 |
| :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :--- |
| 44100 | 44100 | mp3 | 192 | 1 | **1** | 0 | 1 | 11 | 较温和扩展 |
| 44100 | 44100 | mp3 | 128 | 1 | **1** | 0 | 1 | 10 | 标准扩展 |
| 44100 | 44100 | mp3 | 64 | 1 | **1** | 0 | 1 | 8 | 最强档位（需注意齿音） |
| 44100 | 44100 | aac | 128 | 1 | **1** | 0 | 1 | 11 | 标准扩展 |
| 44100 | 44100 | aac | 64 | 1 | **1** | 0 | 1 | 8 | 最强档位 |
| 48000 | 48000 | aac | 64 | 1 | **1** | 0 | 1 | 8 | 最强档位 |
| 32000 | 48000 | mp3 | 64 | 1 | **1** | 0 | 1 | 8 | 需先重采样到 48k |
| 24000 | 48000 | aac | 48 | 1 | **1** | 0 | 1 | 8 | 需先重采样到 48k |
| 22050 | 44100 | mp3 | 32 | 1 | 0 | 0 | 1 | 16 | **自动关闭** |
| 16000 | 48000 | mp3 | 32 | 1 | 0 | 0 | 1 | 16 | **自动关闭**（`dsx_clamp_level` 钳死 16） |
| 11025 | 44100 | mp3 | 24 | 1 | 0 | 0 | 1 | 16 | **自动关闭** |
| 44100 | 44100 | flac | 900 | 1 | 0 | 0 | 1 | 16 | 无损同率自动关闭 F76 |
| 44100 | 88200 | mp3 | 128 | 3 | **1** | **1** | 2 | 10 | 阶段 2 目标模式（有线） |
| 44100 | 88200 | flac | 900 | 2 | 0 | **1** | 2 | 16 | 无损升频仅开 F80 |
| 44100 / 48000 | 同率 | opus | 64 | — | — | — | — | — | **`fill_source rc=4`（不支持）** |
| 44100 | 同率 | vorbis | 96 | — | — | — | — | — | **`fill_source rc=4`（不支持）** |

> 补充说明：码本选择表 `dsx_select_codebook_root()` 仅对 `content_idx` 为 `4..7`（22.05 / 24 / 32 / 44.1 kHz）和 `8`（48 kHz）提供码本，且 `dsx_clamp_level()` 会将 `<= 16 kHz`（`content_idx <= 3`）的 `level` 强制钳为 `16`（关闭 F76）。因此低采样率语音流及 Opus/Vorbis 流需要明确旁路并记录原因。

### 2.4 仍未验证的事项（需在阶段 0 补齐）

1. **X2000 真实 MIPS CPU 占用与功耗**（纯 DSP + 与 `ff_dec` HTTPS/AAC 解码并发）。
2. **真实音乐与人声素材下改造版 vs 原版 `Ext80` 的 SNR / 误差**（目前仅用合成信号验证）。
3. **F76 对中文人声谈话播客的主观听感**（是否会放大底噪、“s/sh” 齿音或引入相位感）。
4. **单声道源端到端处理表现**（前置验证仅测试立体声）。
5. **HEQ + F76（及 F80）的精确群延迟帧数**（决定 EOF `flush` 排空长度）。

---

## 3. 结合现有代码的架构核查与 6 个关键工程陷阱

### 陷阱 1：工具链参数与发布门禁约束
- 参考 `build_tools/build_v273_app.sh` 与 `disc-v273-app/Makefile`：实际交叉编译使用系统 `mipsel-linux-gnu-gcc` 配合 SDK glibc 2.28 sysroot wrapper，核心编译参数为：
  `-EL -march=mips32r2 -mhard-float -mfp64 -fno-stack-protector -U_FORTIFY_SOURCE`
- 必须严格通过两道门禁：
  - **GLIBC 门禁**：所有符号版本严格 `<= GLIBC_2.29`；
  - **`DT_NEEDED` 白名单门禁**：仅允许 `libdisc_hw.so.1`、`libtinyalsa.so.1`、`libpthread.so.0`、`libm.so.6`、`libdl.so.2`、`libc.so.6`。
- 因此移植 `DSEE_HX_RE` 时**必须移除**：`__declspec(dllexport/dllimport)`、`-mavx/-mfma`、`-fopenmp`（严禁引入 `libgomp.so`；且双声道开 OpenMP 反而更慢）。

### 陷阱 2：单声道播客的声道数错位
- `disc-v273-app/ff_dec.c:618-619` 的 `swr_alloc_set_opts()` 固定将输出布局转为 `AV_CH_LAYOUT_STEREO`（双声道交错 `S32_LE`）。
- `dsee_heq()` 在 `native/kern/heq/heq_proc.c` 中硬编码按双声道交错读写，而 `dsee_f76_frame()` / `dsee_f80_pipeline()` 依赖 `DseeSource.channels` 决定 `nslots`。
- 若将单声道播客的原始 `src_channels = 1` 直接传给 `dsee_open_source()`，会导致 `nslots = 1` 与实际双声道交错缓冲错位并产生严重杂音。
- **对策**：调用 `dsee_open_source()` 时**固定传入 `facts.channels = 2`**；同时当 `src_channels == 1` 时，按立体声等效码率 `bit_rate * 2` 估算码本档位（或结合试听对单声道人声设置更高/更温和的 `level` 上限），防止误判为极低码率而放大齿音。

### 陷阱 3：蓝牙 A2DP 路由能力限制
- 当前 `disc-v273-app/ui.c:2043-2055` 蓝牙编码仅支持 `SBC / AAC`（最高 48 kHz），`audio_out.c:157-205` 会通过 `snd_pcm_hw_params_test_rate()` 探测设备支持的采样率。
- **对策**：
  - 阶段 1 的 **F76 同率增强**在蓝牙和有线全路径可用；
  - 阶段 2 的 **F80 `2×` 升频**仅在有线输出（`!audio_out_is_bluetooth(out)`）下启用；蓝牙连接期间自动降级为 F76 同率增强（未来若蓝牙支持 LDAC 88.2/96 kHz，再按 `actual_rate` 动态放行）。

### 陷阱 4：`player.c` 存在 7 处分散的采样率同步逻辑
核查 `disc-v273-app/player.c`，目前以下 **7 个位置**各自重复了 `ensure_audio_out` + `out_rate = audio_out_get_rate()` + `ff_dec_set_output_rate(fdec, out_rate)` 逻辑：
1. 初始打开流（`player.c:713-725`）
2. 暂停恢复（`player.c:856-870`）
3. 有线 ↔ 蓝牙路由热切换（`player.c:882-895`）
4. 播放中 Seek（`player.c:950-961`）
5. 蓝牙写错恢复（`player.c:1102-1111`）
6. 有线写错恢复（`player.c:1133-1138`）
7. Audio runaway 恢复（`player.c:1210-1218`）

**对策**：在接入 DSEE 前，先统一收敛为 `player_sync_output_pipeline()` 辅助函数，确保阶段 1 与阶段 2 的解码率、DSEE 模式、输出率与 `reset` 行为不会在某个恢复分支中遗漏或产生状态不一致。

### 陷阱 5：`ff_dec.c` 跨二进制 ABI 风险与码率获取
- `ff_dec.c` 在运行时 `dlopen` 固件自带的 FFmpeg 4.2.2 动态库，并在文件顶部通过 `_Static_assert` 锁定 `AVFormatContext`、`AVStream`、`AVFrame` 字段偏移。
- 若需读取 `AVCodecParameters.bit_rate`（或 `AVCodecContext.bit_rate`），必须先反汇编/核对 V2.73 固件 `libavcodec.so.58` / `libavformat.so.58` 中的实际结构体偏移，并在 `ff_dec.c` 的 `#ifdef __mips__` 块中补充对应的 `_Static_assert`。
- **码率回退策略**：
  - **播客（有已知时长与文件大小）**：优先使用 `total_bytes * 8 / duration_sec` 计算平均码率（若有效）；
  - **网络电台 / HLS / 无 `total_bytes`**：优先读 `AVCodecParameters.bit_rate`；仍为 0 时回退默认 `128000` bps（避免因码率缺失导致选错档位或关闭 F76）。

### 陷阱 6：全局覆盖状态与热路径内存分配
- `DSEE_HX_RE` 中的 `g_heq_enabled`（`frame.c`）、`g_level_override` / `g_f80_override`（`open_source.c`）均为**文件级静态全局变量**，不是每会话字段，多线程并发修改不安全。
- 原版 `frame.c` 的 `dsee_process_i32()` 每次调用都会执行 `malloc(heq)`、`malloc(frame)`、`free(...)` 和 `getenv("DSEE_PROFILE")`，且输出为 `float` 而非 `int32_t`。
- **对策**：
  - 移除热路径中的 `malloc/free` 与 `getenv()`，改为会话初始化时预分配 `heq` / `frame` 缓冲；
  - 新增直出 `int32_t`（Q31 饱和裁剪）的接口，省去无谓的 `float ↔ int32_t` 往返转换；
  - 所有 DSEE 打开、配置覆盖、处理与重置严格收敛在 `play_worker_main`（`player.c:1348`）单播放线程内执行，UI 设置变更仅通过原子变量传递目标模式，在下次安全边界/开流时生效。

---

## 4. 分阶段详细实施方案

```mermaid
flowchart LR
    FF["ff_dec_read\n(S32_LE stereo @ base_rate)"] --> CARRY["128-frame carry buffer\n(dsee_stage.c)"]
    CARRY --> HEQ["HEQ\n(all-pass lattice)"]
    HEQ --> F76["F76\n(in-band 10-20 kHz)"]
    F76 -->|"Stage 1: base_rate\n(wired + BT)"| OUT1["audio_out_write_ex\n(44.1 / 48 kHz)"]
    F76 -->|"Stage 2: wired only\n(experimental)"| F80["F80 2x\n(88.2 / 96 kHz)"]
    F80 --> OUT2["audio_out_write_ex\n(CS43131 88.2 / 96 kHz)"]
```

### 阶段 0：实机基准测试与听感验证（门禁阶段）

**目标**：在不修改任何播放器逻辑的前提下，确认 X2000 实机算力、功耗与 F76 主观听感是否达标。

1. **迁入裁剪后的 DSEE 内核源码**至 `disc-v273-app/dsee/kern/`（保留 `native/kern/` 与 `native/config/` 最小集合），按如下清单完成静态改造：
   - `dsee/kern/common/ext80/ext80.c`：移除 `Ext80` 软浮点实现与 `unsigned __int128`，仅保留原生 `double` 版 `dsee_biquad_apply_gain()` 和 `dsee_biquad_df1_section()`。
   - `dsee/kern/common/ext80/biquad_df1.h`：将 `Ext80 ec0..ec3` 参数改为 `double ec0..ec3`，去掉 `#include "ext80.h"`。
   - `dsee/kern/dsx/upsample/dsp.c`、`dsee/kern/dsx/band/biquad_cascade.c`：`ext80_from_f32(x)` 改为 `(double)x`，`Ext80` 改为 `double`。
   - `dsee/kern/dsx/band/band_frame.h` 与 `dsp.c`：引入 `dsee_fmaf(a, b, c)` 内联函数 `(float)((double)a * (double)b + (double)c)` 替换全部 `fmaf()`。
   - `dsee/kern/include/dsee_kern.h`、`dsee/config/include/dsee_config.h`：剥离 Windows `__declspec(dllexport/dllimport)` 宏，补充 `dsee_reset` / 会话缓冲接口声明。
   - `dsee/kern/frame/frame.c`：移除 `getenv("DSEE_PROFILE")` 与每帧 `malloc/free`，使用会话预分配暂存缓冲；增加 `dsee_process_i32_to_i32()` 直出 `S32_LE`。
   - 移除所有 `#pragma omp` / `-fopenmp` / `-mavx` / `-mfma` 编译选项。
2. **编写并运行独立压测工具 `dsee_bench`**（不入最终发布包）：
   - 使用与 `build_tools/build_v273_app.sh` 完全一致的 SDK sysroot wrapper 与 `-EL -march=mips32r2 -mhard-float -mfp64 -O2 -fno-strict-aliasing -ffp-contract=off` 编译。
   - 拷至设备 TF 卡运行，分别测试 44.1k/48k 下 **F76-only** 与 **F76 + F80 2×** 的单核实时耗时（目标音频时长 60 s）、稳态温度与 RSS 内存。
3. **真实素材 A/B 听感与误差核验**：
   - 选取 3 类代表素材：中文纯人声播客（低码率 MP3 64k / AAC 48k，含单声道）、音乐类播客（MP3 128k–192k）、网络电台（AAC 64k / 128k）。
   - 在主机上分别用原版 `Ext80` 与改造版处理，核对真实素材 SNR；再拷到播放器试听 `OFF / F76 level=8 / level=10 / level=11`（必要时加 `F80 2×`）。
   - 顺带用单位脉冲响应测量 HEQ + F76（及 F80）的精确群延迟帧数，确定阶段 1 `flush` 冲刷长度。

**阶段 0 准入门禁（必须全部满足）**：
- [x] `dsee_bench` 交叉编译通过双门禁且完成主机/qemu 一致性与真实编解码误差验证；
- [x] X2000 实机 `F76` 单核占用 `<= 50%`（实测 `13.5%–14.8%`，留有 >35% 解码余量，`report.txt` 结果 **PASS**）；
- [ ] 连续播放 1 小时无 ALSA XRUN（待主播放器实机试听阶段验证）；
- [ ] 实机主观试听确定默认推荐的 F76 档位（如人声齿音过重，考虑限制最高档位或增加柔和档）。

### 阶段 0 主机实测与交叉编译记录（2026-12-29）

1. **内核移植与静态审计（`disc-v273-app/dsee/`）**：
   - 已移除 `ext80.h`、软件 `Ext80` 与 `unsigned __int128`，改用原生 `double` 双二阶与 `dsee_fmaf()`，清理全部 `__declspec` / `_OPENMP` / `__AVX__` / `windows.h` / `getenv` / `malloc` / `fmaf(`（静态扫描 0 命中，全目录纯 LF）。
   - `frame.c` 改为 1024 样本栈缓冲并新增直出 Q31 的 `dsee_process_i32_s32()`（HEQ-only 无浮点往返）。
2. **`dsee_bench` 构建、门禁与跨架构一致性**：
   - **宿主机 ASan/UBSan/LSan**：`--cli --quick` 0 错误、0 泄漏；`dsee_mem_size = 144,768`；`s32_vs_f32 max_lsb`: `f76=0`、`2x=0`、`heq_q31_vs_f32=0`。
   - **MIPS32r2 交叉编译与门禁**：`ELF 32-bit LSB executable, MIPS, MIPS32 rel2`，`Flags: 0x70001007`（`Hard float (32-bit CPU, 64-bit FPU)`，与 `podcast_radio`、`disc_bench` 完全一致）；`text=1,339,905 B`、`data=22,752 B`、`bss=976,016 B`；最高符号 `GLIBC_2.28 <= 2.29`（PASS）；`DT_NEEDED` 仅 `libdisc_hw.so.1`、`libpthread.so.0`、`libm.so.6`、`libc.so.6`（PASS）。
   - **说明（`nan2008` 与 qemu 加载）**：SDK 附带的 `libdisc_hw.so.1` / `libtinyalsa.so` 带有 `nan2008` 标志，而 SDK `libc.so.6` / `ld-2.28.so` 为 `0x70001007`；为与已上板正常运行的 `podcast_radio` / `disc_bench` 保持一致，`dsee_bench` 未额外加 `-mnan=2008`。qemu 校验改用无 `libdisc_hw` 依赖的 `mips-cli` 目标，**5 组 FNV-1a 64 校验和与 6 组群延迟同 x86_64 逐比特完全一致**。
   - **TF 卡测试包**：`out/v273_tfcard/apps/dsee_bench/`（`dsee_bench` 1.6 MB、`libdisc_hw.so.1` 35 KB、`app.json`、`icon.png`）。
3. **主机 `-O2` 基准与群延迟实测（`i7-11700`, `RSS = 2,784 KiB`）**：

| 压测项 | `level` | 耗时 (`4 s` 音频) | 倍率 / CPU | FNV-1a 64（x86_64 ≡ MIPS qemu） |
| :--- | :---: | :---: | :---: | :--- |
| `F76 MP3 128k 44.1k` | 10 | `0.076 s` | `52.5× RT` / `1.9%` | `6d19bfbff21f1a60` |
| `F76 AAC  64k 48.0k` | 8 | `0.082 s` | `49.0× RT` / `2.0%` | `a41d844053f2433e` |
| `2x  MP3 128k 88.2k` | 10 | `0.144 s` | `27.7× RT` / `3.6%` | `7df161e7ef90d6ec` |
| `2x  AAC  64k 96.0k` | 8 | `0.155 s` | `25.8× RT` / `3.9%` | `38da4776aa526f0f` |
| `4x  MP3 128k 176.4k` | 10 | `0.182 s` | `22.0× RT` / `4.5%` | `1ebf4489cfb43e23` |

| 脉冲群延迟探针（`-90 dB re peak`） | 峰值帧（延迟） | 尾长末帧 | 最小 `flush` hop |
| :--- | :---: | :---: | :---: |
| `HEQ 44.1k` | `5 f`（`0.11 ms`） | `5 f` | `1 hop` |
| `HEQ 48.0k` | `6 f`（`0.12 ms`） | `6 f` | `1 hop` |
| `F76 44.1k MP3 128k` | `34 f`（`0.77 ms`） | `105 f` | `1 hop` |
| `F76 48.0k AAC  64k` | `36 f`（`0.75 ms`） | `101 f` | `1 hop` |
| `2x  88.2k MP3 128k` | `202 f`（`2.29 ms`） | `345 f` | `1 hop` |
| `2x  96.0k AAC  64k` | `206 f`（`2.15 ms`） | `335 f` | `1 hop` |

   > 结论：全部 6 组配置的 `-90 dB` 尾长均在脉冲所在 hop 后的 **1 个零 hop** 内衰减完毕；阶段 1 `dsee_stage_flush()` 采用 **2 个零 hop**（256 输入帧）具备充分余量。

4. **真实编解码回环验证（`ffmpeg` 编码→解码 WAV，移植版 vs 上游 `Ext80`）**：

| 素材（8 s） | 相对上游 `Ext80` 误差 | `1–4 kHz` | `12–16 kHz` | `16–20 kHz` | `22–36 kHz` (`2×`) |
| :--- | :---: | :---: | :---: | :---: | :---: |
| `MP3 128k 44.1k F76` (`lv=10`) | **0 LSB**（`maxabs=0`） | `-41.6 → -41.6 dB` | `-55.9 → -55.0 dB` (`+0.9`) | `-57.0 → -60.0 dB` (`-3.0`) | — |
| `MP3 128k 44.1k 2x` (`lv=10`) | **0 LSB**（`maxabs=0`） | — | — | — | `-87.2 dB` |
| `AAC  64k 48.0k F76` (`lv=8`) | **0 LSB**（`maxabs=0`） | `-41.1 → -41.0 dB` | `-65.6 → -58.1 dB` (`+7.5`) | **`-114.0 → -66.9 dB` (`+47.1`)** | — |
| `AAC  64k 48.0k 2x` (`lv=8`) | **0 LSB**（`maxabs=0`） | — | — | — | `-85.9 dB` |
| `Speech MP3 64k mono F76` (`×2 → lv=10`) | **0 LSB**（`maxabs=0`） | `-31.9 → -31.9 dB` | `-44.6 → -44.4 dB` (`+0.2`) | `-53.1 → -51.6 dB` (`+1.5`) | — |

   > 单声道验证：码率 `×2` 折算后启用 `lv=10`（避免误落入最强档 `lv=8`），输出左右声道 `max diff = 0.000e+00`，峰值 `0.8715` 无削波；既有 `MP3 128k` 在 16–20 kHz 呈 `-3.0 dB` 整形说明 F76 按码本目标包络重塑高频而非盲目增益。

5. **既有单元测试回归**：`podcast_radio` 全部 5 组 host ASan/UBSan 套件（`stream_io` / `store_rss` / `mp3_hls` / `downloader` / `discover_pinyin`）全部通过。

### 阶段 0 X2000 实机基准报告（`x:\apps\dsee_bench\report.txt`）

- **硬件与内存**：`xburst2-based (2 cores, BogoMIPS 2387.14)`；`dsee_mem_size=144768 (OK)`；`RSS=4184 KiB`（宿主机 `i7-11700` 为 `2840 KiB`）。
- **一致性与温升**：`s32_vs_f32 max_lsb: f76=0 2x=0 heq_q31_vs_f32=0`；`BAT0: 79% 4040mV -133mA 28.0C -> BAT1: 79% 4026mV -181mA 28.0C`（单核满载下电流增量 `+48 mA`，温升 `0.0 °C`）。
- **门禁结果**：`[Stage 0 Gate: F76 <= 50% 1-core (leaves >=10% for decode)] Result: PASS`。

| 实机压测项（X2000） | `level` | 音频 → 耗时 | 倍率 / 单核 CPU | FNV-1a 64（≡ `i7-11700` 逐比特一致） |
| :--- | :---: | :---: | :---: | :--- |
| `F76 MP3 128k 44.1k` | 10 | `29.99s -> 4.049s` | **`7.4× RT` / `13.5%`** | `d349b63a4979c19f` |
| `F76 AAC  64k 48.0k` | 8 | `29.99s -> 4.427s` | **`6.8× RT` / `14.8%`** | `83b2085cf3b53a63` |
| `2x  MP3 128k 88.2k` | 10 | `29.99s -> 10.663s` | **`2.8× RT` / `35.6%`** | `59056600d9198b5f` |
| `2x  AAC  64k 96.0k` | 8 | `29.99s -> 11.623s` | **`2.6× RT` / `38.8%`** | `6db1aa5171b926c1` |
| `4x  MP3 128k 176.4k` | 10 | `14.99s -> 7.414s` | **`2.0× RT` / `49.5%`** | `68f8b98d475b6ec0` |

> 实机脉冲群延迟（`-90 dB re peak`）与宿主机/qemu 完全一致：`HEQ 44.1k=5f (0.11ms)`、`HEQ 48.0k=6f (0.12ms)`、`F76 44.1k=34f (0.77ms) tail=105f`、`F76 48.0k=36f (0.75ms) tail=101f`、`2x 88.2k=202f (2.29ms) tail=345f`、`2x 96.0k=206f (2.15ms) tail=335f`，全部 `flush=1hops`。
> 结论：不仅 F76 远优于门槛（`13.5%–14.8%`），`2×` 在 X2000 上也有 `35.6%–38.8%` 单核余量，具备阶段 1 与阶段 2 同步落地的算力基础。

---

### 阶段 1：F76 同采样率增强主线接入（有线 + 蓝牙）

**目标**：在不改变输出采样率和 DAC 配置的前提下，将 F76 稳定接入主播放器并支持 UI 开关、断点/Seek 无爆音与过载自动保护。

#### 1.1 新增封装层：`dsee_stage.h` / `dsee_stage.c`

定义统一模式枚举与会话接口（全部无锁、仅在 `play_worker_main` 线程调用）：

```c
typedef enum {
    DSEE_MODE_OFF   = 0,  /* 关闭（默认） */
    DSEE_MODE_F76   = 1,  /* 阶段 1：HEQ + F76 同采样率增强（有线 + 蓝牙） */
    DSEE_MODE_HX_2X = 2,  /* 阶段 2：HEQ + F76 + F80 2x（仅有线输出） */
} dsee_mode_t;

typedef struct dsee_stage dsee_stage_t;

typedef struct {
    dsee_mode_t mode;       /* 用户期望模式 */
    const char *codec;      /* FFmpeg 编解码器名（如 "mp3", "aac", "flac", "opus"） */
    int src_rate;           /* 源文件真实采样率 (Hz) */
    int src_channels;       /* 源文件原始声道数（仅用于码率折算，内核固定按 2ch 打开） */
    int bit_rate_bps;       /* 估算码率（bps），0 表示未知 */
    int work_rate;          /* 解码器输出/DSEE 工作基准率（44100 或 48000） */
    int out_rate;           /* 输出设备采样率（阶段 1 == work_rate；阶段 2 == 2*work_rate） */
    bool is_bluetooth;      /* 当前是否为蓝牙输出 */
    bool legacy_decoder;    /* 是否回退至 libfiio_decoder.so */
} dsee_stage_cfg_t;

dsee_stage_t *dsee_stage_create(void);
void dsee_stage_destroy(dsee_stage_t *st);
bool dsee_stage_configure(dsee_stage_t *st, const dsee_stage_cfg_t *cfg, const char **reason_out);
bool dsee_stage_is_active(const dsee_stage_t *st);
int  dsee_stage_out_rate(const dsee_stage_t *st);
const char *dsee_stage_bypass_reason(const dsee_stage_t *st);

/* 处理任意帧数的立体声 S32_LE 输入，内部用 128 帧结转缓冲对齐 hop；
 * out_frames_out 返回实际输出的帧数（可能为 0 或 128 的整数倍）。 */
int  dsee_stage_process(dsee_stage_t *st, const int32_t *in_pcm, unsigned int in_frames,
                        int32_t *out_pcm, unsigned int out_cap_frames,
                        unsigned int *out_frames_out);

/* Seek / 重开流 / 暂停后重置所有延迟线与结转缓冲 */
void dsee_stage_reset(dsee_stage_t *st);

/* EOF 冲刷：补零送入结转残留及延迟尾巴（默认 2 个零 hop = 256 输入帧，以阶段 0 实测为准） */
int  dsee_stage_flush(dsee_stage_t *st, int32_t *out_pcm, unsigned int out_cap_frames,
                      unsigned int *out_frames_out);

/* 过载保护：置位旁路请求，在安全边界切换或配合短淡入淡出避免爆音 */
void dsee_stage_force_bypass(dsee_stage_t *st, const char *reason);
```

#### 1.2 激活与自动旁路规则表

| 条件 | 行为 | `bypass_reason` |
| :--- | :--- | :--- |
| `mode == DSEE_MODE_OFF` | 旁路 | `"off"` |
| `legacy_decoder == true`（回退 `libfiio_decoder.so`） | 旁路 | `"legacy_dec"` |
| 编解码器不在白名单（非 `mp3 / mp2 / aac / libfdk_aac / wmav1 / wmav2 / wmapro`） | 旁路（含 Opus、Vorbis、FLAC/ALAC/APE 同率） | `"codec_unsup"` |
| `src_rate < 22050`（如 16k / 11.025k / 8k） | 旁路 | `"low_src_rate"` |
| `work_rate != 44100 && work_rate != 48000` | 旁路 | `"bad_work_rate"` |
| 单声道源（`src_channels == 1`） | 仍传 `facts.channels = 2` 给内核，估算码率按 `×2` 折算 | — |
| `bit_rate_bps == 0`（电台无码率信息） | 回退 `128000` bps（可在阶段 0 试听后微调） | — |
| 阶段 2 下 `is_bluetooth == true` | 自动降级为 F76 同率增强（若 F76 条件满足） | `"bt_no_upsample"` |
| 连续 3 s 解码+DSP 耗时超过块时长 75% 或触发 XRUN | 运行期安全旁路 | `"cpu_overload"` / `"xrun"` |

#### 1.3 `ff_dec.h` / `ff_dec.c` 最小改动
- 在 `ff_dec_info_t` 中新增 `int bit_rate;`（单位 bps，未知为 0）。
- 在 `ff_dec_open_io()` 中填充码率：读取 `AVCodecParameters.bit_rate`（仅在核实 V2.73 固件 `libavcodec.so.58` 结构体偏移并添加 `_Static_assert` 后启用）；若仍为 0，由 `player.c` 用 `total_bytes * 8 / duration_sec` 估算。

#### 1.4 `player.c` 改造要点
1. **收敛采样率同步辅助函数**：新增 `player_sync_output_pipeline(...)`，替换 `player.c` 第 `713 / 856 / 882 / 950 / 1102 / 1133 / 1210` 行的 7 处重复代码，集中完成：
   - 计算 `work_rate`（44100 或 48000；若非 DSEE 激活则保持原有 `audio_out_supported_wired_rate(src_rate)` 行为）；
   - 打开/重开 `audio_out`；
   - 设置 `ff_dec_set_output_rate(fdec, dec_rate)`；
   - 配置或重置 `dsee_stage`；
   - 重置 pace 计时窗口与安全帧计数。
2. **数据路径接入**：
   - 在 `ff_dec_read()` 之后、`audio_out_write_ex()` 之前调用 `dsee_stage_process()`。
   - **关键细节**：`dsee_stage_process()` 在阶段 1 因 128 帧结转，若 `ff_dec_read()` 某次返回非 128 整数倍（例如 EOF 前尾包），可能出现 `out_frames == 0`（正常等待下一块，不计入 `empty_reads` 误报超时）。
   - `played_frames` 严格累加**实际写入 `audio_out` 的输出帧数**，配合 `out_rate` 计算进度、断点与 runaway 判定。
3. **状态重置与冲刷时机**：
   - 每次开流、流重开、播放中 Seek、暂停中 Seek、有线/蓝牙路由切换时调用 `dsee_stage_reset()`。
   - 收到 `FFDEC_EOF` 时（播客自然结束），在 `audio_out_drain()` 之前调用 `dsee_stage_flush()` 并写入尾部残留帧。
4. **CPU 过载保护与健康日志**：
   - 累计每个 2 s pace 窗口内的 `win_dec_ms + win_dsp_ms`；若连续 2 个窗口（或 ≥ 3 s）超过实时耗时的 75%，或检测到 `xrun_recoveries > 0`，触发 `dsee_stage_force_bypass()`。
   - 切换时机优先选在下一个安全边界或执行短周期（约 128 帧 ≈ 2.7 ms）交叉淡出/静音斜坡，消除群延迟突变引起的爆音。
   - 30 s `Health` 日志补充 `dsp=%llums(max=%llu) dsee=%d/%s`（便于实机调优与排查）。
5. **缓冲尺寸**：阶段 1 输出缓冲从 `512` 帧扩至 `640` 帧（预留 128 帧结转余量）；若阶段 1/2 一次写清缓冲宏，可直接定义为 `DSEE_OUT_MAX_FRAMES 1280U`（静态/堆上单次分配，避免增大播放线程栈占用）。

#### 1.5 设置持久化与 UI 接入
- `store.h` / `store.c`：仿照 `store_get_auto_sleep_sec`（`store.c:703`）与 `store_get_bt_codec`（`store.c:727`），在 SQLite KV 中新增 `dsee_mode`（默认 `0` 关闭），提供 `store_get_dsee_mode(void)` / `store_set_dsee_mode(int mode)`。
- `backend.h` / `backend.c`：新增 `backend_get_dsee_mode(void)` / `backend_request_set_dsee_mode(int mode)`，写入 DB 后更新原子变量通知播放线程在下次安全边界切换。
- `ui.c`：参照设置页 `set_bt_codec_toggle` / `update_settings_labels`（`ui.c:2043-2146`）新增“DSEE 增强”条目：
  - 阶段 1 选项：`关` / `标准`（默认 `关`，通过实机长时间稳定性验证后再评估是否改为默认开）；
  - 阶段 2 扩展：`关` / `标准` / `升频2×`（并标注“升频2× 仅对有线生效”）。

#### 1.6 构建与主机单元测试
- `disc-v273-app/Makefile`：
  - 将 `dsee_stage.c` 及 `dsee/kern/` 下全部 `.c` 加入 `OBJECTS`；
  - 针对 `build/dsee_%.o` / `build/dsee/%.o` 单独附加 `-fno-strict-aliasing -ffp-contract=off`；
  - 确认不引入任何新 `DT_NEEDED` 依赖，保留 `-lm`。
- 新增 `disc-v273-app/tests/test_dsee_stage.c` 并接入 `make test-host`（x86_64 ASan/UBSan + `-Wall -Wextra -Werror`）：
  1. 非 128 倍数分块输入（如 `1 / 37 / 127 / 129 / 512` 帧混合）与整块输入输出逐帧一致；
  2. 单声道源（`src_channels=1`）固定按 `2ch` 打开且折算码率不越界/无错位；
  3. `dsee_stage_reset()` 后重新输入相同音频与冷启动输出一致；
  4. `dsee_stage_flush()` 正确排空残余帧且无越界写；
  5. Opus / Vorbis / FLAC 同率 / `<= 16 kHz` / `legacy_decoder` 均按表旁路并返回正确 `bypass_reason`；
  6. `dsee_stage_force_bypass()` 后立即/平滑透传且输出帧数正确；
  7. （阶段 2）`2×` 模式下 128 → 256 输出比例精确、蓝牙标志置位时自动降级为 F76 同率。

---

### 阶段 2：F80 `2×` 升频输出（仅有线 CS43131 DAC，实验性可选档位）

**前提**：阶段 1 在设备端稳定运行且无 XRUN/爆音问题后实施。

1. **解码率与输出率解耦**：
   - 在 `player_sync_output_pipeline()` 中，当 `user_mode == DSEE_MODE_HX_2X` 且 `!audio_out_is_bluetooth(*out_ptr)` 且流满足 F76/F80 激活条件时：
     - `base_rate = (src_rate % 4000 != 0) ? 44100 : 48000`；
     - `out_rate = base_rate * 2`（`88200` 或 `96000`）；
     - 打开 `audio_out` 申请 `out_rate`（若 `app_dac_set_rate()` 或 `open_local()` 失败并回退至 48000，则自动将 `dsee_stage` 降级回 F76 同率）；
     - `ff_dec_set_output_rate(fdec, base_rate)`（由 `libswresample` 仅做整数/基率归一化，把倍频上采样交给 F80）。
2. **蓝牙热切换回落**：
   - `audio_out_is_bluetooth(*out_ptr)` 为真时，强制 `out_rate = base_rate` 并降级为 F76 同率；有线拔插或蓝牙连断触发 `route_version` 变化时，由 `player_sync_output_pipeline()` 自动重配 `dsee_stage` 与 `out_rate`。
3. **缓冲区与时间轴校准**：
   - 输出缓冲容量确保 `>= 1280` 帧（覆盖 `512 × 2` + `128 × 2` 结转输出）。
   - `played_frames` 严格按 DSEE 升频后的输出帧数累加，`pace_warmup_target = out_rate / 2`、`pace_window_target = out_rate * 2` 及 `pos_ms = base_ms + played_frames * 1000 / out_rate` 自然对齐真实时长。
4. **UI 与用户提示**：
   - 方案 B（已于 2026-12-29 实机 1 小时听感反馈后落地）：设置页拆分为两行独立开关——「DSEE 增强」（`关` / `人声` / `标准`，其中 `人声` 将自动码本档位下限钳位至 `lv >= 11` 以压制中文人声齿音，支持与升频自由组合）与「DSEE 升频」（`关` / `2x`，仅有线生效、蓝牙自动回落）；由于 `ui.c` 未引入 `×` 字形故使用 ASCII `x`。正在播放页角标在激活时显示 `播客 · DSEE`、`蓝牙 · DSEE`、`循环 · DSEE`、`播客 · 88.2k`、`播客 · 96k` 等状态。

### 阶段 1 + 阶段 2 集成与验证记录（2026-12-29）

1. **核心集成要点**：
   - `dsee_stage.h` / `dsee_stage.c`：统一封装 `DSEE_MODE_OFF (0)`、`DSEE_MODE_F76 (1)`、`DSEE_MODE_HX_2X (2)`；`DSEE_STAGE_HOP_FRAMES=128`、`DSEE_STAGE_OUT_MAX_FRAMES=1280`；跨族蓝牙防误升频保护（如 44.1k MP3 经 48k 蓝牙输出时传 `facts.rate=48000`）；单声道码率 `×2` 并钳位 `320 kbps`；`force_bypass` 带 128 帧 Q16 线性淡入斜坡；`dsee_stage_flush()` 补 `2` 个零 hop。
   - `ff_dec.h` / `ff_dec.c`：`ff_dec_info_t` 新增 `int bit_rate;`，MIPS32 o32 下补充 `_Static_assert(offsetof(AVCodecParameters, bit_rate) == 24)` 并通过交叉编译校验。
   - `player.c`：收敛原有 7 处输出/采样率同步逻辑至 `player_sync_output_pipeline()`；当蓝牙协商出与 `planned_dec` 不同的 `44.1k/48k` 基率时自动令 `ff_dec` 匹配蓝牙输出率以保持 F76 可用；支持运行中实时切换模式、暂停/实时 Seek `dsee_stage_reset()`、播客 EOF `dsee_stage_flush()`；写错重试仅在 `pipe.out_rate == prev_out_rate` 时重发缓冲；2 s pace 窗口将 `xrun_recoveries` 累加进 30 s `health_xruns`，按纯 CPU 耗时（排除 `io_time_us`）连续 2 窗口 `> 75%` 或触发 XRUN 时先 `2x -> f76` 再 `f76 -> off` 保护。
   - `store.{h,c}` / `backend.{h,c}` / `ui.c`：新增 KV `dsee_mode`（默认 `0`，钳位 `0..2`）；`backend_start()` 启动同步至 `player_set_dsee_mode()`；关于弹窗更新为 `音频引擎: FFmpeg 4.2 / DSEE HX`。
2. **宿主机 ASan/UBSan 单元测试（6/6 全量通过，新增文件 `-Wall -Wextra -Werror` 零警告）**：
   - `test_stream_io`、`test_store_rss`（含 `dsee_mode` 持久化与越界钳位断言）、`test_mp3_hls`、`test_downloader`、`test_discover_pinyin` 全部 PASS。
   - `test_dsee_stage` 5 组用例全部 PASS：分块 vs 整块 0-LSB（F76 + 2x 88.2k/96k）、单声道码率 `×2` 与 L/R 一致性、`reset` 确定性与 `flush`（768 帧）、旁路矩阵/蓝牙降级/跨族保护/DAC 回退、`force_bypass` 斜坡与粘性重置。
3. **MIPS32r2 交叉编译与门禁**：
   - 产物：`out/v273_tfcard/apps/podcast_radio/podcast_radio` = **`2,207,360 B`**（对比 v4.1.5 基线 `2,132,136 B` 仅增加 **`+75,224 B` / `+73.5 KiB`**）。
   - ELF 段尺寸：`text=1,870,415 B`、`data=47,192 B`、`bss=1,211,376 B`、`dec=3,128,983 B`；`Flags: 0x70001007, noreorder, pic, cpic, o32, mips32r2`。
   - `GLIBC` 最高符号：`GLIBC_2.28`（严格 `<= 2.29`，**PASS**）。
   - `DT_NEEDED` 白名单：`libdisc_hw.so.1`、`libtinyalsa.so.1`、`libpthread.so.0`、`libm.so.6`、`libdl.so.2`、`libc.so.6`（**PASS**）。

### 1 小时实机日志反馈、方案 B 与 `xrun_guard` 修复（2026-12-29）

1. **1 小时实机日志分析（`x:\apps\podcast_radio\data\native-player.log`，12:33–13:34）**：
   - **蓝牙 F76（`44.1 kHz`）**：`MP3 128k (lv=10)` 与 `AAC 64k (lv=8)` 每 30 s `dsp=4.3–4.6 s`（单核 `~15%`），`0 XRUN`。
   - **有线热切换**：12:40:05 蓝牙断连后无缝回落有线 `44.1 kHz (lv=8)`，`0 XRUN`。
   - **有线 `2x`（`88.2 / 96 kHz`）**：`MP3 128k 88.2k (lv=10)` `dsp=10.6–10.8 s`（`~35.5%`）、连续播放 21+ 分钟 `0 XRUN`；`AAC 48k 81k 96k (lv=10)` `dsp=11.6–11.8 s`（`~39%`），`0 XRUN`；RSS 稳在 `20–33 MB`（常见 `22–23 MB`）。
   - **无明显发热原因**：单核满载 `dsee_bench` 电流仅 `+48 mA`、温升 `0.0 °C`；播放器下 `2x` 每 30 s 仍有 `17–19 s` 阻塞等待 DAC 缓冲，故机身无明显发热属正常现象。
   - **发现的问题**：
     1. 听感：60–64 kbps AAC 播客/电台命中 `lv=8` 导致中文人声齿音加重；同时 `2x` 声底偏厚重受到偏好。
     2. 误降级：`Lofi247` 网络卡顿（`Slow decode read=1551ms`）时 `dsp` 仅 `~707–713 ms / 2.4–3.0 s`，但旧 `xrun_guard` 见 `xruns > 0` 即误降级 `2x -> f76 -> off`（且 `demux_time_us` 包含阻塞网络等待 `av_read_frame()`）。
2. **方案 B 改造与修复**：
   - `dsee_stage.{h,c}`：新增 `DSEE_STAGE_VOICE_MIN_LEVEL = 11`、`dsee_profile_t`（`OFF / VOICE / STANDARD`）及 `dsee_stage_effective_user_mode()`；先按自动码本探测 `dsee_open_source()`，仅当 `f76 != 0 && profile == VOICE && lv < 11` 时以 `level_override=11` 重开并立刻恢复全局 `0`，同时在 `dsee_stage_reset()` 中保留 `st->level_override` 防止 Seek 回退。
   - `store.{h,c}` / `backend.{h,c}` / `player.{h,c}` / `ui.c`：保留 `dsee_mode` KV 存 `dsee_profile_t`（`0=关 / 1=人声 / 2=标准`），新增 `dsee_upsample` KV（`"0"/"1"`）；设置页拆为「DSEE 增强」与「DSEE 升频」两行，支持自由组合 `人声 + 2x`。
   - `player.c` `xrun_guard` 修复：`pure_cpu_ms` 排除 `demux_time_us`，仅保留 `win_dsp_ms + (ddc + dsw)/1000`；仅在连续 2 窗口 `pure_cpu_ms > 75% * nominal_ms` 或 `xruns > 0 && pure_cpu_ms > 55% * nominal_ms && win_max_dec_ms < 250ms` 时触发降级，非 CPU 导致的 XRUN 记录 `DSEE kept active across non-CPU XRUN` 并保持激活。
3. **验证与产物**：
   - 宿主机 ASan/UBSan：`6/6` 套件全部 PASS（新增 `test_voice_profile_level_clamp` 覆盖 `AAC 64k` `8->11`、`AAC 48k + 2x` 组合、`reset` 保持 `lv=11` 且逐字节一致、`MP3 320k` 保持 `lv=13`、`22.05k 32k` 仍旁路、`g_level_override` 无泄漏；`test_store_rss` 覆盖 `dsee_upsample` 持久化）。
   - MIPS32r2 构建：`out/v273_tfcard/apps/podcast_radio/podcast_radio` = **`2,208,288 B`**（较上一提交 `+928 B`），`text=1,873,190 B`、`data=47,224 B`、`bss=1,211,376 B`、`dec=3,131,790 B`；新增/修改文件 0 警告；`GLIBC_2.28 <= 2.29` PASS；`DT_NEEDED` PASS。

### Pop 音修复、`强力`（`lv=8`）档位扩展与播放列表精简（2026-12-29，按用户需求移除 `4x`）

1. **晚间实机日志复核（`e:\DISC\log\native-player.log`，14:17–21:34）**：
   - 下午与晚间累计 `40+` 分钟测试全程 **`0 XRUN`**；蓝牙 44.1 kHz 跨族播放 48 kHz 192k MP3（`dec=44100 out=44100 bt=1 lv=11`）稳定运行 10 分钟并在断连时无缝热切回有线 48 kHz；`AAC 64k` 在 `人声` 下稳在 `lv=11`、`标准` 为 `lv=8`，`320k MP3 (lv=12)` 与 `256k AAC (lv=14)` 保持原值。
2. **Pop 音根因与修复**：
   - `app.c`：新增 `dac_muted` 状态锁保护；在 `app_dac_set_mute(true)`、`app_dac_set_power(false)` 及 `app_dac_set_rate()` 变更采样率前先执行 CS43131 硬件静音并等待 `12 ms`（重复静音不重复等待）。
   - `audio_out.c`：有线 `audio_out_close()` 先 `app_dac_set_mute(true)` 再 `pcm_close()`；`write_local()` 增加按采样率自适应 `~8 ms`（`rate / 125`）的 Q16 线性淡入斜坡（XRUN 重开也复位淡入）；`audio_out_open_ex()` 与 `audio_out_reset()` 将蓝牙起始增益设为 `0` 以沿现有 `384` 帧软淡入；有线支持 `2x -> 1x -> 48k` 分级采样率回退。
   - `player.c`：切曲进入 `run_play_job()` 前、暂停关闭 PCM 前、实时 Seek（含 `mp3` 字节偏移重开）前立即调用静音/关闭逻辑，消除欠载断流与硬切 Pop。
3. **`强力` 档（纯原厂 `lv=8`）与 `DSEE 升频` 维持 `关 / 2x`**：
   - `dsee_stage.{h,c}`：新增 `DSEE_STAGE_STRONG_LEVEL = 8`、`DSEE_PROFILE_STRONG = 3`；按用户确认**移除 `4x` 升频**，`DSEE_STAGE_OUT_MAX_FRAMES` 维持 `1280U`；`强力` 同样先按自动码本确认 `f76 != 0` 后再强制 `lv=8`（不影响 `codebook_off` 流，且 `reset()` 保持 `st->level_override` 并立即恢复全局 `0`）。
   - `store.{h,c}` / `backend.{h,c}` / `player.{h,c}`：`dsee_mode` 扩展为 `0..3`（`关 / 人声 / 标准 / 强力`），`dsee_upsample` 保持布尔 `0/1`（`关 / 2x`），`player.c` 维持 **`2x -> f76 -> off`** 二级自动降级保护。
   - `ui.c`：设置页「DSEE 增强」4 档（`关 / 人声 / 标准 / 强力`）、「DSEE 升频」2 档（`关 / 2x`）；播放页角标保持 `88.2k` / `96k` / `DSEE`；播客播放列表去掉 `[离线] ` 前缀，已下载节目改用绿色 `COL_GREEN`（当前项保持 `COL_ACCENT`），与节目列表统一。
4. **验证与产物**：
   - 宿主机 ASan/UBSan：`6/6` 套件全部 PASS（`test_strong_profile_level_8` 覆盖 `MP3 128k` `10->8`、`MP3 320k 48k + 2x` `12->8`、`768` 帧冲刷/复位/无全局泄漏；`test_store_rss` 覆盖 `dsee_mode` `0..3` 与 `dsee_upsample` 布尔持久化）。
   - MIPS32r2 构建：`out/v273_tfcard/apps/podcast_radio/podcast_radio` = **`2,208,376 B`**（`text=1,874,214 B`、`data=47,224 B`、`bss=1,211,376 B`、`dec=3,132,814 B`）；新增/修改文件 0 警告；`GLIBC_2.28 <= 2.29` PASS；`DT_NEEDED` PASS。

### 残余切换 / 快进异响深度修复（2026-12-29 22:04 日志复核）

1. **残余异响根因（基于 `e:\DISC\log\native-player.log` 21:47–22:03 与 `libdisc_hw.so.1` 反汇编）**：
   - `ensure_audio_out()` 在 `pcm_open()` 后、ALSA I2S DMA/BCLK/LRCLK 尚未启动前即解除 CS43131 静音（日志 `21:58:53.481 alsa_st=1` 可见），产生时钟启动噗声；且 `12 ms` 静音等待余量偏紧。
   - `ff_dec_seek()` 与 MP3 字节跳转（`did_byte_seek`）后，解码器吐出的前 2–3 帧存在损坏的 MDCT 重叠相加 / 缺失位池残帧，导致有线与蓝牙在 Seek 后均出现咔哒声并激振 DSEE IIR。
   - 实时切换 DSEE 档位（同采样率未重开 PCM）未触发淡入；`8 ms` 淡入在陡峭处仍偏短。
2. **修复要点**：
   - `app.c`：CS43131 软静音等待从 `12 ms` 增至 **`25 ms`**（仅在 `false -> true` 切换时等待）。
   - `audio_out.{h,c}` + `player.c`：有线打开时保持静音，直到 `write_local()` 先写入 **`~60 ms` 全零**（启动 I2S DMA/时钟）+ `usleep(15000)` 锁定后再 `app_dac_set_mute(false)`；有线与蓝牙淡入均扩至 **`~20 ms`**（有线 `rate / 50U`，蓝牙 `BT_FADEIN_FRAMES = 960U`，旋钮调音仍保留 `384` 帧）；`player_sync_output_pipeline()` 每次重配均调用 `audio_out_trigger_fade_in()`；XRUN 重开保持快路径（不重新阻塞灌静音）。
   - `ff_dec.{h,c}` + `player.c`：新增 `ff_dec_set_discard_ms()`（在 `ff_dec_read()` 内按最终 `dst_rate` 懒换算丢弃帧数）；`ff_dec_seek()` 后丢弃 **`55 ms`** priming 残帧，MP3 字节跳转（`did_byte_seek`）后丢弃 **`85 ms`** 位池残帧（正常从 `0 s` 起播不裁剪）。
3. **验证与产物**：
   - 宿主机 ASan/UBSan：`6/6` 套件全部 PASS；新增/修改文件 0 警告。
   - MIPS32r2 构建：`out/v273_tfcard/apps/podcast_radio/podcast_radio` = **`2,208,612 B`**（较 `a2805c5` `+236 B`），`text=1,874,887 B`、`data=47,236 B`、`bss=1,211,376 B`、`dec=3,133,499 B`；`GLIBC_2.28 <= 2.29` PASS；`DT_NEEDED` PASS。

---

## 5. 涉及文件清单与改动范围总表

| 类型 | 文件路径（相对仓库根目录） | 所属阶段 | 主要职责 |
| :--- | :--- | :---: | :--- |
| **新增** | `disc-v273-app/dsee/kern/...`、`dsee/config/...` | 0 | 裁剪并改造后的 `DSEE_HX_RE` 纯 C 内核（原生 `double`、`dsee_fmaf`、无 OpenMP/AVX/`__declspec`） |
| **新增** | `disc-v273-app/dsee_bench/`（`dsee_bench.c`、`Makefile`、`build_dsee_bench.sh`、`app.json`、`icon.png`） | 0 | 实机 LVGL/CLI 压测、离线 WAV 处理与群延迟探针工具 |
| **新增** | `disc-v273-app/dsee_stage.h` / `dsee_stage.c` | 1 | 播放器封装层（128 帧结转、激活表、单声道折算、`reset`/`flush`/过载旁路） |
| **新增** | `disc-v273-app/tests/test_dsee_stage.c` | 1 | 主机 x86_64 ASan/UBSan 单元测试 |
| **修改** | `disc-v273-app/ff_dec.h` / `ff_dec.c` | 1 | `ff_dec_info_t` 新增 `bit_rate` 并补充 firmware ABI `_Static_assert` |
| **修改** | `disc-v273-app/player.c` | 1 / 2 | 收敛 7 处同步逻辑为 `player_sync_output_pipeline()`；接入 DSP、reset/flush、CPU 保护、Health 日志；阶段 2 解耦解码率与输出率并扩容缓冲 |
| **修改** | `disc-v273-app/store.h` / `store.c` | 1 | SQLite KV 新增 `dsee_mode`（默认 `0`） |
| **修改** | `disc-v273-app/backend.h` / `backend.c` | 1 | 暴露 `backend_get_dsee_mode` / `backend_request_set_dsee_mode` |
| **修改** | `disc-v273-app/ui.c` | 1 / 2 | 设置页新增“DSEE 增强”开关（阶段 1 两档，阶段 2 三档） |
| **修改** | `disc-v273-app/Makefile` | 1 | 加入 `dsee/` 对象与 `-fno-strict-aliasing -ffp-contract=off`，接入 `test_dsee_stage` |

---

## 6. 风险矩阵与回退方案

| 风险 | 影响 | 概率 | 缓解措施 / 回退方案 |
| :--- | :--- | :---: | :--- |
| X2000 实机算力超标导致卡顿或 XRUN | 播放断续 | 中 | 阶段 0 先压测；运行期连续 3 s 超过 75% 或出现 XRUN 自动旁路；默认开关设为 `关` |
| 纯人声谈话播客齿音刺耳、底噪放大 | 听感下降 | 中 | 阶段 0 先用真实播客做 A/B 试听；单声道码率 `×2` 折算避免误入 `level=8` 强档；支持随时一键关闭 |
| `Seek` / 切换 / 过载旁路产生爆音 | 听感受损 | 中 | Seek/重开/路由切换强制 `dsee_stage_reset()`；过载切换置于安全边界或做 ~2.7 ms 淡入淡出 |
| `AVCodecParameters.bit_rate` 偏移与固件不符 | 读错码率或崩溃 | 低–中 | 修改 `ff_dec.c` 前先核对 V2.73 固件 `libavcodec.so.58` 偏移并加 `_Static_assert`；失败时回退 `total_bytes * 8 / duration_sec` 与 `128 kbps` |
| 有线 ↔ 蓝牙热切换状态错乱 | 无声或异常倍速 | 中 | 收敛 7 处逻辑为 `player_sync_output_pipeline()`；`audio_out_is_bluetooth()` 为真时强制回落同率；阶段 2 专项回归热切换 |
| 续航明显下降 / 机身发热 | 体验下降 | 中 | 仅在用户主动开启时运行；阶段 2 默认不开启、仅提供实验档位 |
| 误触 `GLIBC` / `DT_NEEDED` 发布门禁 | 无法上板运行 | 低 | 全程走 `build_tools/build_v273_app.sh` 的 SDK sysroot 编译与双门禁检查 |

**快速回退方式**：若实机遇到任何不可预期问题，只需将设置项切换回 `关`（完全旁路 DSEE 内核），或切回 `main` 分支重新打包覆盖 TF 卡 `apps/podcast_radio/` 即可（本项目为免刷机应用，不影响机身固件）。

---

## 7. 分阶段验收清单（Checklist）

### 阶段 0 验收
- [x] `dsee_bench` 使用 SDK sysroot wrapper 零报错交叉编译，且通过 `GLIBC <= 2.29` 与 `DT_NEEDED` 检查
- [x] 主机完成真实 MP3/AAC 编解码素材与原版 `Ext80` 的 SNR 对比（全部 0 LSB）、高频能量验证、单声道 L/R 验证与 6 组精确群延迟测量（`flush=2` hop 余量充足）
- [x] `qemu-mipsel-static` 校验 5 组 FNV-1a 64 校验和与 6 组群延迟同 x86_64 逐比特一致
- [x] 实测 X2000 上 `F76-only`（`13.5%–14.8%`）与 `F76 + F80 2×`（`35.6%–38.8%`）及 `4×`（`49.5%`）的单核耗时、`RSS=4184 KiB`、电流 `+48 mA`、温升 `0.0 °C`，5 组校验和与 `i7-11700` 逐比特一致
- [x] `dsee_bench` 单核 F76 门禁 **PASS**（待主播放器实机确认并发解码总占用与 1 小时 0 XRUN）
- [ ] 使用 `dsee_bench_host --wav` 生成的 A/B 样本或主播放器实机试听，确认中文人声播客齿音与默认档位策略

### 阶段 1 验收
- [x] `make test-host`（含新增 `test_dsee_stage.c` 与 `test_store_rss.c` 的 `dsee_mode` 断言）全量 6/6 通过，ASan/UBSan 零报错
- [x] `build_tools/build_v273_app.sh` 全流程通过（`GLIBC_2.28 <= 2.29`、`DT_NEEDED` 白名单、`_Static_assert(offsetof(AVCodecParameters, bit_rate) == 24)`）
- [ ] 有线输出：MP3/AAC 播客与电台开启/关闭对比正常，暂停/恢复、播放中/暂停中 Seek 无爆音，播至 EOF 无截断
- [ ] 蓝牙输出（SBC/AAC）：开启 F76 稳定播放无卡顿、无 XRUN
- [ ] 异常/边界：Opus/FLAC/低采样率自动旁路且日志原因清晰；断网重连/流重开后 DSEE 状态正常恢复；过载保护可正常触发旁路
- [ ] 设置持久化：重启应用后 `dsee_mode` 正确保留

### 阶段 2 验收
- [ ] 有线 CS43131 DAC 成功切换至 `88.2 / 96 kHz`，进度条、断点续播时间轴与实际听感严格一致
- [ ] 并发后台限速下载播放 1 小时连续 0 XRUN，记录 CPU 占用、温升与续航变化
- [ ] 播放中有线 ↔ 蓝牙热切换自动完成 `2× ↔ 1×` 降级/恢复，无爆音、无倍速、无崩溃
- [x] UI 已接入两行独立开关（`DSEE 增强: 关 / 人声 / 标准 / 强力` + `DSEE 升频: 关 / 2x`）、播放页角标（`88.2k` / `96k` / `DSEE`）及播放列表去 `[离线]` 前缀；待实机验证 Pop 音消除与 `强力` 档听感

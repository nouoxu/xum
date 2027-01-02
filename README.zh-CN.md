# `xum` — 更快更全的一站式音视频与直播工具

[English](README.md) · [简体中文](README.zh-CN.md)

`xum`（`v0.3.4`）是一款轻快高效的音视频处理、人声美化、直播推流与离线 AI 工具，支持 **macOS**（`arm64` / `x64`）、**Linux**（`x64` / `arm64`）和 **Windows**（`x64`）—— 实测平均比 `FFmpeg 9.0.1` 快 **3.26×**，同时兼容常用 FFmpeg 命令，上手零门槛。

[CLI 使用指南](docs/CLI.zh-CN.md) · [FFmpeg 性能横测](bench/reports/ffmpeg_comparison.md) · [发布版本](https://github.com/nouoxu/xum/releases) · [贡献指南](CONTRIBUTING.md)

## 主要用途与优点

- **毫秒级查看、裁剪与合并视频**：快速探测媒体信息、剪切、拼接、循环、修复并转换常见格式（`MP4`、`MOV`、`MKV`、`WebM`、`TS`、`FLV`、`AVI`、`Ogg`、`AVIF`、`HLS`/`DASH`），无损重封装又快又省心。
- **高效视频剪辑、调色与特效**：支持缩放、防抖、倒放、延时摄影、拼图/时间轴、中文字幕与横幅、HDR 转 SDR 色调映射，以及 **76 种视觉特效 / 66 套预设**，充分利用硬件加速。
- **让播客与人声更动听**：自动音量均衡、静音检测、降噪、去齿音、播客平衡、背景音乐自动压低、不变调变速、节拍与调性识别、人声伴奏分离、波形图与频谱图生成。
- **轻松搭建与管控直播**：内置低延迟推流、采集、中继与多码率分发（`RTMP`/`SRT`/`RTSP`/`HTTP-FLV`/`LL-HLS`/`DASH`）以及可视化播控台。
- **本地离线 AI 小助手**：直接在本机完成语音转文字、按文字剪视频、画面文字识别（OCR）、横屏智能转竖屏、敏感区域自动打码、抠图以及封面抽帧，保护素材隐私。
- **平滑迁移 FFmpeg，方便 AI 调用**：兼容常见 `ffmpeg` / `ffprobe` 命令，支持先预览执行计划再运行，也可直接接入 AI 智能体自动处理音视频任务。

## 安装

### macOS 与 Linux

```sh
curl -fsSL https://github.com/nouoxu/xum/releases/latest/download/install.sh | sh
```

### Windows（`x64`，PowerShell）

```powershell
irm https://github.com/nouoxu/xum/releases/latest/download/install.ps1 | iex
```

或从 [GitHub Releases](https://github.com/nouoxu/xum/releases) 下载 `xum-v0.3.4-windows-x64.zip`，保持 `xum.exe` 与 `native/` 目录位于同一路径下，并将该目录添加到 `PATH`。

### 平台支持

| 目标平台 | 发布压缩包 | 原生桥接库 |
| --- | --- | --- |
| **macOS `arm64`** | `xum-macos-arm64.tar.gz` | Apple Metal、VideoToolbox、AudioToolbox、ANE、Portable C11/SIMD |
| **macOS `x64`** | `xum-macos-x64.tar.gz` | Apple VideoToolbox、AudioToolbox、Portable C11/SIMD |
| **Linux `x64`** | `xum-linux-x64.tar.gz` | Portable C11/SSE2（`libavcodec` 8/10-bit、NVENC/VAAPI/QSV/AMF/V4L2、`libopus`、`libturbojpeg`、`zlib`、ONNX） |
| **Linux `arm64`** | `xum-linux-arm64.tar.gz` | Portable C11/NEON（`libavcodec` 8/10-bit、V4L2/VAAPI、`libopus`、`libturbojpeg`、`zlib`、ONNX） |
| **Windows `x64`** | `xum-windows-x64.zip` | Portable C11/SSE2（`avcodec` 8/10-bit、NVENC/AMF/QSV/MF、UTF-8 Win32 I/O、`zlib`、ONNX） |

> 零拷贝容器命令（`probe`、`remux`、`concat`、`split`、`loop`、`tag`、`hash`）与纯 Xu 音频 DSP（`loudness`、`silence`、`waveform`、`spectrogram`）无需任何外部依赖即可运行。Linux 与 Windows 上的创意/视频管线在 `PATH` / `LD_LIBRARY_PATH` 存在系统 FFmpeg 共享库（`libavcodec`/`libavutil`）时自动启用。

## 快速开始

```sh
xum --version --verbose               # 查看版本、GPU/Portable 后端与插件状态
xum doctor                            # 检查硬件、原生桥接与编解码就绪状态
xum --help                            # 查看分类命令总览与示例
xum help run                          # 查看指定命令的参数与示例
xum probe input.mp4 --json            # 零拷贝容器 / HDR10 / GOP 探测
xum remux input.mp4 faststart.mp4     # 零拷贝 faststart MP4 / MKV / TS 重封装
xum run 4k_hdr.mp4 -o 1080p.mp4 --resize 1080p --hdr sdr --tonemap bt2390 --vcodec hevc
xum enhance talk.mp4 -o clean.mp4 --preset podcast
xum --ffmpeg -i in.mp4 -vf scale=1280:-2 -c:v libx264 out.mp4
xum serve --rtmp 127.0.0.1:1935 --srt 127.0.0.1:9000 --http-flv 127.0.0.1:8080 --ll-hls
xum live --in lavfi:testsrc2 --size 1280x720 --fps 30 --audio --out rtmp://127.0.0.1:1935/live/main
xum serve --mcp --profile agent       # 启动 MCP 2.0 服务（agent: 19 / core: 36 / full: 173）
```

完整命令目录、`--ffmpeg` / `--ffprobe` 迁移指南及智能体 / MCP 用法请参见 [docs/CLI.zh-CN.md](docs/CLI.zh-CN.md)。

## 性能横测（`xum` vs `FFmpeg 9.0.1`）

以下数据在 **Apple M4（`10` 核，`macOS arm64`，`Xu v0.18.4`，`FFmpeg 9.0.1`）** 上通过确定性等价负载实测获得，统计多次运行 Wall Time 中位数，并通过零错误解码验证与载荷/像素/LUFS/指标一致性校验（`运行效率倍率 = FFmpeg 耗时 / xum 耗时`）：

- **原生实测（`34/34` 通过）**：`30/30`（100%）可比负载效率 ≥ 1.00×，相对 `FFmpeg 9.0.1` 几何平均提速 **3.26×**，较 `v0.3.3` 提速 **1.18×**（`Inspection & Hashing`：**6.93×**，`Broadcast Audio DSP`：**5.23×**，`Quality, Visuals & Agent Runtime`：**4.41×**，`Zero-Copy Containers & Remux`：**2.99×**）。

| 类别 | 负载数 | 相对 `FFmpeg 9.0.1` 运行效率 |
| --- | ---: | ---: |
| Inspection & Hashing（探测与哈希） | 3 | **6.93×** |
| Zero-Copy Containers & Remux（零拷贝容器与重封装） | 9 | **2.99×** |
| GPU / Hardware Video & ABR（GPU / 硬件视频与自适应码流） | 6 | **1.55×** |
| Cross-Platform Portable CPU（跨平台通用 CPU 后端） | 2 | **2.05×** |
| Broadcast Audio DSP（广播级音频 DSP） | 8 | **5.23×** |
| Quality, Visuals & Agent Runtime（画质、可视化与智能体） | 6 | **4.41×** |
| **总计（`34/34 PASS`，`30/30 ≥ 1.00×`）** | **34** | **3.26×** |

完整分项实测明细见 [bench/reports/ffmpeg_comparison.md](bench/reports/ffmpeg_comparison.md)（[JSON](bench/reports/ffmpeg_bench_v0.3.4.json)）。本地复现命令：

```sh
python3 bench/run_ffmpeg_benchmark.py --binary v0.3.4=./xum --with-ffmpeg --reports-dir bench/reports
```

## 从源码构建

需要与 [xu.xun](xu.xun) 匹配的 Xu SDK（`v0.18.4`）、宿主机 C/ObjC 工具链以及 Python 3。

```sh
make build          # 编译原生桥接库与 xum 二进制
make check          # 执行 Xu 静态类型 / 借用 / 安全检查
make test           # 运行单元测试与容器测试套件
make build-linux    # 交叉编译 Linux arm64 ELF 与 .so 桥接库
make build-windows  # 交叉编译 Windows x64 PE32+ 与 .dll 桥接库
make bench-ffmpeg   # 运行版本化 xum vs FFmpeg 性能横测
make verify-all     # 运行全量跨里程碑回归套件
```

## 参考文献与致谢

XuMedia 的音频 DSP、色彩科学、GPU/CPU 视频滤镜、感知画质分析、容器编解码与实时流媒体子系统站在信号处理、计算机图形学、计算机视觉与多媒体工程领域众多开创性研究与开放标准之上。完整论文、技术规范与致谢清单见 [REFERENCES.md](REFERENCES.md)（每次正式发布前强制核对并更新）。

## 开源协议

MIT License — 详见 [LICENSE](LICENSE)。

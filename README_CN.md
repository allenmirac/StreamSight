# StreamSight

> AI 增强型直播流处理平台 — 自研 RTSP/RTP 协议栈 + FFmpeg C API 管线，
> 在实时音视频链路中集成帧级 AI 处理与直播特效能力。

[English](README.md)

---

## 项目简介

StreamSight 是一个自研的 AI 增强型直播流处理平台。它在进程内完成
"视频接入 → 解码 → AI 处理/特效叠加 → 编码 → 多协议输出"的全链路闭环。

**核心特色:**
- **自研 RTSP/RTP 协议栈（rtsp）**: 基于 Reactor 模式（epoll），支持 H.264/H.265/AAC，
  处理后视频可通过网络被任意 RTSP 客户端拉流播放
- **FFmpeg C API 进程内管线**: 3-stage 流水线（Demux+Decode → AI Process → Encode），RingBuffer 背压 + FrameDropPolicy 自适应丢帧
- **可扩展 EffectPlugin 体系**: 人脸检测识别（YuNet + ArcFace ONNX）作为首个插件 demo，后续可扩展水印、马赛克、安全检测、美颜等
- **RTMP 直播分发**: 内置 RTMP Push Client，对接外部 SRS/nginx-rtmp 实现大规模分发
- **EffectFactory**: 基于 JSON 配置的动态插件创建
- **EventBus**: 线程安全的结构化事件发布/订阅
- **StreamSession**: 单会话抽象（启动/停止/获取状态）
- **StreamApiServer**: 合并 HTTP API（session CRUD + 旧版路由）

```
Ingest → StreamPipeline (Demux+Decode → AI Process → Encode) → Output Adapters
              │                                      │
              │  Stage2: AI Process                   │
              │  ├── EffectChain (IEffectPlugin[])     │
              │  └── Content Understanding (future)    │
              │                                      │
              ▼                                      ▼
    RTSP 实时流输出 (自研协议栈)    RTMP Push (外部 SRS)
    局域网/跨网段客户端直接拉流     大规模直播分发
```

---

## 快速开始

### 安装依赖

```bash
# 运行时 + AI
sudo apt install libopencv-dev ffmpeg
# FFmpeg C API 管线
sudo apt install libavformat-dev libavcodec-dev libavutil-dev libswscale-dev
```

### 编译

```bash
mkdir -p build && cd build
cmake .. && make -j$(nproc)
```

### 运行测试

```bash
cmake -S . -B build -DBUILD_TESTS=ON
cmake --build build -j$(nproc)
ctest --test-dir build --output-on-failure
ctest --test-dir build -L fast --output-on-failure   # 无需 FFmpeg/OpenCV
```

测试目标、覆盖矩阵、sanitizer 与 CI 车道见 [docs/testing.md](docs/testing.md)。

### 下载 AI 模型

```bash
mkdir -p models
wget -O models/face_detection.onnx \
  https://github.com/opencv/opencv_zoo/raw/main/models/face_detection_yunet/face_detection_yunet_2023mar.onnx
wget -O models/face_recognition.onnx \
  https://github.com/opencv/opencv_zoo/raw/main/models/face_recognition_sface/face_recognition_sface_2021dec.onnx
```

### 运行

```bash
# 主入口: 文件输入 + AI 分析 + RTSP 输出
./build/bin/streamsight --input pic/test.mp4 --port 8554

# 摄像头输入
./build/bin/streamsight --source camera --input 0 --port 8554

# 跳过 AI 处理
./build/bin/streamsight --input pic/test.mp4 --no-ai --port 8554

# RTMP 输出 (需要先启动 SRS，见下方说明)
./build/bin/streamsight --input pic/test.mp4 --rtmp rtmp://localhost:1935/live/stream --port 8554
```

### 播放与查询

```bash
# RTSP 播放（直连，无需外部服务器）
ffplay rtsp://localhost:8554/live

# 局域网内其他机器播放
ffplay rtsp://192.168.1.x:8554/live

# HTTP API 查询
curl http://localhost:8080/api/current       # 当前帧检测结果
curl http://localhost:8080/api/status        # 服务状态

# 注册人脸
curl -X POST http://localhost:8080/api/faces \
  -F "name=张三" -F "image=@photo.jpg"
```

---

## RTMP 分发说明

StreamSight 的 `RtmpOutputAdapter` 是 RTMP Push Client，用于将处理后流推送到外部 RTMP Server。

**rtmp://localhost:8888/live/test → Connection refused**
这是因为本机没有 RTMP Server 监听 8888 端口。需要先启动外部 RTMP Server。

```bash
# 启动 SRS
docker-compose up -d srs

# StreamSight 推送处理后流到 SRS
./build/bin/streamsight --input pic/test.mp4 --rtmp rtmp://localhost:1935/live/stream --port 8554

# RTMP 播放
ffplay rtmp://localhost:1935/live/stream
```

详细说明见下方「REST API」及 `docs/api.md`。

---

## EffectPlugin 插件架构

```cpp
// IEffectPlugin: 所有特效/分析插件的统一接口
class IEffectPlugin {
    virtual std::string Name() const = 0;
    virtual bool Process(uint8_t* bgr, int w, int h, int linesize,
                         EffectResult* result) = 0;
};

// EffectChain: 有序执行多个插件
EffectChain chain;
chain.AddPlugin(std::make_shared<FaceRecognitionPlugin>(...));
chain.ProcessFrame(bgr_data, width, height, linesize, results);
```

当前内置: `FaceRecognitionPlugin` (人脸检测 + 识别 + 框选叠加)

---

## 目录结构

```
src/
├── main.cpp   ★ 主入口: 把 StreamSession 接到 RTSP 服务端与 HTTP API
├── net/       Reactor 网络框架 (EventLoop, epoll, TcpServer, RingBuffer)
├── rtsp/      RTSP/RTP/RTCP 协议栈 (RtspServer, MediaSession, H264Source...)
├── ffmpeg/    FFmpeg C API 管线 (StreamPipeline, StreamSession, IOutputAdapter...)
├── effect/    EffectPlugin 插件体系 (IEffectPlugin, EffectChain, FaceRecognitionPlugin, EffectFactory)
├── api/       HTTP REST API (StreamApiServer — session CRUD, 特效配置, 性能指标)
├── ai/        AI 模型加载 (FaceDetector, FaceRecognizer, FaceDatabase, FrameAnalyzer)
├── observe/   可观测性 (MetricsRegistry, LatencyTracer, EventBus)
└── third_party/  第三方头文件 (httplib)

tests/
├── unit/
│   ├── core/       net、rtsp、observe、FaceDatabase、JSON
│   ├── ai/         FaceDetector、Overlay、Analyzer、EventLogger、Effect
│   ├── ffmpeg/     Pacer、FFmpegUtils、输出适配器、StreamSession
│   └── api/        StreamApiServer 会话注册表
├── integration/    RTSP 服务端端到端（握手、RTCP、GOP 重放）
├── support/        测试辅助（临时目录、socketpair、假时钟、端口）
├── lsan_suppressions.txt
├── net_bench.cpp
└── stress_tester.cpp

docs/
├── README.md        文档索引
├── architecture.md  系统架构说明
├── api.md           REST API 文档
├── setup.md         安装与运行指南
├── testing.md       测试分层、覆盖矩阵、sanitizer 与 CI
└── latency-testing.md  延迟追踪与测量
```

---

## REST API 接口

所有路由由 StreamApiServer 在单一端口（默认 8080）提供：

| 方法 | 路径 | 描述 |
|------|------|------|
| GET | `/api/status` | 服务运行状态 + 运行时长 |
| GET | `/api/current` | 当前帧检测结果 |
| GET | `/api/events?limit=N` | 最近检测事件 |
| GET | `/api/faces` | 已注册人脸列表 |
| POST | `/api/faces` | 注册人脸 (multipart: name + image) |
| DELETE | `/api/faces/{name}` | 删除人脸 |
| GET | `/api/latency/stats` | 管线延迟百分位数 |
| GET | `/api/latency/recent?limit=N` | 最近延迟追踪记录 |
| POST | `/api/latency/reset` | 重置延迟统计 |
| GET | `/api/v1/sessions` | 列出所有会话 |
| POST | `/api/v1/sessions` | 创建会话 (JSON body) |
| GET | `/api/v1/sessions/:id` | 会话状态 + 指标 |
| DELETE | `/api/v1/sessions/:id` | 从注册表移除会话（不停止底层流） |
| PUT | `/api/v1/sessions/:id/effects` | 更新特效配置 (JSON body) |
| GET | `/api/v1/sessions/:id/results` | 按会话查询检测结果 |

---

## 开发路线

**已完成** — Phase 1：进程内 FFmpeg 管线（取代 fork+pipe）+ EffectPlugin 接口 · Phase 2：进程级共享 StreamServer + StreamSession/EventBus · Phase 3：合并式 HTTP API + Effect 动态配置 · Phase 4：legacy `ai::` fork+pipe 死代码清理 · 遗留修复：人脸检测、帧率 pacing、serial 埋点（2026-10-03） · net 层微基准（`streamsight-netbench`，2026-10-03）。

**规划中**

- **EncoderPool** —— 共享编码线程池，目标 8 路 P99 < 300ms
- **边缘 LLM 推理调度器** —— 以模型测速可行性为前置闸门
- **内容理解** —— 视频摘要 + Agent 工具接口
- **CDN** —— 基于自研 RPC 的边缘调度（不引入 gRPC）

---

## 环境要求

| 组件 | 版本 |
|------|------|
| 编译器 | GCC 9+ / Clang 9+ (C++17) |
| OpenCV | 4.x，含 DNN 模块 |
| FFmpeg | 4.x+ (libavformat/libavcodec/libavutil/libswscale) |
| CMake | 3.14+ |
| 操作系统 | Linux (epoll) / Windows (select) |

---

## 参与贡献

欢迎贡献！构建、测试与代码规范请见 [CONTRIBUTING.md](CONTRIBUTING.md)，并请遵守[行为准则](CODE_OF_CONDUCT.md)。

## 许可证

[Apache License 2.0](LICENSE)
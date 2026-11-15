# 安装与运行指南

## 1. 依赖安装

### 系统要求

- Linux (Ubuntu 20.04+ / Debian 11+)
- GCC 9+ / Clang 9+（C++17；测试目标使用 `std::filesystem`）
- FFmpeg（用于 H.264 编码）
- OpenCV 4.x（含 DNN 模块）
- CMake 3.14+

### 安装依赖

```bash
# 基础构建工具
sudo apt update
sudo apt install -y build-essential pkg-config cmake

# FFmpeg（H.264 编码必需）
sudo apt install -y ffmpeg

# FFmpeg 开发库（streamsight 目标需要）
sudo apt install -y libavformat-dev libavcodec-dev libavutil-dev libswscale-dev

# OpenCV 4（含 DNN 模块）
sudo apt install -y libopencv-dev

# 验证 OpenCV 版本
pkg-config --modversion opencv4
```

### 验证 FFmpeg 与 OpenCV

```bash
ffmpeg -version | head -1
# 应输出: ffmpeg version 4.x.x ...

pkg-config --libs opencv4
# 应输出: -lopencv_core -lopencv_dnn ... 等
```

---

## 2. 获取 AI 模型

### 人脸检测模型（YuFaceDetectNet / ONNX）

```bash
mkdir -p models

# 下载 YuFaceDetectNet (320×320 输入)
wget -O models/face_detection.onnx \
  https://github.com/opencv/opencv_zoo/raw/main/models/face_detection_yunet/face_detection_yunet_2023mar.onnx
```

> **备选**：也可使用 RetinaFace-MobileNet ONNX 模型。
> 若模型输出格式不同，需调整 `FaceDetector::PostProcess()` 中的解析逻辑。

### 人脸识别模型（ArcFace / ONNX）

```bash
# 下载 ArcFace (InsightFace MobileNet 版本)
wget -O models/face_recognition.onnx \
  https://github.com/opencv/opencv_zoo/raw/main/models/face_recognition_sface/face_recognition_sface_2021dec.onnx
```

> **注意**：若使用 InsightFace 的 ArcFace（512-D 输出），需确认模型输入为 112×112 RGB，
> 与 `FaceRecognizer.cpp` 的预处理一致（`/127.5 - 1`）。

---

## 3. 编译

### CMake 构建（主构建方式）

```bash
mkdir -p build && cd build
cmake .. && make -j$(nproc)
# 编译产物在 build/bin/
```

CMake 会自动检测 FFmpeg 和 OpenCV 依赖，缺少依赖时只跳过相关目标：`test_core` 始终构建；`test_ai_core` 需要 OpenCV；`test_ffmpeg` / `test_api`、`streamsight` 和 `streamsight-stress` 需要 FFmpeg + OpenCV。

### 构建选项

```bash
# 启用测试目标（GoogleTest + ctest）
cmake .. -DBUILD_TESTS=ON && make -j$(nproc)
ctest --output-on-failure            # 全部
ctest -L fast --output-on-failure    # 无 FFmpeg/OpenCV 依赖的快车道
ctest -L tsan --output-on-failure    # test_core + test_rtsp_integration（标签，不启用 TSan 检测）
```

测试目标、覆盖范围与新增测试约定见 [testing.md](testing.md)。

### 测试与 sanitizer

测试依赖 GoogleTest：优先安装系统包 `libgtest-dev`；系统未提供时 CMake 会通过 FetchContent 自动拉取（离线环境需预置源码）。测试目标使用 `std::filesystem`，因此编译器需 GCC 9+ / Clang 9+。

```bash
# ASan + UBSan（含泄漏检测）
cmake -S . -B build-asan -DBUILD_TESTS=ON -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DENABLE_SANITIZERS=address,undefined
cmake --build build-asan -j$(nproc)
ASAN_OPTIONS=detect_leaks=1 \
LSAN_OPTIONS=suppressions=$PWD/tests/lsan_suppressions.txt \
UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 \
ctest --test-dir build-asan --output-on-failure

# TSan（core 测试 + tsan 标签用例）
cmake -S . -B build-tsan -DBUILD_TESTS=ON -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DENABLE_SANITIZERS=thread
cmake --build build-tsan --target test_core -j$(nproc)
ctest --test-dir build-tsan -L tsan --output-on-failure
```

### 编译产物

| 目标 | 说明 |
|---|---|
| `streamsight` | ★ 主入口：StreamSession + StreamApiServer（音视频 + RTMP） |
| `test_core` | net / rtsp / observe / FaceDatabase / JSON 工具，无外部依赖 |
| `test_rtsp_integration` | RTSP 服务端端到端：握手、RTCP 指标、GOP 重放、慢客户端隔离 |
| `test_ai_core` | AI 与 Effect 纯逻辑（需要 OpenCV） |
| `test_ffmpeg` | FFmpeg 工具、输出适配器、Pacer 与 StreamSession 生命周期 |
| `test_api` | StreamApiServer 会话注册表（HTTP 路由尚未覆盖） |
| `streamsight-netbench` | 网络层微基准（工具，不注册进 ctest） |
| `streamsight-stress` | 多流压力测试（工具，不注册进 ctest） |

---

## 4. 运行

### 模式一：本地视频文件（streamsight，推荐）

```bash
# 基础 RTSP 推流（含音频）
./build/bin/streamsight --input pic/test.mp4 --port 8554

# RTSP + RTMP 双输出
./build/bin/streamsight --input pic/test.mp4 --rtmp rtmp://localhost:1935/live/test --port 8554

# USB 摄像头（含 AI）
./build/bin/streamsight --source camera --input 0 --port 8554

# 跳过 AI
./build/bin/streamsight --input pic/test.mp4 --no-ai --port 8554
```

### 禁用 AI（仅转码推流）

```bash
./build/bin/streamsight --input pic/test.mp4 --no-ai --port 8554
```

---

## 5. 验证

### 播放 RTSP 流

```bash
# ffplay
ffplay rtsp://localhost:8554/live

# VLC
vlc rtsp://localhost:8554/live
```

### 查询 REST API

```bash
# 服务状态
curl http://localhost:8080/api/status

# 当前帧分析结果
curl http://localhost:8080/api/current | python3 -m json.tool

# 最近 10 条事件
curl "http://localhost:8080/api/events?limit=10"

# 列出所有 session
curl http://localhost:8080/api/v1/sessions

# session 详情
curl http://localhost:8080/api/v1/sessions/session_1
```

### 运行压力测试

```bash
# 使用 stress_config.yaml 配置
./build/bin/streamsight-stress --config scripts/stress_config.yaml

# 或使用 Python 脚本
python3 scripts/stress_test.py --streams 4 --duration 60
```

### 注册人脸

```bash
# 准备一张清晰正面人脸照片
curl -X POST http://localhost:8080/api/faces \
  -F "name=Alice" \
  -F "image=@/path/to/alice.jpg"

# 确认注册
curl http://localhost:8080/api/faces
```

### 查看事件日志

```bash
tail -f events.jsonl | python3 -c "
import sys, json
for line in sys.stdin:
    obj = json.loads(line)
    for f in obj['faces']:
        print(f'[{obj[\"ts\"]}] {f[\"name\"]} conf={f[\"conf\"]:.2f}')
"
```

---

## 6. 配置选项速查

| 选项 | 默认值 | 说明 |
|------|--------|------|
| `--source` | `file` | 输入类型：`file`（文件/URL）或 `camera`（v4l2） |
| `--input` | `test.h264` | 输入 URL（文件路径 / 摄像头索引 / `rtsp://...`） |
| `--width` | `640` | 输出宽度（像素） |
| `--height` | `480` | 输出高度（像素） |
| `--fps` | `25` | 帧率 |
| `--port` | `8554` | RTSP 端口 |
| `--http-port` | `8080` | HTTP API 端口 |
| `--suffix` | `live` | RTSP 路径后缀 |
| `--detect-model` | `models/face_detection.onnx` | 检测模型路径 |
| `--recog-model` | `models/face_recognition.onnx` | 识别模型路径 |
| `--db` | `faces.json` | 人脸数据库路径 |
| `--log` | `events.jsonl` | 事件日志路径 |
| `--analyze-fps` | `5` | AI 分析帧率（降低此值可减少 CPU 占用） |
| `--no-ai` | — | 禁用 AI，仅编码推流 |
| `--no-audio` | — | 禁用音频 |
| `--rtmp` | — | RTMP 推流地址（如 rtmp://localhost:1935/live/stream） |
| `--bitrate` | `2000000` | 编码码率（bps） |
| `--threads` | `2` | 编码线程数 |
| `--pipeline-mode` | `serial` | 管线模式：`serial`（单线程）或 `parallel`（3-stage） |
| `--ringbuf-size` | `4` | RingBuffer 大小（parallel 模式） |
| `--max-frame-age-ms` | `500` | 帧最大存活时间（背压修剪） |
| `--time-window-ms` | `0` | 滑动时间窗口宽度（背压修剪） |
| `--eventloop-threads` | `2` | 进程级 EventLoop 线程数 |
| `--session-timeout` | `60` | RTSP 会话保活超时（秒）：任何 RTSP 请求或 RTCP 包都算保活，超时未活动则回收；`0` 关闭回收 |
| `--max-clients-per-session` | `4` | 单条流允许的最大拉流客户端数，超出时 DESCRIBE 返回 503 |
| `--max-total-kbps` | `0` | 全部客户端输出带宽上限（kbps），达到后新客户端 DESCRIBE 返回 503；`0` 表示不限 |

### 延迟追踪环境变量

| 变量 | 默认值 | 说明 |
|------|--------|------|
| `STREAMSIGHT_LATENCY_ENABLE` | (空) | 设置为 `1` 开启延迟追踪 |
| `STREAMSIGHT_LATENCY_LOG` | `runtime/latency_events.jsonl` | JSONL 日志输出路径 |
| `STREAMSIGHT_LATENCY_BUFFER_SIZE` | `10000` | 内存环形缓冲区大小 |

开启方式、埋点范围与日志分析见 [latency-testing.md](latency-testing.md)。

---

## 7. 常见问题

**Q: 编译时找不到 OpenCV**

```
pkg-config --exists opencv4 || echo "OpenCV 4 not found"
# 若未找到，尝试：
sudo apt install libopencv-dev
# 或从源码编译 OpenCV 4
```

**Q: 端口 554 权限被拒**

```bash
# 使用非特权端口
./build/bin/streamsight --input pic/test.mp4 --port 8554

# 或给二进制添加 CAP_NET_BIND_SERVICE
sudo setcap 'cap_net_bind_service=+eip' ./build/bin/streamsight
```

**Q: AI 模型加载失败**

程序会打印警告并继续运行，但不做 AI 分析。请确认：
1. `models/` 目录下存在对应 `.onnx` 文件
2. OpenCV 编译时包含 DNN 模块：`pkg-config --libs opencv4 | grep dnn`

**Q: ffplay 播放花屏**

H.264 流可能在 P 帧前缺少 SPS/PPS。检查 FFmpeg GOP 设置（`-g` 参数），确保关键帧间隔不超过 2 秒。

# REST API 接口文档

HTTP API 默认监听 `http://0.0.0.0:8080`。所有响应均为 JSON，包含 CORS 头。

`StreamApiServer` 是进程级控制面：它在单端口上提供查询、管理和统计接口，只做路由、参数解析与 JSON 序列化，不参与解码、推理、编码或 RTP 发送。两条容易混淆的路由是：`/api/v1/sessions` 表示服务端**流会话注册表**，`/api/v1/rtsp/sessions` 表示 RTSP **客户端侧**实时统计。

---

## GET /api/status

返回服务器运行状态。

**响应**

```json
{
  "status": "running",
  "uptime_seconds": 3600,
  "port": 8080
}
```

---

## GET /api/current

返回最近一帧的分析结果。

> 当前 `main.cpp` 的事件订阅只填充 `frame_id` 与 `timestamp_ms`，因此实际响应中的 `faces` 为空数组；下面的结构是接口字段定义。

**响应**

```json
{
  "timestamp_ms": 1710000000000,
  "frame_id": 1234,
  "faces": [
    {
      "name": "Alice",
      "confidence": 0.951,
      "similarity": 0.720,
      "recognized": true,
      "box": { "x": 100, "y": 50, "width": 80, "height": 90 }
    },
    {
      "name": "unknown",
      "confidence": 0.823,
      "similarity": 0.210,
      "recognized": false,
      "box": { "x": 300, "y": 120, "width": 65, "height": 75 }
    }
  ]
}
```

**字段说明**

| 字段 | 类型 | 说明 |
|------|------|------|
| `timestamp_ms` | int64 | Unix 毫秒时间戳 |
| `frame_id` | int | 帧序号 |
| `faces[].name` | string | 识别出的姓名，未识别为 `"unknown"` |
| `faces[].confidence` | float | 检测置信度 [0,1] |
| `faces[].similarity` | float | 与最近匹配的余弦相似度 |
| `faces[].recognized` | bool | 是否超过识别阈值 |
| `faces[].box` | object | 人脸框像素坐标 |

---

## GET /api/events?limit=100

返回最近 N 条包含人脸的检测事件。服务端只保留人脸列表非空的事件；当前事件来源不携带人脸明细，因此实际返回空数组。

**查询参数**

| 参数 | 类型 | 默认值 | 说明 |
|------|------|--------|------|
| `limit` | int | 100 | 返回的最大事件数 |

**响应**：与 `/api/current` 格式相同的 JSON 数组。

```json
[
  { "timestamp_ms": ..., "frame_id": ..., "faces": [...] },
  ...
]
```

---

## GET /api/faces

返回已注册的人脸姓名列表。

**响应**

```json
["Alice", "Bob", "Charlie"]
```

---

## POST /api/faces

注册新人脸（或覆盖同名记录）。

**请求**：`multipart/form-data`

| 字段 | 类型 | 说明 |
|------|------|------|
| `name` | string | 人员姓名 |
| `image` | file | 人脸图片（JPEG/PNG/BMP，包含清晰正面人脸） |

**示例**

```bash
curl -X POST http://localhost:8080/api/faces \
  -F "name=Alice" \
  -F "image=@alice.jpg"
```

**响应（成功）**

```json
{ "ok": true, "name": "Alice" }
```

**响应（失败）**

```json
{ "error": "Cannot decode image" }
```

---

## DELETE /api/faces/{name}

删除指定姓名的人脸记录。

**示例**

```bash
curl -X DELETE http://localhost:8080/api/faces/Alice
```

**响应**

```json
{ "ok": true, "name": "Alice" }
```

若姓名不存在，`ok` 为 `false`，`name` 仍回显请求中的姓名：

```json
{ "ok": false, "name": "Alice" }
```

---

---

## GET /api/latency/stats

返回各模块延迟统计（avg/p50/p95/p99/max），需先开启 LatencyTracer（设置 `STREAMSIGHT_LATENCY_ENABLE=1`）。
开启方式、埋点范围与日志分析见 [latency-testing.md](latency-testing.md)。

**响应**

响应是一个以指标名为 key 的对象，每个指标包含以下字段（时间单位均为毫秒）：

```json
{
  "pipeline.full": {
    "count": 150,
    "avg_ms": 18.7,
    "min_ms": 12.1,
    "max_ms": 32.1,
    "p50_ms": 17.5,
    "p90_ms": 24.8,
    "p95_ms": 25.3,
    "p99_ms": 28.9,
    "total_ms": 2805.0
  }
}
```

| 字段 | 含义 |
|------|------|
| `count` | 采样次数 |
| `avg_ms` / `total_ms` | 平均耗时 / 累计耗时 |
| `min_ms` / `max_ms` | 最小 / 最大耗时 |
| `p50_ms` / `p90_ms` / `p95_ms` / `p99_ms` | 分位数耗时 |

未开启延迟追踪时返回空对象 `{}`。

---

## GET /api/latency/recent?limit=100

返回最近 N 条延迟追踪事件（JSON 数组）。

**查询参数**

| 参数 | 类型 | 默认值 | 说明 |
|------|------|--------|------|
| `limit` | int | 100 | 返回的最大事件数 |

每条事件包含 `timestamp_ms`、`trace_id`、`stream_id`、`frame_id`、`module`、`stage`、`event`、`duration_us`。

---

## POST /api/latency/reset

重置内存中的延迟统计数据（不删除磁盘日志文件）。

**响应**

```json
{ "ok": true }
```

---

## GET /api/v1/rtsp/sessions

返回所有活跃 **RTSP 媒体会话**的拉流统计：每会话的客户端数、总输出码率、
背压丢包与 UDP 丢包累计。与下文的 `/api/v1/sessions`（推流会话注册表）
是两个不同的概念：前者描述 RTSP 客户端侧（谁在看、看得有多流畅），
后者描述服务端的编码/推流会话。

数据来自每秒采样一次的内部指标（`session.<sid>.client.<ip>_<port>.<field>`），
客户端在 PLAY 后开始产出统计，连接断开或被回收后自动消失。

**响应**

```json
{
  "sessions": [
    {
      "session_id": 7,
      "clients": 2,
      "output_kbps": 4000,
      "backpressure_drops": 12,
      "udp_drops": 0,
      "client_details": [
        {
          "client": "127.0.0.1_50000",
          "output_kbps": 2100,
          "fps": 25,
          "pps": 130,
          "fraction_lost": 0,
          "rtt_us": 1200,
          "watermark": 3.4,
          "backpressure_drops": 12,
          "udp_drops": 0
        }
      ]
    }
  ]
}
```

字段说明：

| 字段 | 含义 |
|---|---|
| `session_id` | RTSP 媒体会话 ID（JSON 数字） |
| `clients` | 该流当前的 RTSP 拉流客户端数（会话级聚合） |
| `client` | 客户端标识，形如 `<ip>_<rtsp_port>`（仅 `client_details` 内） |
| `output_kbps` | 该客户端（或会话内所有客户端合计）的实时输出码率 |
| `fps` / `pps` | 帧率 / 包率；按 RTP marker 位统计一帧 |
| `fraction_lost` / `rtt_us` | 来自客户端 RTCP RR 的丢包率与环回延迟 |
| `watermark` | TCP interleaved 发送队列水位百分比（已积压包数 / 队列容量 500 × 100） |
| `backpressure_drops` | 进入「丢到下一个 I 帧」状态后丢弃的包数（写队列满触发） |
| `udp_drops` | UDP 模式下内核发送缓冲满（EAGAIN）丢弃的包数 |

列表接口的每个会话对象包含会话级聚合字段（`session_id`、`clients`、
`output_kbps`、`backpressure_drops`、`udp_drops`，后三者为该会话所有
客户端之和），以及逐客户端的 `client_details` 数组；`fps`、`pps`、
`fraction_lost`、`rtt_us`、`watermark` 只出现在 `client_details` 的元素中。

---

## GET /api/v1/rtsp/sessions/:id

返回指定 RTSP 媒体会话的客户端明细。响应与列表接口使用同一
`{"sessions":[...]}` 信封，其中数组只含一个元素（该会话对象），结构
与上一接口中的单个会话对象相同。

会话不存在（或尚未有存活客户端）时返回 `404`，响应体为：

```json
{ "error": "Unknown session" }
```

---

## GET /api/v1/sessions

返回所有已注册流会话的 ID 数组。ID 由服务端生成，形如 `sess_<n>`。

**响应**

```json
["sess_1", "sess_2"]
```

**说明**：该接口只返回 ID，不返回会话状态；单个会话的详细状态使用 `GET /api/v1/sessions/:id`。

---

## POST /api/v1/sessions

根据 JSON body 创建新的 StreamSession，并在注入了共享 StreamServer 时尝试启动它。

**请求**：JSON body

```json
{
  "input_url": "pic/test.mp4",
  "width": 640,
  "height": 480,
  "fps": 25,
  "rtsp_suffix": "live",
  "http_port": 8080,
  "bitrate": 2000000,
  "pipeline_mode": "serial",
  "enable_ai": true,
  "analyze_fps": 5,
  "enable_audio": true,
  "rtmp_url": "",
  "effects_json": ""
}
```

| 字段 | 类型 | 默认值 | 说明 |
|------|------|--------|------|
| `input_url` | string | 空字符串 | 输入 URL（文件路径 / `v4l2:/dev/videoN` / `rtsp://...`）。业务上必填，但代码不做非空校验 |
| `width` | int | 640 | 输出宽度 |
| `height` | int | 480 | 输出高度 |
| `fps` | int | 25 | 帧率 |
| `rtsp_suffix` | string | "live" | RTSP 路径后缀 |
| `http_port` | int | 8080 | 写入会话状态并在 `GET /:id` 中回报；不会为新会话单独启动 HTTP 服务 |
| `bitrate` | int | 2000000 | 编码码率 (bps) |
| `pipeline_mode` | string | "serial" | 管线模式：`serial` 或 `parallel` |
| `enc_threads` | int | 2 | 编码线程数 |
| `ringbuf_size` | int | 4 | 管线 RingBuffer 容量 |
| `max_frame_age_ms` | int | 500 | 帧最大存活时间 |
| `time_window_ms` | int | 0 | 丢帧策略的滑动时间窗（0 表示未启用） |
| `enable_ai` | bool | true | 是否启用 AI 分析 |
| `analyze_fps` | int | 5 | AI 分析帧率 |
| `enable_audio` | bool | true | 是否启用音频 |
| `rtmp_url` | string | "" | RTMP 推流地址（空则不推） |
| `effects_json` | string | "" | Effect 插件 JSON 配置 |

**响应**

```json
{ "session_id": "sess_1" }
```

**说明**：响应不含 `ok` 字段；当前实现不检查底层 `StreamSession::Start()` 的返回值，启动失败时仍会返回新 ID。

---

## GET /api/v1/sessions/:id

返回指定 session 的详细状态。

**响应**

```json
{
  "stream_id": "sess_1",
  "running": true,
  "frames_processed": 1500,
  "frames_dropped": 3,
  "uptime_seconds": 60,
  "rtsp_port": 8554,
  "http_port": 8080
}
```

| 字段 | 类型 | 说明 |
|------|------|------|
| `stream_id` | string | 会话 ID（等于请求路径中的 `:id`） |
| `running` | bool | 管线是否在运行 |
| `frames_processed` / `frames_dropped` | int64 | 已处理 / 已丢弃帧数 |
| `uptime_seconds` | int64 | 会话运行时长 |
| `rtsp_port` / `http_port` | int | 会话使用的 RTSP / HTTP 端口 |

会话不存在时 HTTP 状态仍为 `200`，响应中额外带 `error` 字段：

```json
{
  "stream_id": "sess_missing",
  "running": false,
  "frames_processed": 0,
  "frames_dropped": 0,
  "uptime_seconds": 0,
  "rtsp_port": 0,
  "http_port": 0,
  "error": "Session not found"
}
```

---

## DELETE /api/v1/sessions/:id

从注册表中移除指定 session。当前实现只删除注册表条目，不调用底层 `StreamSession::Stop()`，也不会立即中断已建立的 RTSP 拉流。

**响应（存在）**

```json
{ "ok": true, "session_id": "sess_1" }
```

**响应（不存在）**

```json
{ "ok": false, "session_id": "sess_1" }
```

---

## PUT /api/v1/sessions/:id/effects

动态更新 session 的 Effect 插件配置。

**请求**：JSON body

```json
{
  "detect_model": "models/face_detection.onnx",
  "recog_model": "models/face_recognition.onnx",
  "analyze_fps": 10
}
```

**响应（成功）**

```json
{ "ok": true, "session_id": "sess_1" }
```

**响应（会话不存在）**：`404`

```json
{ "error": "Session not found" }
```

`UpdateEffects` 返回失败时 HTTP 状态仍为 `200`：

```json
{ "ok": false, "session_id": "sess_1" }
```

---

## GET /api/v1/sessions/:id/results

返回指定 session 的当前状态、已启用的特效列表，以及人脸插件是否就绪。

**响应**

```json
{
  "session_id": "sess_1",
  "status": {
    "stream_id": "sess_1",
    "running": true,
    "frames_processed": 1500,
    "frames_dropped": 3,
    "uptime_seconds": 60,
    "rtsp_port": 8554,
    "http_port": 8080
  },
  "effects": ["FaceRecognition"],
  "face_plugin": "active"
}
```

| 字段 | 说明 |
|------|------|
| `status` | 与 `GET /api/v1/sessions/:id` 相同的状态对象 |
| `effects` | 当前 EffectChain 中的插件名称数组 |
| `face_plugin` | 人脸插件存在时为 `"active"`，否则为 `null` |

**当前实现边界**：该路由注册在通用 `GET /api/v1/sessions/:id` 之后，httplib 按注册顺序取首个匹配，因此当前实际请求会被通用路由截获并返回会话状态。接入方应以 `GET /api/v1/sessions/:id` 为准。

---

## 错误响应

| HTTP 状态码 | 场景 |
|-------------|------|
| 400 | 人脸接口缺少 `name` / `image` 字段，或图片无法解码 |
| 404 | `PUT /effects` 或 `/api/v1/rtsp/sessions/:id` 指定的会话不存在 |
| 422 | 图片中无法提取人脸特征 |
| 503 | 人脸数据库/识别器未注入 |

`POST /api/v1/sessions` 当前没有失败状态码：即使底层启动失败也返回 `200` 和新 ID。

---

## 当前实现边界

以下行为来自当前实现，接入方需要按实际行为处理；对应接口的详细说明见上文各节。

1. `POST /api/v1/sessions` 不校验 `input_url` 是否为空，也不检查 `StreamSession::Start()` 的返回值；启动失败时仍返回新 ID。
2. `DELETE /api/v1/sessions/:id` 只移除注册表条目，不停止底层 `StreamSession`。
3. `GET /api/v1/sessions/:id` 对未知 id 返回 HTTP `200` 和 `error` 字段，而不是 `404`。
4. `GET /api/v1/sessions/:id/results` 被通用 `GET /api/v1/sessions/:id` 路由遮蔽，当前不可达。
5. 当前事件来源不含人脸明细，`/api/current` 的 `faces` 恒为空数组，`/api/events` 恒为空数组。

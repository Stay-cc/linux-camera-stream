# 相机私有控制协议设计（LCSP/1）

> LCSP = Linux Camera Stream Protocol  
> 版本：v1（明文 TCP，面向局域网/本机调试；认证与加密作为 v2 扩展）  
> 定位：相机设备的**控制面**协议，与 RTSP/RTP **数据面**分离。

---

## 1. 目标与非目标

### 目标
- 控制相机：曝光、增益、亮度等参数的读取/设置与能力查询；
- 控制流媒体生命周期：配置、启动、停止、状态查询；
- 事件推送：流状态变化、统计信息、参数变化；
- 可扩展、可调试、易实现：长度前缀成帧 + 二进制 TLV + CRC32；
- 客户端与服务端都能处理 TCP 粘包/拆包、超时、断线重连。

### 非目标（v1 不做）
- 认证/加密（后续 AUTH/TLS，v2 再做）；
- 流媒体数据传输（音视频数据仍走 RTSP/RTP，不经过本协议）；
- 固件升级、文件传输、多用户权限管理；
- 跨公网部署（v1 默认仅限可信 LAN 或本机）。

---

## 2. 总体架构

```
┌──────────────────── 控制面（TCP 默认 9000）────────────────────┐
│  Client / Qt UI / CLI                    Camera Device         │
│  ┌─────────────┐   LCSP/1 over TCP      ┌─────────────────┐   │
│  │ CameraClient │◄======================►│ ControlServer    │   │
│  │ (pending map │   REQ / RSP / EVENT    │  └─ CameraService│   │
│  │  + 重连)     │                        │       ├─ V4L2 ctrl│   │
│  └─────────────┘                        │       └─ Pipeline │   │
└─────────────────────────────────────────┴─────────────────────┘
                                                      │
                                    H.264 帧 / RTP / RTSP（数据面）
                                                      ▼
                                            RTSP Server / Client
```

原则：
- **控制面与数据面分离**：控制协议只发命令、状态、少量事件，不传图像数据；
- **一问一答 + 异步事件**：REQ 必须对应 RSP（按 `seq` 匹配），EVENT 单向推送；
- **命令串行化**：所有改变相机/流状态的命令交由 `CameraService` 单线程队列执行，避免并发状态竞争。

---

## 3. 传输与成帧

### 3.1 传输
- TCP；默认端口 **9000**（可配置）；
- 所有多字节整数使用**网络字节序（大端）**；
- 字符串为 UTF-8，不带 `\0` 结尾；
- 一个 TCP 连接可承载任意数量请求，靠 `seq` 匹配应答（不要求按发送顺序返回，但必须每个都回）。

### 3.2 帧格式

```
+------------------- 固定 16 字节 Header -------------------+------+------+
| magic | ver | type | cmd_id | status | seq_id | payload_len | payload | crc32 |
| 2B    | 1B  | 1B   | 2B     | 2B     | 4B     | 4B          | N B     | 4B    |
+------------------------------------------------------------+------+------+
```

| 字段 | 大小 | 说明 |
|---|---|---|
| magic | 2B | `0xCA 0xFE`，帧起始标识 |
| version | 1B | 协议版本，当前 `0x01` |
| type | 1B | `0x01`=REQUEST，`0x02`=RESPONSE，`0x03`=EVENT |
| cmd_id | 2B | 命令号/事件号（见第 5、6 节） |
| status | 2B | 仅 RESPONSE 使用，请求/事件填 0；状态码见第 4 节 |
| seq_id | 4B | 请求序号；RESPONSE 必须回显对应请求的 seq；EVENT 由服务端递增生成 |
| payload_len | 4B | payload 字节数，0 表示无负载 |
| payload | N B | TLV 序列（可空，N 可为 0） |
| crc32 | 4B | 对 `magic..payload`（Header 16B + Payload N）做 IEEE CRC32 |

> Header 总计 `2+1+1+2+2+4+4 = 16` 字节。  
> CRC32 参数：多项式 `0xEDB88320`，初始值 `0xFFFFFFFF`，结果异或 `0xFFFFFFFF`（即常规 IEEE 802.3 CRC32）。

### 3.3 长度与安全限制
- `MAX_PAYLOAD_LEN = 16384` 字节；超长帧直接判非法并断开连接；
- `MAX_PACKET_LEN = 16 + 16384 + 4 = 16404`；
- 接收端必须按字节流重组：先读满 16B header → 校验 magic/version/长度 → 再读满 `payload_len + 4` 字节 → 校验 CRC；
- **禁止假设一次 recv 等于一帧**；必须处理半包、多帧粘连；
- 任何 magic/version/length/CRC 错误：记录日志并**关闭该连接**（避免解析错误数据）；未知命令/未知 TLV 则回错误码或忽略，不断开。

---

## 4. 消息类型与状态码

### 4.1 type
| 值 | 名称 | 说明 |
|---|---|---|
| 0x01 | REQUEST | 客户端→服务端，需要应答 |
| 0x02 | RESPONSE | 服务端→客户端，必须带原请求 seq 和 status |
| 0x03 | EVENT | 服务端→客户端，异步推送 |

### 4.2 status（RESPONSE 使用）
| 值 | 名称 | 含义 |
|---|---|---|
| 0x0000 | OK | 成功 |
| 0x0001 | INVALID_ARGUMENT | 参数非法/越界/配置不支持 |
| 0x0002 | UNKNOWN_COMMAND | 不支持的 cmd_id |
| 0x0003 | UNSUPPORTED | 该功能/参数当前设备不支持 |
| 0x0004 | INVALID_STATE | 当前状态不允许该操作（如采集中不允许重新配置） |
| 0x0005 | BUSY | 正在状态迁移，稍后重试 |
| 0x0006 | NOT_FOUND | 参数/设备/资源不存在 |
| 0x0100 | INTERNAL_ERROR | 内部错误 |
| 0x0101 | IO_ERROR | 设备/网络 I/O 错误 |
| 0x0102 | RESOURCE_ERROR | 资源不足（内存/线程/端口） |

错误时可在 payload 中带 `ERROR_TEXT`（tag 0x0001，string）方便排查；客户端**不能依赖错误文本做逻辑判断**，必须以 status 为准。

---

## 5. TLV 负载格式

### 5.1 结构
```
+---------+----------+----------------+
| tag     | length   | value          |
| 2B (BE) | 2B (BE)  | length Bytes   |
+---------+----------+----------------+
```
- `length` 是 value 字节数，不包含 4 字节 TLV 头；
- 按顺序连续排列直到 payload 结束；
- 未知 tag：接收方必须根据 length **跳过**，不得崩溃（向前兼容）；
- 已知 tag 重复出现：除明确允许重复的（如 `PARAM_DESC`）外，取最后一个或返回 `INVALID_ARGUMENT`；v1 建议约定明确：普通字段不允许重复，`PARAM_DESC` 可重复；
- 容器类 tag（如 `PARAM_DESC`）：value 本身是子 TLV 序列。

数据类型编码：
| 类型 | 编码 |
|---|---|
| u8 / u16 / u32 / u64 | 1/2/4/8 字节大端 |
| i32 | 4 字节二进制补码大端 |
| bool | u8，0=false，1=true |
| string | UTF-8 字节序列，无终止符，length 为字节数 |

### 5.2 Tag 分配表

**通用**
| Tag | 名称 | 类型 | 说明 |
|---|---|---|---|
| 0x0001 | ERROR_TEXT | string | RSP 出错时的描述 |

**设备信息**
| Tag | 名称 | 类型 | 说明 |
|---|---|---|---|
| 0x1001 | MODEL | string | 设备型号 |
| 0x1002 | FIRMWARE | string | 固件/程序版本 |
| 0x1003 | SERIAL | string | 序列号 |
| 0x1004 | API_VERSION | u16 | 协议/接口版本，当前 1 |

**参数**
| Tag | 名称 | 类型 | 说明 |
|---|---|---|---|
| 0x2001 | PARAM_ID | u16 | 参数号（见 5.3） |
| 0x2002 | PARAM_VALUE | i32 | 参数当前值 |
| 0x2003 | PARAM_NAME | string | 参数可读名/单位说明 |
| 0x2004 | PARAM_MIN | i32 | 最小值 |
| 0x2005 | PARAM_MAX | i32 | 最大值 |
| 0x2006 | PARAM_STEP | i32 | 步进，>0 |
| 0x2007 | PARAM_DEFAULT | i32 | 默认值 |
| 0x2010 | PARAM_DESC | container | 重复；子 TLV：0x2001/0x2003~0x2007 |

**流配置与状态**
| Tag | 名称 | 类型 | 说明 |
|---|---|---|---|
| 0x3001 | STREAM_URL | string | 拉流地址，如 `rtsp://192.168.1.10:8554/live` |
| 0x3002 | WIDTH | u16 | 宽 |
| 0x3003 | HEIGHT | u16 | 高 |
| 0x3004 | FPS | u16 | 目标帧率 |
| 0x3005 | BITRATE | u32 | 目标码率，单位 bps |
| 0x3006 | STATE | u8 | 0=IDLE，1=STARTING，2=STREAMING，3=STOPPING，4=ERROR |
| 0x3007 | FRAME_COUNT | u64 | 已采集/处理帧总数 |
| 0x3008 | DROP_COUNT | u64 | 丢弃帧总数 |
| 0x3009 | CODEC | string | 编码名，如 `"H264"` |
| 0x300A | ACTUAL_FPS_X100 | u16 | 实际帧率×100，如 2500=25.00fps |
| 0x300B | STREAM_ERROR | string | 流错误描述（可选） |
| 0x300C | RECONNECT_COUNT | u64 | 设备断连后重连成功恢复出帧的次数 |
| 0x300D | RECONNECT_ATTEMPTS | u64 | 重开设备的尝试次数 |
| 0x300E | QUEUE_DROP_COUNT | u64 | SPSC 队列满时丢弃的新帧数 |
| 0x300F | ENCODE_MS_X100 | u32 | 单帧编码平均耗时×100（单位 0.01ms，如 103=1.03ms，最近 600 帧窗口） |
| 0x3010 | ENCODE_P95_MS_X100 | u32 | 单帧编码耗时 P95×100（0.01ms） |
| 0x3011 | ENCODE_P99_MS_X100 | u32 | 单帧编码耗时 P99×100（0.01ms） |
| 0x3012 | ENCODE_MAX_MS_X100 | u32 | 单帧编码耗时最大值×100（0.01ms） |

### 5.3 参数 ID 表（v1）
| PARAM_ID | 含义 | V4L2 对照 | 类型 | 备注 |
|---|---|---|---|---|
| 0x0001 | 曝光 | `V4L2_CID_EXPOSURE_ABSOLUTE`（或驱动等价项） | i32 | 单位/范围以 `GET_PARAM_CAPABILITIES` 与驱动 `VIDIOC_QUERYCTRL` 为准 |
| 0x0002 | 增益 | `V4L2_CID_GAIN` / `V4L2_CID_ANALOGUE_GAIN` | i32 | 按驱动实际支持的 CID 映射 |
| 0x0003 | 亮度 | `V4L2_CID_BRIGHTNESS` | i32 | 可能只读，能力查询会标注/过滤 |

> v1 只实现设备实际支持的参数；`GET_PARAM_CAPABILITIES` 返回实际可用列表。参数 ID 预留 `0x0100+` 作为后续扩展。

---

## 6. 命令集

所有 REQUEST 的 `status` 填 0；RESPONSE 带 `seq_id` 和 `status`。

### 6.1 命令总表

| cmd_id | 名称 | 请求 payload | 成功响应 payload | 状态约束 |
|---|---|---|---|---|
| 0x0001 | PING | 空 | 空 | 任意 |
| 0x0010 | GET_DEVICE_INFO | 空 | MODEL, FIRMWARE, SERIAL, API_VERSION | 任意 |
| 0x0011 | GET_PARAM_CAPABILITIES | 空 | 重复 PARAM_DESC | 任意 |
| 0x0020 | GET_PARAM | PARAM_ID | PARAM_ID, PARAM_VALUE | STREAMING（M3：先启动流再读参数；IDLE 返回 INVALID_STATE） |
| 0x0021 | SET_PARAM | PARAM_ID, PARAM_VALUE | PARAM_ID, PARAM_VALUE（生效值） | STREAMING（M3：先启动流再设参数；只读/越界/驱动拒绝返回错误） |
| 0x0030 | GET_STREAM_STATUS | 空 | STATE, STREAM_URL, WIDTH, HEIGHT, FPS, BITRATE, CODEC, FRAME_COUNT, DROP_COUNT, ACTUAL_FPS_X100, RECONNECT_COUNT, RECONNECT_ATTEMPTS, QUEUE_DROP_COUNT, ENCODE_MS_X100, ENCODE_P95_MS_X100, ENCODE_P99_MS_X100, ENCODE_MAX_MS_X100 | 任意 |
| 0x0031 | STREAM_CONFIGURE | WIDTH, HEIGHT, FPS, BITRATE | 回显生效配置（同名 tag） | 仅 IDLE；否则 INVALID_STATE |
| 0x0032 | STREAM_START | 空 | STREAM_URL, STATE | 仅 IDLE；STREAMING 幂等返回当前 URL；STARTING/STOPPING 返回 BUSY；ERROR 需先 STOP |
| 0x0033 | STREAM_STOP | 空 | 空 | STREAMING→IDLE；IDLE 幂等 OK；ERROR→清理后 IDLE；STARTING/STOPPING 返回 BUSY |

### 6.2 关键语义说明

- **PING**：用于保活；服务端收到后立即回空 RSP。
- **GET_PARAM_CAPABILITIES**：对每个实际支持的参数返回一个 `PARAM_DESC`，例如：
  ```
  PARAM_DESC(container)
    PARAM_ID        = 0x0001
    PARAM_NAME      = "exposure"
    PARAM_MIN       = 1
    PARAM_MAX       = 10000
    PARAM_STEP      = 1
    PARAM_DEFAULT   = 156
  ```
- **GET_PARAM**：找不到参数返回 `NOT_FOUND`；参数存在但设备不支持返回 `UNSUPPORTED`。
- **SET_PARAM**：
  - 校验范围/步进；越界返回 `INVALID_ARGUMENT`；
  - 需要停流才能改的参数（如某些驱动限制）在 STREAMING 状态返回 `UNSUPPORTED` 或 `INVALID_STATE`，错误信息注明；
  - 成功返回实际生效值（驱动可能做四舍五入/取整）。
- **STREAM_CONFIGURE**：
  - 保存配置，下一次 STREAM_START 生效；只允许 IDLE，因为运行时切换分辨率会涉及缓冲重建/流重启，v1 不做无感切换；
  - 若设备不支持该分辨率/帧率/码率，返回 `INVALID_ARGUMENT`，配置保持不变。
- **STREAM_START**：
  - 校验配置 → 启动采集/编码/推流（或内置 RTSP 服务）→ 返回 `STREAM_URL`；
  - 失败：清理资源、状态置 ERROR、返回 `IO_ERROR/RESOURCE_ERROR/INTERNAL_ERROR`，并广播 `EVENT_STREAM_STATE(ERROR, STREAM_ERROR)`；
  - 成功：广播 `EVENT_STREAM_STATE(STREAMING, STREAM_URL)`。
- **STREAM_STOP**：
  - 停止采集线程、关闭编码/推流、释放资源；成功广播 `EVENT_STREAM_STATE(IDLE)`。
  - 幂等：IDLE 直接 OK。
- **GET_STREAM_STATUS**：返回快照；`ACTUAL_FPS_X100` 来自流水线统计，未运行时填 0。

---

## 7. 事件（EVENT）

服务端主动推送；`type=0x03`，`status=0`，`seq_id` 为服务端按连接递增的事件序号（从 1 开始，回绕按 uint32）。

| cmd_id | 名称 | payload | 触发时机 |
|---|---|---|---|
| 0x8001 | EVENT_STREAM_STATE | STATE, STREAM_URL（可选）, STREAM_ERROR（可选） | 状态迁移：STARTING/STREAMING/STOPPING/IDLE/ERROR |
| 0x8002 | EVENT_STREAM_STATS | FRAME_COUNT, DROP_COUNT, ACTUAL_FPS_X100, RECONNECT_COUNT, RECONNECT_ATTEMPTS, QUEUE_DROP_COUNT, ENCODE_MS_X100, ENCODE_P95_MS_X100, ENCODE_P99_MS_X100, ENCODE_MAX_MS_X100 | 约 1 秒一次（STREAMING 时） |
| 0x8003 | EVENT_PARAM_CHANGED | PARAM_ID, PARAM_VALUE | 参数被修改成功后（包括其他客户端修改） |

事件队列要求：
- 每个客户端有**有界发送队列**（如最多 64 条事件），慢客户端丢弃最旧事件，绝不阻塞采集/控制线程；
- 客户端断开后停止向其发送并清理连接；
- 断线重连后客户端不依赖旧事件，主动调用 GET_STREAM_STATUS / GET_PARAM 做一次状态同步。

---

## 8. 流状态机

```
           STREAM_START 成功
   IDLE ───────────────────────► STARTING ──────► STREAMING
    ▲                              │ 失败             │
    │ STREAM_STOP                  ▼                  │ STREAM_STOP / 运行异常
    │                          ERROR ────STOP清理────► STOPPING ──► IDLE
    └───────────────────────────┘
```

- `STARTING` / `STOPPING` 是过渡态；v1 中 START/STOP 放控制工作线程同步执行，但状态变更和事件仍要覆盖；
- 任何状态查询（GET_STREAM_STATUS）以服务端当前状态快照为准；
- 同一时间只允许一个 START/STOP 在执行：命令队列串行化 + 状态检查，防止重复启动；
- 断线（客户端断开）**不自动停止拉流/采集**，由显式 STREAM_STOP 控制；采集进程异常退出由服务端监控并转 ERROR（v1 先靠返回码/异常捕获）。

---

## 9. 会话、心跳、超时与重连

### 9.1 心跳
- 客户端每 **2s** 发一次 PING（可配置）；
- 连续 3 次无响应（约 6s）或 TCP 断开 → 判定连接失效；
- 服务端若 **10s** 内没收到该连接的任何合法帧 → 主动关闭连接，回收资源。

### 9.2 请求超时
- 客户端每个 REQUEST 默认 **2s** 超时（可配置）；
- 超时后：把对应 pending 项标记失败（不再等待晚到的 RSP；晚到 RSP 的 seq 不在表里则忽略并记录）；
- 服务端慢操作（START/STOP）应在内部有超时/错误返回，不能无限挂起。

### 9.3 断线重连
- 客户端指数退避重连（如 0.5s→1s→2s→... 上限 5s，可加抖动）；
- 重连后**不自动重放 SET/START 等非幂等操作**；先查询设备信息、参数、流状态恢复 UI；
- 旧连接上的 pending 请求全部以“连接断开”失败返回，避免 UI 永久转圈；
- 每个新 TCP 连接独立维护接收缓冲区与事件序号；会话不跨连接保存（相机状态由设备本身保持）。

### 9.4 RTSP 客户端会话管理（内置 RTSP 服务端）

- 每个客户端 RTSP 控制连接一个线程，`SETUP` 创建会话（分配 UDP RTP 端口 + Session ID），`PLAY/PAUSE/TEARDOWN` 控制推流；
- **会话超时**：响应头返回 `Session: <id>;timeout=60`；收到该会话的 RTSP 请求（`OPTIONS`/`GET_PARAMETER` 等保活）或成功发送 RTP 时刷新 `lastActivity`；如果 60s 内既无请求也没有 RTP 发送（例如 SETUP 后未 PLAY、或 PAUSE 后长期空闲），则释放 UDP 端口和会话并关闭控制连接；
- **客户端上限**：默认同时最多 16 个会话（可用 `LCSP_RTSP_MAX_CLIENTS` 覆盖），超出时 `SETUP` 返回 `503 Service Unavailable` + `Retry-After: 5`；
- **环境变量**：`LCSP_RTSP_SESSION_TIMEOUT`（默认 60s，最小 5s）、`LCSP_RTSP_MAX_CLIENTS`（默认 16）便于测试；
- **空闲连接回收**：尚未建立会话且 30s 内没有任何请求的控制连接会被关闭；
- **异常断开**：控制连接断开（`recv == 0` 或出错）或 `TEARDOWN` 时清理会话、关闭 RTP socket。

---

## 10. 并发与线程模型（服务端）

```
TCP accept
   │
   ├── ClientConn 读线程（每连接一个或统一 epoll）：
   │       read → 帧重组 → 校验 CRC → 解析 Header+TLV
   │       │
   │       └─ REQUEST → 投递到 CameraService 命令队列（单线程串行执行）
   │
   ├── CameraService 工作线程：
   │       串行处理 GET/SET/START/STOP，维护 state + config
   │       ├─ 调用 V4L2 控制接口（CameraCapture）
   │       ├─ 调用 CapturePipeline / RTSP Server 启停
   │       └─ 生成 RSP / EVENT
   │
   └── 发送：
           每个连接一个有界发送队列 + 写线程 / 写锁；
           RSP 走高优先级队列（或直接加锁 send 小帧），EVENT 可丢弃最旧；
           不在持锁状态下做阻塞 send。
```

设计要点：
1. **状态命令串行执行**：START/STOP/SET/CONFIGURE 都走 `CameraService` 单一 worker 队列，消除“两个客户端同时 START/STOP”的竞态；
2. **查询不阻塞采集**：GET_STREAM_STATUS 读原子统计快照（`frame_count/drop_count/actual_fps`）或轻量快照锁，不能拿相机锁等编码完成；
3. **不在锁内做阻塞 I/O**：发响应、写 socket、启停 pipeline、等线程 join 都不能在全局锁中；
4. **事件与采集解耦**：统计线程/定时器产生快照，向连接注册表广播；慢客户端队列满直接丢事件，不影响采集线程；
5. **控制与采集对象生命周期**：`CameraService` 持有 `CapturePipeline`（或工厂创建）；STOP 时先置停止标志、join 采集/编码线程、再释放；控制命令与 STOP 互斥，避免访问已销毁对象；
6. **V4L2 控制并发**：对 `CameraCapture` 的 `VIDIOC_G_CTRL/S_CTRL` 加内部互斥保护 fd 生命周期；控制 ioctl 很快，允许在流运行中执行（是否成功由驱动决定）。

客户端（UI/CLI）线程模型：
- 一个接收线程负责读帧、按 seq 匹配 pending 表、分发响应/事件；
- pending 表 `seq → Promise/Callback`，带发送时间做超时清理；
- UI 线程只投递请求并订阅结果，Qt 下通过 `queued connection`/信号回到 UI 线程刷新；
- 重连逻辑独立，不让 UI 卡住。

---

## 11. 与现有代码的衔接（A + B 一起做）

### 11.1 控制协议侧（B）
新增模块建议：
```
src/protocol/
    protocol.h          // 常量、命令号、状态码、tag 定义
    frame_codec.h/.cpp  // 16B header + CRC32 + 帧编解码、流式拆包
    tlv.h/.cpp          // TLV 编解码工具（含容器）
    control_server.h/.cpp // TCP 服务、连接管理、事件广播
    camera_service.h/.cpp // 协议命令 → 相机/流水线操作、状态机
    camera_client.h/.cpp  // 可复用的客户端库（CLI/Qt 共用）
```
对现有代码的小改动：
- `CameraCapture`：增加参数控制接口（如 `queryControl(id, min/max/step/default/current)`、`getControl(id)`、`setControl(id,val)`），加内部锁保护；
- `CapturePipeline`：提供 `start/stop` 可从外部调用的生命周期接口与统计快照（`frame_count/drop_count/actual_fps`）；`stop()` 应幂等并可等待线程退出；
- `main.cpp`：增加“服务模式”——启动 `ControlServer(port=9000)`，由控制命令控制 pipeline 启停；保留原有 CLI 模式便于回归。

### 11.2 RTP/RTSP 侧（A）
- 增加 `RtpH264Packetizer`（Annex-B NAL 拆分、单 NAL/FU-A、seq/90k timestamp/marker/payload type 96）；
- 增加最小 RTSP 服务端（OPTIONS/DESCRIBE/SETUP/PLAY/TEARDOWN），SDP 中带 `sprop-parameter-sets`（来自 `AVCodecContext.extradata`）；
- 控制协议的 `STREAM_URL` 填内置 RTSP 服务地址（如 `rtsp://<ip>:8554/live`）；
- 实现顺序建议：先做 `RtpH264Packetizer` + UDP 验证，再接最小 RTSP 服务端；控制协议可先与现有 `CapturePipeline` 接好，`STREAM_URL` 暂用外部 RTSP 推流地址，等内置服务就绪后替换。

### 11.3 端到端流程（验收）
```
Client: GET_DEVICE_INFO / GET_PARAM_CAPABILITIES
      → SET_PARAM(exposure/gain)
      → STREAM_CONFIGURE(width,height,fps,bitrate)
      → STREAM_START → 收到 STREAM_URL + EVENT_STREAM_STATE
      → 用 ffplay/VLC 打开 STREAM_URL 拉流（RTSP 服务端 → RTP）
      → EVENT_STREAM_STATS 持续上报
      → SET_PARAM 运行中改曝光/增益
      → STREAM_STOP → EVENT_STREAM_STATE(IDLE)
```

---

## 12. 错误处理与兼容性

### 12.1 解析错误
| 情况 | 处理 |
|---|---|
| magic 错 / version 不支持 / payload_len 超限 / CRC 错 | 记录日志，关闭连接（最安全） |
| 未知 cmd_id | 返回 RSP：status=UNKNOWN_COMMAND，seq 回显 |
| 未知 TLV tag | 跳过（按 length 前进），不崩溃 |
| 缺必需 TLV / 类型长度不符 | 返回 RSP：INVALID_ARGUMENT，附 ERROR_TEXT |
| 未知参数 ID | GET_PARAM 返回 NOT_FOUND；SET_PARAM 返回 NOT_FOUND/UNSUPPORTED |
| 状态不允许 | 返回 INVALID_STATE（或 BUSY） |

### 12.2 版本兼容
- 协议 header 有 version；v1 服务端拒收非 1 版本并关闭；
- 新增字段用新 tag，老客户端自动跳过；
- 不允许改变已定义 tag 的语义/字节序；破坏性修改升 version；
- 命令号/状态码分段保留（cmd 0x00xx 基础、0x01xx 设备、0x02xx 参数、0x03xx 流；event 0x8xxx）。

---

## 13. 测试计划

1. **编解码单测**：
   - 帧编码/解码往返、CRC 正确/错误、payload_len 0/最大/超限、TLV 容器与未知 tag 跳过；
   - 构造半包、两帧粘连、1 字节分片输入，验证接收状态机。
2. **命令测试（本机 loopback）**：
   - PING、GET_DEVICE_INFO、GET_PARAM_CAPABILITIES；
   - GET_PARAM / SET_PARAM 正常、越界、未知参数、运行时改参数；
   - STREAM_CONFIGURE 在 IDLE/STREAMING 下行为（后者应 INVALID_STATE）；
   - STREAM_START/STOP 幂等、重复 START、错误配置；
   - 断线重连后 GET_STREAM_STATUS 恢复状态。
3. **异常与竞态**：
   - 多客户端同时 GET_STATUS/PING；两个客户端同时 START/STOP（应串行化，无竞态/崩溃）；
   - 慢客户端不读数据时服务端发送队列不阻塞采集（丢事件）；
   - 用 valgrind/ASan 查泄漏；长跑（30 分钟）看内存/线程数稳定。
4. **联调**：
   - 控制协议启动流后，ffplay/VLC 通过返回的 STREAM_URL 拉流成功；
   - 运行中改曝光/增益，画面变化可观察；
   - STREAM_STOP 后拉流端断开/超时，重新 START 可恢复。

---

## 14. v1 实施里程碑

| 阶段 | 内容 | 验收 |
|---|---|---|
| M1 | protocol.h / tlv / frame_codec + 单测 | 编解码与拆包测试通过 |
| M2 | CameraService + ControlServer（先接现有 pipeline/CLI 外部 RTSP 推流） | CLI/Python 客户端能 PING、查询、启停流 |
| M3 | V4L2 参数控制 + 能力查询 + 事件 | 客户端能读写曝光/增益，收到状态/统计事件 |
| M4 | RtpH264Packetizer + 最小 RTSP Server | ffplay 通过内置 `STREAM_URL` 拉流成功 |
| M5 | 稳定性测试、README/协议文档更新 | 长跑无崩溃；两端流程可演示 |

---

## 15. 后续扩展（v2+，先留设计位）
- 认证：连接后 AUTH（token/challenge）或 TLS；
- 多分辨率/格式能力查询（GET_STREAM_CAPS）+ 运行时切换；
- 固件升级/文件传输（独立命令域或数据面）；
- RTCP（SR/RR/PLI）与丢包反馈、按需请求关键帧；
- 多客户端权限控制、会话超时管理；
- 协议 version 升级与 EOL 策略。

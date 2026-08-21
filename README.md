# Media Call — P2P 音视频通话系统

基于 **UDP/RTP** 的点对点音视频通话系统，包含独立的 **Linux/Windows 信令服务器** 与 **Qt6 跨平台客户端**。

> 适用场景：两台客户端经公网/局域网互打音视频电话。为在任意 NAT 环境下保证连通性，系统采用「**默认走服务器 UDP 中继** + P2P 打洞作为优化方向」的稳妥设计。

---

## ✨ 功能特性

- **TCP 信令**：注册 / 登录 / 在线用户列表 / 呼叫 / 早回答(call_early) / 应答 / 挂断 / 端口发现 / 中继 ID 下发
- **音频通话**：8 kHz 16-bit 单声道 PCM（G.711 PCMA），20 ms 一帧，实时采集→发送→播放
- **视频通话**：MJPEG 编码（320×240，质量默认 65），RTP 分片传输，约 10 FPS
- **抗丢包**：
  - 音频：自定义 `JitterBuffer`（按 seq 排序、缺包检测、按序取包）
  - 视频：按帧做分片连续性检测，**缺片整帧丢弃**避免花屏；解码失败也计入丢帧，保证统计诚实
- **NAT 穿越**：UDP 端口发现（学自己公网端口）+ 双向提前打洞 + 服务器 UDP 中继兜底
- **同局域网/同路由不同主机直连**：客户端上报内网 IP（`lanIp`），服务器改写 SDP 指向对端内网地址
- **Qt GUI**：登录 / 用户列表 / 来电弹窗 / 本地预览 / 远端视频 / 静音 / 挂断
- **信令客户端自动重连**

---

## 🏗️ 架构概览

系统为 **C/S 架构**，分两个平面：

```
┌──────────────────┐                    ┌──────────────────┐
│  客户端 A (Qt6)   │                    │  客户端 B (Qt6)   │
│  CallManager      │                    │  CallManager      │
│  SignalingClient ─┼── TCP 信令 ────────┼── SignalingClient │
│  RtpSession       │                    │  RtpSession       │
└────────┬─────────┘                    └────────┬─────────┘
         │  UDP 媒体（默认经服务器中继 或 直连打洞）  │
         └──────────────┬──────────────────────────┘
                        ▼
              ┌──────────────────────┐
              │  信令服务器 callserver │  TCP 信令转发 + UDP 发现/中继
              └──────────────────────┘
```

- **信令平面（TCP）**：JSON over TCP（一行一条），由服务器 `Session` 转发。负责登录、呼叫邀请/应答/挂断、端口发现通知、`relay_id` 下发。
- **媒体平面（UDP）**：RTP over UDP。**默认经服务器 UDP 中继**（`TCP端口+1` 上的自定义 relay 协议）；P2P 打洞仅在 `relay_info` 到达前的极短窗口尝试，之后即切中继。
- **客户端核心**：单例 `CallManager` 用信号槽把 `SignalingClient`（信令）、`RtpSession`（媒体）、四个 `MediaDevice`（音视频采集/播放/渲染）串成状态机。

### 一次通话的信令流程（123 主叫 → 333 被叫）

| 消息            | 谁发  | 时机                       | 作用                                          |
| ------------- | --- | ------------------------ | ------------------------------------------- |
| `call_offer`  | 主叫  | 拿到自己公网端口后                | 携带 `公网port:本地port` + `lanIp`，服务器改写 SDP 后转发  |
| `call_early`  | 被叫  | **收到 offer 后自动发，不等用户接受** | 携带被叫映射端口，让主叫立即反向打洞                          |
| `call_answer` | 被叫  | **用户点击"接受"才发**           | 正式接通信号，并**触发服务器创建中继绑定**                     |
| `relay_info`  | 服务器 | 处理 `call_answer` 时       | 向双方下发同一 `relayId`，客户端据此启用中继并发 `relay hello` |

---

## 📡 媒体传输与 RTP 细节

媒体封装为自定义 RTP（12 字节标准头，大端；音频/视频**各自独立**的 seq 与 SSRC，符合 RFC 3550 的"seq 按 SSRC 独立计数"）：

| 流   | 触发                      | 包构造                                                                                             |
| --- | ----------------------- | ----------------------------------------------------------------------------------------------- |
| 音频  | `audioSendTimer` 20 ms  | 攒满 320 B（20 ms@8k）才发；`PT=8`(PCMA)，`ts+=160`/包                                                   |
| 视频  | `videoSendTimer` 100 ms | 取最新帧 → 缩放 320×240 → JPEG(质量 65) → 按 **1200 B** 循环分片；同帧各片 `ts` 相同、`seq` 仅视频流内自增、末片 `marker=true` |

- **接收（音频）**：`JitterBuffer.addPacket`（QMap 按 seq 排序、检测缺包）→ 按 `expectedSeq_` 取包 → `AudioPlayback` 播放。
- **接收（视频）**：`handleVideoPacket` 按 `ts` 聚合分片；`marker=true` 时校验 `分片数 == (maxSeq-minSeq+1)`，缺片**整帧丢弃**；完整则按 seq 顺序拼 JPEG → 解码 → 渲染；解码失败同样计入丢帧。
- 1200 B 是保守 MTU 值（1200+28 IP/UDP 头+8 中继头=1236 < 1500），避免 IP 层二次分片。

### NAT 穿越与中继协议

1. **端口发现**：客户端向服务器 UDP 口（`TCP端口+1`）发 1 字节探针，服务器记录其 NAT 转换后的公网地址/端口，经 TCP 回 `port_discovered`。
2. **SDP 改写**：服务器按两端是否同源 IP 改写——
   - 同网络 → `对端上报的 lanIp : 本地port`（缺失回退 `127.0.0.1`）；
   - 跨网络 → `peerIp : 公网port`。
3. **中继包格式**：`0x5A4C | ver=1 | reserved=0 | relayId(4B 大端)` + RTP 数据（8 字节头）。
4. **中继端点学习**：客户端 `enableRelay()` 时发**空负载 relay hello**，服务器据此把两端地址学进 `RelayBinding` 的 A/B 槽；两端学齐后即可互转（去头后的 RTP 转发给对方）。

> **设计取舍**：当前为"用带宽换连通确定性"——默认全程中继，P2P 直连打洞仅作极短窗口尝试，未做"打洞成功后切回直连"（避免两端定时器对齐不可靠的历史坑）。中继带宽约每路 1~2 Mbps 双向。

---

## 🧰 技术栈

| 层次    | 技术                                                   |
| ----- | ---------------------------------------------------- |
| 语言    | C++17                                                |
| 客户端框架 | Qt 6.6 (Widgets / Multimedia / MultimediaWidgets)    |
| 客户端构建 | CMake + Visual Studio 2022 (Windows)                 |
| 服务器   | 原生 POSIX/Winsock socket + `select` 单线程事件循环（无任何第三方依赖） |
| 信令协议  | JSON over TCP（一行一条）                                  |
| 媒体传输  | 自定义 RTP over UDP                                     |
| 音频编码  | 8 kHz 16-bit PCM（G.711 PCMA），直传                      |
| 视频编码  | MJPEG over RTP（JPEG 质量可调，默认 65）                      |
| 抖动缓冲  | 自定义 `JitterBuffer`（序号排序 + 丢包检测）                      |

---

## 📁 项目结构

```
media_call_project/
├── CMakeLists.txt              # 根 CMake，BUILD_SERVER / BUILD_CLIENT 开关（默认均 ON）
├── callserver/                 # 信令服务器（Linux / Windows 均可运行，无 Qt 依赖）
│   ├── CMakeLists.txt
│   └── src/
│       ├── main.cpp            # 入口，信号处理
│       ├── signaling_server.h/cpp  # select 事件循环、会话管理、UDP 中继
│       ├── session.h/cpp       # TCP 会话，JSON 消息解析与转发（含 SDP 改写）
│       └── socket_util.h       # 跨平台 socket 封装
└── callclient/                 # Qt 客户端
    ├── CMakeLists.txt
    └── src/
        ├── main.cpp            # 入口，信号槽连接，默认服务器地址/端口
        ├── call/
        │   └── call_manager.h/cpp   # 状态机：登录/呼叫/挂断/媒体管理/中继决策
        ├── media/
        │   ├── media_device.h       # 媒体设备抽象基类（策略模式）
        │   ├── audio_capture.h/cpp  # 麦克风采集 (QAudioSource)
        │   ├── audio_playback.h/cpp # 扬声器播放 (QAudioSink)
        │   ├── video_capture.h/cpp  # 摄像头采集 (QCamera + QVideoSink)
        │   └── video_render.h/cpp   # 视频渲染 (QWidget + paintEvent)
        ├── signaling/
        │   └── signaling_client.h/cpp  # 信令客户端 (QTcpSocket + JSON)
        ├── transport/
        │   ├── rtp_packet.h/cpp       # RTP 协议编解码
        │   ├── rtp_session.h/cpp      # RTP 会话：音视频收发/重组/中继/打洞
        │   └── jitter_buffer.h/cpp    # 抖动缓冲：排序/去抖/丢包检测
        └── ui/
            ├── main_window.h/cpp      # 主界面：登录/用户列表/呼叫
            └── call_window.h/cpp      # 通话界面：远端视频/本地预览/挂断
```

---

## 🔨 构建方法

### 依赖

- **Windows 客户端**：Qt 6.6+（需安装 `multimedia` 与 `multimediawidgets` 组件）、Visual Studio 2022
- **Linux 服务器**：g++ / clang++，无需 Qt

### 编译客户端 (Windows)

```bash
cd media_call_project
mkdir build && cd build
cmake -G "Visual Studio 17 2022" -A x64 ^
    -DCMAKE_PREFIX_PATH=C:/Qt/6.6.3/msvc2022_64 ^
    -DBUILD_SERVER=OFF -DBUILD_CLIENT=ON ..
cmake --build . --config Debug
```

### 编译服务器 (Linux / Windows)

```bash
cd media_call_project
mkdir build_server && cd build_server
cmake -DBUILD_SERVER=ON -DBUILD_CLIENT=OFF ..
cmake --build .
```

---

## ▶️ 运行方式

> **端口约定**：信令走 TCP 端口 `P`（默认 **8889**），服务器在 `P+1`（默认 **8890**）上开 UDP 口，用于端口发现与媒体中继。

### 1. 启动信令服务器

```bash
# Linux
./call_server 0.0.0.0 8889

# Windows
call_server.exe 0.0.0.0 8889
```

### 2. 启动客户端并指定服务器

客户端默认连接 `47.116.98.181:8889`，也可通过**命令行参数**覆盖（无需改代码）：

```bash
# 用法：call_client <服务器IP> <端口>
call_client.exe 192.168.1.100 8889     # 局域网
call_client.exe 47.116.98.181 8889     # 公网
```

> 也可直接修改 `callclient/src/main.cpp` 中的默认 `serverIp` / `serverPort`。

### 3. 发起通话

启动多个客户端实例，用不同用户名登录，在用户列表中选中对方即可呼叫。

> **同机测试注意**：摄像头通常同时只能被一个进程占用；建议插 USB 摄像头做第二设备，或用两台机器测试。

---

## ⚠️ 已知限制 / 设计说明

- **默认全程中继**：为保证任意 NAT 下连通，媒体默认经服务器转发（约 1~2 Mbps/路 双向带宽开销）。P2P 打洞代码保留作优化方向，但**未做"打洞成功后自动切回直连"**。
- **自定义 RTP**：媒体头为项目自实现的简化 RTP，音频/视频各用独立 SSRC 与 seq，便于排查但**非标准 RTP 栈**，对接第三方 SIP/WebRTC 等需适配。
- **视频质量**：MJPEG 压缩、320×240、约 10 FPS，定位为"能看清人脸"的轻量通话，非高清。
- **中继为单点**：服务器下线则所有通话不可用；当前为单进程 `select` 模型，适合小规模/自部署。

---

## 📄 许可证

待定（请自行添加 LICENSE 文件）。

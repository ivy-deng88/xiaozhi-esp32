# 下行丢包与上行编码队列溢出

本文记录两个和回声无关、但都会让播报听起来断续的问题：

- `MQTT: Received audio packet with wrong sequence: N, expected: M`
- `AudioService: Encode queue is full, dropping oldest frame`

两者是**同一个根因**：编解码和收包任务的优先级低于 AFE，播报期间被饿死。

## 1. 根因：任务优先级

| 任务 | 优先级 | 核心 |
| :--- | :--- | :--- |
| `audio_input` | 8 | Core 0 |
| `audio_output` | 4 | 不绑核 |
| `audio_afe`（AFE 处理） | 3 | 不绑核 |
| `opus_codec` | **2**（已改为 3） | 不绑核 |
| `doa_worker` | 2 | Core 1 |
| `eye_render` | 1 | Core 1 |
| `servo_pan` | 1 | Core 0 |
| `udp_receive` | **1**（已改为 5） | 不绑核 |

播报期间 `audio_input`(8)、`audio_output`(4)、`audio_afe`(3) 都在跑，
`opus_codec`(2) 和 `udp_receive`(1) 排在它们后面：

- `opus_codec` 被饿死 → 上行 PCM 堆在编码队列里 → `Encode queue is full`，
  丢最旧帧。队列原本只有 2 帧（120 ms），几乎立刻就满。
- `udp_receive` 被饿死 → lwIP 接收缓冲溢出 → 下行 UDP 包被内核丢弃 →
  固件看到序号空洞，打印 `wrong sequence`。Opus 解码器没有 PLC 模式，
  空洞直接播成静音，就是"说话一卡一卡"。

`udp_receive` 在 `managed_components/78__esp-ml307` 里，而 `managed_components/`
被 gitignore 并在 `idf.py reconfigure` 时重建，所以它的改动由
[`../patch_managed_components.sh`](../patch_managed_components.sh) 在每次编译前
重新应用（`flash.sh` 已自动调用）。

## 2. 修复

### 2.1 `opus_codec` 优先级 2 → 3

和 `audio_afe` 同级，靠时间片轮转拿到 CPU。仍低于 `audio_output`(4) 和
`audio_input`(8)，所以播放和采集不受影响。

### 2.2 编码队列 2 → 8 帧

`audio_service.h` 的 `MAX_ENCODE_TASKS_IN_QUEUE`。8 帧是 480 ms 的余量，约 15 KB PCM。

### 2.3 每次循环排空编码队列

`OpusCodecTask()` 原来每轮只编码 1 帧，于是每解码一帧上行就多等一轮。
改成一次排空（队列容量 8，所以单轮最多 8 次，不会饿死解码）。

### 2.4 `udp_receive` 优先级 1 → 5

见上面关于 `managed_components` 的说明。5 高于音频任务、仍低于应用主循环。

### 2.5 丢包补偿（PLC）——已移除

`mqtt_protocol.cc` 曾实现 PLC：检测到序号空洞时用上一帧重复填充，最多 3 帧（180 ms）。

2026-12-12 移除。根因是 **Opus 帧不是幂等的**：解码器跨帧携带 LPC/LTP 状态，
把上一帧再喂一次，解码器会从一个已经消化过该帧的状态继续预测，得到的不是干净重复，
而是失真的延续，并且污染后续帧。实测表现是"播报不再断，但音调明显跑偏"。
`esp_opus_dec` 也没有 PLC 模式可用。

所以序号空洞现在直接留成一小段静音。若 `wrong sequence` 明显增多，应按下面第 4 节
从 WiFi 信号和下行突发入手，**不要恢复 PLC**——它换来的是一种更难听的故障。

## 3. 验证

看固件日志：

| 观察点 | 修复前 | 应变为 |
| :--- | :--- | :--- |
| `Encode queue is full` | 播报期间反复出现，dropped 累加到 11 | 消失或极少 |
| `wrong sequence` | 一次对话 8 次左右 | 明显减少 |
| 播报听感 | 偶有断续 | 连续 |

`wrong sequence` 不可能完全消失——WiFi 本身会丢包。PLC 已移除（见 2.5），所以它
可能再次出现；判断标准是**听起来是否连续**，而不是日志里有没有 warning。

## 4. 如果还有断续

按顺序排查：

1. **WiFi 信号**：RSSI 太低或信道干扰会直接丢 UDP 包。用 `idf.py monitor` 看
   `wifi:` 相关日志，或者把设备挪近路由器。
2. **下行突发**：`tts.go` 的发送循环已经按帧时长限速，但如果网络卡顿后队列堆积，
   服务端会突发补发。可以给 `mqtt_udp` 的发送协程加最小包间隔。
   注意 PLC 已移除，突发造成的大跳跃现在会播成一段静音，这是预期行为
   （见 2.5 的帧非幂等说明）。
3. **改用 WebSocket 传输**：TCP 不会丢包，但会引入队头阻塞。固件按
   `ota_->HasMqttConfig()` / `HasWebsocketConfig()` 二选一，需要同时确认服务端的
   WebSocket 路径可用。

## 5. 相关文档

- 回声、播报被切：[AF_ECHO_FIX.md](AF_ECHO_FIX.md)
- 编译烧录：[BUILD_FLASH.md](BUILD_FLASH.md)

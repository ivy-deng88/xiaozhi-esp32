# 全双工回声故障：现象、根因与修复（2026-12-10）

本文记录 my-s3-diy 接自建服务端（`xiaozhi-esp32-server-golang`）时出现的
**回声 / 播报被切 / 说话卡顿** 三连故障，以及最终定位到的根因。

> 结论先行：**回声参考信号没有按音量缩放。** 音量 50 时喇叭实际只播放 0.25 倍，
> 而送给 AFE 的参考信号是满幅，两者差 4 倍，回声消除器因此过度抵消。

---

## 1. 现象

| 症状 | 具体表现 |
| :--- | :--- |
| 回声 | 播完欢迎语后，设备把助手自己的声音识别成用户输入：`>> 你好，我是小天。`、`>> 虽。`、`>> You` |
| 播报被切 | 让它讲故事，只说完"好的。"就停了；欢迎语 1.05 s 就断 |
| 卡顿 | 说话一卡一卡，`Encode queue is full, dropping oldest frame` 反复出现 |
| 自问自答 | 静置不说话时也会触发新一轮回复 |

服务端日志里能看到打断的来源：

```text
[session.go:308] ASR 文本触发打断: mode=5 text="You"
[common.go:40]   stop speaking requested: reason=OnAsrFirstTextCallback realtime ASR text interrupt
[llm.go:1132]   处理 LLM 响应失败: context canceled
```

## 2. 根因

`dual_mic_audio_codec.cc` 的 `Write()` 里，喇叭和回声参考用了**不同的电平**：

```cpp
const int32_t volume_factor =
    (int32_t)(pow((double)output_volume_ / 100.0, 2) * 65536.0);
for (int i = 0; i < samples; ++i) {
    buffer[i] = (int64_t)data[i] * volume_factor;   // 喇叭：data × volume_factor
}
i2s_channel_write(tx_handle_, buffer.data(), ...);
...
StorePlaybackReference(data, samples);               // 参考：原始 data（没乘音量）
```

`volume_factor / 65536` 就是实际播放的幅度系数：

| 音量 | `volume_factor` | 喇叭实际 | 参考信号 | 差距 |
| :--- | :--- | :--- | :--- | :--- |
| 50 | 16384 | 0.25× | 1.0× | **4 倍** |
| 70 | 32112 | 0.49× | 1.0× | 2 倍 |
| 100 | 65536 | 1.0× | 1.0× | 一致 |

回声消除器按满幅参考去减，实际只该减 0.25 倍，于是**过度抵消**，输出里留下一大坨
残差。残差被 AFE 的 VAD 判成"有人说话"，上传到服务端后被 ASR 硬凑成一句话。

音量 100 时系数恰好是 1.0，参考和喇叭完全匹配，所以故障**看起来和音量有关**——
这是排查时最大的误导。

### 残差的量级

修复前后的 `AFE voice out rms`（安静房间、无人说话）：

| | 麦克风（`DualMicAudio`） | AFE 输出 |
| :--- | :--- | :--- |
| 修复前 | `rms=194/427` | `1000 ~ 16082`，`vad=1` 恒成立 |
| 修复后 | `rms=124/174` | `100 ~ 400`，与麦克风同量级 |

AFE 输出比它自己的输入大 5~20 倍——一个本该降噪的模块把信号放大了，这就是
ASR 幻听的来源。

## 3. 修复清单

### 3.1 回声参考按音量缩放（根因）

`dual_mic_audio_codec.cc` / `.h`：

```cpp
const float ref_gain = static_cast<float>(volume_factor) / 65536.0f;
StorePlaybackReference(data, samples, ref_gain);
```

`StorePlaybackReference()` 新增 `gain` 参数，在重采样插值之后乘上去。

### 3.2 空闲时参考输出静音

`PopPlaybackReference()` 原来在环形缓冲为空时返回 `ref_last_`（最后一个播放采样值），
也就是一个**恒定直流**。自适应滤波器会把它当成持续存在的信号去抵消，输出垃圾。

现在返回 `0`；`EnableOutput(false)` 时还会清空参考队列和 `ref_last_`。

### 3.3 mono 路径加 200 Hz 高通

`mono` 送进 AFE 之前过 `mono_dc_block_`（复用 `DoaBiquad`）。DOA 路径一直有
500 Hz 高通，所以它的 rms 读数正常；mono 路径原本是原始 20 bit 采样，INMP441 的
直流偏置和次低频隆隆声全部保留。200 Hz 完整保留语音和唤醒词频段。

### 3.4 上行门控改为能量门限

`audio_service.cc` / `.h`：播报期间不再用 AFE 的 VAD 做门控（它在这块板子上几乎恒为 1），
改用电平：

```c
#define UPLINK_MIN_RMS_DURING_PLAYBACK 2000
```

实测数据（参考信号修正之后）：

| 场景 | `AFE voice out rms` |
| :--- | :--- |
| 播报期间的残留 | 100 ~ 1460 |
| 用户真的在说话 | 11383 |

低于门限的帧丢弃；为了不丢语音起始音节，会缓存最多 3 帧，一旦有帧过门限就一起 flush。

### 3.5 尾音硬静音 800 ms → 1200 ms

`application.cc` 的 `StartTtsEchoTailGuard()`。实测 `tts stop` 后 670 ms 仍有
`rms=1972 vad=1` 的残留。

### 3.6 保留的应急开关

`AudioEngine::SetRawUplink(bool)`（`audio_engine.h` / `afe_audio_engine.*` /
`audio_service.h`）：打开后上行直接用原始麦克风，绕过 AFE。

**默认关闭。** 只有在 AFE 再次出问题、需要临时保证可用时才打开——原始麦克风没有
回声消除，播报期间必须同时硬静音上行。

## 4. 诊断日志

`DUAL_MIC_LOG_AFE_INPUT`（默认 `1`）每秒打印一行送进 AFE 的实际信号：

```text
DualMicAudio: AFE input: mono rms=52 ref rms=0
AfeAudioEngine: AFE voice out rms=316 vad=1 samples=512
```

两行对照就能判断：

| 观察 | 含义 |
| :--- | :--- |
| `mono rms` 高（1000+） | 麦克风本身就吵，AFE 没放大 |
| `mono rms` 低（200~500）而 `AFE voice out` 高（1000+） | AFE 在放大，检查回声参考 |
| `ref rms` 恒为 0 | 喇叭没在播，或参考没接上 |
| 播报期间 `ref rms` 明显大于 0 | 参考正常 |

排查完可以把 `DUAL_MIC_LOG_AFE_INPUT` 设成 `0` 关掉。

## 5. 验证

1. 唤醒后**静置 20 秒**：只应有一次欢迎语，不应出现任何 `>> ...`；
2. 让它**讲故事，中途不说话**：应完整讲完；
3. 让它讲故事，**中途直接说话**：应被打断并回答新问题；
4. 观察 `AFE voice out rms`：安静时应为 100~400，不应出现 1000+ 且 `vad=1`。

## 6. 调参

| 现象 | 调哪个 | 方向 |
| :--- | :--- | :--- |
| 还有残留回声 | `UPLINK_MIN_RMS_DURING_PLAYBACK` | 调大（2000 → 3000） |
| 说话太小声打不断 | `UPLINK_MIN_RMS_DURING_PLAYBACK` | 调小（2000 → 1200） |
| 尾音被识别成用户话 | `StartTtsEchoTailGuard()` 的时长 | 调大（1200 → 1500） |

## 7. 排查过程中走过的弯路

写下来是为了避免以后重复：

1. **先怀疑服务端。** 加了一堆过滤规则（文本相似度、短指令白名单、语种不符过滤、
   短片段丢弃）。这些规则本身是对的、也留下来了，但它们堵不住源头——信号本身就是脏的，
   ASR 凑出来的句子可以完全不像刚播报的内容。
2. **怀疑 AFE 的 VAD。** 确实不可用（几乎恒为 1），但它是症状不是原因：VAD 判的是
   回声消除之后的残差，残差干净了 VAD 自然就准了。
3. **怀疑直流偏置。** 加了 80 Hz 高通，`rms` 从 1085~16082 降到 969~13500，有改善但
   远不够。真正的大头在回声参考的电平。
4. **怀疑下行采样率。** 自建服务端会把 TTS 升到 24 kHz，官方服务端是 16 kHz。加了
   `chat.force_16k_tts_output` 开关验证，结果与采样率无关——开关保留，默认关闭。
5. **对比备份定位。** 和 `xiaozhi-backup-2026-12-09_d902641_fullduplex-aec-final` 逐文件
   diff，确认 AFE 引擎、codec、audio_service、config.h、config.json、sdkconfig 音频项
   **完全一致**，才把方向转到运行时条件（服务端 TTS / 音量），最终在 `Write()` 里
   找到电平不一致。

**教训**：这类"自己听自己说话"的问题，先看送进回声消除器的**参考信号和实际播放
是否一致**，再谈算法和过滤规则。

## 8. 遗留问题

- `Encode queue is full, dropping oldest frame`：播报期间有帧过门限就会编码，偶尔
  打满队列。可把门限调高到 3000 减少误放行。
- `MQTT: Received audio packet with wrong sequence`：UDP 下行丢包，与回声无关。
  如果播报听起来有断续，需要单独处理（改 WebSocket 传输或加序号重传）。

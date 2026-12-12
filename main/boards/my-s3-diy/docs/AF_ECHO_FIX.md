# 全双工回声故障：现象、根因与修复

本文记录 my-s3-diy 接自建服务端（`xiaozhi-esp32-server-golang`）时出现的
**回声 / 播报被切 / 说话卡顿** 三连故障，以及最终定位到的根因。

> 结论先行：**回声参考信号没有按音量缩放。** 音量 50 时喇叭实际只播放 0.25 倍，
> 而送给 AFE 的参考信号是满幅，两者差 4 倍，回声消除器因此过度抵消。

时间线：2026-12-10 定位根因并修好；12-11 追加两个根因（参考重采样 off-by-one、
`aec_nlp_level` 不能放松）+ 持续帧数门控；12-12 定版并在服务端落地"任意话都能打断"。
**当前设备侧定版值总表见 6.1.5**，那一节也是最后一处改动记录。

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
#define UPLINK_MIN_RMS_DURING_PLAYBACK 1500
```

实测数据（参考信号修正之后）：

| 场景 | `AFE voice out rms` |
| :--- | :--- |
| 播报期间的残留 | 100 ~ 1460 |
| 用户真的在说话 | 11383 |

低于门限的帧丢弃；为了不丢语音起始音节，会缓存最多 `kUplinkHoldFrames`（6 帧 = 360 ms），
一旦有帧过门限就一起 flush。2026-12-11 起门限降为 **1500**，并追加**持续帧数**判定
（见 6.1.5）。

### 3.5 尾音硬静音 800 ms → 1200 ms → 400 ms

`application.cc` 的 `StartTtsEchoTailGuard()`。实测 `tts stop` 后 670 ms 仍有
`rms=1972 vad=1` 的残留。

2026-12-11 又从 1200 ms 降回 **400 ms**：1200 ms 会硬静音掉紧跟播报送来的回答的开头
（实测"我想听三只小猪的故事"被采成"小猪的故事。"）。服务端自己也有 3 s 的文本回声
保护窗口，少数穿过来的尾音帧由它在文本层过滤。400 ms 覆盖扬声器尾音 + AEC 参考延迟。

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

> 表中数值是 2026-12-10 首版时的记录。**当前定版值**：门限 `1500`、持续帧数 `5`、
> 尾音 `400 ms`，见 6.1.5 的当前值总表。调过量时会和真实插话的电平重叠，见 6.1.3。

## 6.1 2026-12-11 补充：两个新的根因与一条走不通的路

这次是"打断词不生效 + 服务端把助手自己的回复识别成用户输入"一起出现时定位的，
结论是**回声链路上有两个独立缺陷**，而且**有一条调参捷径是走不通的**。

### 6.1.1 参考重采样器 off-by-one

`StorePlaybackReference()` 里源区间写成 `interval_end = ref_in_count_ + 1`，
而这个点上可用的源样本其实是上一帧的 `ref_last_` 和当前 `data[i]`，
真实区间是 `[ref_in_count_-1, ref_in_count_)`。结果第 k 个送出的参考样本持有
`playback[k*step - 1]`，即参考信号**整体超前播放一个输出采样**
（24 kHz 下 41.7 µs，折算 0.67 个输入采样）。

超前比滞后更糟：自适应滤波器会收敛到互相关最大的位置，一致的时间错位是它
平均不掉的失配误差，剩下的就是"AFE 输出比麦克风还响"那一段残差。用同一个
重采样器喂斜坡信号验证：改前 `mean_err 0.99 / max_err 1.00` 输出采样，
改后 `mean 0.25 / max 0.5`——剩下的 0.25/0.5 正好是 `1.5k` 取整到最近整数的
量化误差（k 为奇数时 `.5`，无偏），时序已对齐。

### 6.1.2 `aec_nlp_level` 不能为了插话而放松

曾把它从 `AEC_NLP_LEVEL_VERYAGGR` 降到 `NORMAL`，理由是"打断已改成服务端白名单，
漏点残差可以接受"。实测否定了这个前提：`NORMAL` 下**送进 AFE 的麦克风信号
`mono rms=0`，输出却 `11773`**（同一句里还出现 6359/7550），自适应滤波器在残差上
自由运行，而不是在抵消回声。修复后的残差带是 `100~1460`，`7000~12000` 已经是
故障前水位，服务端 ASR 于是把助手自己刚说的话当成用户输入。

### 6.1.3 为什么单一门限在物理上无解

`VERYAGGR` 会把与播放相关的近端语音一起压掉（真实"停"只剩 `137~313`），
而干净残差带是 `100~1460`。这两个区间**互相重叠**，所以
`UPLINK_MIN_RMS_DURING_PLAYBACK` 无论取 1500 还是 2000：
取低了放着残差进去（ASR 转录助手自己的话），取高了真实的"停"进不去（打断失效）。
要恢复插话只能在 **AFE 之前的麦克风电平上**另做一路检测，不能在 AEC 输出上
调阈值。

### 6.1.4 `DUAL_MIC_REF_DELAY_MS` 保持 0 是对的（曾误判为 60 ms 缺陷）

怀疑过 DMA 缓冲让参考滞后 60 ms。算过 DMA 几何后否定了：`Write()` 一次送
1440 帧，而 DMA 容量恰好是 `6 × 240 = 1440`，`i2s_channel_write()` 必须等
整个描述符环空出才返回，所以该块的第一个采样返回时正要播放。真正的延迟上限
只有**一个描述符 = 10 ms**，这也解释了 2026-12-09 那次"加 60 ms 反而更差"。
不要凭 DMA 概念去加这个延迟，要看一次 `Write()` 是否正好等于 DMA 容量。

### 6.1.5 2026-12-12 定版：设备侧参数总表与"打断放哪里做"

前三轮修完（参考按音量缩放、重采样 off-by-one、AEC 锁 VERYAGGR）之后，设备侧
回声链路已经干净。12-12 用三个长故事 + 多次插话验证，主路径全部通过：
故事完整讲完、任意一句话都能打断、goodbye 能说完。**当前定版值**：

| 参数 | 值 | 位置 |
| :--- | :--- | :--- |
| `UPLINK_MIN_RMS_DURING_PLAYBACK` | `1500` | `main/audio/audio_service.h:57` |
| `UPLINK_GATE_MIN_CONSECUTIVE_FRAMES` | `5`（300 ms） | `main/audio/audio_service.h:69` |
| `kUplinkHoldFrames` | `6`（360 ms） | `main/audio/audio_service.h:75` |
| `aec_nlp_level` | `AEC_NLP_LEVEL_VERYAGGR` | `main/audio/engines/afe_audio_engine.cc:166` |
| `DUAL_MIC_REF_DELAY_MS` | `0` | `main/boards/my-s3-diy/config.h:171` |
| TTS 尾音硬静音 | `400 ms` | `main/application.cc:1562` |

#### 为什么"持续帧数"必须在设备侧

6.1.3 说单一门限在物理上无解，那是就**AEC 输出**而言的。加上"连续 N 帧"之后就分开
了：自适应抵消器在一句近端语音之后会**振铃**，实测 `peak_rms 12000~23000` 而同时
`mono rms` 只有 6~1500，即那一帧几乎全是抵消器过冲而非人声。但这类脉冲只持续
1~10 帧（每帧 60 ms），而一句"等一下停"要跨几十帧。取 5 帧 = 300 ms，
真实语音过得去、脉冲过不去。

#### 为什么打断判定最终放在服务端

设备侧门控只能决定"**上传什么**"，决定不了"**什么时候停**"。停必须是服务端发
`tts stop`，因为只有它知道自己在播什么。12-11 曾把 stt 收到就打断的逻辑
（`application.cc` 的 `AbortSpeaking`）去掉，原因就是设备一看到 stt 就停、
服务端却还在继续推音频，两边状态对不上。

服务端的打断分两条并联通道（在 `xiaozhi-esp32-server-golang` 侧实现）：

1. **白名单通道**（原有）：ASR 文本命中"停/等一下/别说了"等暂停词才打断。
    实测延迟 240~920 ms，且回声常把用户插话和播报内容连成一句
    （"算了，你还是不要说了"），白名单要么漏判、要么被当成纯停止指令吞掉。
2. **音量通道**（2026-12-12 新增）：VAD 命中 + 本帧归一化 RMS ≥ 0.10 +
    连续 4 帧（240 ms）才打断。阈值按上表实测标定：残差 `100~1460` 折合约
    `0.003~0.045`，真人插话 `11383` 折合约 `0.35`。

配置项 `chat.interrupt_on_voice_energy`（默认 `true`）、
`chat.realtime_energy_interrupt_rms`（默认 `0.10`）。误打断就调大后者，
声音小打不断就调小；关掉前者即退回纯白名单。

#### 一个必须同步处理的坑：goodbye 自己打断自己

打开音量通道后必须同时处理 goodbye：设备说"拜拜"后服务端播
"好的，再见！期待下次与您聊天～"，此时 realtime 模式上行仍开着，这段播报的回声被
ASR 识别成"好的，再见"，命中退出词白名单，反过来 `stopSpeaking` 掐掉了正在播的
goodbye。服务端日志直接印出 `发送再见语失败: TTS 处理上下文已取消`，
设备表现是"话没说完就断连"。服务端用 `speakingGoodbye` 标志在 goodbye 播报期
屏蔽全部打断路径（音量 / 白名单 / mode 1 VAD），代价是 goodbye 的 2~3 秒内
无法打断——可接受，因为此时服务端已经在 `Close()` 断连。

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
6. **怀疑 DMA 缓冲造成 60 ms 参考滞后。** 算错了一次 `Write()` 的大小：一个 60 ms
   Opus 帧在 24 kHz 下就是 1440 帧，正好等于整个 DMA 描述符环，所以阻塞写返回时
   播放刚要开始。真实上限只是一个描述符（10 ms）。另外**参考超前**（6.1.1）比
   滞后更容易被忽略，因为它不会让参考"变空"，而是持续错位，看起来像残差大。

**教训**：这类"自己听自己说话"的问题，先看送进回声消除器的**参考信号和实际播放
是否一致**，再谈算法和过滤规则。

## 8. 遗留问题

- `Encode queue is full, dropping oldest frame`：播报期间有帧过门限就会编码，偶尔
  打满队列。12-11 把编码队列从 2 帧扩到 8 帧后未再复现；若再现可参考
  [PACKET_LOSS.md](PACKET_LOSS.md) 的优先级分析。
- `MQTT: Received audio packet with wrong sequence`：UDP 下行丢包，与回声无关。
  如果播报听起来有断续，见 [PACKET_LOSS.md](PACKET_LOSS.md)。
- **goodbye 播报的 2~3 秒内无法打断**（6.1.5 末节）。这是打开音量打断通道的必要
  代价，服务端用 `speakingGoodbye` 屏蔽换来的是"goodbye 一定能说完"。
- **打断延迟**：音量通道已把它从"等 ASR 出文本"（240~920 ms）降到约 240 ms
  （4 帧）。若还想更快，只能缩短 `energyInterruptMinRunFrames`，但那会放宽到
  1~2 帧的残差脉冲也能触发，见 6.1.5 "为什么持续帧数必须在设备侧"。

### 未验证的推测（留档，不要再走一遍）

- 2026-12-11 怀疑过播放期间 `ref rms` 大面积为 0 会让滤波器发散。该读数
  （`AFE input` 诊断行）是**每秒单帧抽样**，值 0 只说明那一帧 ring 空，不能推断
  整段播放无参考。后来在 `AFE frames: peak_rms=` 行（每帧都统计）上确认了真实
  电平，这个推测就没有再追踪。下次先用 per-frame 的诊断，不要用抽样读数下结论。
- `MQTT: Received audio packet with wrong sequence`：UDP 下行丢包，与回声无关。
  如果播报听起来有断续，需要单独处理（改 WebSocket 传输或加序号重传）。

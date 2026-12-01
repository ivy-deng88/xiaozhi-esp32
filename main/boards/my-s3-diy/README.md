# my-s3-diy 面包板双目机器人

ESP32-S3-DevKitC-1（N16R8）面包板方案：一块 0.91" OLED 做状态/通知，
两块 1.28" GC9A01 圆屏拼成一双眼睛，INMP441 麦克风 + MAX98357A 功放做语音。

> 眼睛的皮肤、状态动效、眨眼参数和 7 套参考纹理的详细说明：
> [EYE_SYSTEM.md](EYE_SYSTEM.md)。

## 硬件

| 部件 | 型号 | 接口 |
| :--- | :--- | :--- |
| 主控 | ESP32-S3-DevKitC-1 N16R8 | — |
| 状态屏 | 0.91" SSD1306 128×32 | I2C |
| 双眼 | 2× GC9A01 240×240 | SPI（共总线，双 CS） |
| 麦克风 | INMP441 | I2S（单工） |
| 功放 | MAX98357A | I2S（单工） |
| 按键 | 3× 轻触开关 + BOOT | GPIO |
| 舵机 | 预留（第四步） | PWM |

## 引脚

| GPIO | 用途 | 备注 |
| :--- | :--- | :--- |
| 0 | BOOT 按键 | 板载；启动时按下进配网，运行中按下切对话 |
| 48 | 板载 WS2812 | 状态灯 |
| 42 / 41 | OLED SDA / SCL | 400 kHz，SDA=GPIO42，SCL=GPIO41 |
| 21 / 47 / 38 / 40 | 双屏 SCLK / MOSI / DC / RST | SPI2，右侧排针 |
| 13 / 14 | 左眼 CS / 右眼 CS | 左侧排针 |
| 17 | 空闲 | 7 针圆屏没有 BLK，背光在模块内部常亮 |
| 10 / 11 / 12 | 双麦 WS / SCK / SD | 两只 INMP441 共用，SD 并联到 12 |
| 15 / 16 / 7 | 功放 BCLK / LRCK / DIN | 与麦克风独立时钟 |
| 47 / 40 / 39 | 原 CHAT / VOL+ / VOL− | 当前均为 NC，未接线 |
| 0 | BOOT | 配网 / 切对话 |
| 39 | 舵机 PWM | 右排针从上往下第 9 根（GND 算第 1 根），紧挨 GPIO40 |

> 板载占用已核对：19/20 是 USB，26–37 是 Flash/PSRAM，43/44 是日志串口，
> 0/45/46 是 strapping。上表没有和它们冲突。
> 41/42 与 40/39 同时占用了排针 JTAG；本项目用 UART 烧录/日志，不受影响。

### 右侧排针双眼接法（当前，推荐）

`config.h` 现在让 4 根共用 SPI 线沿开发板右侧排针和 C 板右边缘走，
两根 CS 从左排针走，不再从眼睛上方跨过去：`EYE_USE_RIGHT_HEADER = 1`、
`EYE_RIGHT_ENABLED = 1`。
只有两个 CS 改用左侧 GPIO13 / GPIO14，其余 SPI 线仍从右侧走。

| 圆屏引脚 | 接到 | 说明 |
| :--- | :--- | :--- |
| VCC | C 板上排红轨 3.3V | 两只屏都接，**不能接 5V** |
| GND | C 板上排蓝轨 GND | 两只屏都接 |
| SCL / CLK | GPIO21 | 两只屏共用 |
| SDA / MOSI | GPIO47 | 两只屏共用 |
| RES / RST | GPIO40 | 两只屏共用 |
| DC | GPIO38 | 两只屏共用 |
| CS（左眼） | GPIO13（左排针） | 左眼独占 |
| CS（右眼） | GPIO14（左排针） | 右眼独占 |
| （无 BLK） | 不接 | 7 针模块背光内部常亮 |

右侧排针上可用的是 `GPIO1 / GPIO2 / GPIO21 / GPIO38 / GPIO39 / GPIO40 / GPIO47`。
不要用 `19/20`（USB）、`35/36/37`（8MB PSRAM）、`43/44`（串口日志）、
`45/46`（strapping）、`0`（BOOT）和 `48`（板载 RGB）；`41/42` 已经被 OLED 占用。
两个 CS 现在改走左排针 GPIO13 / GPIO14，右排针的 GPIO39 / GPIO1 不再用于眼睛。
如果以后要改回左侧布局，把 `EYE_USE_RIGHT_HEADER` 设为 `0`，引脚会恢复为
`SCLK=12 / MOSI=11 / DC=13 / RST=10 / 左CS=14 / 右CS=21`。

### 双麦接法与声源定位（第四步当前阶段）

两只 INMP441 共用 `SCK=GPIO11`、`WS=GPIO10` 和 `SD=GPIO12`，走左侧排针下部；
靠 `L/R` 引脚区分左右声道：

| INMP441 | VDD | GND | L/R | SCK | WS | SD |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| 麦 A（左声道） | 3.3V | GND | **GND** | GPIO11 | GPIO10 | GPIO12 |
| 麦 B（右声道） | 3.3V | GND | **3.3V** | GPIO11 | GPIO10 | GPIO12 |

> 两只麦的 `SD` 是并联到同一根 GPIO12 的；`L/R` 一个接 GND、一个接 3.3V。
> 不要把两只麦都接成左声道，否则拿不到左右时间差。

`config.h` 里：

```c
#define DUAL_MIC_ENABLED 1
#define DUAL_MIC_DISTANCE_MM 130
#define DUAL_MIC_LEFT_GAIN 3.0f   // 只作用于 DOA 的左声道，用来配平两只麦
#define DUAL_MIC_MONO_CHANNEL 1   // 0=左麦 1=右麦 2=平均，喂 ASR/唤醒
```

`DUAL_MIC_DISTANCE_MM` 要改成两只麦实际中心间距。底层 I2S 仍按立体声读取两只 INMP441，
但上层 ASR 保持已验证可靠的**单声道**路径；立体声数据只在 codec 内部供 DOA 使用。

#### 当前标定值总表（2026-11-30，对着现有硬件）

| 参数 | 当前值 | 作用 / 什么时候改 |
| :--- | :--- | :--- |
| `DUAL_MIC_ENABLED` | `1` | 双麦 + DOA 总开关；改 `0` 退回单麦 |
| `DUAL_MIC_DISTANCE_MM` | `130` | 两只麦**中心到中心**的距离，换结构必须重测 |
| `DUAL_MIC_LEFT_GAIN` | `3.0f` | 只配平 DOA 的左声道，让两路 `ac` 接近 |
| `DUAL_MIC_MONO_CHANNEL` | `1` | ASR/唤醒用右麦；两路确认干净后改 `2`（平均） |
| `DUAL_MIC_LOG_IDLE_LEVEL` | `0` | 静音不刷 `mic idle ac`；换麦/重接线时改 `1` 排错 |
| `DOA_BEARING_SIGN` | `+1.0f` | 正负方向；往左走读数变正才改 `-1.0f` |
| `DOA_BEARING_OFFSET_DEG` | `-35.0f` | 0° 指向你的中间座位（按实测标定） |
| `SERVO_ENABLED` | `1` | 舵机总开关；默认已开 |
| `SERVO_DEG_PER_BEARING` | `1.0f` | 跟随比例；定稿 1:1，**不建议再降** |
| `SERVO_SIGN` | `+1.0f` | 舵机转向；角度对但转头方向反了才改 |

#### 左右声道增益配平（先做这一步）

两只 INMP441 的灵敏度、走线和焊点不可能完全一致，实测这一对相差约 2.7 倍。增益不配平
时，静音日志会长这样（左路明显偏弱）：

```text
DualMicAudio: mic idle ac L=530 R=1425 dc L=419 R=-3618
```

这时去算 DOA 没有意义：弱的那一路基本只有底噪，互相关的峰会被推到头（`raw=±90`
或 `delay=±6.06`），或者直接被 2.5 倍的左右电平比门限拦下，全部打印 `suppressed`。
把 `DUAL_MIC_LEFT_GAIN` 调到两路 `ac` 大致相等（当前 3.0f 就是照这对麦量的）即可：

```text
DualMicAudio: mic idle ac L=1420 R=1425 ...
```

`DUAL_MIC_LEFT_GAIN` 只乘在 DOA 用的那一路拷贝上，ASR/唤醒走的是没加增益的原始数据，
所以调它不会影响唤醒和识别。DOA 内部用 32 位样本，增益 3 倍也不会削波。

`DUAL_MIC_LOG_IDLE_LEVEL` 已设为 `0`（硬件验证完毕），静音时不再每 3 秒刷日志；
换麦或重接线时把它改回 `1` 可以看到两路电平，用来判断麦是否焊好、有没有被污染。

DOA 只在 AFE 的 VAD 判定“有人说话”时计算和打印。静音、风扇、音乐等非语音状态不会刷角度日志；
同时要求左右声道都有足够电平、电平比不超过 `2.5` 倍，并连续多次有效才更新角度。

进互相关之前，两路都先过 **500 Hz ~ 3.5 kHz 带通**。低频（房间轰鸣、风扇、机壳震动）
在相隔 13cm 的两只麦上几乎同相，会把互相关压成 `lag≈0` 附近一块又宽又平的“高原”，
峰的位置就没有意义了；3.5 kHz 以上只剩嘶声和齿音，只会让峰的位置抖。带通之后相关峰
只有约 5 个样本宽，峰的位置才真正对应方向。分析窗口是 160ms。

**不要用"空间混叠"为由收窄上限。** 阵列的混叠频率是 `c/(2d)`，13cm 间距下等于
`343/(2×0.13) = 1319 Hz`，理论上超过它的声波在镜像方位上会产生相同时差。但实测把上限
降到 1.2 kHz 反而更差：160ms 窗口里相干周期数掉到 50 个以下，峰退化成宽平台，同一句话
内 `delay` 会在 1.8 ~ 6.0 之间反复跳（bearing 41° ↔ 17°），`prom` 跌到 0.16~0.25。
带宽带来的信噪比收益远大于混叠代价，所以保持 3.5 kHz。

相关峰还必须比**离它 4 个样本以外**的任何局部峰高出 `0.06`（日志里的 `prom`），否则
视为这次互相关“分不清”，直接丢弃。注意排他距离必须是 4 而不是 2：正对 0° 时峰本来
就是宽顶，拿自己肩膀当竞争对手会把最准的中间位置全部误杀（`conf` 0.95 却报 `flat`）。

输出角度给后续舵机前会经过目标锁定：

- 取最近 7 次有效角度的中位数，去掉单帧异常值；
- 相关峰落在物理最大延迟之外（`|delay| > max_delay`，即 `±90°` 边界伪值）判定无效，不进锁定；
- 一段静音（默认 `>1s`）后重新开口视为**新的一句**，自动丢弃上一句的锁定，
  这样短句也能立刻反映当前站位，不再被上一句的角度拖住；
- 小于 `5°` 的变化不更新；
- 最大跟随速度 `20°/s`；
- 无效期间保持上一次目标，不回中、不追噪声。

日志中的 `DOA angle` 是**锁定后的目标角度**，`med` 是最近 7 次有效角度的中值（本句的
中心估计），`raw` 是当前帧瞬时值：

```text
DualMicAudio: DOA worker ready: rate=16000 dist=130mm max_lag=8
DualMicAudio: DOA angle=12.3 med=14.0 raw=18.9 delay=0.55 conf=0.71 ratio=1.4 dist=130mm (+right)
DualMicAudio: DOA suppressed reason=flat hold=12.3 med=14.0 raw=6.1 delay=0.19 conf=0.41 prom=0.03 rms=1813/1401 ratio=1.3 dist=130mm
```

`+` 表示声源在本阵列定义的一侧，`-` 表示另一侧；当前固件正数不显示 `+`，所以 `12.3` 就是 `+12.3°`。
判断某句话的方向请看 `med`，`angle` 在限速/死区下会滞后。
`conf` 太低、某一路接近静音、或左右电平差太大时，会打印 `DOA suppressed` 并保持上次目标。
`prom` 是相关峰比“离它 4 个样本以外的最高峰”高多少，小了说明这次互相关分不清方向。
每句话开头 `med` 会先是 `0.0`（本句还没有样本），攒够几次后才给出本句的中心值；
`angle`（锁定目标）则可能还停在上句的方向，直到新的一句锁上为止——这是刻意的，
避免舵机在两句话之间来回甩。

抑制时日志会带 `reason`，这是排查时最有用的一列：

| reason | 含义 | 是否正常 |
| :--- | :--- | :--- |
| `streak` | 有效次数还没攒够 5 次（≈200ms） | 句子开头正常 |
| `flat` | 相关峰不够突出，多个峰差不多高（混响/两个声源） | 偶尔出现正常 |
| `conf` | 相关峰低于 0.35 | 弱音、距离远 |
| `range` | 峰值被推到 ±90° 边界（时差超出 6.06 个样本） | 若长期出现说明仍有单路噪声 |
| `rms` | 某一路电平过低 | 麦克风没接好 |
| `ratio` | 左右电平差超过 2.5 倍 | 增益没配平 |

### 方位角参考方向与舵机（0° = 面朝用户）

两只麦克风是左右排列，所以 **0° 是垂直于阵列的“正前/正后”那条线**。用户坐在机器人
身后（6 点钟方向）时，0° 正好指向用户；向前/后不可区分这一点在当前场景不需要处理：

标定完成后的参考表（`DOA_BEARING_OFFSET_DEG = -35`，也就是 2026-11-30 的实测）：

| 你的位置 | 日志里的 `med` |
| :--- | :--- |
| 中间座位（约定的 0°） | ≈ 0° |
| 你的左侧座位 | ≈ −35° |
| 你的右侧座位 | ≈ +35° |
| 继续偏到阵列端射方向 | 趋近 ±90°，抖动会变大 |

正后方和正前方在双麦看来都是 0°，这是水平阵列的固有限制；只在你始终位于身后时使用，
就不受影响。两个方向开关分工不同，**只改其中一个**：往左走读数反而变正 → 改
`DOA_BEARING_SIGN`；角度对但舵机转反 → 改 `SERVO_SIGN`。

> 所以**不需要**再做一次 180° 旋转把“6 点变成 0°”：6 点本来就是 0°。真要按“小智面向你”
> 的坐标重算，物理上所有角度只能落在后半圈（90°~270°），对双麦阵列没有意义。
> 需要调的只有两件事：日志里正负号的方向（`DOA_BEARING_SIGN`，默认 `+1` 表示
> “声源在右手那只麦那一侧为正”，改成 `-1.0f` 就整体镜像）和舵机的转向
> （`SERVO_SIGN`）。两个都是标定开关，只改一个，别同时改。

#### 标定 0°：让“我正对着它”读成 0

麦条装歪了、或者 C 板相对你的座位转了角度，都会让“中间”读成一个非零值。做法是：

1. 坐在你自己的**正中间座位**、以及**左/右两侧**各说一句长句（3~4 秒），记下三者的
   `med` 中心值；
2. 三个值应该是单调的（例：左 `0°`、中 `+31°`、右 `+70°`）；
3. 令 `DOA_BEARING_OFFSET_DEG = -(左 + 右) / 2`，本例就是 `-(0 + 70) / 2 = -35`；
4. 重刷后中间座位应读 `≈0`，左右分别读 `≈-35°` 和 `≈+35°`。

取两侧的平均而不是直接用中间值，是因为两侧的读数来自完全不同的方向，能抵掉一部分
单点误差。**更好的办法是直接把 C 板转正**（让麦条法线正对你的座位），然后把
`DOA_BEARING_OFFSET_DEG` 改回 `0` —— 这样打印出来的就是真实的方位角。

DOA 的计算门控是 **AFE 的 VAD**（`AudioService::OnVadStateChange` →
`AudioCodec::SetVoiceActivity`），不是设备状态机：只有 VAD 报“有人在说话”时才累积
窗口、跑互相关。唤醒词本身由 WakeNet 单独识别，那句话期间 VAD 仍是 `vad=0`，
所以“说你好小智”的那一刻还没有角度——第一帧 `DOA angle=..` 出现在唤醒之后的
第一句真正的话里。想让它在唤醒瞬间就转头，需要把 DOA 改成常驻计算（VAD 空闲时
也跑，只靠能量/`conf`/`prom` 门控），目前没有启用。

### 双屏供电会污染麦克风（已确认的坑）

双眼两只 GC9A01 的 `VCC`/`GND` 如果和麦克风共用同一段飞线和同一个面包板地，
屏的背光电流会在共地阻抗上产生压降，直接灌进 INMP441 的地参考。实测表现是：
左声道 `ac` 在 20000~30000 之间乱跳（满量程噪声），右声道正常，唤醒直接失效；
只把两只屏的 `VCC`/`GND` 拔掉（SPI 信号线还连着），噪声立刻消失。

因此：

- 双屏的 3.3V 和 GND 各用**两根**跳线并联，线尽量短、尽量粗，直接回到开发板电源排针；
- 麦克风的 3.3V/GND 单独走一路，不要串在屏的供电后面；
- 麦的 VDD 与 GND 之间就近加 `0.1µF`（再并一个 `100~470µF` 更好）；
- 屏的电源地与麦的地最后只在开发板电源排针处汇合（单点接地），不要在 C 板上乱串。

### 舵机（SG90）：1:1 指向你

`SERVO_ENABLED` 已默认 `1`。信号线只接
GPIO39（右侧排针，紧挨眼睛 RST 的 GPIO40），VCC/GND 走 C 板下排橙轨 5V，
**和屏、麦的电源完全分开**；橙轨的地必须和控制板
GND 连起来（共地），否则 PWM 脉宽没有参考电平，舵会完全不动
（这是实测踩过的坑：没共地时舵机毫无反应，连上共地立刻正常）。

```c
#define SERVO_ENABLED 1                  // 默认已开
#define SERVO_PWM_PIN GPIO_NUM_39        // 右排针；只接信号线，供电走 C 板下排橙轨 5V
#define SERVO_CENTER_DEG 90.0f           // bearing=0 时的舵机脉宽角度 = 指向你
#define SERVO_DEG_PER_BEARING 1.0f       // 1:1 指向；定稿值
#define SERVO_SIGN (+1.0f)               // 转反了就改 -1.0f
#define SERVO_MIN_DEG 20.0f              // 两端各留 20° 余量，别顶到机械限位
#define SERVO_MAX_DEG 160.0f
```

**为什么 `SERVO_DEG_PER_BEARING` 是 1.0 而不是 0.6：**

使用场景是面对面：你正对着小智，只在它前面左右走位。整段走位落在方位角
±60° 以内，远离端射的 ±90°。所以要求就是**角度 1:1** —— 从 bearing −15° 走到
+45°，舵机正好转 60° 指着你。用 0.6 时这段走位只剩 36° 舵机角，指向感明显变弱。

13cm 的阵列在 16kHz 下，1 个采样点就等于 **9.45°**；越靠近端射（±80°）`asin` 越敏感，
时差变 0.3 个样本角度就能跳 15°。也就是说 DOA 本身有 ±5~10° 的抖动，这是几何决定的，
改代码消不掉。这部分抖动由 DOA 目标锁定吸收，见下一节。

启用后一个低优先级任务每 100 ms 读取 `GetLockedAngle()`，按
`servo = center + sign * deg_per_bearing * bearing` 驱动舵机；无语音时保持在最后一次
目标（开机即停在 `center`，指向你）。**只在有语音时跟随**，见最后一节。

#### 为什么偶尔还会抖，以及怎么定的参

原地不动时 DOA 也会给出 ~12° 的分歧（1 个采样的时差噪声，经 `asin` 在
低方位角区被放大），这是物理下限。定稿的四道防线（都在 `dual_mic_audio_codec.cc` 顶部）：

| 常量 | 值 | 作用 |
| :--- | :--- | :--- |
| `kMinConfidence` | `0.55f` | 低于此的帧直接丢弃。低质帧集中在 0.34~0.50，真实帧在 0.68~0.95 |
| `kMinPeakProminence` | `0.15f` | 峰突出度门限。造成跳变的帧 `prom` 就是 0.14 |
| `kLockConfidence` | `0.62f` | 进目标锁定的门槛，比有效性门槛更严 |
| `kAngleHistorySize` | `5` | 中位数窗口。7 个样本会被单个陈旧读数推动，5 个落在 3-1-1 分布中间，单个离群值撼不动 |
| `kLockDeadbandDeg` | `10.0f` | 死区内完全不动 |
| `kLockSlewDegPerSec` | `12.0f` | 限速，转得更稳而非更快 |
| `kLockConfirmRuns` | `2` | **止抖核心**：超出死区后要连续 2 个窗口同向才移动 |

`kLockConfirmRuns` 是关键：单帧极值只能凑到 1 次，不构成移动；而你真的换位置时读数会
持续偏同一侧，2 个窗口（约 320 ms）后正常跟随。

**定稿实测效果**（2026-12-01，右-中-左对话测试）：

| 你的位置 | `angle` 跨度 | 判定 |
| :--- | :--- | :--- |
| 中间 | **0.0°** | 完全定住 |
| 左侧 | **1.4°** | 基本不动 |
| 右侧 | 略大 | 接近端射，尚可接受 |

代价是换位置时响应慢约 300~400 ms。这是"定住"与"响应快"在当前信噪比下的必要取舍。
如果实测发现该转的时候也不转，把 `kLockConfirmRuns` 改回 `1` 即可，那是唯一需要回调的旋钮。

#### 标定与排错

1. **先看日志，不接舵机**：坐正中间说一句长句（3~4 秒），看 `DOA angle=` 是否收敛到稳定值；
2. 接上舵机后，手转叶片让它在 `bearing=0` 时正对你，再拧紧舵机臂；
3. 你往左/右走位说话，看叶片是否朝你转：**转反了就改 `SERVO_SIGN`**，
   不要同时改 `DOA_BEARING_SIGN`；
4. 舵机完全不动：先查**共地**，再查信号线是否真在 GPIO39，最后才是代码。


#### 唤醒的那一刻还不会转

DОА 的触发门控是 **AFE 的 VAD**，而 VAD 只在语音处理分支里更新
（`afe_audio_engine.cc` 的 `HandleVoiceResult` → `SetVoiceActivity`）；说唤醒词的
那几秒走的是唤醒分支（`HandleWakeWordResult`），VAD 不会翻。所以：

- **唤醒瞬间舵机是停在开机位置 `SERVO_CENTER_DEG = 90`**（即 bearing 0，指向你的中间座位）；
- 你说**唤醒后的第一句话**时 DOA 才第一次算出 bearing，舵机开始跟着你；
- 你停下来不说话之后，bearing 保持最后一次目标，不会回中。

想让它在唤醒那一刻就转过来，需要把 DOA 改成常驻计算（VAD 空闲时也按能量/`conf`/`prom`
门限跑），目前没有启用——改之前先把 1:1 的方向和 `SERVO_SIGN` 标定完，一次只动一个变量。

### C 板 3.3V / GND 供电（先只接眼睛时）

你现在已经有跑通的 A 板，最省事的是从 A 板的电源轨引到 830 孔 C 板：

| 从 | 到 | 线色建议 |
| :--- | :--- | :--- |
| A 板上排红轨（3.3V） | C 板上排红轨任意孔 | 红 |
| A 板上排蓝轨（GND） | C 板上排蓝轨任意孔 | 黑 / 蓝 |

如果两端都是面包板孔（A 板电源轨 → C 板电源轨），用两头都是针的
**公对公跳线**。如果直接从 ESP32 的裸排针引到面包板孔，才用**母对公**：
母头套排针，公头插面包板。A 板红轨已经是同一路 3.3V，从 A 板引通常更好走线。

两条 C 板电源轨的分工：

- C 板上排红轨只给两只圆屏的 `VCC`，**绝不能接 5V**
- C 板上排蓝轨给两只圆屏的 `GND`
- C 板下排橙轨是舵机专用 `5V`，现在还没接舵机，先保持空着
- 以后接舵机时，再把 C 板上蓝轨和下蓝轨用一根 GND 线桥接；正极红轨和橙轨永远不要相连

如果 830 板的上排电源轨中间有断点，左右两段要分别补一根 3.3V，
或者用短跳线把同一颜色的两段连起来；连接前先确认它们确实是同一电压。

## 编译

需要 ESP-IDF `release/v6.1`（最低 v6.0.1，5.x 不支持）。

```bash
source ~/esp/esp-idf/export.sh

# 中文固件（推荐）
python3 scripts/build.py my-s3-diy --name my-s3-diy --language zh-CN

# 英文固件
python3 scripts/build.py my-s3-diy --name my-s3-diy
```

第一次编译要联网下载组件。国内网络建议先设镜像：

```bash
export IDF_COMPONENT_STORAGE_URL="https://components-file.espressif.cn"
```

## 烧录

**推荐直接运行板级脚本**（自动 source ESP-IDF、编译、烧录、打开 monitor）：

```bash
./main/boards/my-s3-diy/flash.sh                    # 默认 /dev/ttyUSB0
./main/boards/my-s3-diy/flash.sh /dev/ttyACM0       # 指定串口
SKIP_BUILD=1 ./main/boards/my-s3-diy/flash.sh      # 跳过编译，只刷现有 build/
```

脚本内已固定 ESP-IDF 路径为 `/home/lrbmike/esp/esp-idf/export.sh`，无需手动 source。

脚本内部固定用 `python3 scripts/build.py ...` 编译、再用 `python3 "$IDF_PATH/tools/idf.py"`
烧录，避免 Python 路径混用。原因：裸 `idf.py` 的 shebang 走 `.../bin/python`，而
`scripts/build.py` 配置的 CMake 缓存记的是 `.../bin/python3`。ESP-IDF 要求两者路径字符串完全一致，
混用时会报：

```text
'.../bin/python' is currently active in the environment while the project was
configured with '.../bin/python3'. Run 'idf.py fullclean' to start again.
```

用脚本就不会再遇到这个问题。

只查看 monitor、不编译也不烧录：

```bash
./main/boards/my-s3-diy/monitor.sh                 # 默认 /dev/ttyUSB0
./main/boards/my-s3-diy/monitor.sh /dev/ttyACM0    # 指定串口
```

`/dev/ttyUSB0` 是板子右侧 FTDI 串口；如果你的系统里不是这个编号，用
`ls /dev/ttyUSB* /dev/ttyACM*` 查看。也可以直接刷合并镜像：

```bash
esptool --chip esp32s3 -p /dev/ttyUSB0 -b 460800 write-flash 0x0 build/merged-binary.bin
```

## 显示分工

- **OLED（128×32）**：状态文字、系统消息、通知。默认**不显示** user/assistant
  对话字幕，避免逐字刷新和眼睛抢 CPU；需要调试时把 `config.h` 里的
  `OLED_SHOW_SUBTITLES` 改成 `1`。
- **双圆屏（2×240×240）**：只画眼睛。走 `DualEyeDisplay`，独立渲染任务，
  一帧算一次、同时推给两块屏。当前 60ms 周期（约 16 fps），眼睛任务在 CPU1。
- 眼睛帧缓冲放在 PSRAM，并开启 `psram_dma_direct`：SPI DMA 直接读 PSRAM，
  不再为每一帧申请约 115 KB 的内部 DMA 临时缓冲（音频初始化后内部 RAM 不够，
  否则会出现 `Failed to allocate priv TX buffer`，画面停在最后一帧）。
- 两者由 `CompositeDisplay` 合成一个 `Display` 交给应用层，核心代码不知道有两块屏。

### 眼睛状态动效

| 触发源 | 眼睛表现 |
| :--- | :--- |
| 本地四态（待机/聆听/思考/说话） | 只做轻微基础姿态和正常眨眼，不再大幅扫视/转圈/点头 |
| 服务端 `llm.emotion` | 映射到五种视觉状态，优先级高于基础姿态，持续约 2–4 秒后淡出 |
| MCP `self.eye.set_emotion` | 手动/显式触发同一套表情，可指定持续时间 |

> 固件没有独立的“思考中”设备状态，所以 `SetChatMessage("user", ...)`
> （服务端识别出用户这句话）时仍会进入本地思考基础姿态，但视觉上已经弱化。
> 串口日志 `Eye mode -> ...` 看本地状态，`Eye expression -> ...` 看表情事件。

## 单眼调试（可选）

当前正式固件已经启用双眼。若需要单独排查某一块屏，可临时把
`EYE_RIGHT_ENABLED` 改成 `0`，只初始化左眼（当前布局 CS=GPIO13）。
单眼阶段只接下面 7 根线，右眼的 CS 先不接。圆屏排针按实物从左到右是
`RST / CS / DC / SDA / SCL / GND / VCC`（`SDA` 是 SPI 数据，`SCL` 是 SPI 时钟）：

| 圆屏引脚 | 接到 |
| :--- | :--- |
| VCC | 3.3V 红轨 |
| GND | GND 蓝轨 |
| SCL / CLK | GPIO21 |
| SDA / MOSI | GPIO47 |
| RES / RST | GPIO40 |
| DC | GPIO38 |
| CS | GPIO13（左眼） |
| （无 BLK） | 7 针模块背光内部常亮 |

左眼点亮、颜色和方向确认无误后，再把第二块屏接上：VCC/GND/SCL/SDA/RES/DC
全部并联，只有 CS 接 GPIO14，然后把 `EYE_RIGHT_ENABLED` 改成 `1` 重新编译。

## 换皮肤

内置 3 套程序化配色（不占 Flash 素材）：

| 名字 | 效果 |
| :--- | :--- |
| `default` | 白眼球 + 深蓝虹膜 |
| `dark` | 黑眼球 + 红虹膜（机器人风） |
| `cute` | 白眼球 + 粉虹膜 |

**不用重新烧录就能换**：设备连上后在 MCP 里调用

```
self.eye.set_style  {"style": "dark"}
```

选择会存进 NVS，下次开机保持。也可以通过小智的 MCP 工具面板点。

想改**默认**皮肤（新板第一次开机用哪套）：改 `config.h` 里的
`EYE_DEFAULT_STYLE` 再编译；已经存过 NVS 的板子不受影响，用 MCP 工具切回来即可。

想加**新皮肤**：在 `eye_style.cc` 里照抄一个 `EyeStyle` 结构体（9 个 RGB565 颜色），
加进 `kStyles[]` 数组，编译即可。渲染逻辑不用动。

## 表情

视觉状态共 **8 种**：`default` + `喜 / 怒 / 哀 / 乐 / 思考 / 惊 / 困放松`。

| 视觉状态 | 触发名 | 表现 |
| :--- | :--- | :--- |
| `default` | `neutral / robot_2` 及未知表情 | 居中、正常眨眼 |
| 喜 | `happy / 喜 / glad / delighted` | 半睁笑眼，瞳孔略放大 |
| 怒 | `angry / 怒 / mad` | 上眼睑压低，瞳孔缩小 |
| 哀 | `sad / 哀 / crying / upset` | 左下视线，下眼睑湿润泪痕 + 外侧泪滴下滑 |
| 乐 | `laughing / 乐 / joy / funny / silly / delicious` | 强眯眼，保留虹膜/瞳孔缝 |
| 思考 | `thinking / 思考` | 视线左上、瞳孔略缩、缓慢小圈漂移 |
| 惊 | `surprised / shocked / 惊 / 惊讶` | 眼睛睁大、瞳孔缩小、短暂定住 |
| 困放松 | `sleepy / relaxed / cool / 困 / 放松` | 半睁、慢眨眼、轻微下垂 |

旧 RoPet 21 项表情名仍被接受，但只作为输入别名映射到上述 8 种状态，不再各自独立渲染。
用户语句到达时本地会立即触发“思考”，服务端后续 `llm.emotion` 会覆盖它。
表情淡入约 200 ms、默认持续 1.2–3.5 秒、淡出约 350 ms，然后回到当前本地基础姿态。

手动调试：

```
self.eye.set_emotion  {"emotion": "乐", "duration_ms": 3000}
```

串口会先打印服务端/MCP 原始表情，再打印映射后的视觉状态：

```text
Application: LLM emotion: happy
EyeCompositor: Eye expression -> happy(喜) (3000 ms)
```

## 已知限制

- 单屏一帧约 23 ms，双屏约 46 ms；当前单眼按 60 ms 周期运行（约 16 fps）。
  主要瓶颈是逐像素渲染 + SPI 传输，不是 OLED 字幕。
- 眼睛渲染任务跑在 Core 1、优先级 1，和 LVGL 分时；音频和主程序在 Core 0。
- DOA 方位角已接入**舵机**（1:1 跟随，`SERVO_ENABLED=1`），但**故意不接入眼睛**：
  面对面场景要求视线保持正视，瞳孔跟着方位角瞟会像斜眼看人。
  `DualEyeDisplay::SetGazeAngle(float)` 仍作为保留接口存在，当前无人调用。
- 舵机只在**你说话时**跟随（DOA 由 AFE 的 VAD 门控）。唤醒词那几句 VAD 不翻，
  所以唤醒瞬间舱机指向开机位置 `SERVO_CENTER_DEG`；要改成唤醒即跟随需把 DOA
  改为常驻计算，尚未启用。
- 双麦不分前后：方位角只覆盖你所在的半圈（±90°）。靠墙使用时不受影响。

## 调试

- 屏幕全黑：先量 VCC 是否为 3.3V、GND 是否共地，再看 RST 是否在开机时被拉低过一次，
  最后确认 DC / CS / SCL / SDA 没有接反。
- 颜色反了：`my_s3_diy_board.cc` 里 `esp_lcd_panel_invert_color(panel, true)` 改成 `false`。
- 左右眼装反：把两块屏的 CS 线对调，或交换 `CreateEyePanel` 的两个调用顺序。
- 眼睛上下颠倒：`esp_lcd_panel_mirror(panel, false, true)`。

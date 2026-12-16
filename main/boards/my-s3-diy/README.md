# my-s3-diy 面包板双目机器人

ESP32-S3-DevKitC-1（N16R8）面包板方案：一块 0.91" OLED 做状态/通知，
两块 1.28" GC9A01 圆屏拼成一双眼睛，INMP441 麦克风 + MAX98357A 功放做语音，
MG996 舵机做声源定位跟随。

## 文档索引

| 文档 | 内容 |
| :--- | :--- |
| [docs/HARDWARE_WIRING.md](docs/HARDWARE_WIRING.md) | 引脚表、双屏/双麦接线、**双屏供电污染麦克风**的坑、C 板供电 |
| [docs/AUDIO_DOA.md](docs/AUDIO_DOA.md) | 双麦声源定位：标定值总表、左右配平、带通与 10 cm 取舍、角度锁定与止抖、日志读法 |
| [docs/SERVO.md](docs/SERVO.md) | 舵机接线与供电、标定流程、MCP 工具、抖动与蜂鸣 |
| [docs/DISPLAY.md](docs/DISPLAY.md) | OLED 与眼睛的分工、状态动效、单眼调试、换皮肤、表情 |
| [docs/BUILD_FLASH.md](docs/BUILD_FLASH.md) | 编译、烧录、monitor、常见报错 |
| [docs/PEER_DISCUSSION.md](docs/PEER_DISCUSSION.md) | 双机讨论操作手册：双板刷机顺序、唤醒发起、停止方法、常见问题 |
| [docs/WAKE_WORD.md](docs/WAKE_WORD.md) | 双板唤醒词分配、构建刷机规则、欢迎语配置 |
| [docs/AF_ECHO_FIX.md](docs/AF_ECHO_FIX.md) | **全双工回声故障**的现象、根因与修复（含排查弯路） |
| [docs/PACKET_LOSS.md](docs/PACKET_LOSS.md) | 下行 UDP 丢包（`wrong sequence`）和上行编码队列溢出（`Encode queue is full`） |
| [EYE_SYSTEM.md](EYE_SYSTEM.md) | 眼睛皮肤、状态动效、眨眼参数和 7 套参考纹理 |

> **先看 [docs/AF_ECHO_FIX.md](docs/AF_ECHO_FIX.md)**：设备把自己说的话听回来、
> 播报被切、说话卡顿，根因是**回声参考信号没有按音量缩放**（音量 50 时参考比
> 喇叭实际输出响 4 倍）。改音量、改下行采样率、换 TTS 厂商之前先看这篇。
>
> 该文 6.1.5 节是**设备侧定版参数总表**（门限 1500 / 持续 5 帧 / VERYAGGR /
> 尾音 400 ms），排回声和插话问题时直接查表，不用从头读。打断判定在服务端，
> 见 `xiaozhi-esp32-server-golang` 的 `chat.interrupt_on_voice_energy`。

## 硬件速览

| 部件 | 型号 | 接口 |
| :--- | :--- | :--- |
| 主控 | ESP32-S3-DevKitC-1 N16R8 | — |
| 状态屏 | 0.91" SSD1306 128×32 | I2C |
| 双眼 | 2× GC9A01 240×240 | SPI（共总线，双 CS） |
| 麦克风 | 2× INMP441 | I2S（单工，共用时钟，L/R 分声道） |
| 功放 | MAX98357A | I2S（单工） |
| 按键 | 3× 轻触开关 + BOOT | GPIO（当前三个键均 NC） |
| 舵机 | MG996 13kg·cm 180° | PWM（GPIO39，5V/3A 独立供电） |

## 引脚速览

| GPIO | 用途 |
| :--- | :--- |
| 0 | BOOT 按键（配网 / 切对话） |
| 48 | 板载 WS2812 状态灯 |
| 42 / 41 | OLED SDA / SCL |
| 21 / 47 / 38 | 双屏 SCLK / MOSI / DC |
| 8 | 双屏 RST（左侧 J1-12） |
| 17 / 40 | 左眼 CS / 右眼 CS |
| 10 / 11 / 12 | 双麦 WS / SCK / SD |
| 15 / 16 / 7 | 功放 BCLK / LRCK / DIN |
| 39 | 舵机 PWM |
| 1 / 2 | 空闲，留给扩展 |

完整引脚表、排针编号和接线注意事项见
[docs/HARDWARE_WIRING.md](docs/HARDWARE_WIRING.md)。

## 编译与烧录

```bash
# 编译 + 烧录 + monitor（未指定时自动检测串口；新板为 /dev/ttyACM0）
./main/boards/my-s3-diy/flash.sh

# 跳过编译，只刷现有 build/
SKIP_BUILD=1 ./main/boards/my-s3-diy/flash.sh /dev/ttyACM0
```

需要 ESP-IDF `release/v6.1`。脚本已固定 ESP-IDF 路径和 `python3` 调用方式，
避免 `bin/python` 与 `bin/python3` 路径不一致导致的 `idf.py fullclean` 报错。
详情和其他常见报错见 [docs/BUILD_FLASH.md](docs/BUILD_FLASH.md)。

## 已知限制

- 单屏一帧约 23 ms，双屏约 46 ms；当前单眼按 60 ms 周期运行（约 16 fps）。
  主要瓶颈是逐像素渲染 + SPI 传输，不是 OLED 字幕。
- 眼睛渲染任务跑在 Core 1、优先级 1，和 LVGL 分时；音频和主程序在 Core 0。
- DOA 方位角已接入**舵机**（1:1 跟随，`SERVO_ENABLED=1`），但**故意不接入眼睛**：
  面对面场景要求视线保持正视，瞳孔跟着方位角瞟会像斜眼看人。
  `DualEyeDisplay::SetGazeAngle(float)` 仍作为保留接口存在，当前无人调用。
- 舵机在**你说话时**跟随（DOA 锁定由 AFE 的 VAD 驱动），且**唤醒瞬间就转**
  （`DUAL_MIC_WAKE_CANDIDATE_ENABLED=1`）：待机时 DOA 常驻计算但只攒一个
  “候选角度”（最近 3 个证据块的中值，不动舵机）；喊「你好小智」被 WakeNet
  命中时，若候选还新鲜（1.5 秒内），立即发布为锁定角度，舵机在问候语准备
  期间就转向你。唤醒那句的 DOA 日志（`DOA angle=..`）和发布日志（`Wake DOA:`）
  都能在 monitor 里看到；没有新鲜候选时保持原行为（停在上次目标）。
- 双麦不分前后：方位角只覆盖你所在的半圈（±90°）。靠墙使用时不受影响。

## 快速排错

| 现象 | 先看 |
| :--- | :--- |
| 自己听自己说话 / 播报被切 | [docs/AF_ECHO_FIX.md](docs/AF_ECHO_FIX.md) |
| 说话打不断 / 误打断 / 打断没反应 | [docs/AF_ECHO_FIX.md](docs/AF_ECHO_FIX.md) 6.1.5 节 + 服务端 `realtime_energy_interrupt_rms` |
| 播报断续 / `wrong sequence` / `Encode queue is full` | [docs/PACKET_LOSS.md](docs/PACKET_LOSS.md) |
| 唤醒失效、左声道满量程噪声 | [docs/HARDWARE_WIRING.md](docs/HARDWARE_WIRING.md) 的"双屏供电会污染麦克风" |
| 屏幕全黑 / 颜色反了 / 眼睛上下颠倒 | [docs/DISPLAY.md](docs/DISPLAY.md) 的"显示排错" |
| 舵机不动 / 转头方向反 / 停住后蜂鸣 | [docs/SERVO.md](docs/SERVO.md) |
| 方位角乱跳 / 一直打印 `DOA suppressed` | [docs/AUDIO_DOA.md](docs/AUDIO_DOA.md) 的"左右声道增益配平"和日志 `reason` 表 |
| 编译报 target 不匹配 | [docs/BUILD_FLASH.md](docs/BUILD_FLASH.md) 的"常见报错" |
| "拜拜"后 goodbye 没说完就断连 | 服务端 `speakingGoodbye` 屏蔽（[docs/AF_ECHO_FIX.md](docs/AF_ECHO_FIX.md) 6.1.5 末节）|
| 讨论停不下来 / 停了又自己聊 / 讨论叫不起来 | [docs/PEER_DISCUSSION.md](docs/PEER_DISCUSSION.md) 第 4、5 节 |

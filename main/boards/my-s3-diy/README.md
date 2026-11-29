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
| 18 | 舵机 PWM | 第四步启用 |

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
```

`DUAL_MIC_DISTANCE_MM` 要改成两只麦实际中心间距。底层 I2S 仍按立体声读取两只 INMP441，
但上层 ASR 保持已验证可靠的**单声道**路径；立体声数据只在 codec 内部供 DOA 使用。

DOA 只在 AFE 的 VAD 判定“有人说话”时计算和打印。静音、风扇、音乐等非语音状态不会刷角度日志；
同时要求左右声道都有足够电平、电平比不超过 `2.5` 倍，并连续多次有效才更新角度。

输出角度给后续舵机前会经过目标锁定：

- 取最近 7 次有效角度的中位数，去掉单帧异常值；
- 小于 `5°` 的变化不更新；
- 最大跟随速度 `20°/s`；
- 无效期间保持上一次目标，不回中、不追噪声。

日志中的 `DOA angle` 是**锁定后的目标角度**，`raw` 是当前帧瞬时值：

```text
DualMicAudio: DOA worker ready: rate=16000 dist=130mm max_lag=8
DualMicAudio: DOA angle=12.3 deg raw=18.9 delay=0.55 conf=0.71 ratio=1.4 dist=130mm (+right)
DualMicAudio: DOA suppressed hold=12.3 conf=0.08 rms=18133/1 ratio=18133.0 dist=130mm
```

`+` 表示声源在右侧，`-` 表示左侧；当前固件正数不显示 `+`，所以 `12.3` 就是 `+12.3°`。
`conf` 太低、某一路接近静音、或左右电平差太大时，会打印 `DOA suppressed` 并保持上次目标。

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
- 双麦方位角（DOA）已实现并打印日志，但还没有接入眼睛或舵机；
  `DualEyeDisplay::SetGazeAngle(float)` 和 `SERVO_PWM_PIN` 仍作为下一步接口保留。

## 调试

- 屏幕全黑：先量 VCC 是否为 3.3V、GND 是否共地，再看 RST 是否在开机时被拉低过一次，
  最后确认 DC / CS / SCL / SDA 没有接反。
- 颜色反了：`my_s3_diy_board.cc` 里 `esp_lcd_panel_invert_color(panel, true)` 改成 `false`。
- 左右眼装反：把两块屏的 CS 线对调，或交换 `CreateEyePanel` 的两个调用顺序。
- 眼睛上下颠倒：`esp_lcd_panel_mirror(panel, false, true)`。

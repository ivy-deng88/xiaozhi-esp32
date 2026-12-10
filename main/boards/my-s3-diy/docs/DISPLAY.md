# 显示：OLED + 双圆屏眼睛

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

## 眼睛状态动效

| 触发源 | 眼睛表现 |
| :--- | :--- |
| 本地四态（待机/聆听/思考/说话） | 只做轻微基础姿态和正常眨眼，不再大幅扫视/转圈/点头 |
| 服务端 `llm.emotion` | 映射到五种视觉状态，优先级高于基础姿态，持续约 2–4 秒后淡出 |
| MCP `self.eye.set_emotion` | 手动/显式触发同一套表情，可指定持续时间 |

> 固件没有独立的“思考中”设备状态，所以 `SetChatMessage("user", ...)`
> （服务端识别出用户这句话）时仍会进入本地思考基础姿态，但视觉上已经弱化。
> 串口日志 `Eye mode -> ...` 看本地状态，`Eye expression -> ...` 看表情事件。

眼睛的皮肤、状态动效、眨眼参数和 7 套参考纹理的详细说明见
[../EYE_SYSTEM.md](../EYE_SYSTEM.md)。

## 单眼调试（可选）

当前正式固件已经启用双眼。若需要单独排查某一块屏，可临时把
`EYE_RIGHT_ENABLED` 改成 `0`，只初始化左眼（当前布局 CS=GPIO17）。
单眼阶段只接下面 7 根线，右眼的 CS 先不接。圆屏排针按实物从左到右是
`RST / CS / DC / SDA / SCL / GND / VCC`（`SDA` 是 SPI 数据，`SCL` 是 SPI 时钟）：

| 圆屏引脚 | 接到 |
| :--- | :--- |
| VCC | 3.3V 红轨 |
| GND | GND 蓝轨 |
| SCL / CLK | GPIO21（右，J3-18） |
| SDA / MOSI | GPIO47（右，J3-17） |
| RES / RST | GPIO8（左，J1-12） |
| DC | GPIO38（右，J3-10） |
| CS | GPIO17（左，J1-11） |

左眼点亮、颜色和方向确认无误后，再把第二块屏接上：VCC/GND/SCL/SDA/RES/DC
全部并联，只有 CS 接 **GPIO40（右，J3-8）**，然后把 `EYE_RIGHT_ENABLED` 改成 `1`
重新编译。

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

## 显示排错

- 屏幕全黑：先量 VCC 是否为 3.3V、GND 是否共地，再看 RST 是否在开机时被拉低过一次，
  最后确认 DC / CS / SCL / SDA 没有接反。
- 颜色反了：`my_s3_diy_board.cc` 里 `esp_lcd_panel_invert_color(panel, true)` 改成 `false`。
- 左右眼装反：把两块屏的 CS 线对调，或交换 `CreateEyePanel` 的两个调用顺序。
- 眼睛上下颠倒：`esp_lcd_panel_mirror(panel, false, true)`。
- 画面停在最后一帧并报 `Failed to allocate priv TX buffer`：内部 RAM 不够，
  确认眼睛帧缓冲走的是 PSRAM 且 `psram_dma_direct` 已开。

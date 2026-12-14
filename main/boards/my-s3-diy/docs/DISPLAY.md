# 显示：OLED + 双圆屏眼睛

## 显示分工

- **OLED（128×32）**：状态文字、系统消息、通知。默认**不显示** user/assistant
  对话字幕，避免逐字刷新和眼睛抢 CPU；需要调试时把 `config.h` 里的
  `OLED_SHOW_SUBTITLES` 改成 `1`。
- **双圆屏（2×240×240）**：只画眼睛。走 `DualEyeDisplay`，独立渲染任务，
  双眼各算一帧、各推一块屏（内容可不对称）。目标周期 60ms（约 16 fps），
  实际周期受双屏 SPI 传输和调度影响；眼睛任务在 CPU1。
- 眼睛帧缓冲放在 PSRAM，并开启 `psram_dma_direct`：SPI DMA 直接读 PSRAM，
  不再为每一帧申请约 115 KB 的内部 DMA 临时缓冲（音频初始化后内部 RAM 不够，
  否则会出现 `Failed to allocate priv TX buffer`，画面停在最后一帧）。
- 每块圆屏的 SPI `trans_queue_depth` 固定为 `1`，并注册 DMA 完成回调。渲染任务在
  复用帧缓冲前等待对应传输完成，避免异步 DMA 仍读取旧帧时出现残影。当前诊断版本
  默认整帧刷新（`kPartialRefresh=false`），先排除变化行带造成的水平接缝；串口会打印
  `present` 行，包含刷新范围、左右屏传输等待时间、帧间隔和 DMA 超时计数。
- 两者由 `CompositeDisplay` 合成一个 `Display` 交给应用层，核心代码不知道有两块屏。
- `EyeCompositor` 只由双眼渲染任务访问；应用、协议和 MCP 任务通过有界命令队列提交
  情绪/模式/播放冻结/皮肤变更。每帧开始时一次性消费待处理命令，避免表情更新与
  `Tick`/绘制并发读写姿势状态而产生半更新帧。队列满时情绪/皮肤接口会报告失败，
  高频模式和冻结状态更新则保持非阻塞，避免拖住音频与主事件任务。

## 眼睛状态动效

| 触发源 | 眼睛表现 |
| :--- | :--- |
| 本地状态（待机/聆听/说话） | 待机/聆听保持基础姿势并正常眨眼；TTS 说话期间冻结姿势、停止眨眼以降低音频竞争；唤醒连接期间不切思考姿势 |
| 服务端 `llm.emotion` | 映射到 12 种视觉状态，优先级高于基础姿态，持续约 2–4 秒后淡出 |
| MCP `self.eye.set_emotion` | 手动/显式触发同一套表情，可指定持续时间 |

> STT 文本到达时不会触发本地 thinking 姿势或表情；服务端下发 `llm.emotion` 后才显示对应表情。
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

眼睛已按《爆笑虫子》(Larva) 重构：竖长卵形眼球躺在“面盘”里，上眼睑是
兜帽、下眼睑是鼓起的肉囊，虹膜小、瞳孔相对更小。情绪主要靠眼形挤压拉伸、
眼睑兜幅、双眼非对称（单眼眨、斜眼、斗眼）和配件（泪滴/汗滴/腮红/爱心
高光/螺旋虹膜/怒筋）表达，不再靠拟真眼那点虹膜大小变化。双眼现在是
独立渲染的两帧，不再是同一帧复制两份。

视觉状态共 **12 种**：`default` + `喜 / 乐 / 怒 / 哀 / 思考 / 惊 / 困放松 /
爱 / 困惑 / 害羞 / 调皮`。

| 视觉状态 | 触发名 | 表现 |
| :--- | :--- | :--- |
| `default` | `neutral / robot_2` 及未知表情 | 竖卵中性眼，待机/聆听时正常眨眼；视线保持稳定 |
| 喜 | `happy / 喜 / glad / delighted / excited` | 眼球压扁变宽、笑意兜帽、腮红、弹跳 |
| 乐 | `laughing / 乐 / joy / funny / silly / delicious` | ^^ 弧缝强眯眼，果冻抖动 |
| 怒 | `angry / 怒 / mad` | 内侧眼睑下压（倒八字）、瞳孔针尖、对眼瞪视、青筋 |
| 哀 | `sad / 哀 / crying / upset` | 内侧眉毛上挑、外角下垂、视线下外、泪滴下滑 |
| 思考 | `thinking / 思考` | 左上视线、单眼微眯、缓慢环视漂移 |
| 惊 | `surprised / shocked / 惊 / 惊讶` | 眼球拉高、兜帽全掀、瞳孔针尖、冻住不眨眼 |
| 困放松 | `sleepy / relaxed / cool / 困 / 放松` | 半睁下垂、慢眨眼、轻微摇晃 |
| 爱 | `loving / kissy / love / 喜欢 / 爱` | 大虹膜大瞳孔、爱心形高光、腮红、对眼看你 |
| 困惑 | `confused / 困惑 / dizzy / 晕` | 单眼眯单眼睁、螺旋虹膜旋转、汗滴、视线乱 wander |
| 害羞 | `embarrassed / shy / 害羞 / 尴尬` | 视线躲闪下垂、重腮红、汗滴 |
| 调皮 | `winking / wink / playful / confident / 调皮` | 左眼 wink 闭合、右眼睁大、弹跳 |

`intensity`：表情强度（姿势从基础位向完整表情位插值的比例，0 = 不变，
100 = 全力演出）。两个入口：MCP `self.eye.set_emotion` 的 `intensity`
参数（0–100），以及服务端 `llm` 消息的可选字段 `emotion_intensity`
（Go 服务端从回复开头的 `[[emo:<情绪>:<强度>]]` 标记解析，标记本身不朗读、
不进聊天历史）。两处都不给时用每种表情的内置默认值（0.85–1.0）。

服务端 `llm.emotion` 直接决定实际表情。
表情按各自曲线淡入（惊/怒约 85–110 ms 弹出带过冲，哀/困约 420–450 ms
缓缓沉下）、默认持续 1.6–4 秒、淡出约 400 ms，然后回到当前本地基础姿态；
表情之间直接切换时从当前姿势交叉淡化，不经中性位。

手动调试：

```
self.eye.set_emotion  {"emotion": "乐", "duration_ms": 3000, "intensity": 100}
```

串口会先打印服务端/MCP 原始表情，再打印映射后的视觉状态：

```text
Application: LLM emotion: happy
EyeCompositor: Eye expression -> happy(喜) (3000 ms)
```

## 显示排错

诊断版开机应出现 `refresh=full dma_wait=on`。情绪/模式命令之后最多记录 4 次
实际刷新（连续命令会重新计数）；超过 250 ms 的慢帧和传输错误也会记录：

- `present #N ok=1`：这一帧两屏传输完成；`ok=0` 时检查附近的 `draw failed`
  或 `DMA timeout`。超时后保持源缓冲，收到完成通知前不继续渲染。
- `render`：两眼像素计算耗时；`tx+wait=L/R`：各屏从提交到收到 DMA 完成通知的
  任务侧耗时，包含任务调度等待，不是面板扫描时间。
- `rows=[0,240)/[0,240)`：两屏均整帧覆盖。若图像静止后仍留横条，说明需要继续
  排查像素内容、SPI 信号或面板，而不能只按动画帧率解释。
- `gap`：距离上次成功刷新完成的时间，静态跳帧时变大是正常现象。
- `blink trace`：眨眼时暂存每一帧的实际 tick 间隔、光栅耗时、SPI 提交耗时、DMA 等待、总耗时和开合度；整次眨眼完成后才输出，减少日志本身对动画节拍的干扰。`tick_gap` 大说明渲染任务被调度延迟，`rasterL` 大说明绘制计算慢，`wait` 大则主要耗在 SPI/DMA。
- `cache=1` 表示中性待机/聆听眨眼帧来自 PSRAM 预绘缓存，`cache=0` 表示走实时光栅绘制。`level=N/M` 是实际命中的缓存档位；缓存优先用 17 档，PSRAM 不足时回退到 9 档。缓存仅在姿势稳定时逐帧建立；若日志没有 `blink cache ready`，检查 PSRAM 余量或观察模式/表情是否仍在变化。当前单次眨眼采用 60/70/110ms 的闭合/保持/睁开曲线，随任务帧节拍约呈现 4–5 帧。
- 汇总行的 `per-loop` 耗时仍除以全部 120 次循环（含静态跳过），不是每次实际
  渲染的平均耗时；单帧瓶颈应看 `present` 行。

7 针模块没有接出 TE 扫描同步脚；DMA 完成不保证屏幕无撕裂。整帧刷新是当前排查
残影的对照方案，需同时观察切换过程中瞬时横线和静止后持续横线的区别。

- 屏幕全黑：先量 VCC 是否为 3.3V、GND 是否共地，再看 RST 是否在开机时被拉低过一次，
  最后确认 DC / CS / SCL / SDA 没有接反。
- 颜色反了：`my_s3_diy_board.cc` 里 `esp_lcd_panel_invert_color(panel, true)` 改成 `false`。
- 左右眼装反：把两块屏的 CS 线对调，或交换 `CreateEyePanel` 的两个调用顺序。
- 眼睛上下颠倒：`esp_lcd_panel_mirror(panel, false, true)`。
- 画面停在最后一帧并报 `Failed to allocate priv TX buffer`：内部 RAM 不够，
  确认眼睛帧缓冲走的是 PSRAM 且 `psram_dma_direct` 已开。

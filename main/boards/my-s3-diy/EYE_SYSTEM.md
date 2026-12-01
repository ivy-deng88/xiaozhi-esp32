# 眼睛系统说明（my-s3-diy）

> 适用板级：`main/boards/my-s3-diy/`  
> 文档版本：v1.2（2026-11-27，新增思考/惊/困放松，共八种视觉状态）  
> 接线、编译、烧录看 [README.md](README.md)；本文只讲眼睛。

---

## 1. 一句话概括

两块 GC9A01 圆屏显示同一张程序绘制的眼睛；OLED 只显示状态文字。
眼睛的形状、视线、眨眼和表情由 `EyeCompositor` 计算，颜色由 `EyeStyle` 决定。

当前固件内置 **3 套程序化配色皮肤**；参考项目 RoPet 里的 **7 套纹理皮肤**
尚未移植，原因和移植成本见 §5。

> 当前 `config.h` 已切到右侧排针双眼接法：
> `EYE_USE_RIGHT_HEADER = 1`、`EYE_RIGHT_ENABLED = 1`。
> 如需单眼排查，把 `EYE_RIGHT_ENABLED` 设为 `0`；具体引脚以
> `config.h` 和 README 为准。

---

## 2. 代码地图

| 文件 | 作用 |
| :--- | :--- |
| `my_s3_diy_board.cc` | 初始化 SPI、OLED、圆屏、皮肤和 MCP 工具 |
| `composite_display.cc/.h` | 一个 `Display` 同时管理 OLED 和双眼；把状态映射成眼睛模式 |
| `dual_eye_display.cc/.h` | 眼睛渲染任务、双帧缓冲、把同一帧推给两块屏 |
| `eye_compositor.cc/.h` | 纯数学绘制：巩膜、虹膜、瞳孔、高光、眼睑、眨眼、状态动效 |
| `eye_style.cc/.h` | 皮肤调色板（当前 3 套） |
| `config.h` | 引脚、`EYE_RIGHT_ENABLED`、`EYE_DEFAULT_STYLE`、`OLED_SHOW_SUBTITLES` |

数据流：

```text
Application
  └─ SetStatus() / SetEmotion() / SetChatMessage()
       └─ CompositeDisplay
            ├─ OledDisplay        状态文字
            └─ DualEyeDisplay     眼睛
                 └─ EyeCompositor 计算一帧 240×240
                      ├─ GC9A01 左眼（CS=13，正式布局）
                      └─ GC9A01 右眼（CS=14，正式布局）
```

---

## 3. 一只眼睛由什么组成

| 名称 | 代码字段 | 说明 |
| :--- | :--- | :--- |
| 巩膜 | `sclera` / `sclera_edge` | 眼白，边缘会稍微压暗 |
| 虹膜 | `iris` / `iris_inner` / `iris_ring` | 眼珠的有色部分，内圈更亮，外圈有深色环 |
| 瞳孔 | `pupil` | 虹膜中央的黑色圆 |
| 高光 | `highlight` | 左上角的小白点，让眼睛有神 |
| 眼睑 | `eyelid` | 眨眼时盖住眼睛的颜色 |
| 背景 | `background` | 圆形眼白以外的区域，通常是黑色 |

这些元素都是**程序画出来的圆和渐变**，不加载图片。

---

## 4. 当前固件的 3 套皮肤

### 4.1 颜色对照

| 颜色槽 | `default`（蓝瞳） | `dark`（红瞳） | `cute`（粉瞳） |
| :--- | :--- | :--- | :--- |
| 背景 `background` | 黑 `#000000` | 黑 `#000000` | 黑 `#000000` |
| 眼白 `sclera` | 亮白 `#F6F6FA` | 近黑 `#18181C` | 白偏粉 `#FAF8FA` |
| 眼白边缘 `sclera_edge` | 灰 `#C4C8D4` | 深灰 `#0A0A0C` | 灰粉 `#D6CAD6` |
| 虹膜外圈 `iris` | 深蓝 `#2460BE` | 红 `#C6201C` | 粉 `#D64A96` |
| 虹膜内圈 `iris_inner` | 亮蓝 `#60ACE8` | 橙红 `#F06034` | 浅粉 `#F89ECE` |
| 虹膜环 `iris_ring` | 深蓝黑 `#0E2252` | 暗红 `#480606` | 紫红 `#601840` |
| 瞳孔 `pupil` | 近黑 `#06080E` | 黑 `#040000` | 近黑 `#0E060C` |
| 高光 `highlight` | 纯白 `#FFFFFF` | 暖白 `#FFDCC8` | 冷白 `#FFFAFF` |
| 眼睑 `eyelid` | 黑 `#1C161A` | 黑 `#0C0C0E` | 黑紫 `#1E141C` |

> 代码里用 RGB565；上表写的是源码输入的 8 位颜色，实际显示会按 RGB565 量化。

### 4.2 不同点到底是什么

**只有 9 个颜色槽不同。**

以下内容三套皮肤完全共用：

- 眼睛大小、虹膜/瞳孔比例；
- 高光位置和大小；
- 5 种视觉表情（default + 喜/怒/哀/乐）与旧表情名兼容映射；
- 四种弱化后的本地状态动效（待机/聆听/思考/说话）；
- 眨眼曲线和眼睑形状。

所以它们是“同一只眼睛换配色”，不是换眼型或换纹理。

### 4.3 代码位置

- 皮肤定义：`eye_style.cc:11`（`kDefault`）、`:25`（`kDark`）、`:39`（`kCute`）
- 皮肤列表：`eye_style.cc:52` 的 `kStyles[]`
- 颜色字段：`eye_style.h:12`

---

## 5. 参考项目的 7 套皮肤

RoPet 的 `Application::eye_style()`（`main/application.cc:1818`）确实有 7 套，
但它们是 **虹膜纹理 + 眼白纹理** 的组合，不是纯换色：

| # | 虹膜 | 眼白 | 风格 |
| :--- | :--- | :--- | :--- |
| 1 | `iris_default` | `sclera_default` | 默认蓝瞳 |
| 2 | `iris_style_blood` | `sclera_style_white` | 血红瞳 |
| 3 | `iris_style_cospa1` | `sclera_style_cute_girl` | 二次元可爱风 |
| 4 | `iris_style_spikes` | `sclera_style_white` | 放射/尖刺纹 |
| 5 | `iris_style_ribbon` | `sclera_style_ocean_girl` | 缎带纹 + 海洋风眼白 |
| 6 | `iris_style_black_star` | `sclera_style_zhuozhu` | 黑星纹 |
| 7 | `iris_style_straw` | `sclera_style_lufei` | 草帽/麦穗纹 |

纹理数据在 `RoPet_ESPS3_AI_EYE/main/eye_data/240_240/`：

- 虹膜是 **471×75 的极坐标展开图**，每套约 69 KB；
- 眼白是 **375×375 的位图**，每套约 275 KB；
- 7 套虹膜约 0.49 MB；
- 6 张不同的眼白约 1.69 MB；
- 全部搬过来约 2.2 MB，而当前固件应用分区只剩约 1.58 MB，**放不下 7 套完整纹理**。

可行方案：

1. **只移植 7 个虹膜纹理**（约 0.49 MB），眼白继续用程序绘制；
2. 挑 2–3 套完整纹理移植；
3. 继续做程序化皮肤，只增加新的配色（几乎不占空间）。

> `eye_data/240_240/` 里还有一个未参与 switch 的 `big_blue.h`，不算在这 7 套里。

---

## 6. 怎么切换皮肤

### 6.1 运行时切换（不用重新烧录）

通过 MCP 工具：

```text
self.eye.set_style  {"style": "dark"}
```

可选值：`default`、`dark`、`cute`。  
选择会写入 NVS（命名空间 `eye`，键 `style`），下次开机保持。

也可以直接对小智说“把眼睛换成红色/粉色”，由模型调用这个工具。

### 6.2 改开机默认皮肤

修改 `config.h`：

```c
#define EYE_DEFAULT_STYLE "cute"
```

重新编译。已经存过 NVS 的板子仍以 NVS 为准，用 MCP 工具切回来即可。

### 6.3 新增一套程序化配色

1. 在 `eye_style.cc` 里复制一个 `EyeStyle` 结构体；
2. 填 9 个 RGB565 颜色；
3. 把指针加进 `kStyles[]`；
4. 重新编译。

渲染器不用改。

---

## 7. 状态动效

### 7.1 设备状态 → 眼睛模式

映射代码在 `composite_display.cc` 的 `SetStatus()`：

| OLED 状态文字（`Lang::Strings`） | 眼睛模式 |
| :--- | :--- |
| `STANDBY`（待命） | `kIdle` |
| `LISTENING`（聆听中...） | `kListening` |
| `SPEAKING`（说话中...） | `kSpeaking` |
| `CONNECTING` / `ACTIVATION` / `CHECKING_NEW_VERSION` / `LOADING_PROTOCOL` / `REGISTERING_NETWORK` / `DETECTING_MODULE` | `kThinking` |

补充规则：

- 固件没有独立的“思考中”设备状态，所以识别到用户这句话时
  （`SetChatMessage("user", ...)`，也就是服务端返回 STT 文本）先切到 `kThinking`；
- TTS 开始后进入 `kSpeaking`；
- TTS 结束后自动模式回到 `kListening`，手动模式回到 `kIdle`；
- 服务端 `SetEmotion("thinking")` 也会切到 `kThinking`。

### 7.2 四种模式的具体动作

参数在 `eye_compositor.cc` 的 `ApplyModePose()` 和 `Tick()`。
屏幕上的实际位移 = 归一化偏移 × 0.34 × 半径（240 屏半径约 119 px）。

| 模式 | 基础视线 | 叠加动画 | 实际幅度（约） |
| :--- | :--- | :--- | :--- |
| `kIdle` 待机 | 正中 `(0, 0)` | 横向 `0.06·sin(0.50t)`，纵向 `0.04·sin(0.35t+1.2)` | 横 ±2 px，纵 ±2 px |
| `kListening` 聆听 | 正中 `(0, 0)` | 横向 `0.08·sin(1.10t)`，纵向 `0.02·sin(1.80t)` | 横 ±3 px，纵 ±1 px |
| `kThinking` 思考 | 正中 `(0, 0)` | `0.06·sin(1.30t)` / `0.05·cos(1.30t)` | ±2 px 小圈 |
| `kSpeaking` 说话 | 正中 `(0, 0)` | 横向 `0.03·sin(2.00t)`，纵向 `0.08·sin(6.00t)` | 横 ±1 px，纵 ±3 px |

效果总结：

- 本地四态只提供**很轻的基础姿态**，不再大幅扫视 / 转左上 / 点头；
- 服务端 `llm.emotion` 或 MCP 表情事件优先级更高，会覆盖基础姿态约 2–4 秒；
- 表情淡出后才回到最新的本地基础姿态。

### 7.3 一次对话的动效时间线

```text
待机（轻微漂移）
  → 说“你好小智”
  → 聆听（轻微漂移）
  → 说完一句，服务端返回 STT
  → 本地思考基础姿态（不再左上打转）
  → 服务端 llm.emotion / MCP 触发表情
  → 喜/怒/哀/乐 覆盖约 2–4 秒
  → 表情淡出，回到聆听/说话/待机的基础姿态
```

串口日志会打印：

```text
EyeCompositor: Eye mode -> idle
EyeCompositor: Eye mode -> listening
EyeCompositor: Eye mode -> thinking
EyeCompositor: Eye mode -> speaking
```

### 7.4 服务端表情和状态动效的关系

- `neutral`、`robot_2`：不覆盖当前状态姿态，只重新应用当前模式的姿势；
- `thinking`：切到 `kThinking`，并使用思考姿态（不使用表情表里的坐标）；
- 其它表情（`happy`、`sad`、`angry` 等）：临时修改基础视线和虹膜大小，
  状态动画仍会叠加在上面。下一个状态切换时会恢复该状态的姿态。

---

## 8. 眨眼

### 8.1 时间曲线

当前一次眨眼总时长 **240 ms**：

| 阶段 | 时长 | 动作 |
| :--- | :--- | :--- |
| 闭合 | 60 ms | 眼睑快速合上 |
| 保持 | 70 ms | 完全闭合，保证 16 fps 下至少有一帧闭眼 |
| 睁开 | 110 ms | 稍慢睁开 |

原来的 140–200 ms 眨眼在 16 fps 下只有 2–3 帧，经常跳过完全闭合的瞬间，
看起来像“抽一下”。现在改成上面的三段式，闭眼更明确。

### 8.2 眼睑形状

- 上下眼睑同时向中间合拢，合拢线在中心偏下（`kMeetY = 0.40`）；
- 眼睑边缘是弧形的，闭合过程中弧线逐渐变平，最后完全合上，不留缝；
- 闭合线附近有一条浅灰色眼睑褶，闭眼时不会变成一块纯黑圆盘；
- 眼睑褶在 `Render()` 里用 `eyelid` 和 `sclera_edge` 混合得到；
- 表情通过 `lid_curve` 改变上眼睑弧度：正值形成笑眼/闭眼弯弧，负值形成怒视压眉。

### 8.3 眨眼间隔

| 模式 | 间隔 |
| :--- | :--- |
| 待机 | 2.5–6.0 s |
| 聆听 | 3.0–6.5 s |
| 思考 | 2.0–4.5 s |
| 说话 | 1.4–2.8 s |

`乐` 表情期间 `blink` 关闭，眼睛保持 `^^` 弯弧；其他表情仍按上表随机眨眼。

---

## 9. 八种视觉表情

视觉状态在 `eye_compositor.cc` 顶部的 `kExpressionPoses[]`，不再是一张 21 项坐标表。

| 视觉状态 | 触发名 | 表现 |
| :--- | :--- | :--- |
| `default` | `neutral / robot_2` 及未知表情 | 居中、正常眨眼 |
| 喜 | `happy / 喜 / glad / delighted` | 半睁笑眼，瞳孔略放大 |
| 怒 | `angry / 怒 / mad` | 上眼睑压低、瞳孔缩小、短促前视 |
| 哀 | `sad / 哀 / crying / upset` | 左下视线、下眼睑上抬，下眼睑湿润泪痕 + 外侧泪滴下滑 |
| 乐 | `laughing / 乐 / joy / funny / silly / delicious` | 强眯眼，保留一条虹膜/瞳孔可见的缝 |
| 思考 | `thinking / 思考` | 左上视线、瞳孔略缩、缓慢小圈漂移 |
| 惊 | `surprised / shocked / 惊 / 惊讶` | 睁大眼睛、瞳孔缩小、短暂定住 |
| 困放松 | `sleepy / relaxed / cool / 困 / 放松` | 半睁、慢眨眼、轻微下垂 |

旧 RoPet 21 项表情名全部保留为输入别名，但只映射到这 8 种状态，不再各自独立渲染。
其中 `loving / kissy / embarrassed / confident` 等“行为/态度类”表情走 `default`，
避免普通积极闲聊一直显示“喜”。
用户语句到达时本地会立即触发“思考”，服务端后续 `llm.emotion` 会覆盖它。
`neutral` 和 `robot_2` 会淡出当前表情，回到当前本地基础姿态。
表情淡入约 200 ms，默认持续 1.2–3.5 秒，淡出约 350 ms。

服务端原始 emotion 会在 monitor 打印：

```text
Application: LLM emotion: happy
EyeCompositor: Eye expression -> happy(喜) (3000 ms)
```

前者是服务端返回值，后者是固件映射后的视觉状态。

---

## 10. 性能和内存

| 项目 | 当前做法 |
| :--- | :--- |
| 渲染任务 | Core 1，优先级 1，和 LVGL 分时 |
| 帧周期 | 60 ms（约 16 fps） |
| 单屏 SPI | 40 MHz，一帧约 23 ms |
| 双屏 | 同一帧依次推两块屏，约 46 ms |
| 帧缓冲 | 2 × 115,200 字节，放在 PSRAM，64 字节对齐 |
| SPI DMA | `psram_dma_direct = 1`，直接读 PSRAM，不申请 115 KB 内部临时缓冲 |
| OLED | 默认不显示对话字幕，只显示状态/系统消息/通知 |

如果出现 `Failed to allocate priv TX buffer`，说明 SPI 又在申请内部 DMA 缓冲，
检查 `my_s3_diy_board.cc` 里的 `psram_dma_direct` 是否被改掉。

如果出现 `task_wdt` 且当前任务是 `eye_render`，说明渲染任务没有让出 CPU，
检查 `dual_eye_display.cc` 的 `RenderLoop()` 是否仍然每帧 `vTaskDelay()`。

---

## 11. 调试与验收

### 11.1 正常表现

1. 上电后眼睛居中缓慢漂移，偶尔眨眼；
2. 说“你好小智”，OLED 显示“聆听中...”，眼睛只有很轻微的左右漂移；
3. 说完一句，进入本地思考基础姿态，不再大幅转左上角；
4. 服务端 `llm.emotion` 到达后，短暂呈现喜/怒/哀/乐之一；
5. 表情持续约 2–4 秒后淡出，回到当前本地基础姿态；
6. 串口出现 `Eye mode -> ...` 和 `Eye expression -> ...` 两类日志。

### 11.2 常见问题

| 现象 | 先检查 |
| :--- | :--- |
| 屏幕全黑 | VCC 3.3V、GND 共地、RST 开机时是否被拉低、DC/CS/SCL/SDA 是否接反 |
| 颜色反了 | `my_s3_diy_board.cc` 的 `esp_lcd_panel_invert_color(panel, true)` |
| 眼睛上下颠倒 | `esp_lcd_panel_mirror(panel, false, true)` |
| 眼睛停在最后一帧 | 是否有 `Failed to allocate priv TX buffer`，检查 `psram_dma_direct` |
| 眼睛卡顿/看门狗 | 渲染任务是否在 CPU1、是否每帧让出 1 tick |
| 状态文字变了但眼睛不变 | 看 `Eye mode ->` 日志；确认 `CompositeDisplay::SetStatus()` 的字符串映射 |

---

## 12. 后续计划

- 当前两只眼睛都已按正式布局启用（`EYE_RIGHT_ENABLED = 1`）；
- **瞳孔故意不跟随 DOA**：面对面场景要求视线保持正视，眼睛跟着方位角瞟会像
  斜眼看人。`DualEyeDisplay::SetGazeAngle()` 与 `EyeCompositor::SetGazeAngle()`
  保持可用但无人调用，想改回"转眼珠"只需在板级建一个常驻任务周期性调用它；
- DOA 方位角驱动**舵机**（`SERVO_PWM_PIN = GPIO39`，右侧排针，`SERVO_ENABLED = 1`），
  1:1 跟随，实现与标定步骤见 `README.md` 的舵机一节；
- 如需进一步调表情，只调 `eye_compositor.cc` 里 8 组 `ExpressionPose` 即可；
- 按需移植 RoPet 的纹理皮肤（建议先只移植虹膜纹理）。

---

## 13. 变更记录

| 版本 | 日期 | 内容 |
| :--- | :--- | :--- |
| v1.2 | 2026-11-27 | 新增思考、惊、困/放松三种视觉状态；用户 STT 本地触发思考；泪滴改为下滑淡出动画 |
| v1.1 | 2026-11-26 | 表情收敛为 `default + 喜/怒/哀/乐`；旧 21 项表情名改为兼容别名；本地四态动效弱化；新增 `self.eye.set_emotion` |
| v1.0 | 2026-11-26 | 初版：3 套配色、7 套参考纹理、四种状态动效、眨眼参数、21 种表情 |

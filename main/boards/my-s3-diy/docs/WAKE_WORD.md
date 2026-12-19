# 唤醒词配置（双机同室）

两块板（小明/小丽）在同一声场使用时，必须设**不同的唤醒词**，否则一句
唤醒词会被两台同时检测到、互相抢答。2026-12-14 的实测曾出现：小丽先抢到
对话后，小明也因听到同一唤醒词进入监听并与服务端发生会话冲突（服务端在
为它重启 ASR 时写阿里云 FunASR 连接 `broken pipe`，直接关闭了整条会话），
重连回来时发起句已过去，无法参与讨论。

## 当前分配

| 设备 | 板子 | 唤醒模型 | 唤醒词 | 触发讨论的说法 |
|---|---|---|---|---|
| 小红 | 旧板（FTDI，`/dev/ttyUSB0`） | Multinet `mn7_cn` 自定义 | 「你好小红」 | 喊「你好小红」唤醒它，再说"小黄，我们讨论一下…" |
| 小黄 | 新板（沁恒 `1a86:55d3`，`/dev/ttyACM0`） | Multinet `mn7_cn` 自定义 | 「你好小黄」 | 喊「你好小黄」唤醒它，再说"小红，我们讨论一下…" |

esp-sr 预置 WakeNet 模型目录里没有"小黄/小红"对应的词，两台都改用
Multinet 拼音自定义短语（`ni hao xiao huang` / `ni hao xiao hong`，
显示文本「你好小黄」/「你好小红」），短语与昵称一致且互不冲突；
不再使用 wn9「小明同学」。唤醒哪台，就由哪台发起讨论；另一台
因唤醒短语不匹配保持待机，只在服务端点名发言时才出声。

## 构建与刷机

`scripts/build.py` 用 `--wake-word <model>` 选型，本板脚本的 `flash.sh`
通过环境变量 `WAKE_WORD` 传入：

```bash
# 查看全部可选模型（名称与中文短语）
python3 scripts/build.py --list-wake-words

# 小红：完整构建 Multinet 自定义「你好小红」并刷机（先退出该板 monitor）
WAKE_WORD=custom CUSTOM_WAKE_WORD="ni hao xiao hong" CUSTOM_WAKE_WORD_DISPLAY="你好小红" bash main/boards/my-s3-diy/flash.sh /dev/ttyUSB0

# 小黄：完整构建 Multinet 自定义「你好小黄」并刷机
# （可选覆盖 CUSTOM_WAKE_WORD / CUSTOM_WAKE_WORD_DISPLAY / CUSTOM_WAKE_WORD_THRESHOLD）
WAKE_WORD=custom bash main/boards/my-s3-diy/flash.sh /dev/ttyACM0
```

注意事项：

- **不能与 `SKIP_BUILD=1` 组合**：唤醒模型是编译期选进固件的
  （sdkconfig + srmodels 打包），`SKIP_BUILD=1` 只刷 `build/` 里现有的
  二进制，`WAKE_WORD` 会被忽略（脚本现在会打印警告）。`SKIP_BUILD=1`
  只适合"刚构建完同一版本、马上重刷"的情形。
- `build/` 只有一份，两台板要按上面顺序一台一台构建+刷机，后构建的会
  覆盖 `build/` 产物，但已刷入另一块板的固件不受影响。
- 判断板上跑的是哪个构建看启动日志的 `ELF file SHA256` 前缀，
  不要看 `Compile time`：增量构建会复用旧的 `esp_app_desc.c.obj`，
  编译时间可能停留在首次构建时间（`flash.sh` 完整构建路径会删除该对象，
  `SKIP_BUILD=1` 路径不会）。

刷完的验证清单：

1. 喊「你好小红」→ 只有小红唤醒；喊「你好小黄」→ 只有小黄唤醒。
2. 被唤醒的设备进入聆听后说讨论触发句（两个昵称 + 触发词 + 主题），
   讨论应正常启动、两台交替发言（见服务端 `docs/v_0_0_1/discussion.md`）。
3. 欢迎语回复：固件唤醒后会把实际短语作为 listen detect 发给服务端，服务端
   仅当短语在配置 `wakeup_words` 列表内（且 `enable_greeting` 开启）时才播欢迎语。
   服务端 `config/config.yaml` 的 `wakeup_words` 需包含每台设备实际使用的短语
   （当前含"小智/小知/你好小智/你好小红/你好小黄"），改后重启主服务生效；不在列表内时
   设备仍会正常进入聆听，只是没有欢迎语回复。欢迎语文本本身来自服务端全局的
   `greeting_list` 配置（随机抽一条），如需改文案编辑该列表后重启。
   欢迎语支持按设备定制：条目可写 `{name}` 占位符，
   服务端 `HandleWelcome` 会用设备昵称（manager 设备配置下发的
   `device_nickname`，即控制台里设备的昵称）替换，取不到昵称时回退"小智"；
   当前 `config.yaml` 的三条欢迎语均为 `{name}` 模板，故小红/小黄会分别
   自报"我是小红""我是小黄"。该能力需主服务与 manager 同时更新到包含
   此逻辑的版本并重启。

## WakeNet9 预置模型全表（esp-sr 当前版本，共 64 个）

来源：`python3 scripts/build.py --list-wake-words`（模型名、短语与支持芯片）。
`wn9s_` 为轻量版（WakeNet9s）、`wn9l_` 为大模型版（WakeNet9L）、`wn9_` 为标准版；
同一短语可能有多代命名。本板（ESP32-S3 + AFE 唤醒）构建时用标准 `wn9_` 模型，
`--wake-word` 接受上表任意模型全名，或别名 `nihaoxiaozhi`、`hiesp`、`disabled`。

| 模型 | 唤醒短语 | 支持芯片 |
|---|---|---|
| `wn9s_hilexin` | Hi,乐鑫 | esp32,esp32c3,esp32c5,esp32c6,esp32s3,esp32p4,esp32s31 |
| `wn9s_hiesp` | Hi,ESP | esp32,esp32c3,esp32c5,esp32c6,esp32s3,esp32p4,esp32s31 |
| `wn9s_nihaoxiaozhi` | 你好小智 | esp32,esp32c3,esp32c5,esp32c6,esp32s3,esp32p4,esp32s31 |
| `wn9s_hijason` | Hi,Jason | esp32,esp32c3,esp32c5,esp32c6,esp32s3,esp32p4,esp32s31 |
| `wn9_hilexin` | Hi,乐鑫 | esp32,esp32s3,esp32p4,esp32s31 |
| `wn9_hiesp` | Hi,ESP | esp32,esp32s3,esp32p4,esp32s31 |
| `wn9l_ja_konnichihaesp_tts3` | こんにちは ESP | esp32,esp32s3,esp32p4,esp32s31 |
| `wn9l_fr_bonjouresp_tts3` | Bonjour ESP | esp32,esp32s3,esp32p4,esp32s31 |
| `wn9_nihaomiaoban_tts2` | 你好喵伴 | esp32,esp32s3,esp32p4,esp32s31 |
| `wn9_xiaoaitongxue` | 小爱同学 | esp32,esp32s3,esp32p4,esp32s31 |
| `wn9l_xiaoaitongxue` | 小爱同学 | esp32,esp32s3,esp32p4,esp32s31 |
| `wn9_nihaoxiaozhi_tts` | 你好小智 | esp32,esp32s3,esp32p4,esp32s31 |
| `wn9l_nihaoxiaozhi_tts3` | 你好小智 | esp32,esp32s3,esp32p4,esp32s31 |
| `wn9_alexa` | Alexa | esp32,esp32s3,esp32p4,esp32s31 |
| `wn9_jarvis_tts` | Jarvis | esp32,esp32s3,esp32p4,esp32s31 |
| `wn9_computer_tts` | computer | esp32,esp32s3,esp32p4,esp32s31 |
| `wn9_heywillow_tts` | Hey,Willow | esp32,esp32s3,esp32p4,esp32s31 |
| `wn9_himfive` | Hi,M Five | esp32,esp32s3,esp32p4,esp32s31 |
| `wn9_sophia_tts` | Sophia | esp32,esp32s3,esp32p4,esp32s31 |
| `wn9_heywanda_tts` | Hey,Wanda | esp32,esp32s3,esp32p4,esp32s31 |
| `wn9_hijolly_tts2` | Hi,Jolly | esp32,esp32s3,esp32p4,esp32s31 |
| `wn9_hifairy_tts2` | Hi,Fairy | esp32,esp32s3,esp32p4,esp32s31 |
| `wn9_heyprinter_tts` | Hey,Printer | esp32,esp32s3,esp32p4,esp32s31 |
| `wn9_mycroft_tts` | Mycroft | esp32,esp32s3,esp32p4,esp32s31 |
| `wn9_hijoy_tts` | Hi,Joy | esp32,esp32s3,esp32p4,esp32s31 |
| `wn9_hijason_tts2` | Hi,Jason | esp32,esp32s3,esp32p4,esp32s31 |
| `wn9_astrolabe_tts` | Astrolabe | esp32,esp32s3,esp32p4,esp32s31 |
| `wn9_heyily_tts2` | Hey,Ily | esp32,esp32s3,esp32p4,esp32s31 |
| `wn9_bluechip_tts2` | Blue Chip | esp32,esp32s3,esp32p4,esp32s31 |
| `wn9_hiandy_tts2` | Hi,Andy | esp32,esp32s3,esp32p4,esp32s31 |
| `wn9_heyivy_tts2` | Hey,Ivy | esp32,esp32s3,esp32p4,esp32s31 |
| `wn9l_histackchan_tts3` | Hi,Stack Chan | esp32,esp32s3,esp32p4,esp32s31 |
| `wn9_heykira_tts3` | Hey,Kira | esp32,esp32s3,esp32p4,esp32s31 |
| `wn9l_heygigi_tts3` | Hey,GiGi | esp32,esp32s3,esp32p4,esp32s31 |
| `wn9_xiaolongxiaolong_tts` | 小龙小龙 | esp32,esp32s3,esp32p4,esp32s31 |
| `wn9_himiaomiao_tts` | Hi,喵喵 | esp32,esp32s3,esp32p4,esp32s31 |
| `wn9_miaomiaotongxue_tts` | 喵喵同学 | esp32,esp32s3,esp32p4,esp32s31 |
| `wn9_nihaoxiaoxin_tts` | 你好小鑫 | esp32,esp32s3,esp32p4,esp32s31 |
| `wn9_xiaomeitongxue_tts` | 小美同学 | esp32,esp32s3,esp32p4,esp32s31 |
| `wn9_hilili_tts` | Hi,Lily/Hi,莉莉 | esp32,esp32s3,esp32p4,esp32s31 |
| `wn9_hitelly_tts` | Hi,Telly/Hi,泰力 | esp32,esp32s3,esp32p4,esp32s31 |
| `wn9_xiaobinxiaobin_tts` | 小滨小滨/小冰小冰 | esp32,esp32s3,esp32p4,esp32s31 |
| `wn9_haixiaowu_tts` | Hi,小巫 | esp32,esp32s3,esp32p4,esp32s31 |
| `wn9_xiaoyaxiaoya_tts2` | 小鸭小鸭 | esp32,esp32s3,esp32p4,esp32s31 |
| `wn9_linaiban_tts2` | 璃奈板 | esp32,esp32s3,esp32p4,esp32s31 |
| `wn9_xiaosurou_tts2` | 小酥肉 | esp32,esp32s3,esp32p4,esp32s31 |
| `wn9_xiaoyutongxue_tts2` | 小宇同学 | esp32,esp32s3,esp32p4,esp32s31 |
| `wn9_xiaomingtongxue_tts2` | 小明同学 | esp32,esp32s3,esp32p4,esp32s31 |
| `wn9_xiaokangtongxue_tts2` | 小康同学 | esp32,esp32s3,esp32p4,esp32s31 |
| `wn9_xiaojianxiaojian_tts2` | 小箭小箭 | esp32,esp32s3,esp32p4,esp32s31 |
| `wn9_xiaotexiaote_tts2` | 小特小特 | esp32,esp32s3,esp32p4,esp32s31 |
| `wn9_nihaoxiaoyi_tts2` | 你好小益 | esp32,esp32s3,esp32p4,esp32s31 |
| `wn9_nihaobaiying_tts2` | 你好百应 | esp32,esp32s3,esp32p4,esp32s31 |
| `wn9_nihaodongdong_tts2` | 你好东东 | esp32,esp32s3,esp32p4,esp32s31 |
| `wn9_hiwalle_tts2` | Hi Wall E or Hi 瓦力 | esp32,esp32s3,esp32p4,esp32s31 |
| `wn9_xiaoluxiaolu_tts2` | 小鹿小鹿 | esp32,esp32s3,esp32p4,esp32s31 |
| `wn9_nihaoxiaoan_tts2` | 你好小安 | esp32,esp32s3,esp32p4,esp32s31 |
| `wn9_ni3hao3xiao3mai4_tts2` | 你好小脉 | esp32,esp32s3,esp32p4,esp32s31 |
| `wn9_ni3hao3xiao3rui4_tts3` | 你好小瑞 | esp32,esp32s3,esp32p4,esp32s31 |
| `wn9_hai1xiao3ou1_tts3` | 嗨小欧 | esp32,esp32s3,esp32p4,esp32s31 |
| `wn9_xiao3jia1xiao3jia1_tts3` | 小珈小珈 | esp32,esp32s3,esp32p4,esp32s31 |
| `wn9_xiao3feng1xiao3feng1_tts3` | 小峰小峰 | esp32,esp32s3,esp32p4,esp32s31 |
| `wn9_hai1xiao3xiang4_tts3` | 嗨小象 | esp32,esp32s3,esp32p4,esp32s31 |
| `wn9l_ni3hao3xing1bao3_tts3` | 你好星宝 | esp32,esp32s3,esp32p4,esp32s31 |

## 自定义唤醒词（目录里没有的词）

WakeNet 预置模型是"一词一模型"的专用检测器，词必须与训练短语一致。
想要目录里没有的词（如直接唤醒"小丽"）有两条路：

### Multinet 自定义唤醒（本项目已支持该机制，不需训练模型包）

固件类型 `USE_CUSTOM_WAKE_WORD`（`main/Kconfig.projbuild`）走 ESP-SR
通用 Multinet 命令词模型（`mn7_cn` 等，`main/audio/wake_words/custom_wake_word.cc`），
唤醒词用拼音字符串在配置里定义：

| 配置 | 说明 | 示例 |
|---|---|---|
| `CONFIG_CUSTOM_WAKE_WORD` | 拼音短语（空格分隔音节） | `"xiao li xiao li"` |
| `CONFIG_CUSTOM_WAKE_WORD_DISPLAY` | 显示名/发给服务端的问候文本 | `"小丽"` |
| `CONFIG_CUSTOM_WAKE_WORD_THRESHOLD` | 阈值(%)，越小越灵敏，默认 20 | `20` |

注意：

- `scripts/build.py` 已支持 custom 通道：`--custom-wake-word "<拼音短语>"` +
  `--custom-wake-word-display "<显示文本>"`（可选 `--custom-wake-word-threshold`），
  与 `--wake-word` 互斥；它会选 `CONFIG_USE_CUSTOM_WAKE_WORD=y` +
  `CONFIG_SR_MN_CN_MULTINET7_QUANT=y`，资源打包脚本据此把 `mn7_cn` 和
  `multinet_model` 命令写进 `index.json`。本板 `flash.sh` 用
  `WAKE_WORD=custom` 触发（短语/显示/阈值可用同名环境变量覆盖）。
  不要在变体 `sdkconfig_append` 里手写 `USE_CUSTOM_WAKE_WORD`，会与构建脚本
  注入的唤醒选项冲突。
- Multinet 是小型命令词识别模型，抗噪和误触发表现不如专用 WakeNet：
  同室另一台说话时，其语音中的音节可能引起误唤醒，阈值必须按现场环境实测调。
- PSRAM 紧张时 `mn7_cn` 建模会因分配失败崩溃重启（`Item psram alloc failed`
  → `dl_layer_liglu_init` StoreProhibited）：双目显示的眨眼缓存默认预留仅
  1MB，custom 构建时 `dual_eye_display.cc` 自动把预留提高到 3MB、缓存降到
  紧凑档（9 级），眨眼动画略粗但不再抢占模型内存。
- 讨论中对端发言期间固件会关闭语音处理和上行、只保留本地唤醒检测，
  被唤醒可接管对话（见 `application.cc` 的 peer 处理路径），所以 Multinet
  误触发主要影响待机状态下听到对方 TTS 的场景。

### WakeNet 在线定制模型（追求专用检测器级鲁棒性时）

乐鑫 ESP-SR 提供在线定制平台：提交目标短语，由平台训练生成专属
WakeNet 模型包，再按 esp-sr 模型方式打包进固件的 srmodels。
流程重（账号、审核、配额、集成），一般只在产品化时才值得。
`CustomWakeWord::Initialize` 在找不到 Multinet 模型时也会打印乐鑫
自定义唤醒词文档的链接（见 `custom_wake_word.cc`）。

## 排障

- **双唤醒/抢答**：两台用了同一唤醒词，或唤醒词发音过于接近。按上表分开设置；
  也可临时只给一台启用唤醒词、另一台靠按键（BOOT）发起。
- **误唤醒**：Multinet 阈值太低或环境噪声大。调高
  `CONFIG_CUSTOM_WAKE_WORD_THRESHOLD`；WakeNet 预置模型本身较少误唤醒，
  先确认没有把两台的短语设得音近。
- **唤不醒**：先确认刷入的二进制 ELF SHA 与目标构建一致（见上，注意
  `SKIP_BUILD=1` 不换唤醒词），再用 `--list-wake-words` 核对短语拼写。
- **唤醒后会话被服务端关闭**：与唤醒词无关时，看服务端日志里 ASR 重启
  路径（FunASR 空闲超时/连接重置）的报错，属于服务端鲁棒性问题。

## 讨论进行时如何停止

双机讨论期间任意一台参与设备被用户接管都会结束整场讨论，三条路径
（服务端实现见服务端仓库 `discussion_manager.go` / `session.go`）：

1. **唤醒没在说话的那台参与设备**（小红用「你好小红」、小黄用「你好小黄」）：
   对端发言期间听众设备只保留本地唤醒检测，唤醒 detect 到达服务端即停
   讨论；不需要再隔着 TTS 把「停止讨论」喊进 ASR。注意：正在发言的那台在
   实时模式下唤醒检测是关着的，对它喊唤醒词不会触发（2026-12-15 实测）。
2. **按对话键打断正在发言的那台**：固件发 abort，服务端据此停讨论。
3. **喊停止词**：停止讨论 / 结束讨论 / 别讨论了等完整词，或被 ASR 听成的
   短片段（停。/停车。/别讨论。/停下/别说了）。只喊一声「停」在旧版本不生效，
   2026-12-15 起短句也判为停止意图。

停止后设备必须回待机：服务端在讨论结束时发 `listen/stop`，固件用粘性
标志 `idle_after_tts_stop_` 记住它，直到当前/通知播放（「讨论已停止」）
结束才进待机，而不是自动重进聆听——旧固件里 listen stop 会被通知轮的
播放覆盖，两台留在聆听里互相把回声当输入继续对话（2026-12-15 实测了两次）。

同一晚还发现另一形态：讨论在某台**生成阶段还没出声**时被停，服务端先发
tts start 又发 tts stop（零音频回合），固件的过早停止保护会吞掉 tts stop
卡在 Speaking，15 秒无音频兜底又把设备扔进聆听。修复：过早停止保护让行
于待机标志、`listen/stop` 直接把非 peer 的 Speaking 拉回待机、无音频兜底
回待机而非聆听（均查 `idle_after_tts_stop_`）。

## 相关文档

- 双机讨论操作手册（刷机顺序、发起、停止、排错）：[PEER_DISCUSSION.md](PEER_DISCUSSION.md)
- 刷机与监控（含双板双窗口监控）：[BUILD_FLASH.md](BUILD_FLASH.md)
- 讨论功能服务端设计：服务端仓库 `docs/v_0_0_1/discussion.md`、
  `docs/v_0_0_1/peer-events.md`

# 编译、烧录与日志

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
./main/boards/my-s3-diy/flash.sh                    # 未指定时自动检测串口（优先 /dev/ttyUSB0，否则唯一的 ttyACM*/ttyUSB*）
./main/boards/my-s3-diy/flash.sh /dev/ttyACM0       # 指定串口（新板沁恒 1a86:55d3 枚举为 ttyACM*，旧板 FTDI 为 ttyUSB*）
SKIP_BUILD=1 ./main/boards/my-s3-diy/flash.sh /dev/ttyACM0  # 跳过编译，只刷现有 build/
WAKE_WORD=wn9_xiaomingtongxue_tts2 ./main/boards/my-s3-diy/flash.sh /dev/ttyUSB0  # 用「小明同学」唤醒词构建+刷机
```

两块板同处一室时，用不同唤醒词避免双唤醒抢答：小明板刷 `WAKE_WORD=wn9_xiaomingtongxue_tts2`（「小明同学」），小丽板用默认「你好小智」。唤醒哪台就由哪台发起讨论。可用模型见 `python3 scripts/build.py --list-wake-words`，详情见 [WAKE_WORD.md](WAKE_WORD.md)；双机讨论的完整操作流程见 [PEER_DISCUSSION.md](PEER_DISCUSSION.md)。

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

`flash.sh` 构建前会自动运行 `patch_managed_components.sh`，对 gitignored 的
`managed_components/` 打三个幂等补丁（依赖更新重生成后会自动重打）：

- `esp-ml307` 的 UDP / TCP 接收任务优先级 1 → 5。接收任务优先级过低时会被
  AFE/Opus 饿死，下行音频成簇迟到，是播放卡顿的已知根因之一，**不要绕过脚本构建**；
- `esp_lvgl_port` 在 I2C 面板 draw 失败时调用 `lv_disp_flush_ready`，避免
  LVGL 任务在锁上永久挂死。

手动用 `scripts/build.py` 构建前请先运行一次该脚本。

只查看 monitor、不编译也不烧录：

```bash
./main/boards/my-s3-diy/monitor.sh                 # 未指定时自动检测串口（同 flash.sh）
./main/boards/my-s3-diy/monitor.sh /dev/ttyACM0    # 指定串口
```

同时插新旧两块板时，用两个命令行窗口分别显式指定串口即可同时监控（各窗口
独立进程，只占用各自的端口，互不影响；等第一个窗口出现监控画面后再开第二个，
避开启动时的构建检查锁）：

```bash
# 窗口1：新板（沁恒 1a86:55d3，通常为 /dev/ttyACM0）
./main/boards/my-s3-diy/monitor.sh /dev/ttyACM0
# 窗口2：旧板（FTDI，通常为 /dev/ttyUSB0）
./main/boards/my-s3-diy/monitor.sh /dev/ttyUSB0
```

重插后编号可能变化时可用 `/dev/serial/by-id/` 下的稳定链接（按芯片序列号区分
新旧板），用 `ls -l /dev/serial/by-id/` 查看。每个窗口按 Ctrl+] 独立退出 monitor。

旧板右侧 FTDI 串口枚举为 `/dev/ttyUSB0`，新板沁恒 `1a86:55d3` 芯片枚举为
`/dev/ttyACM0`（`ls /dev/ttyUSB* /dev/ttyACM*` 或 `/dev/serial/by-id/` 查看）。
也可以直接刷合并镜像：

```bash
esptool --chip esp32s3 -p /dev/ttyACM0 -b 460800 write-flash 0x0 build/merged-binary.bin  # 新板；旧板改 /dev/ttyUSB0
```

## 常见报错

### `CMAKE_TOOLCHAIN_FILE 'toolchain-esp32s3' does not match currently selected IDF_TARGET 'esp32'`

`sdkconfig` 被改成了别的板子（默认会退回 `esp32` + `bread-compact-esp32`）。
确认 `sdkconfig` 里是：

```text
CONFIG_IDF_TARGET="esp32s3"
CONFIG_BOARD_TYPE_MY_S3_DIY=y
```

如果 `build/CMakeCache.txt` 里记的还是旧 target，需要 `idf.py fullclean` 之后重新编译。
`build/sdkconfig.old` 是上一次成功配置留下的备份，可以直接拿来恢复。

### 编译通过但行为不对

先确认 `sdkconfig` 里的板型和 AEC 相关开关没被改掉：

```text
CONFIG_BOARD_TYPE_MY_S3_DIY=y
CONFIG_USE_AUDIO_PROCESSOR=y
CONFIG_USE_DEVICE_AEC=y
CONFIG_USE_LOW_COST_DEVICE_AEC=y
```

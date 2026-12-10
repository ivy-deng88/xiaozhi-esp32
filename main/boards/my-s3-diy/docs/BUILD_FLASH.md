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

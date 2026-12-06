# SD 卡录音（4 通道 48 kHz）

把板子的 4 麦音频直接录到 microSD，10 分钟一段，掉电最多丢一段。
定位（DOA）和灯环照常跑，录音是并行的一路。

## 1. 接线（SDMMC 1-bit）

| SD 卡座 | 接板子 | 说明 |
|---|---|---|
| CLK | GPIO41 | IO2 排针 |
| CMD | GPIO42 | 需 10k 上拉到 3V3（卡座模块一般自带） |
| DAT0 | GPIO40 | IO2 排针 |
| VDD | 3V3 | 卡座带 LDO 的直接接 5V 也稳 |
| GND | GND | 共地 |

- GPIO39~42 是 S3 的 JTAG 脚，占用后没有传统 JTAG；本板用内置 USB Serial/JTAG 下载，不受影响
- 不要用 33~37（8 MB octal PSRAM）、26~32（Flash）、0/3/45/46（strapping）
- 卡座 VDD 就近并 100 µF + 100 nF；走线 < 10 cm，CLK 单独走
- 卡选工业级/高耐久：4ch/48k = 384 KB/s ≈ **33 GB/天**

## 2. 编译

```bash
idf.py -B build-sd -DREC_TO_SD=ON build
idf.py -B build-sd -p /dev/ttyACM0 flash monitor
```

- `REC_TO_SD` 与 `DOA_PCM_STREAM` 互斥（一个是写卡，一个是往 USB 推），CMake 里会直接报错
- 没插卡也能启动：挂载失败只打警告，定位/识别/网页照常，日志里是
  `SD 挂载失败 (...)，录音功能关闭，定位/识别不受影响`

## 3. 输出

```
/sdcard/rec/20261206-190000-00.wav     ← 4 通道 48k/16bit
/sdcard/rec/20261206-190000-00.json    ← 这一段的质量记录
```

json 内容：

```json
{"file":"20261206-190000-00.wav","frames":28800000,"fs":48000,"ch":4,
 "bytes":230400000,"seconds":600.0,"closed":true,
 "blocks":35156,"dropped":0,"write_errors":0}
```

- `dropped > 0`：ringbuffer 满过（SD 写不过来），这段的连续性可疑
- `write_errors > 0`：出现过短写 / 拔卡
- `closed:false`：这段没正常收尾（掉电），WAV 头未回填，用 sox 修一下即可

## 4. 实现要点（改代码前先看这几条）

| 关注点 | 做法 | 为什么 |
|---|---|---|
| 不丢帧 | 音频任务只 `xRingbufferSend(...,0)`，写卡在独立任务 | 在 I2S 任务里直接写卡会拖垮采样 |
| 抖动余量 | ringbuffer 256 KB 放 PSRAM（≈0.68 s） | SD 写有几十~几百毫秒抖动 |
| 掉电 | 每段独立文件 + 每 5 s `fsync` + 关闭时回填 WAV 头 | 最多丢一段；`sox` 可修 |
| 长文件名 | 开 `CONFIG_FATFS_LFN_HEAP`；没开时自动退回 `R00001.WAV` | FATFS 默认 8.3，长名会 `fopen` 失败 |
| 通道顺序 | **保持固件原生顺序** `ch1=270° ch2=180° ch3=0° ch4=90°` | 与 `DOA_PCM_STREAM` 输出一致，ODAS 的 `mapping` 要写 `(3,4,2,1)` |

## 5. 验收

1. 录 10 分钟：`frames == 48000 × 600`（json 里能直接看），`dropped == 0`
2. Audacity 打开：4 条波形都在、没有静音通道
3. 拍手：四通道起始沿时差符合 40 mm 几何（最大约 116 µs）
4. 拔电：文件还在，`sox in.wav out.wav` 修完长度与 json 的 `frames` 一致
5. 连续 24 小时：不重启、不报错（WiFi 可关、灯环调暗省电）

## 6. 主机侧单元测试

WAV 头构造抽到了 `main/storage/wav_header.h`（纯 C、无 IDF 依赖），可以在 PC 上直接验证：

```bash
gcc -Wall -Wextra -I main/storage tools/test_wav_header.c -o /tmp/twh
/tmp/twh > /tmp/t.wav
python3 -c "import wave; w=wave.open('/tmp/t.wav'); print(w.getnchannels(), w.getsampwidth()*8, w.getframerate(), w.getnframes())"
# 期望：4 16 48000 120
```

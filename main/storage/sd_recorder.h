/*
 * SD 卡录音：把 4 通道 TDM 音频分段落盘成 WAV
 *
 * 设计要点（为什么这么写）：
 *   1. 音频任务只做 ringbuffer 拷贝，写卡在独立低优先级任务里
 *      —— 直接在 I2S 读任务里写 SD 是这类项目最常见的丢帧原因
 *   2. ringbuffer 尽量放 PSRAM（256 KB ≈ 0.68 s 音频），抗 SD 卡写抖动
 *   3. 每段独立文件，WAV 头先写占位、关闭时回填；掉电最多坏当段，sox 能修
 *   4. 每段配一个同名 .json：frames / 丢块 / 写错误，事后判断数据干不干净
 *
 * 硬件：SDMMC 1-bit
 *   CLK = GPIO41   CMD = GPIO42   D0 = GPIO40
 *   （这三个在板子的 IO2 排针上，本工程其余外设没占用；39~42 是 S3 的 JTAG 脚，
 *     占用后没有传统 JTAG，但本板用内置 USB Serial/JTAG 下载，不影响）
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 挂载 SD 并启动写卡任务。没有卡/挂载失败返回错误码，调用方可以直接忽略（不影响定位）。 */
esp_err_t sd_recorder_start(uint32_t sample_rate, uint8_t channels);

/** 音频任务每帧调用：只做一次 ringbuffer 拷贝，绝不阻塞。 */
void sd_recorder_feed(const int16_t *interleaved_pcm, int frames);

/** 是否正在录（已挂载且任务在跑）。 */
bool sd_recorder_ready(void);

/** 收尾：关闭当前段、写 json、卸载。掉电场景不会走到这里，属正常路径用。 */
void sd_recorder_stop(void);

/** 运行统计，写进 /api 面板或日志用，返回写入长度。 */
int sd_recorder_status_json(char *out, size_t n);

#ifdef __cplusplus
}
#endif

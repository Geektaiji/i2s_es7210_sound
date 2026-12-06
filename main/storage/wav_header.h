/*
 * PCM WAV 头构造（纯 C、无 IDF 依赖，方便在主机上做单元测试）
 *
 * 支持多通道（本工程用 4 通道），16 bit，只写标准 44 字节头。
 * data_size 传 WAV_DATA_SIZE_PLACEHOLDER 时表示"边录边写、关闭时回填"。
 */
#pragma once

#include <stdint.h>
#include <string.h>

#define WAV_HEADER_BYTES           44u
#define WAV_DATA_SIZE_PLACEHOLDER  0xFFFFFFFFu

static inline void wav_put16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)(v >> 8);
}

static inline void wav_put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)((v >> 8) & 0xFF);
    p[2] = (uint8_t)((v >> 16) & 0xFF);
    p[3] = (uint8_t)((v >> 24) & 0xFF);
}

static inline void wav_build_header(uint8_t *h, uint32_t fs, uint16_t channels, uint32_t data_size)
{
    const uint32_t bytes_per_frame = (uint32_t)channels * 2u;
    const uint32_t byte_rate = fs * bytes_per_frame;      /* 16 bit → 每帧 channels*2 字节 */
    const uint16_t block_align = (uint16_t)bytes_per_frame;

    memcpy(h + 0, "RIFF", 4);
    wav_put32(h + 4, (data_size == WAV_DATA_SIZE_PLACEHOLDER) ? WAV_DATA_SIZE_PLACEHOLDER
                                                             : (36u + data_size));
    memcpy(h + 8, "WAVEfmt ", 8);
    wav_put32(h + 16, 16);              /* fmt chunk 大小 */
    wav_put16(h + 20, 1);               /* 编码 = PCM */
    wav_put16(h + 22, channels);
    wav_put32(h + 24, fs);
    wav_put32(h + 28, byte_rate);
    wav_put16(h + 32, block_align);
    wav_put16(h + 34, 16);              /* 位深 */
    memcpy(h + 36, "data", 4);
    wav_put32(h + 40, data_size);
}

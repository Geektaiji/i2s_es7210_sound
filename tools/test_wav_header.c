/*
 * WAV 头单元测试（主机上跑，不依赖 ESP-IDF）
 *
 * 编译： gcc -I ../../main/storage test_wav_header.c -o /tmp/twh
 * 输出： 写到 stdout 的二进制 = 44 字节头 + 960 字节假数据（120 帧 × 4ch × 2B）
 *       然后由 Python 用 wave 模块读回来核对。
 */
#include <stdio.h>
#include <string.h>

#include "wav_header.h"

int main(int argc, char **argv)
{
    uint32_t fs = 48000;
    uint16_t ch = 4;
    uint32_t data = 960;                       /* 120 帧 × 4ch × 2B */

    uint8_t h[WAV_HEADER_BYTES];
    wav_build_header(h, fs, ch, data);
    fwrite(h, 1, sizeof(h), stdout);

    /* 960 字节假 PCM，让 wave 模块能算出帧数 */
    uint8_t pcm[960];
    for (int i = 0; i < 960; i += 2) {
        pcm[i] = (uint8_t)(i & 0xFF);
        pcm[i + 1] = (uint8_t)((i >> 8) & 0xFF);
    }
    fwrite(pcm, 1, sizeof(pcm), stdout);

    if (argc > 1 && strcmp(argv[1], "--placeholder") == 0) {
        /* 模拟"边录边写占位头、关闭时回填"：先写占位，再把前 44 字节改回来 */
        uint8_t ph[WAV_HEADER_BYTES];
        wav_build_header(ph, fs, ch, WAV_DATA_SIZE_PLACEHOLDER);
        fwrite(ph, 1, sizeof(ph), stderr);
        fprintf(stderr, "\n[placeholder riff=%u data=%u]\n",
                (unsigned)(ph[4] | (ph[5] << 8) | (ph[6] << 16) | ((uint32_t)ph[7] << 24)),
                (unsigned)(ph[40] | (ph[41] << 8) | (ph[42] << 16) | ((uint32_t)ph[43] << 24)));
    }
    return 0;
}

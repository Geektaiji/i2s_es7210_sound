/*
 * SD 卡录音实现（SDMMC 1-bit + FATFS + 分段 WAV）
 *
 * 线程模型：
 *   audio_task(prio 5, core1) --feed()--> ringbuffer --writer_task(prio 3, core0)--> SD
 *   feed() 只做非阻塞拷贝；writer 阻塞在 ringbuffer 上，写卡慢也不影响采样。
 */
#include "sd_recorder.h"
#include "wav_header.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "driver/sdmmc_host.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_vfs_fat.h"
#include "freertos/FreeRTOS.h"
#include "freertos/ringbuf.h"
#include "freertos/task.h"
#include "sdmmc_cmd.h"

static const char *TAG = "SD_REC";

/* ---------------- 可调参数 ---------------- */

#ifndef SD_PIN_CLK
#define SD_PIN_CLK 41
#endif
#ifndef SD_PIN_CMD
#define SD_PIN_CMD 42
#endif
#ifndef SD_PIN_D0
#define SD_PIN_D0 40
#endif

#define REC_MOUNT_POINT   "/sdcard"
#define REC_DIR           REC_MOUNT_POINT "/rec"
#define SEG_MINUTES       10                       /* 每段时长（分钟） */
#define SEG_MAX_BYTES     (512u * 1024u * 1024u)   /* 或每段最大字节数，二者先到为准 */
#define RING_SIZE         (256u * 1024u)           /* ≈0.68 s @48k/4ch，抗写卡抖动 */
#define WRITER_STACK      6144
#define WRITER_PRIO       3
#define SYNC_INTERVAL_US  (5 * 1000 * 1000)        /* 每 5 秒 fsync 一次 */
#define RX_TIMEOUT_MS     500

/* ---------------- 状态 ---------------- */

static bool              s_ready;            /* 已挂载并开始录 */
static bool              s_started;
static uint32_t          s_fs = 48000;
static uint8_t           s_ch = 4;
static RingbufHandle_t   s_rb;
static TaskHandle_t      s_task;
static sdmmc_card_t     *s_card;
static bool              s_mounted;

static FILE             *s_fp;               /* 当前段文件 */
static char              s_cur_path[96];
static char              s_cur_json[96];
static uint32_t          s_seg_index;        /* 本次开机第几段 */
static uint64_t          s_seg_bytes;        /* 当前段已写数据字节（不含头） */
static uint64_t          s_seg_frames;       /* 当前段帧数 */
static int64_t           s_seg_start_us;
static int64_t           s_last_sync_us;

/* 统计（跨段累计） */
static uint32_t          s_blocks_in;
static uint32_t          s_blocks_dropped;   /* ringbuffer 满，丢块 */
static uint32_t          s_write_errors;
static uint64_t          s_bytes_total;
static uint32_t          s_segments_done;

/* ---------------- 小工具 ---------------- */

static inline uint32_t bytes_per_frame(void)
{
    return (uint32_t)s_ch * 2u;
}

/** 时间同步过就用真实时间，否则用开机计数的 uptime */
static void base_name(char *out, size_t n)
{
    time_t now = time(NULL);
    if (now > 1577836800) {                     /* > 2020-01-01 认为对过时 */
        struct tm tmv;
        localtime_r(&now, &tmv);
        strftime(out, n, "%Y%m%d-%H%M%S", &tmv);
    } else {
        snprintf(out, n, "rec-%lus", (unsigned long)(esp_timer_get_time() / 1000000));
    }
}

static void write_json(const char *path, bool closed_ok)
{
    FILE *j = fopen(path, "w");
    if (!j) return;
    fprintf(j,
            "{\"file\":\"%s\",\"frames\":%llu,\"fs\":%lu,\"ch\":%u,"
            "\"bytes\":%llu,\"seconds\":%.2f,\"closed\":%s,"
            "\"blocks\":%lu,\"dropped\":%lu,\"write_errors\":%lu}\n",
            strrchr(s_cur_path, '/') ? strrchr(s_cur_path, '/') + 1 : s_cur_path,
            (unsigned long long)s_seg_frames, (unsigned long)s_fs, (unsigned)s_ch,
            (unsigned long long)s_seg_bytes,
            s_fs ? (double)s_seg_frames / (double)s_fs : 0.0,
            closed_ok ? "true" : "false",
            (unsigned long)s_blocks_in, (unsigned long)s_blocks_dropped,
            (unsigned long)s_write_errors);
    fclose(j);
}

/* ---------------- 段管理 ---------------- */

static void close_segment(bool clean)
{
    if (!s_fp) return;
    if (clean) {
        uint32_t data = (uint32_t)(s_seg_bytes > 0xFFFFFFF0ull ? 0xFFFFFFF0ull : s_seg_bytes);
        uint8_t h[WAV_HEADER_BYTES];
        wav_build_header(h, s_fs, s_ch, data);
        if (fseek(s_fp, 0, SEEK_SET) == 0 && fwrite(h, 1, sizeof(h), s_fp) == sizeof(h)) {
            fflush(s_fp);
            fsync(fileno(s_fp));
        } else {
            s_write_errors++;
        }
    }
    fclose(s_fp);
    s_fp = NULL;
    write_json(s_cur_json, clean);
    s_segments_done++;
    ESP_LOGI(TAG, "段结束 %s：%llu 帧 / %.1f s / %llu 字节%s",
             s_cur_path, (unsigned long long)s_seg_frames,
             s_fs ? (double)s_seg_frames / (double)s_fs : 0.0,
             (unsigned long long)s_seg_bytes, clean ? "" : "（未正常收尾）");
}

static bool open_segment(void)
{
    char base[48];
    base_name(base, sizeof(base));
    snprintf(s_cur_path, sizeof(s_cur_path), REC_DIR "/%s-%02lu.wav",
             base, (unsigned long)(s_seg_index % 100));
    snprintf(s_cur_json, sizeof(s_cur_json), REC_DIR "/%s-%02lu.json",
             base, (unsigned long)(s_seg_index % 100));

    s_fp = fopen(s_cur_path, "wb");
    if (!s_fp) {
        /* FATFS 没开长文件名时（LFN_NONE）会在这里失败，退化成 8.3 名字 */
        snprintf(s_cur_path, sizeof(s_cur_path), REC_DIR "/R%05lu.WAV",
                 (unsigned long)(s_seg_index % 100000));
        snprintf(s_cur_json, sizeof(s_cur_json), REC_DIR "/R%05lu.JSON",
                 (unsigned long)(s_seg_index % 100000));
        s_fp = fopen(s_cur_path, "wb");
        if (!s_fp) {
            ESP_LOGE(TAG, "建文件失败 %s: %s（卡满/写保护/目录不存在？）",
                     s_cur_path, strerror(errno));
            return false;
        }
        ESP_LOGW(TAG, "长文件名不可用，改用 %s（建议开 CONFIG_FATFS_LFN_HEAP）", s_cur_path);
    }

    uint8_t h[WAV_HEADER_BYTES];
    wav_build_header(h, s_fs, s_ch, WAV_DATA_SIZE_PLACEHOLDER);
    if (fwrite(h, 1, sizeof(h), s_fp) != sizeof(h)) {
        s_write_errors++;
        fclose(s_fp);
        s_fp = NULL;
        return false;
    }
    fflush(s_fp);

    s_seg_bytes = 0;
    s_seg_frames = 0;
    s_seg_index++;
    s_seg_start_us = esp_timer_get_time();
    s_last_sync_us = s_seg_start_us;
    ESP_LOGI(TAG, "开新段 %s（%lu Hz / %u ch / %u bit）", s_cur_path,
             (unsigned long)s_fs, (unsigned)s_ch, 16u);
    return true;
}

/* ---------------- 写卡任务 ---------------- */

static void writer_task(void *arg)
{
    (void)arg;
    for (;;) {
        size_t len = 0;
        uint8_t *item = (uint8_t *)xRingbufferReceiveUpTo(s_rb, &len,
                                                          pdMS_TO_TICKS(RX_TIMEOUT_MS),
                                                          (size_t)(32 * 1024));
        if (!item) {
            /* 没数据：顺手 sync 一下，保证拔电最多丢 5 秒 */
            if (s_fp && (esp_timer_get_time() - s_last_sync_us) > SYNC_INTERVAL_US) {
                fflush(s_fp);
                fsync(fileno(s_fp));
                s_last_sync_us = esp_timer_get_time();
            }
            continue;
        }

        if (!s_fp && !open_segment()) {
            vRingbufferReturnItem(s_rb, item);
            vTaskDelay(pdMS_TO_TICKS(1000));      /* 卡问题，稍后再试，别忙等 */
            continue;
        }

        size_t wrote = fwrite(item, 1, len, s_fp);
        vRingbufferReturnItem(s_rb, item);

        if (wrote != len) {
            s_write_errors++;
            ESP_LOGW(TAG, "写卡短写 %u/%u，关闭当前段重试", (unsigned)wrote, (unsigned)len);
            close_segment(false);
            vTaskDelay(pdMS_TO_TICKS(500));
            continue;
        }
        s_seg_bytes += wrote;
        s_bytes_total += wrote;
        s_seg_frames += wrote / bytes_per_frame();

        int64_t now = esp_timer_get_time();
        if ((now - s_last_sync_us) > SYNC_INTERVAL_US) {
            fflush(s_fp);
            fsync(fileno(s_fp));
            s_last_sync_us = now;
        }

        /* 分段：时长或大小先到为准 */
        bool by_time = (now - s_seg_start_us) >= (int64_t)SEG_MINUTES * 60 * 1000000;
        bool by_size = s_seg_bytes >= SEG_MAX_BYTES;
        if (by_time || by_size) {
            close_segment(true);
            if (!open_segment()) {
                vTaskDelay(pdMS_TO_TICKS(1000));
            }
        }
    }
}

/* ---------------- 对外接口 ---------------- */

esp_err_t sd_recorder_start(uint32_t sample_rate, uint8_t channels)
{
    if (s_started) return ESP_OK;
    if (sample_rate == 0 || channels == 0) return ESP_ERR_INVALID_ARG;

    s_fs = sample_rate;
    s_ch = channels;

    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    host.flags = SDMMC_HOST_FLAG_1BIT;          /* 只用 DAT0 */
    host.max_freq_khz = SDMMC_FREQ_DEFAULT;     /* 20 MHz，先稳再谈快 */

    sdmmc_slot_config_t slot = SDMMC_SLOT_CONFIG_DEFAULT();
    slot.width = 1;
    slot.clk = (gpio_num_t)SD_PIN_CLK;
    slot.cmd = (gpio_num_t)SD_PIN_CMD;
    slot.d0  = (gpio_num_t)SD_PIN_D0;
    slot.flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP;

    esp_vfs_fat_sdmmc_mount_config_t mount_cfg = {
        .format_if_mount_failed = false,        /* 卡上有别人的数据，绝不格式化 */
        .max_files = 4,
        .allocation_unit_size = 16 * 1024,
    };

    esp_err_t err = esp_vfs_fat_sdmmc_mount(REC_MOUNT_POINT, &host, &slot, &mount_cfg, &s_card);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "SD 挂载失败 (%s)，录音功能关闭，定位/识别不受影响", esp_err_to_name(err));
        return err;
    }
    s_mounted = true;
    ESP_LOGI(TAG, "SD 卡挂载成功：%s %s", s_card->cid.name, s_card->is_mmc ? "MMC" : "SD");

    mkdir(REC_DIR, 0777);                       /* 已存在会返回 EEXIST，忽略 */

    s_rb = xRingbufferCreateWithCaps(RING_SIZE, RINGBUF_TYPE_BYTEBUF,
                                     MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_rb) {
        /* 没 PSRAM 时退回内部 RAM（容量小一点，但仍能用） */
        s_rb = xRingbufferCreate(64 * 1024, RINGBUF_TYPE_BYTEBUF);
        if (!s_rb) {
            ESP_LOGE(TAG, "ringbuffer 创建失败");
            esp_vfs_fat_sdcard_unmount(REC_MOUNT_POINT, s_card);
            s_mounted = false;
            return ESP_ERR_NO_MEM;
        }
        ESP_LOGW(TAG, "PSRAM ringbuffer 失败，退回内部 RAM 64 KB");
    }

    s_seg_index = 0;
    s_seg_bytes = s_seg_frames = 0;
    s_blocks_in = s_blocks_dropped = s_write_errors = 0;
    s_bytes_total = 0;
    s_segments_done = 0;

    BaseType_t ok = xTaskCreatePinnedToCore(writer_task, "sd_rec", WRITER_STACK, NULL,
                                            WRITER_PRIO, &s_task, 0);
    if (ok != pdPASS) {
        ESP_LOGE(TAG, "写卡任务创建失败");
        vRingbufferDeleteWithCaps(s_rb);
        s_rb = NULL;
        esp_vfs_fat_sdcard_unmount(REC_MOUNT_POINT, s_card);
        s_mounted = false;
        return ESP_ERR_NO_MEM;
    }

    s_ready = true;
    s_started = true;
    ESP_LOGI(TAG, "录音就绪：%lu Hz / %u ch / %u bit → %s（%d 分钟或 %u MB 一段）",
             (unsigned long)s_fs, (unsigned)s_ch, 16u, REC_DIR,
             SEG_MINUTES, (unsigned)(SEG_MAX_BYTES / (1024u * 1024u)));
    return ESP_OK;
}

void sd_recorder_feed(const int16_t *pcm, int frames)
{
    if (!s_ready || !s_rb || !pcm || frames <= 0) return;
    size_t bytes = (size_t)frames * bytes_per_frame();
    s_blocks_in++;
    /* 超时 0 = 绝不阻塞音频任务；满了就丢这一块并计数 */
    if (xRingbufferSend(s_rb, pcm, bytes, 0) != pdTRUE) {
        s_blocks_dropped++;
    }
}

bool sd_recorder_ready(void)
{
    return s_ready;
}

void sd_recorder_stop(void)
{
    if (!s_started) return;
    s_ready = false;                            /* 先停 feed，避免越写越多 */
    if (s_task) {
        vTaskDelay(pdMS_TO_TICKS(RX_TIMEOUT_MS + 100));   /* 让 writer 处理完剩余块 */
    }
    close_segment(true);
    if (s_task) {
        vTaskDelete(s_task);
        s_task = NULL;
    }
    if (s_rb) {
        vRingbufferDeleteWithCaps(s_rb);
        s_rb = NULL;
    }
    if (s_mounted) {
        esp_vfs_fat_sdcard_unmount(REC_MOUNT_POINT, s_card);
        s_mounted = false;
    }
    s_started = false;
    ESP_LOGI(TAG, "录音已停止：%u 段，%llu 字节，丢块 %lu，写错 %lu",
             (unsigned)s_segments_done, (unsigned long long)s_bytes_total,
             (unsigned long)s_blocks_dropped, (unsigned long)s_write_errors);
}

int sd_recorder_status_json(char *out, size_t n)
{
    if (!out || n == 0) return 0;
    return snprintf(out, n,
                    "{\"ready\":%s,\"dir\":\"%s\",\"fs\":%lu,\"ch\":%u,"
                    "\"segments\":%lu,\"bytes\":%llu,\"dropped_blocks\":%lu,\"write_errors\":%lu}",
                    s_ready ? "true" : "false", REC_DIR,
                    (unsigned long)s_fs, (unsigned)s_ch,
                    (unsigned long)s_segments_done, (unsigned long long)s_bytes_total,
                    (unsigned long)s_blocks_dropped, (unsigned long)s_write_errors);
}

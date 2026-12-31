#include "portal.h"
#include "video.h"
#include "uboot_power_api.h"
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#define TAG "rec"
#include "lisa_log.h"

#include "FreeRTOS.h"
#include "task.h"
#include "queue.h"
#include "semphr.h"

#include "lisa_device.h"
#include "lisa_audio.h"
#include "lisa_gpio.h"
#include "lisa_sdmmc.h"
#include "lisa_btn.h"

#include "board.h"
#include "IOMuxManager.h"
#include "lsfs.h"
#include "lvfs.h"
#include "disk/disk_access.h"
#include "sysheap.h"
#include "shell.h"

#include <errno.h>
#include <time.h>
#include "app_state.h"

/* ------------------------------------------------------------------ */
/* Configuration                                                       */
/* ------------------------------------------------------------------ */

#define REC_DIR             "/SD:/REC"
#define REC_FILE_FMT        "/SD:/REC/REC_%04u.WAV"

#define REC_RATE            16000
#define REC_CHANNELS        1
#define REC_BITS            16
#define REC_BYTES_PER_SEC   (REC_RATE * (REC_BITS / 8) * REC_CHANNELS)

#define REC_MIC_GAIN_A      24      /* analog gain dB (36 was clipping)  */
#define REC_MIC_GAIN_D      0       /* digital gain dB                   */
#define REC_RING_SIZE       (256 * 1024)    /* 8 s of 16 kHz mono PCM */
#define WRITE_CHUNK         8192

#define LEVEL_FULL_SCALE    20000u  /* peak that maps to level 1000 */

/* ------------------------------------------------------------------ */
/* Shared state                                                        */
/* ------------------------------------------------------------------ */

rb_shared_t g_rb;

uint32_t rb_now_ms(void)
{
    return (uint32_t)pdTICKS_TO_MS(xTaskGetTickCount());
}

void rb_set_transient(const char *msg)
{
    taskENTER_CRITICAL();
    strncpy(g_rb.transient, msg, sizeof(g_rb.transient) - 1);
    g_rb.transient[sizeof(g_rb.transient) - 1] = '\0';
    g_rb.transient_until_ms = rb_now_ms() + 1500u;
    taskEXIT_CRITICAL();
}

bool rb_get_transient(char *out, size_t out_len)
{
    bool ok = false;

    if (out == NULL || out_len == 0) {
        return false;
    }

    taskENTER_CRITICAL();
    if (g_rb.transient[0] != '\0' &&
        (int32_t)(g_rb.transient_until_ms - rb_now_ms()) > 0) {
        strncpy(out, g_rb.transient, out_len - 1);
        out[out_len - 1] = '\0';
        ok = true;
    } else {
        out[0] = '\0';
    }
    taskEXIT_CRITICAL();
    return ok;
}

/* ------------------------------------------------------------------ */
/* WAV helpers                                                         */
/* ------------------------------------------------------------------ */

typedef struct __attribute__((packed)) {
    char riff[4];
    uint32_t riff_size;
    char wave[4];
    char fmt[4];
    uint32_t fmt_size;
    uint16_t audio_format;
    uint16_t channels;
    uint32_t sample_rate;
    uint32_t byte_rate;
    uint16_t block_align;
    uint16_t bits_per_sample;
    char data[4];
    uint32_t data_size;
} wav_header_t;

static void wav_header_fill(wav_header_t *h, uint32_t data_bytes)
{
    memcpy(h->riff, "RIFF", 4);
    h->riff_size = 36u + data_bytes;
    memcpy(h->wave, "WAVE", 4);
    memcpy(h->fmt, "fmt ", 4);
    h->fmt_size = 16u;
    h->audio_format = 1u;
    h->channels = REC_CHANNELS;
    h->sample_rate = REC_RATE;
    h->byte_rate = REC_RATE * (REC_BITS / 8) * REC_CHANNELS;
    h->block_align = (uint16_t)((REC_BITS / 8) * REC_CHANNELS);
    h->bits_per_sample = REC_BITS;
    memcpy(h->data, "data", 4);
    h->data_size = data_bytes;
}

/* ------------------------------------------------------------------ */
/* Module state                                                        */
/* ------------------------------------------------------------------ */

static lisa_device_t *s_audio;

static uint8_t *s_ring;
static volatile uint32_t s_ring_wr;
static volatile uint32_t s_ring_rd;
static volatile uint32_t s_ring_drop;

static struct lsfs_file_t s_rec_file;
static uint32_t s_rec_data_bytes;


static QueueHandle_t s_evt_q;

/* ------------------------------------------------------------------ */
/* TF card / file system                                               */
/* ------------------------------------------------------------------ */

static bool tf_card_present(void)
{
#ifdef TF_DET_DEVICE_NAME
    lisa_device_t *dev = lisa_device_get(TF_DET_DEVICE_NAME);
    if (dev == NULL || !lisa_device_ready(dev)) {
        return true; /* cannot detect -> let mount decide */
    }
    if (lisa_gpio_configure(dev, TF_DET_PIN, LISA_GPIO_INPUT) != 0) {
        return true;
    }
    int level = lisa_gpio_read_pin(dev, TF_DET_PIN);
    if (level < 0) {
        return true;
    }
    bool inserted = (level == (TF_DET_ACTIVE_LEVEL ? LISA_GPIO_HIGH : LISA_GPIO_LOW));
    LOGI("TF detect level=%d inserted=%d", level, inserted);
    return inserted;
#else
    return true;
#endif
}

static bool sd_mount(void)
{
    static struct lsfs_mount_t mnt = {
        .type = LSFS_FATFS,
        .mnt_point = "/SD:",
        .fs_data = NULL,
    };

    disk_init(NULL);
    int rc = lvfs_init();
    if (rc != 0) {
        LOGE("lvfs init failed: %d", rc);
        return false;
    }
    lsfs_init();

    if (!tf_card_present()) {
        LOGW("no TF card detected");
        return false;
    }

    lisa_device_t *sd = lisa_device_get("sdmmc0");
    if (sd == NULL) {
        LOGE("sdmmc0 device missing");
        return false;
    }

    rc = lisa_sdmmc_probe(sd);
    if (rc != LISA_DEVICE_OK) {
        LOGE("sdmmc probe failed: %d", rc);
        return false;
    }

    rc = lsfs_mount(&mnt);
    if (rc != 0) {
        LOGE("lsfs mount /SD: failed: %d", rc);
        return false;
    }

    LOGI("TF mounted at /SD:");
    return true;
}

unsigned rb_audio_id(const char *name)
{
    const char *digits = "0123456789";
    if (strncmp(name, "REC_", 4) || strspn(name+4, digits) != 4) return 0;
    if (strcmp(name+8, ".WAV") && !(strlen(name) == 42 && name[8] == '_' &&
        strspn(name+9, digits) == 14 && name[23] == '-' && strspn(name+24, digits) == 14 &&
        !strcmp(name+38, ".WAV"))) return 0;
    unsigned number = 0;
    sscanf(name+4, "%4u", &number);
    return number;
}

bool rb_audio_path(unsigned number, char path[64])
{
    struct lsfs_dir_t dir;
    struct lsfs_dirent entry;
    lsfs_dir_t_init(&dir);
    if (!number || lsfs_opendir(&dir, REC_DIR)) return false;
    bool found = false;
    while (!lsfs_readdir(&dir, &entry) && entry.name[0]) {
        if (entry.type != LSFS_DIR_ENTRY_FILE || rb_audio_id(entry.name) != number) continue;
        if (found) {
            found = false;
            break;
        }
        snprintf(path, 64, REC_DIR "/%.42s", entry.name);
        found = true;
    }
    lsfs_closedir(&dir);
    return found;
}

static uint32_t rec_scan_max_index(void)
{
    struct lsfs_dir_t dir;
    struct lsfs_dirent ent;
    uint32_t max_idx = 0;

    lsfs_dir_t_init(&dir);
    if (lsfs_opendir(&dir, REC_DIR) != 0) {
        return 0;
    }

    while (lsfs_readdir(&dir, &ent) == 0 && ent.name[0] != '\0') {
        unsigned idx = rb_audio_id(ent.name);
        if (ent.type == LSFS_DIR_ENTRY_FILE) {
            if (idx > max_idx) {
                max_idx = idx;
            }
        }
    }
    lsfs_closedir(&dir);
    return max_idx;
}

/* ------------------------------------------------------------------ */
/* Capture path: audio callback + ring buffer + writer task            */
/* ------------------------------------------------------------------ */

static void audio_event_cb(const lisa_audio_event_t *evt, void *user)
{
    (void)user;

    if (evt == NULL || evt->record_buffer == NULL || evt->record_samples == 0) {
        return;
    }

    const int16_t *pcm = (const int16_t *)evt->record_buffer;
    uint32_t n = evt->record_samples;

    /* peak level for the VU meter (smoothed, fast attack / slow decay) */
    uint32_t peak = 0;
    for (uint32_t i = 0; i < n; i++) {
        int32_t v = pcm[i];
        if (v < 0) {
            v = -v;
        }
        if ((uint32_t)v > peak) {
            peak = (uint32_t)v;
        }
    }
    uint32_t lvl = (peak * 1000u) / LEVEL_FULL_SCALE;
    if (lvl > 1000u) {
        lvl = 1000u;
    }
    uint32_t cur = g_rb.level;
    cur = (lvl > cur) ? (cur + (lvl - cur) / 2u + 1u) : (cur * 3u / 4u);
    g_rb.level = cur;

    /* push PCM into the ring buffer */
    uint32_t bytes = n * (uint32_t)(REC_BITS / 8);
    uint32_t wr = s_ring_wr;
    uint32_t free_bytes = REC_RING_SIZE - (wr - s_ring_rd);
    if (free_bytes < bytes) {
        s_ring_drop += bytes;
        return;
    }

    uint32_t off = wr & (REC_RING_SIZE - 1u);
    uint32_t first = REC_RING_SIZE - off;
    if (first > bytes) {
        first = bytes;
    }
    memcpy(s_ring + off, pcm, first);
    if (first < bytes) {
        memcpy(s_ring, (const uint8_t *)pcm + first, bytes - first);
    }
    s_ring_wr = wr + bytes;
}

static bool open_segment(void)
{
    char path[48];
    struct lsfs_dirent entry;
    unsigned index = g_rb.last_index;
    int result;
    do {
        if (++index > 9999) return false;
        snprintf(path, sizeof(path), REC_FILE_FMT, index);
        result = lsfs_stat(path, &entry);
    } while (!result);
    if (result != -ENOENT) return false;
    lsfs_file_t_init(&s_rec_file);
    if (lsfs_open(&s_rec_file, path, LSFS_O_WRITE | LSFS_O_CREATE)) return false;
    wav_header_t header;
    wav_header_fill(&header, 0);
    if (lsfs_write(&s_rec_file, &header, sizeof(header)) != sizeof(header)) {
        lsfs_close(&s_rec_file);
        return false;
    }
    s_rec_data_bytes = 0;
    g_rb.cur_index = index;
    LOGI("recording -> %s", path);
    return true;
}

static uint32_t segment_start;

static void timestamp_segment(void)
{
    if (!segment_start) return;
    time_t start = segment_start;
    segment_start += s_rec_data_bytes / REC_BYTES_PER_SEC;
    time_t end = segment_start;
    struct tm parts;
    char from[16], to[16], original[32], target[64];
    if (!gmtime_r(&start, &parts) || !strftime(from, sizeof(from), "%Y%m%d%H%M%S", &parts) ||
        !gmtime_r(&end, &parts) || !strftime(to, sizeof(to), "%Y%m%d%H%M%S", &parts)) return;
    snprintf(original, sizeof(original), REC_FILE_FMT, (unsigned)g_rb.cur_index);
    snprintf(target, sizeof(target), REC_DIR "/REC_%04u_%s-%s.WAV", (unsigned)g_rb.cur_index, from, to);
    struct lsfs_dirent entry;
    if (lsfs_stat(target, &entry) != -ENOENT || lsfs_rename(original, target)) LOGE("timestamp rename failed");
}

static bool finish_segment(void)
{
    wav_header_t header;
    wav_header_fill(&header, s_rec_data_bytes);
    bool ok = !lsfs_seek(&s_rec_file, 0, SEEK_SET) &&
              lsfs_write(&s_rec_file, &header, sizeof(header)) == sizeof(header) && !lsfs_sync(&s_rec_file);
    if (lsfs_close(&s_rec_file)) ok = false;
    if (ok) {
        timestamp_segment();
        g_rb.last_index = g_rb.cur_index;
        LOGI("saved REC_%04u.WAV: %u PCM bytes, ring_drop=%u", (unsigned)g_rb.cur_index,
             (unsigned)s_rec_data_bytes, (unsigned)s_ring_drop);
    }
    return ok;
}

static void writer_task(void *arg)
{
    uint8_t *buf = exram_malloc(4, WRITE_CHUNK);
    if (!buf) {
        g_rb.audio_ok = false;
        vTaskDelete(NULL);
        return;
    }
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(15));
        if (g_rb.state != RB_STATE_RECORDING && g_rb.state != RB_STATE_SAVING) continue;
        uint32_t limit = g_rb.segment_min * 60u * REC_BYTES_PER_SEC;
        bool failed = false;
        while (s_ring_rd != s_ring_wr) {
            if (s_rec_data_bytes == limit && (!finish_segment() || !open_segment())) {
                failed = true;
                break;
            }
            unsigned remaining = limit - s_rec_data_bytes;
            unsigned count = rb_audio_read(buf, remaining < WRITE_CHUNK ? remaining : WRITE_CHUNK);
            if (lsfs_write(&s_rec_file, buf, count) != count) {
                finish_segment();
                failed = true;
                break;
            }
            s_rec_data_bytes += count;
            g_rb.rec_bytes += count;
        }
        if (failed) {
            if (g_rb.state == RB_STATE_RECORDING) rb_microphone_stop();
            rb_set_transient("写入失败");
            g_rb.state = RB_STATE_IDLE;
        } else if (g_rb.state == RB_STATE_SAVING && s_ring_rd == s_ring_wr) {
            bool saved = finish_segment();
            g_rb.rec_elapsed_ms = g_rb.rec_bytes / (REC_BYTES_PER_SEC / 1000);
            rb_set_transient(!saved ? "保存失败" : s_ring_drop ? "有丢帧" : "已保存");
            g_rb.state = RB_STATE_IDLE;
        }
    }
}

int rb_microphone_start(void)
{
    s_ring_rd = s_ring_wr = s_ring_drop = 0;
    g_rb.level = 0;
    lisa_audio_record_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.format.sample_rate = REC_RATE;
    cfg.format.channels = LISA_AUDIO_CH_LEFT;
    cfg.format.sample_bits = LISA_AUDIO_BIT_16;
    cfg.gain.analog_gain = REC_MIC_GAIN_A;
    cfg.gain.digital_gain = REC_MIC_GAIN_D;
    cfg.enable_hpf = true;
    cfg.differential_input = true;

    int rc = lisa_audio_record_config(s_audio, &cfg);
    if (rc == LISA_DEVICE_OK) {
        rc = lisa_audio_record_start(s_audio);
    }
    return rc;
}

void rb_microphone_stop(void)
{
    lisa_audio_record_stop(s_audio);
}

unsigned rb_audio_read(uint8_t *dest, unsigned capacity)
{
    unsigned offset = s_ring_rd & (REC_RING_SIZE - 1);
    unsigned count = s_ring_wr - s_ring_rd;
    if (count > capacity) count = capacity;
    if (count > REC_RING_SIZE - offset) count = REC_RING_SIZE - offset;
    memcpy(dest, s_ring + offset, count);
    s_ring_rd += count;
    return count;
}

static void start_recording(void)
{
    if (!g_rb.sd_ok || !g_rb.audio_ok) {
        rb_set_transient(g_rb.sd_ok ? "无麦克风" : "未插卡");
        return;
    }
    lsfs_mkdir(REC_DIR);
    if (!open_segment()) {
        rb_set_transient("无法新建");
        return;
    }
    g_rb.rec_bytes = 0;
    int rc = rb_microphone_start();
    if (rc != LISA_DEVICE_OK) {
        LOGE("record start failed: %d", rc);
        (void)lsfs_close(&s_rec_file);
        rb_set_transient("麦克风异常");
        return;
    }

    segment_start = portal_time();
    g_rb.rec_start_ms = rb_now_ms();
    g_rb.rec_elapsed_ms = 0;

    g_rb.state = RB_STATE_RECORDING;
}

static void stop_recording(void)
{
    if (g_rb.state != RB_STATE_RECORDING) {
        return;
    }

    rb_microphone_stop();
    if (g_rb.state != RB_STATE_RECORDING) return;
    g_rb.rec_elapsed_ms = rb_now_ms() - g_rb.rec_start_ms;
    g_rb.state = RB_STATE_SAVING;
    LOGI("recording stop requested");
}

/* ------------------------------------------------------------------ */
/* Button + control task                                               */
/* ------------------------------------------------------------------ */

static void btn_event_cb(lisa_btn_event_t evt, uint8_t btn_id, void *user)
{
    (void)btn_id;
    (void)user;

    uint8_t e;
    switch (evt) {
    case LISA_BTN_PRESS_CLICK:
        e = RB_EVT_CLICK;
        break;
    case LISA_BTN_PRESS_DOUBLE_CLICK:
        e = RB_EVT_DOUBLE_CLICK;
        break;
    case LISA_BTN_PRESS_TRIPLE_CLICK:
        e = RB_EVT_VIDEO;
        break;
    case LISA_BTN_PRESS_LONG_HOLD:
        e = RB_EVT_POWER;
        break;
    case LISA_BTN_PRESS_LONG_UP:
        e = RB_EVT_LONG_HOLD;
        break;
    default:
        return;
    }

    if (s_evt_q != NULL) {
        (void)xQueueSend(s_evt_q, &e, 0);
    }
}

static void button_init(void)
{
    static const lisa_btn_gpio_item_t key = {
        .pin_num = POWER_KEY_PIN,
        .iomux_func = CSK_AON_IOMUX_FUNC_DEFAULT,
        .active_level = 0,
        .pull_enable = false,
    };
    static const lisa_btn_gpio_config_t cfg = {
        .gpio_dev_name = "gpiob",
        .button_count = 1,
        .buttons = &key,
        .time_config = {
            .short_press_time = 800,
            .long_press_time = 1600,
            .long_hold_time = 10000,
            .scan_period = 20,
        },
        .callback = btn_event_cb,
        .user_data = NULL,
    };

    lisa_device_t *gpio = lisa_device_get("gpiob");
    lisa_gpio_configure(gpio, POWER_KEY_PIN, LISA_GPIO_CONFIG_INPUT_PULLUP);
    while (lisa_gpio_read_pin(gpio, POWER_KEY_PIN) == LISA_GPIO_LOW) vTaskDelay(pdMS_TO_TICKS(20));
    int ret = lisa_btn_gpio_init(&cfg);
    if (ret != 0) {
        LOGE("button init failed: %d", ret);
    }
}

static void ctrl_task(void *arg)
{
    (void)arg;

    uint8_t evt;
    for (;;) {
        if (xQueueReceive(s_evt_q, &evt, portMAX_DELAY) != pdTRUE) {
            continue;
        }

        bool waking = g_rb.sleeping;
        g_rb.last_input_ms = rb_now_ms();
        g_rb.sleeping = false;
        if (evt == RB_EVT_POWER) {
            g_rb.shutdown = true;
            if (g_rb.state == RB_STATE_RECORDING) stop_recording();
            if (g_rb.state == RB_STATE_VIDEO) video_toggle();
            while (g_rb.state != RB_STATE_IDLE) vTaskDelay(pdMS_TO_TICKS(30));
            vTaskDelay(pdMS_TO_TICKS(400));
            uboot_shutdown_request();
        }
        if (evt == RB_EVT_VIDEO && !portal_visible() && (!waking || g_rb.state == RB_STATE_VIDEO)) {
            video_toggle();
            continue;
        }
        if (evt == RB_EVT_CLICK && (waking || portal_visible())) {
            continue;
        }
        if (g_rb.state == RB_STATE_IDLE) {
            if (evt == RB_EVT_LONG_HOLD) {
                portal_toggle();
            } else if ((evt == RB_EVT_CLICK || evt == RB_EVT_CMD_START_REC) && !portal_visible()) {
                start_recording();
            }
        } else if (evt == RB_EVT_DOUBLE_CLICK || evt == RB_EVT_CMD_STOP_REC) {
            stop_recording();
        }
    }
}

void rb_post_cmd(uint8_t evt)
{
    if (s_evt_q != NULL) {
        (void)xQueueSend(s_evt_q, &evt, 0);
    }
}

/* ------------------------------------------------------------------ */
/* Shell debug command: rec [start|stop|portal|status|list]    */
/* ------------------------------------------------------------------ */

static const char *state_name(rb_state_t st)
{
    switch (st) {
    case RB_STATE_VIDEO:     return "VIDEO";
    case RB_STATE_IDLE:      return "IDLE";
    case RB_STATE_RECORDING: return "RECORDING";
    case RB_STATE_SAVING:    return "SAVING";
    default:                 return "?";
    }
}

static int cmd_rec(int argc, char **argv)
{
    Shell *sh = shellGetCurrent();

    if (argc < 2) {
        shellPrint(sh, "usage: rec <start|stop|portal|status|list>\r\n");
        return 0;
    }

    if (strcmp(argv[1], "start") == 0) {
        rb_post_cmd(RB_EVT_CMD_START_REC);
        shellPrint(sh, "rec start requested\r\n");
    } else if (strcmp(argv[1], "stop") == 0) {
        rb_post_cmd(RB_EVT_CMD_STOP_REC);
        shellPrint(sh, "rec stop requested\r\n");
    } else if (strcmp(argv[1], "portal") == 0) {
        rb_post_cmd(RB_EVT_LONG_HOLD);
    } else if (strcmp(argv[1], "status") == 0) {
        shellPrint(sh,
                   "state=%s sd=%d audio=%d level=%u last=%u cur=%u rec_bytes=%u elapsed_ms=%u segment=%u brightness=%u sleep=%d portal=%d\r\n",
                   state_name(g_rb.state), g_rb.sd_ok ? 1 : 0, g_rb.audio_ok ? 1 : 0,
                   (unsigned)g_rb.level, (unsigned)g_rb.last_index, (unsigned)g_rb.cur_index,
                   (unsigned)g_rb.rec_bytes, (unsigned)g_rb.rec_elapsed_ms, (unsigned)g_rb.segment_min, g_rb.brightness, g_rb.sleeping, portal_visible());
    } else if (strcmp(argv[1], "list") == 0) {
        struct lsfs_dir_t dir;
        struct lsfs_dirent ent;
        int count = 0;
        lsfs_dir_t_init(&dir);
        if (lsfs_opendir(&dir, REC_DIR) != 0) {
            shellPrint(sh, "open %s failed\r\n", REC_DIR);
            return 0;
        }
        while (lsfs_readdir(&dir, &ent) == 0 && ent.name[0] != '\0') {
            shellPrint(sh, "  %s  %u\r\n", ent.name, (unsigned)ent.size);
            count++;
        }
        lsfs_closedir(&dir);
        shellPrint(sh, "%d entries\r\n", count);
    } else {
        shellPrint(sh, "unknown subcommand\r\n");
    }
    return 0;
}

SHELL_EXPORT_CMD(SHELL_CMD_PERMISSION(0) | SHELL_CMD_TYPE(SHELL_TYPE_CMD_MAIN),
                 rec, cmd_rec, recordbox debug command);

/* ------------------------------------------------------------------ */
/* Init                                                                */
/* ------------------------------------------------------------------ */

void rb_recorder_init(void)
{
    memset(&g_rb, 0, sizeof(g_rb));

    s_audio = lisa_device_get("audio0");
    if (s_audio != NULL && lisa_device_ready(s_audio)) {
        if (lisa_audio_register_callback(s_audio, audio_event_cb, NULL) == LISA_DEVICE_OK) {
            g_rb.audio_ok = true;
        } else {
            LOGE("audio callback register failed");
        }
    } else {
        LOGE("audio0 not ready");
    }

    s_ring = (uint8_t *)exram_malloc(4, REC_RING_SIZE);
    if (s_ring == NULL) {
        LOGE("ring buffer alloc failed (%u)", (unsigned)REC_RING_SIZE);
    }

    s_evt_q = xQueueCreate(16, sizeof(uint8_t));
    if (!s_ring || !s_evt_q) {
        g_rb.audio_ok = false;
        return;
    }
    g_rb.segment_min = 10;
    g_rb.timeout_sec = 30;
    g_rb.last_input_ms = rb_now_ms();

    g_rb.sd_ok = sd_mount();
    if (g_rb.sd_ok) {
        g_rb.last_index = rec_scan_max_index();
        LOGI("SD mounted, last REC index = %u", (unsigned)g_rb.last_index);
    }

    button_init();

    if (xTaskCreate(ctrl_task, "rb_ctrl", 4096, NULL, 5, NULL) != pdPASS) {
        LOGE("ctrl task create failed");
    }
    if (xTaskCreate(writer_task, "rb_write", 4096, NULL, 5, NULL) != pdPASS) {
        LOGE("writer task create failed");
    }


    LOGI("recorder init done (sd=%d audio=%d)", g_rb.sd_ok ? 1 : 0, g_rb.audio_ok ? 1 : 0);
}

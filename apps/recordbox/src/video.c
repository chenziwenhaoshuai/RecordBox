#include "video.h"
#include "service_camera.h"
#include "lisa_device.h"
#include "lisa_camera.h"
#include "img_jpeg.h"
#include "app_state.h"
#include "FreeRTOS.h"
#include "task.h"
#include "lsfs.h"
#include "esp_heap_caps.h"
#include <stdio.h>
#include <string.h>
#include <errno.h>

#define WIDTH 320
#define HEIGHT 240
#define FRAME_BYTES (WIDTH * HEIGHT * 2)
#define THUMB_BYTES (160 * 120 * 2)
#define AVI_LIMIT (1024u * 1024u * 1024u)

static volatile bool stopping;
static uint16_t *thumbnail;
static bool fresh;
static uint8_t audio[4096];
static unsigned video_index;

typedef struct {
    uint32_t frames, samples, bytes, peak;
    struct lsfs_file_t file;
} movie_t;

static int avi_header(movie_t *movie)
{
    uint32_t usec = movie->frames ? (uint64_t)movie->samples * 1000000 / (16000 * movie->frames) : 125000;
    if (!usec) usec = 125000;
    uint32_t header[81] = {
        [1]=316+movie->bytes, [4]=292, [7]=56, [8]=usec, [9]=movie->peak*10+32000,
        [12]=movie->frames, [14]=2, [15]=movie->peak, [16]=WIDTH, [17]=HEIGHT,
        [23]=116, [26]=56, [32]=usec, [33]=1000000, [35]=movie->frames,
        [36]=movie->peak, [37]=0xffffffff, [40]=(HEIGHT<<16)|WIDTH,
        [42]=40, [43]=40, [44]=WIDTH, [45]=HEIGHT, [46]=(24<<16)|1, [48]=WIDTH*HEIGHT*3,
        [54]=92, [57]=56, [63]=2, [64]=32000, [66]=movie->samples, [67]=sizeof(audio),
        [68]=0xffffffff, [69]=2, [73]=16, [74]=0x10001, [75]=16000, [76]=32000, [77]=(16<<16)|2,
        [79]=movie->bytes+4
    };
    memcpy(header, "RIFF", 4);
    memcpy(header+2, "AVI LIST", 8);
    memcpy(header+5, "hdrlavih", 8);
    memcpy(header+22, "LIST", 4);
    memcpy(header+24, "strlstrh", 8);
    memcpy(header+27, "vidsMJPG", 8);
    memcpy(header+41, "strf", 4);
    memcpy(header+47, "MJPG", 4);
    memcpy(header+53, "LIST", 4);
    memcpy(header+55, "strlstrh", 8);
    memcpy(header+58, "auds", 4);
    memcpy(header+72, "strf", 4);
    memcpy(header+78, "LIST", 4);
    memcpy(header+80, "movi", 4);
    return lsfs_seek(&movie->file, 0, SEEK_SET) || lsfs_write(&movie->file, header, sizeof(header)) != sizeof(header);
}

static bool append(movie_t *movie, const char *type, uint8_t *data, uint32_t length)
{
    uint32_t head[2] = {0, length};
    memcpy(head, type, 4);
    if (lsfs_write(&movie->file, head, sizeof(head)) != sizeof(head) ||
        lsfs_write(&movie->file, data, length) != length ||
        ((length & 1) && lsfs_write(&movie->file, "", 1) != 1)) return false;
    movie->bytes += 8 + length + (length & 1);
    return true;
}

static bool drain(movie_t *movie)
{
    unsigned count;
    while ((count = rb_audio_read(audio, sizeof(audio)))) {
        if (!append(movie, "01wb", audio, count)) return false;
        movie->samples += count / 2;
    }
    return true;
}

bool video_preview(uint16_t *pixels)
{
    taskENTER_CRITICAL();
    bool updated = fresh;
    if (updated) memcpy(pixels, thumbnail, THUMB_BYTES);
    fresh = false;
    taskEXIT_CRITICAL();
    return updated;
}

static void capture(void *arg)
{
    char path[48];
    movie_t movie = {0};
    struct lsfs_dirent entry;
    bool ok = false;
    uint16_t *pixels = heap_caps_aligned_alloc_try(32, FRAME_BYTES + THUMB_BYTES, MALLOC_CAP_SPIRAM);

    uint32_t capacity = image_jpeg_workspace_size(WIDTH, HEIGHT);
    uint8_t *workspace = NULL;
    if (!pixels) goto done;
    thumbnail = pixels + WIDTH * HEIGHT;
    lsfs_mkdir("/SD:/REC");
    do {
        if (++video_index > 9999) goto done;
        snprintf(path, sizeof(path), "/SD:/REC/VID_%04u.AVI", video_index);
    } while (!lsfs_stat(path, &entry));
    if (service_camera_resume() || service_camera_init()) goto done;
    lisa_camera_set_hmirror(lisa_device_get("camera"), 0);
    workspace = heap_caps_aligned_alloc_try(32, capacity, MALLOC_CAP_SPIRAM);
    lsfs_file_t_init(&movie.file);
    if (lsfs_open(&movie.file, path, LSFS_O_CREATE | LSFS_O_WRITE)) goto done;
    if (!avi_header(&movie) && !rb_microphone_start()) {
        g_rb.rec_start_ms = rb_now_ms();
        ok = true;
        while (!stopping && movie.bytes < AVI_LIMIT) {
            uint32_t start = rb_now_ms();
            uint8_t *jpeg = NULL;
            uint32_t size = 0;
            if (service_camera_capture((uint8_t *)pixels, FRAME_BYTES)) {
                ok = false;
                break;
            }
            if (!fresh) {
                for (unsigned row=0; row<120; row++) {
                    for (unsigned col=0; col<160; col++) thumbnail[row*160+col] = pixels[row*640+col*2];
                }
                fresh = true;
            }
            int result = workspace ? image_rgb565_to_jpeg_with_workspace((uint8_t *)pixels, FRAME_BYTES,
                WIDTH, HEIGHT, workspace, capacity, &jpeg, &size) : -ENOMEM;
            if (result) result = image_rgb565_to_jpeg_low_memory((uint8_t *)pixels, FRAME_BYTES, WIDTH, HEIGHT, &jpeg, &size);
            ok = !result && append(&movie, "00dc", jpeg, size);
            if (jpeg) image_jpeg_free(jpeg);
            if (!ok) break;
            movie.frames++;
            if (size > movie.peak) movie.peak = size;
            if (!(ok = drain(&movie))) break;
            uint32_t spent = rb_now_ms() - start;
            vTaskDelay(pdMS_TO_TICKS(spent < 125 ? 125-spent : 1));
        }
        rb_microphone_stop();
        if (!drain(&movie) || avi_header(&movie) || lsfs_sync(&movie.file)) ok = false;
    }
    if (lsfs_close(&movie.file) || !movie.frames) ok = false;
    if (!movie.frames) lsfs_unlink(path);
    printf("AVI frames=%u samples=%u ok=%d\n", movie.frames, movie.samples, ok);
done:
    service_camera_suspend();
    fresh = false;
    if (workspace) heap_caps_free(workspace);
    if (pixels) heap_caps_free(pixels);
    rb_set_transient(ok ? "已保存" : "录像失败");
    g_rb.state = RB_STATE_IDLE;
    vTaskDelete(NULL);
}

void video_toggle(void)
{
    if (g_rb.state == RB_STATE_VIDEO) {
        stopping = true;
    } else if (g_rb.state == RB_STATE_IDLE) {
        if (!g_rb.sd_ok || !g_rb.audio_ok) {
            rb_set_transient("设备异常");
            return;
        }
        stopping = false;
        g_rb.rec_start_ms = rb_now_ms();
        g_rb.state = RB_STATE_VIDEO;
        if (xTaskCreate(capture, "video", 12288, NULL, 4, NULL) != pdPASS) {
            g_rb.state = RB_STATE_IDLE;
            rb_set_transient("内存不足");
        }
    }
}

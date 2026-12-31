#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#define TAG "recordbox"
#include "lisa_log.h"

#include "lisa_device.h"
#include "lisa_display.h"
#include "board.h"

#include "lvgl.h"
#include "lv_port_disp.h"
#include "extra/others/snapshot/lv_snapshot.h"

#include "FreeRTOS.h"
#include "task.h"
#include "semphr.h"

#include "shell.h"
#include "adb_shell.h"
#include "sysheap.h"
#include "app_state.h"
#include "ui.h"
#include "portal.h"

extern int lisa_shell_init(void);
extern int recordbox_usb_start_async(void);

static lisa_device_t *s_display;

static int display_hw_init(void)
{
    lisa_device_t *spi_dev;
    lisa_device_t *gpioa_dev;
    lisa_device_t *gpiob_dev;
    lisa_display_config_t cfg;

    s_display = lisa_device_get("display");
    if (!s_display || !lisa_device_ready(s_display)) {
        LOGE("display device not ready");
        return -1;
    }

    spi_dev = lisa_device_get("spi0");
    gpioa_dev = lisa_device_get("gpioa");
    gpiob_dev = lisa_device_get("gpiob");
    if (!spi_dev || !gpioa_dev || !gpiob_dev) {
        LOGE("display dependency device missing");
        return -1;
    }

    memset(&cfg, 0, sizeof(cfg));
    cfg.bus_type = LISA_DISPLAY_BUS_SPI_4WIRE;
    cfg.bus_config.spi_4wire.spi_dev = spi_dev;
    cfg.bus_config.spi_4wire.spi_freq = 50 * 1000 * 1000;
    cfg.bus_config.spi_4wire.cs_gpio = gpioa_dev;
    cfg.bus_config.spi_4wire.cs_pin = LCD_CS_PIN;
    cfg.bus_config.spi_4wire.dc_gpio = gpioa_dev;
    cfg.bus_config.spi_4wire.dc_pin = LCD_CD_PIN;
    cfg.te_gpio = gpioa_dev;
    cfg.te_pin = LCD_TE_PIN;
    cfg.backlight.type = LISA_DISPLAY_BACKLIGHT_TYPE_PWM;
    cfg.backlight.blacklight_polarity = LISA_DISPLAY_BLACKLIGHT_POLARITY_HIGH;
    cfg.backlight.config.pwm.dev = lisa_device_get("pwm0");
    cfg.backlight.config.pwm.channel = 1;
    cfg.backlight.config.pwm.freq = 2000;
    cfg.rst_gpio = gpiob_dev;
    cfg.rst_pin = LCD_RST_PIN;

    if (lisa_display_attach_bus(s_display, &cfg) != 0) {
        LOGE("display attach bus failed");
        return -1;
    }

    lisa_display_blanking_on(s_display);
    lisa_display_set_brightness(s_display, 60);
    LOGI("display hw ready");
    return 0;
}

static lv_img_dsc_t *s_snap;
static SemaphoreHandle_t s_snap_done;
static SemaphoreHandle_t s_snap_release;
static volatile bool s_snap_req;

static int cmd_screencap(int argc, char **argv)
{
    (void)argc;
    (void)argv;

    if (s_snap_done == NULL) {
        return -1;
    }

    s_snap_req = true;
    if (xSemaphoreTake(s_snap_done, pdMS_TO_TICKS(3000)) != pdTRUE) {
        return -1;
    }

    lv_img_dsc_t *snap = s_snap;
    int ret = -1;
    if (snap != NULL && snap->data != NULL) {
        uint32_t w = snap->header.w;
        uint32_t h = snap->header.h;
        uint32_t n = w * h * 3;
        uint8_t *rgb = (uint8_t *)exram_malloc(4, n);
        if (rgb != NULL) {
            const lv_color_t *px = (const lv_color_t *)snap->data;
            uint32_t o = 0;
            for (uint32_t i = 0; i < w * h; i++) {
                lv_color32_t c = { .full = lv_color_to32(px[i]) };
                rgb[o++] = (uint8_t)LV_COLOR_GET_R32(c);
                rgb[o++] = (uint8_t)LV_COLOR_GET_G32(c);
                rgb[o++] = (uint8_t)LV_COLOR_GET_B32(c);
            }
            lisa_log_backend_pause("adb_shell");
            ret = adb_shell_write_binary(rgb, (int)n);
            lisa_log_backend_resume("adb_shell");
            exram_free(rgb);
        }
    }

    xSemaphoreGive(s_snap_release);
    return ret;
}

SHELL_EXPORT_CMD(SHELL_CMD_PERMISSION(0) | SHELL_CMD_TYPE(SHELL_TYPE_CMD_MAIN) |
                     SHELL_CMD_DISABLE_RETURN,
                 screencap, cmd_screencap, capture current LVGL screen as raw RGB888 (w*h*3));

static void ui_task(void *arg)
{
    (void)arg;
    uint32_t last_update = 0;
    bool blank = false;
    g_rb.brightness = 60;

    for (;;) {
        if (s_snap_req) {
            s_snap_req = false;
            s_snap = lv_snapshot_take(lv_scr_act(), LV_IMG_CF_TRUE_COLOR);
            xSemaphoreGive(s_snap_done);
            xSemaphoreTake(s_snap_release, portMAX_DELAY);
            if (s_snap != NULL) {
                lv_snapshot_free(s_snap);
                s_snap = NULL;
            }
        }
        uint32_t now = rb_now_ms();
        uint32_t idle = now - g_rb.last_input_ms;
        uint32_t timeout = g_rb.timeout_sec * 1000u;
        if ((int32_t)idle < 0) idle = 0;
        if (timeout && idle >= timeout) g_rb.sleeping = true;
        uint8_t brightness = 60;
        if (g_rb.sleeping) brightness = 0;
        else if (timeout && idle >= timeout / 2) {
            uint32_t fade = idle - timeout / 2;
            brightness = fade >= 800 ? 12 : 60 - fade * 48 / 800;
        }
        if (blank && !g_rb.sleeping) {
            lisa_display_blanking_off(s_display);
            blank = false;
        }
        if (g_rb.brightness != brightness && !lisa_display_set_brightness(s_display, brightness)) {
            g_rb.brightness = brightness;
        }
        if (!blank && g_rb.sleeping) {
            lisa_display_blanking_on(s_display);
            blank = true;
        }
        if (blank) {
            vTaskDelay(pdMS_TO_TICKS(40));
            continue;
        }
        if (now - last_update >= 33u) {
            last_update = now;
            ui_update();
        }
        lv_task_handler();
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

int main(int argc, char **argv)
{
    (void)argc;
    (void)argv;

    LOGI("RecordBox starting...");

    bool display_ok = display_hw_init() == 0;
    if (!display_ok) {
        LOGE("display init failed");
    } else {
        s_snap_done = xSemaphoreCreateBinary();
        s_snap_release = xSemaphoreCreateBinary();
        lv_init();
        lv_port_disp_init(s_display);
        ui_init();
        lisa_display_blanking_off(s_display);
    }

    lisa_shell_init();
    recordbox_usb_start_async();
    rb_recorder_init();

    if (display_ok && xTaskCreate(ui_task, "ui", 4096, NULL, 5, NULL) != pdPASS) {
        LOGE("ui task create failed");
    }

    LOGI("RecordBox init done");
    portal_init();
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
    return 0;
}

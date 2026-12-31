#include <stdio.h>
#include <string.h>
#include <time.h>
#include "lvgl.h"
#include "app_state.h"
#include "portal.h"
#include "ui.h"
#include "video.h"
#include "sysheap.h"
#include "lisa_adc.h"
#include "lisa_gpio.h"
#include "pinmux.h"

extern const lv_font_t lv_font_notosans_cs_medium_14;
extern lv_font_t lv_font_rubik_bold_64_ascii;

#define INK 0x101317
#define WHITE 0xf3f3e9
#define MINT 0xc1fa6a
#define GREY 0x9ca5aa
#define RED 0xff6254
#define BARS 35

static lv_obj_t *face, *panel, *date_label, *state, *hour, *minute, *seconds;
static lv_obj_t *weather, *detail, *bars[BARS], *qr, *info, *password;
static lv_obj_t *badge, *progress_bar, *battery_text, *battery_fill;
static lisa_device_t *battery_adc, *usb_detect;
static lv_obj_t *viewfinder, *video_time, *view, *shutdown_label;
static lv_img_dsc_t frame = {.header.cf=LV_IMG_CF_TRUE_COLOR, .header.w=160, .header.h=120, .data_size=38400};
static int page = -1;
static uint32_t last_second, last_sample, boot_ms;
static uint8_t history[BARS];

static lv_obj_t *block(lv_obj_t *parent, int left, int top, int width, int height, int radius, unsigned color)
{
    lv_obj_t *obj = lv_obj_create(parent);
    lv_obj_remove_style_all(obj);
    lv_obj_clear_flag(obj, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_pos(obj, left, top);
    lv_obj_set_size(obj, width, height);
    lv_obj_set_style_radius(obj, radius, 0);
    lv_obj_set_style_bg_color(obj, lv_color_hex(color), 0);
    lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, 0);
    return obj;
}

static lv_obj_t *label(lv_obj_t *parent, const lv_font_t *font, unsigned color,
                       lv_align_t align, int left, int top, const char *text)
{
    lv_obj_t *obj = lv_label_create(parent);
    lv_obj_set_style_text_color(obj, lv_color_hex(color), 0);
    lv_obj_set_style_text_font(obj, font, 0);
    lv_label_set_text(obj, text);
    lv_obj_align(obj, align, left, top);
    return obj;
}

static int battery_percent(void)
{
    static const uint16_t curves[][11] = {
        {3010, 3424, 3544, 3671, 3717, 3740, 3764, 3813, 3845, 3869, 4000},
        {3257, 3667, 3737, 3820, 3903, 3952, 3979, 4001, 4023, 4060, 4100}
    };
    static uint16_t samples[5];
    static unsigned count, cursor;
    static int last_usb = -1;
    uint16_t raw;
    if (!battery_adc || !usb_detect || lisa_adc_read(battery_adc, 3, &raw) != LISA_DEVICE_OK) return -1;
    int usb = lisa_gpio_read_pin(usb_detect, USB_DET_PIN);
    unsigned millivolts = LISA_ADC_RAW_TO_MV(raw, 3600, LISA_ADC_RESOLUTION_10BIT) * 5u / 2u;
    if (usb < 0 || millivolts < 2000 || millivolts > 4500) return -1;
    if (usb != last_usb) {
        last_usb = usb;
        count = cursor = 0;
    }
    samples[cursor] = millivolts;
    cursor = (cursor + 1) % 5;
    if (count < 5) count++;
    unsigned sum = 0;
    for (unsigned index = 0; index < count; index++) sum += samples[index];
    unsigned voltage = sum / count;
    const uint16_t *curve = curves[usb == LISA_GPIO_HIGH];
    if (voltage <= curve[0]) return 0;
    for (unsigned step = 1; step <= 10; step++) {
        if (voltage <= curve[step]) {
            unsigned lower = curve[step-1];
            return (step-1)*10 + (voltage-lower)*10 / (curve[step]-lower);
        }
    }
    return 100;
}

static void battery_update(uint32_t now)
{
    static uint32_t sampled;
    static int previous = -2;
    if (previous != -2 && now - sampled < 3000) return;
    sampled = now;
    int percent = battery_percent();
    if (percent == previous) return;
    previous = percent;
    unsigned color = percent < 0 ? GREY : percent <= 15 ? RED : percent <= 30 ? 0xffc45c : MINT;
    lv_obj_set_style_text_color(battery_text, lv_color_hex(color), 0);
    lv_obj_set_style_bg_color(battery_fill, lv_color_hex(color), 0);
    if (percent < 0) lv_label_set_text(battery_text, "--%");
    else lv_label_set_text_fmt(battery_text, "%d%%", percent);
    lv_obj_set_width(battery_fill, percent > 0 ? (percent * 20 + 99) / 100 : 0);
}

static void slide(void *obj, int32_t value)
{
    lv_obj_set_y(obj, value);
}

static void reveal(lv_obj_t *obj)
{
    lv_anim_t anim;
    lv_anim_init(&anim);
    lv_anim_set_var(&anim, obj);
    lv_anim_set_values(&anim, 46, 0);
    lv_anim_set_time(&anim, 330);
    lv_anim_set_exec_cb(&anim, slide);
    lv_anim_set_path_cb(&anim, lv_anim_path_overshoot);
    lv_obj_clear_flag(obj, LV_OBJ_FLAG_HIDDEN);
    lv_anim_start(&anim);
}

void ui_init(void)
{
    boot_ms = rb_now_ms();
    lv_obj_t *screen = lv_scr_act();
    lv_obj_clear_flag(screen, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(screen, lv_color_hex(INK), 0);
    face = block(screen, 0, 0, 240, 240, 0, INK);
    date_label = label(face, &lv_font_notosans_cs_medium_14, WHITE, LV_ALIGN_TOP_LEFT, 14, 14, "");
    state = label(face, &lv_font_notosans_cs_medium_14, MINT, LV_ALIGN_TOP_LEFT, 14, 14, "");
    battery_adc = lisa_device_get("adc0");
    usb_detect = lisa_device_get(USB_DET_DEVICE_NAME);
    lisa_adc_channel_config_t config = {.reference = LISA_ADC_REF_VDD_3V6, .resolution = LISA_ADC_RESOLUTION_10BIT};
    if (!battery_adc || !lisa_device_ready(battery_adc) || lisa_adc_channel_setup(battery_adc, 3, &config) != LISA_DEVICE_OK) battery_adc = NULL;
    if (!usb_detect || !lisa_device_ready(usb_detect) || lisa_gpio_configure(usb_detect, USB_DET_PIN, LISA_GPIO_CONFIG_INPUT_PULLDOWN) != LISA_DEVICE_OK) usb_detect = NULL;
    battery_text = label(face, &lv_font_notosans_cs_medium_14, MINT, LV_ALIGN_TOP_RIGHT, -47, 14, "--%");
    block(face, 199, 18, 24, 13, 3, GREY);
    block(face, 200, 19, 22, 11, 2, INK);
    block(face, 224, 22, 2, 5, 1, GREY);
    battery_fill = block(face, 201, 20, 0, 9, 1, MINT);
    hour = label(face, &lv_font_rubik_bold_64_ascii, WHITE, LV_ALIGN_TOP_MID, -55, 48, "--");
    minute = label(face, &lv_font_rubik_bold_64_ascii, MINT, LV_ALIGN_TOP_MID, 55, 48, "--");
    block(face, 116, 70, 8, 8, 4, WHITE);
    block(face, 116, 94, 8, 8, 4, WHITE);
    for (int mark = 0; mark < 60; mark++) {
        block(face, 14 + mark * 212 / 59, 143, 2, mark % 5 ? 3 : 7, 1, 0x495058);
    }
    seconds = block(face, 14, 141, 3, 11, 1, MINT);
    badge = block(face, 14, 224, 8, 3, 1, MINT);
    progress_bar = block(face, 14, 224, 2, 3, 1, MINT);
    lv_obj_add_flag(progress_bar, LV_OBJ_FLAG_HIDDEN);
    weather = label(face, &lv_font_notosans_cs_medium_14, WHITE, LV_ALIGN_TOP_LEFT, 14, 165, "");
    detail = label(face, &lv_font_notosans_cs_medium_14, GREY, LV_ALIGN_BOTTOM_LEFT, 14, -27, "");
    for (int index = 0; index < BARS; index++) {
        bars[index] = block(face, 16 + index * 6, 177, 4, 4, 2, RED);
    }
    viewfinder = block(screen, 0, 0, 240, 240, 0, INK);
    lv_obj_add_flag(viewfinder, LV_OBJ_FLAG_HIDDEN);
    frame.data = exram_malloc(4, frame.data_size);
    view = lv_img_create(viewfinder);
    lv_obj_add_flag(view, LV_OBJ_FLAG_HIDDEN);
    label(viewfinder, &lv_font_notosans_cs_medium_14, RED, LV_ALIGN_TOP_LEFT, 10, 3, "录像中");
    video_time = label(viewfinder, &lv_font_notosans_cs_medium_14, WHITE, LV_ALIGN_TOP_RIGHT, -10, 3, "");
    label(viewfinder, &lv_font_notosans_cs_medium_14, WHITE, LV_ALIGN_BOTTOM_MID, 0, -3, "三击结束录像");
    shutdown_label = label(lv_layer_top(), &lv_font_notosans_cs_medium_14, WHITE, LV_ALIGN_CENTER, 0, 0, "正在关机");
    lv_obj_set_style_bg_color(shutdown_label, lv_color_hex(INK), 0);
    lv_obj_set_style_bg_opa(shutdown_label, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_all(shutdown_label, 24, 0);
    lv_obj_add_flag(shutdown_label, LV_OBJ_FLAG_HIDDEN);
    panel = block(screen, 0, 0, 240, 240, 0, WHITE);
    lv_obj_add_flag(panel, LV_OBJ_FLAG_HIDDEN);
    info = label(panel, &lv_font_notosans_cs_medium_14, INK, LV_ALIGN_TOP_MID, 0, 9, "");
    qr = lv_qrcode_create(panel, 140, lv_color_hex(INK), lv_color_hex(WHITE));
    lv_obj_align(qr, LV_ALIGN_TOP_MID, 0, 33);
    password = label(panel, &lv_font_notosans_cs_medium_14, INK, LV_ALIGN_TOP_MID, 0, 181, "");
    label(panel, &lv_font_notosans_cs_medium_14, INK, LV_ALIGN_BOTTOM_MID, 0, -10, "http://192.168.4.1");
}

void ui_update(void)
{
    uint32_t now = rb_now_ms();
    uint32_t clock = portal_time();
    bool recording = g_rb.state != RB_STATE_IDLE;
    if (g_rb.shutdown) lv_obj_clear_flag(shutdown_label, LV_OBJ_FLAG_HIDDEN);
    if (g_rb.state == RB_STATE_VIDEO) {
        if (page != 3) {
            page = 3;
            lv_obj_add_flag(view, LV_OBJ_FLAG_HIDDEN);
            lv_obj_clear_flag(viewfinder, LV_OBJ_FLAG_HIDDEN);
        }
        if (frame.data && video_preview((uint16_t *)frame.data)) {
            lv_img_set_src(view, &frame);
            lv_img_set_zoom(view, 384);
            lv_obj_center(view);
            lv_obj_clear_flag(view, LV_OBJ_FLAG_HIDDEN);
            lv_obj_invalidate(view);
        }
        unsigned seconds = (now - g_rb.rec_start_ms) / 1000;
        lv_label_set_text_fmt(video_time, "%02u:%02u", seconds / 60, seconds % 60);
        return;
    }
    if (page == 3) lv_obj_add_flag(viewfinder, LV_OBJ_FLAG_HIDDEN);
    int target = portal_visible() && !portal_busy() ? 2 : recording ? 1 : 0;
    bool changed = page != target;
    char line[64];
    if (changed) {
        page = target;
        lv_obj_add_flag(page == 2 ? face : panel, LV_OBJ_FLAG_HIDDEN);
        reveal(page == 2 ? panel : face);
        if (recording) lv_obj_add_flag(badge, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_clear_flag(badge, LV_OBJ_FLAG_HIDDEN);
        memset(history, 0, sizeof(history));
        for (int index = 0; index < BARS; index++) {
            if (recording) lv_obj_clear_flag(bars[index], LV_OBJ_FLAG_HIDDEN);
            else lv_obj_add_flag(bars[index], LV_OBJ_FLAG_HIDDEN);
        }
        lv_obj_set_style_text_color(state, lv_color_hex(recording ? RED : MINT), 0);
    }
    if (recording && now - last_sample >= 75) {
        last_sample = now;
        memmove(history, history + 1, BARS - 1);
        history[BARS - 1] = LV_MIN(39, g_rb.level / 5);
        for (int index = 0; index < BARS; index++) {
            int height = 4 + history[index];
            lv_obj_set_height(bars[index], height);
            lv_obj_set_y(bars[index], 178 - height / 2);
        }
    }
    portal_progress_t task = portal_progress();
    if (portal_busy() && !task.total) {
        unsigned phase = (now - task.started) % 2800;
        unsigned pulse = phase < 1400 ? phase : 2800 - phase;
        lv_obj_set_x(progress_bar, 14 + pulse * 164 / 1400);
        lv_obj_set_width(progress_bar, 48);
        lv_obj_set_style_bg_opa(progress_bar, 80 + pulse * 175 / 1400, 0);
    }
    if (!changed && now / 500 == last_second) return;
    last_second = now / 500;
    if (page == 2) {
        lv_label_set_text(info, portal_status());
        const char *pass = portal_password();
        if (strcmp(lv_label_get_text(password), pass)) {
            lv_label_set_text(password, pass);
            snprintf(line, sizeof(line), "WIFI:T:WPA;S:RecordBox;P:%s;;", pass);
            lv_qrcode_update(qr, line, strlen(line));
        }
        return;
    }
    battery_update(now);
    lv_obj_add_flag(progress_bar, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(badge, LV_OBJ_FLAG_HIDDEN);
    if (!clock) {
        uint32_t uptime = now - boot_ms;
        lv_label_set_text(date_label, "运行时长");
        lv_label_set_text_fmt(hour, "%02u", uptime / 3600000 % 100);
        lv_label_set_text_fmt(minute, "%02u", uptime / 60000 % 60);
        lv_obj_set_x(seconds, 14 + uptime / 1000 % 60 * 212 / 59);
    } else {
        time_t stamp = clock;
        struct tm parts;
        gmtime_r(&stamp, &parts);
        static const char *days[] = {"日", "一", "二", "三", "四", "五", "六"};
        snprintf(line, sizeof(line), "%d月%d日  周%s", parts.tm_mon + 1, parts.tm_mday, days[parts.tm_wday]);
        lv_label_set_text(date_label, line);
        lv_label_set_text_fmt(hour, "%02d", parts.tm_hour);
        lv_label_set_text_fmt(minute, "%02d", parts.tm_min);
        lv_obj_set_x(seconds, 14 + parts.tm_sec * 212 / 59);
    }
    if (recording) {
        lv_obj_add_flag(date_label, LV_OBJ_FLAG_HIDDEN);
        unsigned elapsed = (now - g_rb.rec_start_ms) / 1000;
        lv_label_set_text_fmt(state, "录音 %02u:%02u", elapsed / 60, elapsed % 60);
        lv_label_set_text(weather, "");
        lv_label_set_text(detail, "双击结束并保存");
    } else {
        const char *notice = rb_get_transient(line, sizeof(line)) ? line :
                             !g_rb.sd_ok ? "未插卡" : !g_rb.audio_ok ? "麦克风异常" : NULL;
        if (notice) lv_obj_add_flag(date_label, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_clear_flag(date_label, LV_OBJ_FLAG_HIDDEN);
        lv_label_set_text(state, notice ? notice : "");
        forecast_t forecast;
        unsigned today = clock / 86400;
        if (portal_busy()) {
            lv_label_set_text(weather, task.title ? task.title : "准备任务");
            if (task.total) {
                unsigned percent = (uint64_t)task.sent * 100 / task.total;
                unsigned sent = task.sent / 100000, total = task.total / 100000;
                lv_label_set_text_fmt(detail, "%u%%   %u.%u / %u.%u MB", percent, sent/10, sent%10, total/10, total%10);
                lv_obj_set_x(progress_bar, 14);
                lv_obj_set_style_bg_opa(progress_bar, LV_OPA_COVER, 0);
                lv_obj_set_width(progress_bar, percent * 212 / 100);
            } else {
                unsigned elapsed = (now - task.started) / 1000;
                lv_label_set_text_fmt(detail, "已等待  %02u:%02u", elapsed / 60, elapsed % 60);
            }
            lv_obj_clear_flag(progress_bar, LV_OBJ_FLAG_HIDDEN);
        } else if (portal_forecast(&forecast) && today >= forecast.days[0].day && today <= forecast.days[6].day) {
            unsigned first = today - forecast.days[0].day;
            unsigned index = first + now / 5000 % (7 - first);
            forecast_day_t *day = &forecast.days[index];
            time_t stamp = day->day * 86400;
            struct tm parts;
            gmtime_r(&stamp, &parts);
            lv_label_set_text_fmt(weather, "%s  %s", forecast.city, day->condition);
            lv_label_set_text_fmt(detail, "%02d/%02d     %d ~ %d°C", parts.tm_mon + 1, parts.tm_mday, day->low, day->high);
            lv_obj_set_width(badge, 8 + index * 34);
            lv_obj_clear_flag(badge, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_label_set_text(weather, clock ? "天气待更新" : "等待网络校时");
            lv_label_set_text(detail, "长按 2 秒打开手机管理");
        }
    }
}

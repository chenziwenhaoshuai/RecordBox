#ifndef RECORDBOX_APP_STATE_H
#define RECORDBOX_APP_STATE_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

typedef enum {
    RB_STATE_IDLE = 0,
    RB_STATE_RECORDING,
    RB_STATE_SAVING,
    RB_STATE_VIDEO,
} rb_state_t;

typedef struct {
    volatile rb_state_t state;
    volatile uint32_t rec_start_ms;      /* tick(ms) when recording started */
    volatile uint32_t rec_elapsed_ms;    /* final duration after stop */
    volatile uint32_t rec_bytes;         /* PCM bytes captured so far */
    volatile uint32_t level;             /* 0..1000 mic level for VU meter */
    volatile uint32_t cur_index;         /* REC_xxxx index being recorded/played */
    volatile uint32_t last_index;        /* highest existing REC_xxxx.WAV */
    volatile bool shutdown;
    volatile uint32_t segment_min;
    volatile uint8_t brightness;
    volatile bool sleeping;
    volatile uint32_t last_input_ms;
    volatile uint32_t timeout_sec;
    volatile bool sd_ok;
    volatile bool audio_ok;
    char transient[24];
    volatile uint32_t transient_until_ms;
} rb_shared_t;

extern rb_shared_t g_rb;

uint32_t rb_now_ms(void);
void rb_set_transient(const char *msg);
bool rb_get_transient(char *out, size_t out_len);

/* shell / debug hooks implemented by recorder.c */
void rb_recorder_init(void);
void rb_post_cmd(uint8_t evt);

enum {
    RB_EVT_VIDEO = 8,
    RB_EVT_POWER,
    RB_EVT_CLICK = 1,
    RB_EVT_DOUBLE_CLICK = 2,
    RB_EVT_LONG_HOLD = 3,
    RB_EVT_CMD_START_REC = 4,
    RB_EVT_CMD_STOP_REC = 5,
};

unsigned rb_audio_id(const char *name);
bool rb_audio_path(unsigned number, char path[64]);

#endif

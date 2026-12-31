#pragma once
#include <stdbool.h>
#include <stdint.h>
bool portal_visible(void);
uint32_t portal_time(void);
#include "cloud.h"
bool portal_forecast(forecast_t *out);
bool portal_busy(void);
typedef struct {
    const char *title;
    uint32_t started, sent, total;
} portal_progress_t;
portal_progress_t portal_progress(void);
void portal_upload(unsigned sent, unsigned total);
void portal_stage(const char *text);
void portal_init(void);
void portal_toggle(void);
const char *portal_status(void);
const char *portal_password(void);

#pragma once
#include <stdint.h>
uint32_t network_clock(void);
typedef struct {
    uint32_t day;
    int low, high;
    char condition[12];
} forecast_day_t;

typedef struct {
    char city[16];
    forecast_day_t days[7];
} forecast_t;

int fetch_weather(unsigned city, forecast_t *out);
int transcribe(unsigned number);
const char *transcription_error(void);

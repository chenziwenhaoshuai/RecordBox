#pragma once
#include <stdbool.h>
#include <stdint.h>
void video_toggle(void);
bool video_preview(uint16_t *pixels);
int rb_microphone_start(void);
void rb_microphone_stop(void);
unsigned rb_audio_read(uint8_t *dest, unsigned capacity);

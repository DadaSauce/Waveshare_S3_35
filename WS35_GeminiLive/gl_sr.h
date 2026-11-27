// gl_sr.h - "Hi ESP" wake word only (ESP-SR WakeNet), trimmed from ClockNest's cn_sr
// (itself from the ESP32 core's ESP_SR glue, core 3.3.12, Unlicense / CC0 by Espressif).
#pragma once
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#ifdef __cplusplus
extern "C" {
#endif

// fill: ESP-SR asks for 'len' bytes of 16 kHz 16-bit mono; block until they are there
typedef esp_err_t (*gl_sr_fill_cb)(void *arg, void *out, size_t len, size_t *bytes_read, uint32_t timeout_ms);
// wake: called from ESP-SR's task when the wake word is heard (keep it short)
typedef void (*gl_sr_wake_cb)(void *arg);

esp_err_t gl_sr_start(gl_sr_fill_cb fill_cb, void *fill_arg, gl_sr_wake_cb wake_cb, void *wake_arg);
const char *gl_sr_wake_word(void);   // the model's wake word name (after a good start)

#ifdef __cplusplus
}
#endif

// cn_sr.h - ClockNest's copy of the ESP32 core's speech-recognition glue
// (libraries/ESP_SR/src/esp32-hal-sr.h, core 3.3.x), renamed cn_sr_*.
// Own copy so the voice part can keep its memory in PSRAM (see cn_sr.c).
#pragma once
#include <stddef.h>
#include "esp_err.h"
#ifdef __cplusplus
extern "C" {
#endif

#define CN_SR_CMD_STR_LEN_MAX 64
typedef struct { int command_id; char str[CN_SR_CMD_STR_LEN_MAX]; } cn_sr_cmd_t;
typedef enum { CN_SR_EVENT_WAKEWORD, CN_SR_EVENT_WAKEWORD_CHANNEL, CN_SR_EVENT_COMMAND, CN_SR_EVENT_TIMEOUT } cn_sr_event_t;
typedef enum { CN_SR_MODE_OFF, CN_SR_MODE_WAKEWORD, CN_SR_MODE_COMMAND } cn_sr_mode_t;
typedef void (*cn_sr_event_cb)(void *arg, cn_sr_event_t event, int command_id, int phrase_id);
typedef esp_err_t (*cn_sr_fill_cb)(void *arg, void *out, size_t len, size_t *bytes_read, uint32_t timeout_ms);

// one mic channel ("M"), 16 kHz mono from fill_cb
esp_err_t cn_sr_start(cn_sr_fill_cb fill_cb, void *fill_arg, cn_sr_mode_t mode,
                      const cn_sr_cmd_t *cmds, size_t n_cmds, cn_sr_event_cb cb, void *cb_arg);
esp_err_t cn_sr_pause(void);
esp_err_t cn_sr_resume(void);
esp_err_t cn_sr_set_mode(cn_sr_mode_t mode);

#ifdef __cplusplus
}
#endif

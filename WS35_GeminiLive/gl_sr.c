// gl_sr.c - "Hi ESP" wake word only, trimmed from ClockNest's cn_sr.c (which is the
// ESP32 core's libraries/ESP_SR/src/esp32-hal-sr.c, core 3.3.12, Unlicense / CC0 by
// Espressif). No command recognition (MultiNet): after the wake word, Gemini listens.
//  - AFE memory mode "more PSRAM"; AEC, noise suppression, VAD and AGC off (one mic)
//  - task stacks in PSRAM
#include "sdkconfig.h"
#if CONFIG_IDF_TARGET_ESP32S3
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/idf_additions.h"
#include "esp_heap_caps.h"
#include "esp_afe_sr_models.h"
#include "esp_wn_iface.h"
#include "esp_wn_models.h"
#include "esp_afe_sr_iface.h"
#include "model_path.h"
#include "esp32-hal-log.h"
#include "gl_sr.h"

static const esp_afe_sr_iface_t *afe = NULL;
static esp_afe_sr_data_t *afe_data = NULL;
static gl_sr_fill_cb fill = NULL;  static void *fill_arg = NULL;
static gl_sr_wake_cb wake = NULL;  static void *wake_arg = NULL;
static char wake_name[48] = "";

static void feed_task(void *arg) {
  size_t got = 0;
  int chunk = afe->get_feed_chunksize(afe_data);
  int ch = afe->get_feed_channel_num(afe_data);
  int16_t *buf = heap_caps_malloc(chunk * sizeof(int16_t) * ch, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  if (!buf) { log_e("no memory for the wake word buffer"); vTaskDelete(NULL); }
  for (;;) {
    if (fill(fill_arg, buf, chunk * sizeof(int16_t), &got, portMAX_DELAY) != ESP_OK) { vTaskDelay(100); continue; }
    if (ch > 1)                                          // (one mic: spread to the AFE's channel count)
      for (int i = chunk - 1; i >= 0; i--)
        for (int f = ch - 1; f >= 0; f--) buf[i * ch + f] = f ? 0 : buf[i];
    afe->feed(afe_data, buf);
  }
}

static void detect_task(void *arg) {
  for (;;) {
    afe_fetch_result_t *res = afe->fetch(afe_data);
    if (!res || res->ret_value == ESP_FAIL) continue;
    if (res->wakeup_state == WAKENET_DETECTED && wake) wake(wake_arg);
  }
}

const char *gl_sr_wake_word(void) { return wake_name; }

esp_err_t gl_sr_start(gl_sr_fill_cb fill_cb, void *farg, gl_sr_wake_cb wake_cb, void *warg) {
  if (afe) return ESP_ERR_INVALID_STATE;
  fill = fill_cb; fill_arg = farg; wake = wake_cb; wake_arg = warg;
  srmodel_list_t *models = esp_srmodel_init("model");
  if (!models) return ESP_ERR_NOT_FOUND;                 // no voice model in flash
  afe_config_t *cfg = afe_config_init("M", models, AFE_TYPE_SR, AFE_MODE_LOW_COST);
  if (!cfg) return ESP_FAIL;
  cfg->memory_alloc_mode = AFE_MEMORY_ALLOC_MORE_PSRAM;   // keep the fast RAM for Wi-Fi / HTTPS
  cfg->aec_init = false;
  cfg->se_init = false;
  cfg->ns_init = false;
  cfg->vad_init = false;
  cfg->agc_init = false;
  if (cfg->wakenet_model_name) strlcpy(wake_name, cfg->wakenet_model_name, sizeof(wake_name));
  afe = esp_afe_handle_from_config(cfg);
  afe_data = afe->create_from_config(cfg);
  afe_config_free(cfg);
  if (!afe_data) { afe = NULL; return ESP_ERR_NO_MEM; }
  const UBaseType_t CAPS = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
  if (xTaskCreatePinnedToCoreWithCaps(feed_task, "SR Feed", 4 * 1024, NULL, 5, NULL, 0, CAPS) != pdPASS) return ESP_FAIL;
  if (xTaskCreatePinnedToCoreWithCaps(detect_task, "SR Detect", 8 * 1024, NULL, 5, NULL, 1, CAPS) != pdPASS) return ESP_FAIL;
  return ESP_OK;
}
#endif

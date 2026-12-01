// cn_sr.c - ClockNest's copy of the ESP32 core's speech-recognition glue
// (libraries/ESP_SR/src/esp32-hal-sr.c, core 3.3.12, Unlicense / CC0 by
// Espressif), trimmed and changed to save the fast internal RAM:
//  - AFE memory mode "more PSRAM"; noise suppression, VAD and AGC off
//    (one mic; the codec's gain is set by 'mic gain' / 'mic boost')
//  - the three task stacks live in PSRAM
//  - no stop (ClockNest only pauses it while asleep)
#include "sdkconfig.h"
#if CONFIG_IDF_TARGET_ESP32S3
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "freertos/idf_additions.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_mn_speech_commands.h"
#include "esp_process_sdkconfig.h"
#include "esp_afe_sr_models.h"
#include "esp_mn_models.h"
#include "esp_wn_iface.h"
#include "esp_wn_models.h"
#include "esp_afe_sr_iface.h"
#include "esp_mn_iface.h"
#include "model_path.h"
#include "flite_g2p.h"
#include "esp32-hal-log.h"
#include "cn_sr.h"

#define PAUSE_FEED    BIT3
#define PAUSE_DETECT  BIT4
#define RESUME_FEED   BIT5
#define RESUME_DETECT BIT6

typedef struct { wakenet_state_t wakenet_mode; esp_mn_state_t state; int command_id; int phrase_id; } sr_result_t;

typedef struct {
  model_iface_data_t *model_data;
  const esp_mn_iface_t *multinet;
  const esp_afe_sr_iface_t *afe_handle;
  esp_afe_sr_data_t *afe_data;
  int16_t *afe_in_buffer;
  cn_sr_mode_t mode;
  cn_sr_event_cb user_cb;
  void *user_cb_arg;
  cn_sr_fill_cb fill_cb;
  void *fill_cb_arg;
  TaskHandle_t feed_task, detect_task, handle_task;
  QueueHandle_t result_que;
  EventGroupHandle_t event_group;
} sr_data_t;

static srmodel_list_t *models = NULL;
static sr_data_t *g = NULL;

static void sr_handler_task(void *pv) {
  for (;;) {
    sr_result_t r;
    if (xQueueReceive(g->result_que, &r, portMAX_DELAY) != pdTRUE) continue;
    if (!g->user_cb) continue;
    if (r.wakenet_mode == WAKENET_DETECTED) g->user_cb(g->user_cb_arg, CN_SR_EVENT_WAKEWORD, -1, -1);
    else if (r.wakenet_mode == WAKENET_CHANNEL_VERIFIED) g->user_cb(g->user_cb_arg, CN_SR_EVENT_WAKEWORD_CHANNEL, r.command_id, -1);
    else if (r.state == ESP_MN_STATE_DETECTED) g->user_cb(g->user_cb_arg, CN_SR_EVENT_COMMAND, r.command_id, r.phrase_id);
    else if (r.state == ESP_MN_STATE_TIMEOUT) g->user_cb(g->user_cb_arg, CN_SR_EVENT_TIMEOUT, -1, -1);
  }
}

static void audio_feed_task(void *arg) {
  size_t got = 0;
  int chunk = g->afe_handle->get_feed_chunksize(g->afe_data);
  int ch = g->afe_handle->get_feed_channel_num(g->afe_data);
  int16_t *buf = heap_caps_malloc(chunk * sizeof(int16_t) * ch, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  if (!buf) esp_system_abort("No mem for audio buffer");
  g->afe_in_buffer = buf;
  for (;;) {
    EventBits_t bits = xEventGroupGetBits(g->event_group);
    if (PAUSE_FEED & bits) xEventGroupWaitBits(g->event_group, PAUSE_FEED | RESUME_FEED, 1, 1, portMAX_DELAY);
    if (g->fill_cb(g->fill_cb_arg, (char *)buf, chunk * sizeof(int16_t), &got, portMAX_DELAY) != ESP_OK) { vTaskDelay(100); continue; }
    if (ch > 1)                                          // (one mic: spread to the AFE's channel count)
      for (int i = chunk - 1; i >= 0; i--)
        for (int f = ch - 1; f >= 0; f--) buf[i * ch + f] = f ? 0 : buf[i];
    g->afe_handle->feed(g->afe_data, buf);
    vTaskDelay(2);
  }
}

static void audio_detect_task(void *arg) {
  for (;;) {
    EventBits_t bits = xEventGroupGetBits(g->event_group);
    if (PAUSE_DETECT & bits) xEventGroupWaitBits(g->event_group, PAUSE_DETECT | RESUME_DETECT, 1, 1, portMAX_DELAY);
    afe_fetch_result_t *res = g->afe_handle->fetch(g->afe_data);
    if (!res || res->ret_value == ESP_FAIL) continue;
    if (g->mode == CN_SR_MODE_WAKEWORD) {
      if (res->wakeup_state == WAKENET_DETECTED) {
        sr_result_t r = { WAKENET_DETECTED, ESP_MN_STATE_DETECTING, 0, 0 };
        xQueueSend(g->result_que, &r, 0);
      } else if (res->wakeup_state == WAKENET_CHANNEL_VERIFIED) {
        cn_sr_set_mode(CN_SR_MODE_OFF);
        sr_result_t r = { WAKENET_CHANNEL_VERIFIED, ESP_MN_STATE_DETECTING, res->trigger_channel_id, 0 };
        xQueueSend(g->result_que, &r, 0);
      }
    }
    if (g->mode == CN_SR_MODE_COMMAND && !g->multinet) {   // (no command recognizer loaded)
      cn_sr_set_mode(CN_SR_MODE_OFF);
      continue;
    }
    if (g->mode == CN_SR_MODE_COMMAND) {
      esp_mn_state_t st = g->multinet->detect(g->model_data, res->data);
      if (st == ESP_MN_STATE_DETECTING) continue;
      if (st == ESP_MN_STATE_TIMEOUT) {
        cn_sr_set_mode(CN_SR_MODE_OFF);
        sr_result_t r = { WAKENET_NO_DETECT, st, 0, 0 };
        xQueueSend(g->result_que, &r, 0);
        continue;
      }
      if (st == ESP_MN_STATE_DETECTED) {
        cn_sr_set_mode(CN_SR_MODE_OFF);
        esp_mn_results_t *mr = g->multinet->get_results(g->model_data);
        sr_result_t r = { WAKENET_NO_DETECT, st, mr->command_id[0], mr->phrase_id[0] };
        xQueueSend(g->result_que, &r, 0);
      }
    }
  }
}

esp_err_t cn_sr_set_mode(cn_sr_mode_t mode) {
  if (!g) return ESP_ERR_INVALID_STATE;
  if (mode == CN_SR_MODE_WAKEWORD) { if (g->mode != CN_SR_MODE_WAKEWORD) g->afe_handle->enable_wakenet(g->afe_data); }
  else if (g->mode == CN_SR_MODE_WAKEWORD) g->afe_handle->disable_wakenet(g->afe_data);
  g->mode = mode;
  return ESP_OK;
}

esp_err_t cn_sr_start(cn_sr_fill_cb fill_cb, void *fill_arg, cn_sr_mode_t mode,
                      const cn_sr_cmd_t *cmds, size_t n_cmds, cn_sr_event_cb cb, void *cb_arg) {
  if (g) return ESP_ERR_INVALID_STATE;
  g = heap_caps_calloc(1, sizeof(sr_data_t), MALLOC_CAP_8BIT);
  if (!g) return ESP_ERR_NO_MEM;
  g->result_que = xQueueCreate(3, sizeof(sr_result_t));
  g->event_group = xEventGroupCreate();
  if (!g->result_que || !g->event_group) return ESP_ERR_NO_MEM;
  g->user_cb = cb; g->user_cb_arg = cb_arg;
  g->fill_cb = fill_cb; g->fill_cb_arg = fill_arg;
  g->mode = mode;

  models = esp_srmodel_init("model");
  if (!models) return ESP_ERR_NOT_FOUND;
  afe_config_t *cfg = afe_config_init("M", models, AFE_TYPE_SR, AFE_MODE_LOW_COST);
  if (!cfg) return ESP_FAIL;
  cfg->memory_alloc_mode = AFE_MEMORY_ALLOC_MORE_PSRAM;   // keep the fast RAM for Wi-Fi / HTTPS
  cfg->aec_init = false;
  cfg->se_init = false;
  cfg->ns_init = false;
  cfg->vad_init = false;
  cfg->agc_init = false;
  g->afe_handle = esp_afe_handle_from_config(cfg);
  g->afe_data = g->afe_handle->create_from_config(cfg);
  afe_config_free(cfg);
  if (!g->afe_data) return ESP_ERR_NO_MEM;

  if (n_cmds) {                                             // (ClockNest 1.8.2: none - wake word only, no MultiNet)
    char *mn_name = esp_srmodel_filter(models, ESP_MN_PREFIX, ESP_MN_ENGLISH);
    g->multinet = esp_mn_handle_from_name(mn_name);
    g->model_data = g->multinet->create(mn_name, 5760);     // 5.76 s to ask the question
    if (!g->model_data) return ESP_ERR_NO_MEM;
    esp_mn_commands_alloc((esp_mn_iface_t *)g->multinet, g->model_data);
    for (size_t i = 0; i < n_cmds; i++) {
      char *ph = flite_g2p(cmds[i].str, 1);
      if (!ph) { log_e("no phonemes for '%s'", cmds[i].str); continue; }
      esp_mn_commands_phoneme_add(cmds[i].command_id, cmds[i].str, ph);
      free(ph);
    }
    esp_mn_commands_update();
  }

  // task stacks in PSRAM (allowed by this core's FreeRTOS settings)
  const UBaseType_t STACK_CAPS = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
  if (xTaskCreatePinnedToCoreWithCaps(audio_feed_task, "SR Feed", 4 * 1024, NULL, 5, &g->feed_task, 0, STACK_CAPS) != pdPASS) return ESP_FAIL;
  vTaskDelay(10);
  if (xTaskCreatePinnedToCoreWithCaps(audio_detect_task, "SR Detect", 8 * 1024, NULL, 5, &g->detect_task, 1, STACK_CAPS) != pdPASS) return ESP_FAIL;
  if (xTaskCreatePinnedToCoreWithCaps(sr_handler_task, "SR Handler", 6 * 1024, NULL, configMAX_PRIORITIES - 1, &g->handle_task, 1, STACK_CAPS) != pdPASS) return ESP_FAIL;
  return ESP_OK;
}

esp_err_t cn_sr_pause(void) {
  if (!g) return ESP_ERR_INVALID_STATE;
  xEventGroupSetBits(g->event_group, PAUSE_FEED | PAUSE_DETECT);
  return ESP_OK;
}
esp_err_t cn_sr_resume(void) {
  if (!g) return ESP_ERR_INVALID_STATE;
  xEventGroupSetBits(g->event_group, RESUME_FEED | RESUME_DETECT);
  return ESP_OK;
}
#endif

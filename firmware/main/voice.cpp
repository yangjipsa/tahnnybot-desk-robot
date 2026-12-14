// Mic -> ESP-SR AFE (VAD + "Jarvis" WakeNet) + our "Tahnny" model -> wake actions and voice-question recording.
#include "voice.hpp"

#include <string.h>

#include "driver/i2s_pdm.h"
#include "esp_afe_config.h"
#include "esp_afe_sr_iface.h"
#include "esp_afe_sr_models.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_wn_iface.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"
#include "model_path.h"

#include "eye.hpp"
#include "llm.hpp"
#include "audio.hpp"
#include "wakeword.hpp"
#include "nvs.h"

static const char *TAG = "voice";

#define MIC_CLK_GPIO   42 // XIAO ESP32S3 Sense PDM microphone
#define MIC_DATA_GPIO  41
#define SAMPLE_RATE    16000
#define REC_MAX_MS     8000
#define REC_NO_SPEECH_MS 5000   // give up if nothing is said after the wake word
#define REC_END_SILENCE_MS 1200 // speech then this much silence = end of question
#define TAHNNY_ALWAYS_PHOTO false // true = old behaviour (every "Tahnny" question takes a photo first)
#define REC_GRACE_MS 500        // ignore the tail of the wake word itself
#define REC_MIN_SPEECH_MS 300   // this much speech before we treat the user as talking
#define WN_ASK         "jarvis"

static i2s_chan_handle_t rx = nullptr;
static const esp_afe_sr_iface_t *afe = nullptr;
static esp_afe_sr_data_t *afe_data = nullptr;
static int ask_index = 0; // wakenet_model_index of "Jarvis" (1-based)
static bool tahnny_ok = false;

static esp_err_t mic_init()
{
    i2s_chan_config_t cc = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    ESP_RETURN_ON_ERROR(i2s_new_channel(&cc, nullptr, &rx), TAG, "i2s channel");
    i2s_pdm_rx_config_t pc = {};
    pc.clk_cfg = I2S_PDM_RX_CLK_DEFAULT_CONFIG(SAMPLE_RATE);
    pc.slot_cfg = I2S_PDM_RX_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_MONO);
    pc.gpio_cfg.clk = (gpio_num_t)MIC_CLK_GPIO;
    pc.gpio_cfg.din = (gpio_num_t)MIC_DATA_GPIO;
    ESP_RETURN_ON_ERROR(i2s_channel_init_pdm_rx_mode(rx, &pc), TAG, "pdm rx");
    return i2s_channel_enable(rx);
}

static void feed_task(void *)
{
    const int n = afe->get_feed_chunksize(afe_data) * afe->get_feed_channel_num(afe_data);
    auto *buf = (int16_t *)heap_caps_malloc(n * sizeof(int16_t), MALLOC_CAP_INTERNAL);
    size_t got = 0;
    while (true) {
        if (i2s_channel_read(rx, buf, n * sizeof(int16_t), &got, portMAX_DELAY) == ESP_OK) {
            afe->feed(afe_data, buf);
        }
    }
}

static void detect_task(void *)
{
    bool recording = false, heard_speech = false, with_photo = false, was_speaking = false;
    int64_t rec_start = 0, last_speech = 0, speech_us = 0, prev = 0;
    const size_t rec_cap = SAMPLE_RATE * 2 * REC_MAX_MS / 1000;
    uint8_t *rec = nullptr;
    size_t rec_len = 0;
    int64_t level_t = 0;
    float level_max = -100;
    float rec_peak = -100; // loudest AFE frame while recording (diagnostics)
    int vad_frames = 0, rec_frames = 0;

    while (true) {
        afe_fetch_result_t *r = afe->fetch(afe_data);
        if (!r || r->ret_value == ESP_FAIL) continue;
        int64_t now = esp_timer_get_time();

        if (r->data_volume > level_max) level_max = r->data_volume;
        if (now - level_t > 30000000) { // occasional mic sanity log (+ how close "Tahnny" came, for tuning)
            ESP_LOGI(TAG, "mic peak level %.0f dBFS, tahnny peak %.2f (last 30 s)", level_max, ww_peak());
            level_max = -100, level_t = now;
        }

        if (!recording && audio_speaking()) { // our own voice: no wake words
            was_speaking = true;
            continue;
        }
        if (was_speaking) was_speaking = false, ww_reset();
        if (!recording) {
            bool tahnny = tahnny_ok && ww_feed((const int16_t *)r->data, r->data_size / sizeof(int16_t));
            bool jarvis = r->wakeup_state == WAKENET_DETECTED && r->wakenet_model_index == ask_index;
            if (tahnny || jarvis) {
                rec = (uint8_t *)heap_caps_malloc(rec_cap, MALLOC_CAP_SPIRAM);
                if (!rec) continue;
                // Owner 2026-11-21: "Tahnny" is a plain question too; the model asks for a photo when the question is
                // about what is in front of it ("what is this" -> need_photo -> countdown -> asked again with the photo).
                with_photo = tahnny && TAHNNY_ALWAYS_PHOTO;
                ESP_LOGI(TAG, "WAKE: %s -> listening for a question", tahnny ? "\"Tahnny\"" : "\"Jarvis\"");
                eye_show(":O", REC_MAX_MS + 1000); // listening face + level ring: "talk now"
                eye_listen(true);
                audio_wake(); // owner 2026-11-24: an audible reply when called
                afe->disable_wakenet(afe_data);
                recording = true, heard_speech = false, rec_len = 0, speech_us = 0;
                rec_peak = -100, vad_frames = 0, rec_frames = 0;
                rec_start = last_speech = prev = now;
            }
            continue;
        }
        if (!recording) continue;

        size_t n = r->data_size;
        if (rec_len + n > rec_cap) n = rec_cap - rec_len;
        memcpy(rec + rec_len, r->data, n);
        rec_len += n;
        eye_listen_level(r->data_volume);
        if (r->data_volume > rec_peak) rec_peak = r->data_volume;
        rec_frames++;
        if (r->vad_state == VAD_SPEECH) vad_frames++;
        bool past_grace = now - rec_start > REC_GRACE_MS * 1000LL;
        if (past_grace && r->vad_state == VAD_SPEECH) {
            speech_us += now - prev;
            last_speech = now;
            if (speech_us > REC_MIN_SPEECH_MS * 1000LL) heard_speech = true;
        }
        prev = now;

        int64_t elapsed = (now - rec_start) / 1000, quiet = (now - last_speech) / 1000;
        bool done = (heard_speech && quiet > REC_END_SILENCE_MS) || elapsed >= REC_MAX_MS || rec_len >= rec_cap;
        bool nothing = !heard_speech && elapsed >= REC_NO_SPEECH_MS;
        if (!done && !nothing) continue;

        recording = false;
        ESP_LOGI(TAG, "recording: %lld ms, VAD speech %d/%d frames, speech after grace %lld ms, peak %.0f dBFS",
                 elapsed, vad_frames, rec_frames, speech_us / 1000, rec_peak);
        eye_listen(false);
        afe->enable_wakenet(afe_data);
        ww_reset();
        if (nothing) {
            ESP_LOGI(TAG, "no speech after the wake word, cancelled");
            eye_show("._.", 1500);
            free(rec);
        } else {
            ESP_LOGI(TAG, "question recorded: %.1f s", rec_len / (SAMPLE_RATE * 2.f));
            audio_think();
            eye_show("-_-", 30000); // thinking face right away (the LLM task used to set it a moment later, sometimes never visibly)
            if (!llm_ask_audio((int16_t *)rec, rec_len, with_photo)) { // takes ownership on success
                ESP_LOGW(TAG, "LLM busy, question dropped");
                free(rec);
            }
        }
        rec = nullptr;
    }
}

esp_err_t voice_start()
{
    srmodel_list_t *models = esp_srmodel_init("model");
    char *wn_ask = models ? esp_srmodel_filter(models, ESP_WN_PREFIX, WN_ASK) : nullptr;
    if (!wn_ask) {
        ESP_LOGE(TAG, "wake word model not found in the \"model\" partition");
        return ESP_ERR_NOT_FOUND;
    }
    ESP_RETURN_ON_ERROR(mic_init(), TAG, "mic");

    afe_config_t *cfg = afe_config_init("M", models, AFE_TYPE_SR, AFE_MODE_LOW_COST);
    cfg->wakenet_model_name = wn_ask;
    cfg->wakenet_mode = DET_MODE_90;
    cfg->aec_init = false; // no speaker, nothing to cancel
    cfg->vad_init = true;
    cfg->afe_perferred_core = 1;
    cfg->memory_alloc_mode = AFE_MEMORY_ALLOC_MORE_PSRAM;
    afe = esp_afe_handle_from_config(cfg);
    afe_data = afe->create_from_config(cfg);
    afe_config_free(cfg);
    if (!afe_data) return ESP_FAIL;
    ask_index = 1;
    tahnny_ok = ww_init();
    {   // cutoff saved by "@WAKE thr x" (main.cpp)
        nvs_handle_t h;
        int32_t t = 0;
        if (nvs_open("tune", NVS_READONLY, &h) == ESP_OK) {
            if (nvs_get_i32(h, "wake_thr", &t) == ESP_OK) ww_set_cutoff(t / 100.0f);
            nvs_close(h);
        }
        ESP_LOGI(TAG, "Tahnny cutoff %.2f", ww_cutoff());
    }

    // both on CPU1 with the other non-camera work; above the face renderer so audio never starves
    // stacks in PSRAM: neither task writes flash, and internal RAM is nearly used up by AFE + Wi-Fi + camera
    xTaskCreatePinnedToCoreWithCaps(feed_task, "mic_feed", 4096, nullptr, 6, nullptr, 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    xTaskCreatePinnedToCoreWithCaps(detect_task, "voice", 10240, nullptr, 5, nullptr, 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    ESP_LOGI(TAG, "listening: \"Tahnny\" = photo question%s, \"Jarvis\" = question (%s)",
             tahnny_ok ? "" : " (MODEL FAILED)", wn_ask);
    return ESP_OK;
}

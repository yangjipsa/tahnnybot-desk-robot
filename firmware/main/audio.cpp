#include "esp_attr.h"
// Speaker test sounds (2026-11-08). MAX98357A on I2S1, 16 kHz 16-bit stereo (both slots carry the same sample:
// SD_MODE via R12 1M = (L+R)/2 mode, so a single slot would be -6 dB).
// Speaker = 20 mm 8 ohm 1 W (owner 2026-10-29). At 5 V and the default 9 dB gain the amp reaches ~1.6 W at full scale,
// so the sample amplitude is capped: AMP_CAP = 0.5 of full scale (~0.4 W, -6 dB) at volume 100.
#include "audio.hpp"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "driver/i2s_std.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "nvs.h"

static const char *TAG = "audio";

#define PIN_DIN   GPIO_NUM_4
#define PIN_BCLK  GPIO_NUM_5
#define PIN_LRC   GPIO_NUM_6
#define RATE      16000
#define AMP_CAP   0.5f // fraction of full scale at volume 100 (1 W speaker, see above)
#define FADE_MS   5    // raised-cosine edges against clicks
#define CHUNK     256  // stereo frames per write

struct Note {
    float hz0, hz1; // start / end frequency (chirp if different); 0 = silence
    int ms;
    bool bell; // music-box tone: soft 2nd harmonic + exponential decay (cute event sounds)
};

static i2s_chan_handle_t s_tx;
static QueueHandle_t s_q;
static volatile int s_vol = 60; // 0..100 ("@SND vol", kept in NVS "snd"/"vol")
static volatile bool s_say = true; // speak answers ("@SND say on|off", NVS "snd"/"say")
static char s_voice[24] = "Puck";  // TTS voice name ("@SND voice <name>", NVS "snd"/"voice")
static volatile bool s_speaking = false; // speech being fetched or played: the wake words are muted meanwhile
static void *s_pcm_block;                // malloc'd block that holds the speech (freed after playing)
static const int16_t *s_pcm;
static volatile size_t s_pcm_n; // samples decoded so far
static volatile bool s_pcm_done, s_pcm_fail;
static int s_pcm_rate;
static volatile int s_pitch = 122; // speech played this % faster and higher: small, cute voice ("@SND pitch", NVS)
static volatile int s_wake = 1; // wake reply sound: 0 = off, 1..3 ("@SND wake n", NVS "snd"/"wake")

static void play_note(const Note &n, int16_t *buf)
{
    int total = RATE * n.ms / 1000, fade = RATE * FADE_MS / 1000;
    float amp = 32767.0f * AMP_CAP * s_vol / 100.0f, ph = 0;
    for (int i0 = 0; i0 < total; i0 += CHUNK) {
        int cnt = total - i0 < CHUNK ? total - i0 : CHUNK;
        for (int k = 0; k < cnt; k++) {
            int i = i0 + k;
            float hz = n.hz0 + (n.hz1 - n.hz0) * i / (float)total;
            float env = 1.0f;
            if (i < fade) env = 0.5f - 0.5f * cosf((float)M_PI * i / fade);
            else if (total - i < fade) env = 0.5f - 0.5f * cosf((float)M_PI * (total - i) / fade);
            float w = sinf(ph);
            if (n.bell) w = (0.8f * w + 0.2f * sinf(2 * ph)) * expf(-3.0f * i / total);
            int16_t v = hz > 0 ? (int16_t)(amp * env * w) : 0;
            ph += 2 * (float)M_PI * hz / RATE;
            if (ph > 2 * (float)M_PI) ph -= 2 * (float)M_PI;
            buf[2 * k] = buf[2 * k + 1] = v;
        }
        size_t wr;
        i2s_channel_write(s_tx, buf, cnt * 4, &wr, portMAX_DELAY);
    }
}

// Speech: mono 16-bit PCM at any rate, resampled to RATE (linear). The buffer may still be filling while we play
// (the LLM task decodes the download into it): s_pcm_n grows until s_pcm_done. If we catch up we play silence and wait.
static void play_pcm(int16_t *buf)
{
    const int16_t *p = s_pcm;
    int peak = 4000; // gain from what has arrived so far (the lead); later louder parts are clamped
    for (size_t i = 0, n = s_pcm_n; i < n; i++) {
        int v = p[i] < 0 ? -p[i] : p[i];
        if (v > peak) peak = v;
    }
    float top = 32767.0f * AMP_CAP * s_vol / 100.0f, gain = top / peak;
    size_t out = 0;
    while (s_speaking) {
        size_t n = s_pcm_n;
        bool done = s_pcm_done;
        int cnt = 0;
        for (; cnt < CHUNK; cnt++) {
            uint64_t pos = (uint64_t)(out + cnt) * s_pcm_rate * 256 / RATE; // 24.8 fixed point source position
            size_t a = pos >> 8;
            if (a + 1 >= n) break;
            int f = pos & 255;
            float v = gain * (p[a] + (p[a + 1] - p[a]) * f / 256);
            buf[2 * cnt] = buf[2 * cnt + 1] = (int16_t)(v > top ? top : v < -top ? -top : v);
        }
        if (cnt == 0 && done) break;
        out += cnt;
        for (; cnt < CHUNK; cnt++) buf[2 * cnt] = buf[2 * cnt + 1] = 0; // underrun or tail: silence
        size_t wr;
        i2s_channel_write(s_tx, buf, CHUNK * 4, &wr, portMAX_DELAY);
    }
    while (!s_pcm_done) vTaskDelay(pdMS_TO_TICKS(20)); // stopped early: the writer still owns the buffer
}

static void audio_task(void *)
{
    EXT_RAM_BSS_ATTR static int16_t buf[CHUNK * 2]; // PSRAM: i2s_channel_write copies it into its DMA buffers
    Note n;
    for (;;) {
        xQueueReceive(s_q, &n, portMAX_DELAY);
        i2s_channel_enable(s_tx);
        play_note({0, 0, 20}, buf); // a little silence first: the amp starts after the clocks
        do {
            if (n.hz0 < 0) {
                play_pcm(buf);
                play_note({0, 0, 400}, buf); // silence (not an idle I2S) while the room goes quiet for the wake words
                free(s_pcm_block);
                s_pcm_block = nullptr;
                s_speaking = false;
            } else {
                play_note(n, buf);
            }
        } while (xQueueReceive(s_q, &n, 0) == pdTRUE);
        play_note({0, 0, 60}, buf); // flush the DMA buffers with silence before stopping the clocks
        i2s_channel_disable(s_tx);
    }
}

void audio_init()
{
    i2s_chan_config_t cc = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_1, I2S_ROLE_MASTER);
    cc.dma_desc_num = 4;
    cc.dma_frame_num = CHUNK;
    cc.auto_clear = true; // an underrun sends zeros, never a stale buffer
    if (i2s_new_channel(&cc, &s_tx, nullptr) != ESP_OK) {
        ESP_LOGE(TAG, "i2s channel failed");
        return;
    }
    i2s_std_config_t sc = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {.mclk = I2S_GPIO_UNUSED, .bclk = PIN_BCLK, .ws = PIN_LRC, .dout = PIN_DIN, .din = I2S_GPIO_UNUSED,
                     .invert_flags = {}},
    };
    if (i2s_channel_init_std_mode(s_tx, &sc) != ESP_OK) {
        ESP_LOGE(TAG, "i2s std init failed");
        return;
    }
    nvs_handle_t h;
    if (nvs_open("snd", NVS_READONLY, &h) == ESP_OK) {
        int32_t v;
        if (nvs_get_i32(h, "vol", &v) == ESP_OK) s_vol = v;
        if (nvs_get_i32(h, "wake", &v) == ESP_OK) s_wake = v;
        if (nvs_get_i32(h, "say", &v) == ESP_OK) s_say = v != 0;
        if (nvs_get_i32(h, "pitch", &v) == ESP_OK) s_pitch = v;
        size_t vl = sizeof(s_voice);
        nvs_get_str(h, "voice", s_voice, &vl);
        nvs_close(h);
    }
    s_q = xQueueCreate(16, sizeof(Note));
    xTaskCreatePinnedToCore(audio_task, "audio", 3072, nullptr, 4, nullptr, 1);
    ESP_LOGI(TAG, "speaker ready: I2S1 %d Hz, volume %d (cap %.0f%% of full scale)", RATE, s_vol, AMP_CAP * 100);
}

static void push(float hz0, float hz1, int ms, bool bell = false)
{
    if (!s_q) return;
    Note n = {hz0, hz1, ms, bell};
    xQueueSend(s_q, &n, 0);
}

// "I heard you" reply to the wake word (owner 2026-11-24: a cute sound when called). Under 0.4 s, so it ends inside
// the recorder's grace time and before the user starts the question.
void audio_wake()
{
    switch (s_wake) {
    case 1: // "ti-ring": G6 -> C7
        push(1568, 1568, 80, true), push(2093, 2093, 260, true);
        break;
    case 2: // "pyong": quick upward glide, then a high bell
        push(880, 1760, 110), push(2637, 2637, 220, true);
        break;
    case 3: // "to-ro-rong": E6 G6 C7
        push(1319, 1319, 70, true), push(1568, 1568, 70, true), push(2093, 2093, 240, true);
        break;
    default:
        break;
    }
}

// "Got it, thinking": the wake sound's mirror, going down (owner 2026-11-24). Silent when the wake sound is off.
void audio_think()
{
    if (s_wake > 0) push(2093, 2093, 80, true), push(1568, 1568, 240, true);
}

bool audio_say_enabled() { return s_say; }
const char *audio_voice() { return s_voice; }
bool audio_speaking() { return s_speaking; }
void audio_speak_begin() { s_speaking = true; }
void audio_speak_cancel() { s_speaking = false; } // also stops a running playback at the next chunk

void audio_stream_start(void *block, const int16_t *pcm, size_t samples, int rate)
{
    s_pcm_block = block, s_pcm = pcm, s_pcm_n = samples, s_pcm_rate = rate * s_pitch / 100, s_pcm_done = false;
    Note n = {-1, -1, 0, false};
    if (!s_q || xQueueSend(s_q, &n, 0) != pdTRUE) s_pcm_fail = true; // never played: the writer frees it
}
void audio_stream_avail(size_t samples) { s_pcm_n = samples; }
bool audio_stream_done()
{
    s_pcm_done = true;
    if (!s_pcm_fail) return true;
    s_pcm_fail = false, s_pcm_block = nullptr, s_speaking = false;
    return false;
}

static void save(const char *key, int v)
{
    nvs_handle_t h;
    if (nvs_open("snd", NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_i32(h, key, v);
    nvs_commit(h);
    nvs_close(h);
}

void audio_beep(int hz, int ms) { push(hz, hz, ms); }

void audio_cmd(const char *args)
{
    while (*args == ' ') args++;
    int a = 0, b = 0;
    if (strncmp(args, "beep", 4) == 0) {
        int hz = 1000, ms = 300;
        if (sscanf(args + 4, "%d %d", &a, &b) >= 1) hz = a;
        if (b > 0) ms = b > 3000 ? 3000 : b;
        audio_beep(hz, ms);
        ESP_LOGI(TAG, "beep %d Hz %d ms, volume %d", hz, ms, s_vol);
    } else if (strncmp(args, "scale", 5) == 0) {
        static const float c_major[] = {523.3f, 587.3f, 659.3f, 698.5f, 784.0f, 880.0f, 987.8f, 1046.5f};
        for (float hz : c_major) push(hz, hz, 220);
        ESP_LOGI(TAG, "scale C5-C6, volume %d", s_vol);
    } else if (strncmp(args, "chirp", 5) == 0) {
        push(300, 3000, 1500);
        ESP_LOGI(TAG, "chirp 300-3000 Hz, volume %d", s_vol);
    } else if (strncmp(args, "wake", 4) == 0) { // "@SND wake" = play, "@SND wake n" = choose 0..3 and play
        if (sscanf(args + 4, "%d", &a) == 1) s_wake = a < 0 ? 0 : a > 3 ? 3 : a, save("wake", s_wake);
        audio_wake();
        ESP_LOGI(TAG, "wake sound %d, volume %d", s_wake, s_vol);
    } else if (strncmp(args, "say", 3) == 0) { // "@SND say on|off": speak answers
        if (strstr(args + 3, "on")) s_say = true, save("say", 1);
        else if (strstr(args + 3, "off")) s_say = false, save("say", 0), audio_speak_cancel();
        ESP_LOGI(TAG, "speak answers: %s, voice %s", s_say ? "on" : "off", s_voice);
    } else if (strncmp(args, "voice ", 6) == 0) { // "@SND voice Leda": TTS voice name
        char v[sizeof(s_voice)];
        if (sscanf(args + 6, "%23s", v) == 1) {
            strlcpy(s_voice, v, sizeof(s_voice));
            nvs_handle_t h;
            if (nvs_open("snd", NVS_READWRITE, &h) == ESP_OK) nvs_set_str(h, "voice", s_voice), nvs_commit(h), nvs_close(h);
        }
        ESP_LOGI(TAG, "voice %s", s_voice);
    } else if (strncmp(args, "pitch", 5) == 0) { // "@SND pitch 122": 100 = as generated, higher = cuter and faster
        if (sscanf(args + 5, "%d", &a) == 1) s_pitch = a < 70 ? 70 : a > 170 ? 170 : a, save("pitch", s_pitch);
        ESP_LOGI(TAG, "speech pitch %d %%", s_pitch);
    } else if (strncmp(args, "stop", 4) == 0) {
        audio_speak_cancel();
    } else if (strncmp(args, "think", 5) == 0) {
        audio_think();
    } else if (sscanf(args, "vol %d", &a) == 1) {
        s_vol = a < 0 ? 0 : a > 100 ? 100 : a;
        save("vol", s_vol);
        ESP_LOGI(TAG, "volume %d (%.0f%% of full scale)", s_vol, AMP_CAP * s_vol);
    } else {
        ESP_LOGI(TAG, "volume %d, cap %.0f%% of full scale, wake sound %d. @SND beep [Hz] [ms] | scale | chirp | vol 0..100 | wake [0..3] | think | say on|off | voice <name> | pitch 70..170 | stop. say %s, voice %s, pitch %d",
                 s_vol, AMP_CAP * 100, s_wake, s_say ? "on" : "off", s_voice, s_pitch);
    }
}

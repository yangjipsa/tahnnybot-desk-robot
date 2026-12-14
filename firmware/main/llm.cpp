#include "esp_attr.h"
#include <math.h>
// LLM text Q&A over HTTPS. Gemini REST API:
//   POST https://generativelanguage.googleapis.com/v1beta/models/{model}:generateContent?key=KEY
//   body {system_instruction:{parts:[{text}]}, contents:[{role:"user", parts:[{text}]}], generationConfig:{...}}
//   answer text: candidates[0].content.parts[].text
// The request URL contains the API key: never log it.
#include "llm.hpp"
#include "servo.hpp"

#include <atomic>
#include <string.h>

#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "mbedtls/base64.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"

#include "audio.hpp"
#include "eye.hpp"
#include "esp_netif_sntp.h"
#include <time.h>
#include "net.hpp"

static const char *TAG = "llm";

#define QUESTION_MAX     600  // bytes of UTF-8
#define RESPONSE_MAX     32768
// Light, fast models suit a desk toy (stable per ai.google.dev/gemini-api/docs/models, 2026-09)
#define GEMINI_DEFAULT   "gemini-3.5-flash-lite"
// Fallback when the main model is overloaded, rate limited or stalls. Measured 2026-09-26 (5 questions each):
//   3.5-flash-lite: ~4 s when it answers, but 3/5 stalled past 30 s; 3.8-flash: 5/5 answered, 6-13 s.
#define GEMINI_FALLBACK  "gemini-3.8-flash"
#define HTTP_TIMEOUT_MS  12000 // a stalled request is better retried than waited on
#define ANSWER_FACE_MS   6000
#define PHOTO_COUNTDOWN_MS 3000

// The answer comes back as JSON (responseSchema below): heard / need_photo / answer / face.
// Time zone for the clock that is told to the model (POSIX TZ string). Change both for your location.
#define TIME_ZONE      "KST-9"
#define TIME_ZONE_NAME "Korea time"

static const char FACE_RULE[] =
    "\n\nThe reply is JSON. Put only the answer for the user in answer, and pick the face from the list that fits your mood in face.";
static const char *const FACES[] = {"._.", ":)", "^^", ";)", "><", "ㅠㅠ", "-_-", ":O", "zZ", ":3", ":~"};
EXT_RAM_BSS_ATTR static char question[QUESTION_MAX + 1];
static char model_override[64]; // diagnostics: ask a specific model without touching settings
static bool want_photo_for_question = false;
static std::atomic<bool> photo_wanted{false};
static uint8_t *photo = nullptr; // JPEG from the camera loop
static size_t photo_len = 0;
static uint8_t *audio_wav = nullptr; // voice question as a WAV file
static size_t audio_wav_len = 0;
static std::atomic<bool> busy{false};
static TaskHandle_t task_handle = nullptr;

// Collects the response body into a PSRAM buffer.
struct Body {
    char *buf;
    int len;
    int cap = RESPONSE_MAX;
};

static esp_err_t on_http(esp_http_client_event_t *e)
{
    auto *b = (Body *)e->user_data;
    if (e->event_id == HTTP_EVENT_ON_DATA && b->len + e->data_len < b->cap) {
        memcpy(b->buf + b->len, e->data, e->data_len);
        b->len += e->data_len;
        b->buf[b->len] = 0;
    }
    return ESP_OK;
}

static const char PHOTO_RULE[] = "\n\nThe attached photo is what your camera just saw. Answer from what is visible in it.";
static const char AUDIO_RULE[] =
    "\n\nThe user asked by voice and the recording is attached. Write in heard exactly what was said in the recording "
    "(an empty string if it is unclear). Even when a photo is attached, never make up a question from the photo: heard "
    "must contain only what was actually said. Put the answer to it in answer, in the language the user spoke.";
// Voice question without a photo: let the model ask for one instead of guessing (flow B).
static const char PHOTO_ASK_RULE[] =
    "\n\nThere is no camera photo yet. If the question is about what is in front of you right now (e.g. 'what is this', "
    "'what do you see', 'take a picture'), set need_photo to true and leave answer empty. Otherwise set need_photo to "
    "false and answer.";

// Fresh facts (stock prices, weather, news): the first pass only flags need_search, then a second, text-only
// request runs with Google Search. Measured 2026-11-24 on gemini-3.5-flash-lite: the search tool is used reliably
// only for plain text without a response schema (not with audio input), and that pass takes about 2 s.
static const char SEARCH_ASK_RULE[] =
    "\n\nIf the question needs today's information to answer (stock prices, exchange rates, weather, news, match "
    "results), set need_search to true and leave answer empty (never make up numbers). Otherwise set need_search to false.";
static const char SEARCH_RULE[] =
    "\n\nThis question needs current information. Always search Google and answer from the results, in the language "
    "of the question. Do not repeat the question; give only the answer in at most two sentences. Say what date or time "
    "any number refers to. If the search did not confirm it, say you don't know. No symbols, lists or source citations.";
// Short memory for follow-up questions ("and tomorrow?"): the last few question/answer pairs, forgotten after a pause.
#define HIST_N       3
#define HIST_KEEP_MS (3 * 60 * 1000)
static struct {
    char *q, *a;
} hist[HIST_N];
static int64_t hist_t;

static void hist_add(const char *q, const char *a)
{
    if (!q || !q[0] || !a || !a[0]) return;
    free(hist[0].q), free(hist[0].a);
    for (int i = 0; i + 1 < HIST_N; i++) hist[i] = hist[i + 1];
    hist[HIST_N - 1] = {strdup(q), strdup(a)};
    hist_t = esp_timer_get_time();
}

static bool hist_alive() { return hist_t && esp_timer_get_time() - hist_t < HIST_KEEP_MS * 1000LL; }

// "The current time is ..." for the system prompt once SNTP has set the clock (Korea time); empty before that.
static void now_rule(char *out, size_t len)
{
    out[0] = 0;
    time_t t = time(nullptr);
    struct tm tm;
    localtime_r(&t, &tm);
    if (tm.tm_year < 125) return;
    static const char *const wd[] = {"Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday"};
    static const char *const mo[] = {"January", "February", "March", "April", "May", "June", "July", "August", "September",
                                     "October", "November", "December"};
    int h12 = tm.tm_hour % 12 ? tm.tm_hour % 12 : 12;
    snprintf(out, len, "\n\nThe current time is %s, %d %s %d, %d:%02d %s (" TIME_ZONE_NAME "). When asked about the time, "
             "date or day of the week, answer from this without searching.",
             wd[tm.tm_wday], tm.tm_mday, mo[tm.tm_mon], tm.tm_year + 1900, h12, tm.tm_min, tm.tm_hour < 12 ? "AM" : "PM");
}

// Call once after Wi-Fi is up: the model is told the time (no search needed for "what time is it?").
void llm_clock_start()
{
    setenv("TZ", TIME_ZONE, 1);
    tzset();
    esp_sntp_config_t sc = ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
    esp_netif_sntp_init(&sc);
}

static bool search_mode = false; // second pass: text question + google_search tool, plain text answer

static char *gemini_request_body(const DeskbotSettings &cfg, const char *q)
{
    size_t sys_len = sizeof(cfg.prompt) + sizeof(FACE_RULE) + sizeof(PHOTO_RULE) + sizeof(AUDIO_RULE) +
                     sizeof(PHOTO_ASK_RULE) + sizeof(SEARCH_ASK_RULE) + sizeof(SEARCH_RULE) + 200;
    char now[200];
    now_rule(now, sizeof(now));
    char *sys = (char *)heap_caps_malloc(sys_len, MALLOC_CAP_SPIRAM);
    if (!sys) return nullptr;
    if (search_mode)
        snprintf(sys, sys_len, "%s%s%s", cfg.prompt, now, SEARCH_RULE);
    else
        snprintf(sys, sys_len, "%s%s%s%s%s%s%s", cfg.prompt, now, photo ? PHOTO_RULE : "", audio_wav ? AUDIO_RULE : "",
                 audio_wav && !photo ? PHOTO_ASK_RULE : "", SEARCH_ASK_RULE, FACE_RULE);

    cJSON *root = cJSON_CreateObject();
    cJSON *si = cJSON_AddObjectToObject(root, "system_instruction");
    cJSON *si_parts = cJSON_AddArrayToObject(si, "parts");
    cJSON *sp = cJSON_CreateObject();
    cJSON_AddStringToObject(sp, "text", sys);
    cJSON_AddItemToArray(si_parts, sp);

    cJSON *contents = cJSON_AddArrayToObject(root, "contents");
    if (hist_alive()) { // earlier turns as plain text so "and that one?" has something to refer to
        for (auto &h : hist) {
            if (!h.q || !h.a) continue;
            const char *roles[] = {"user", "model"}, *texts[] = {h.q, h.a};
            for (int i = 0; i < 2; i++) {
                cJSON *m = cJSON_CreateObject();
                cJSON_AddStringToObject(m, "role", roles[i]);
                cJSON *ps = cJSON_AddArrayToObject(m, "parts");
                cJSON *pt = cJSON_CreateObject();
                cJSON_AddStringToObject(pt, "text", texts[i]);
                cJSON_AddItemToArray(ps, pt);
                cJSON_AddItemToArray(contents, m);
            }
        }
    }
    cJSON *msg = cJSON_CreateObject();
    cJSON_AddStringToObject(msg, "role", "user");
    cJSON *parts = cJSON_AddArrayToObject(msg, "parts");
    // attachments first (image, voice), then the question text
    const struct {
        const uint8_t *data;
        size_t len;
        const char *mime;
    } att[] = {{photo, photo_len, "image/jpeg"}, {audio_wav, audio_wav_len, "audio/wav"}};
    for (auto &a : att) {
        if (!a.data || search_mode) continue; // the search pass is text only
        size_t b64_cap = ((a.len + 2) / 3) * 4 + 1, b64_len = 0;
        auto *b64 = (unsigned char *)heap_caps_malloc(b64_cap, MALLOC_CAP_SPIRAM);
        if (b64 && mbedtls_base64_encode(b64, b64_cap, &b64_len, a.data, a.len) == 0) {
            cJSON *ip = cJSON_CreateObject();
            cJSON *inl = cJSON_AddObjectToObject(ip, "inline_data");
            cJSON_AddStringToObject(inl, "mime_type", a.mime);
            cJSON_AddStringToObject(inl, "data", (const char *)b64);
            cJSON_AddItemToArray(parts, ip);
        }
        free(b64);
    }
    cJSON *tp = cJSON_CreateObject();
    cJSON_AddStringToObject(tp, "text", q);
    cJSON_AddItemToArray(parts, tp);
    cJSON_AddItemToArray(contents, msg);

    cJSON *gc = cJSON_AddObjectToObject(root, "generationConfig");
    cJSON_AddNumberToObject(gc, "maxOutputTokens", 1024);
    if (search_mode) {
        cJSON *tools = cJSON_AddArrayToObject(root, "tools");
        cJSON *tool = cJSON_CreateObject();
        cJSON_AddObjectToObject(tool, "google_search");
        cJSON_AddItemToArray(tools, tool);
        char *out = cJSON_PrintUnformatted(root);
        cJSON_Delete(root);
        free(sys);
        return out;
    }
    // structured output: the lite model kept breaking free-text formats ("heard:" line missing, no answer...)
    cJSON_AddStringToObject(gc, "responseMimeType", "application/json");
    cJSON *sc = cJSON_AddObjectToObject(gc, "responseSchema");
    cJSON_AddStringToObject(sc, "type", "OBJECT");
    cJSON *props = cJSON_AddObjectToObject(sc, "properties");
    const char *names[] = {"heard", "need_photo", "need_search", "answer", "face"};
    for (const char *n : names) {
        cJSON *pr = cJSON_AddObjectToObject(props, n);
        cJSON_AddStringToObject(pr, "type", strncmp(n, "need_", 5) == 0 ? "BOOLEAN" : "STRING");
        if (strcmp(n, "face") == 0) {
            cJSON *en = cJSON_AddArrayToObject(pr, "enum");
            for (const char *f : FACES) cJSON_AddItemToArray(en, cJSON_CreateString(f));
        }
    }
    cJSON *req = cJSON_AddArrayToObject(sc, "required");
    for (const char *n : names) cJSON_AddItemToArray(req, cJSON_CreateString(n));
    cJSON *ord = cJSON_AddArrayToObject(sc, "propertyOrdering"); // heard first: transcribe, then decide
    for (const char *n : names) cJSON_AddItemToArray(ord, cJSON_CreateString(n));

    char *out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    free(sys);
    return out;
}

// Concatenate candidates[0].content.parts[].text, skipping thought parts. Returns malloc'd text or nullptr.
static char *gemini_parse(const char *json, char *err, size_t err_len)
{
    cJSON *root = cJSON_Parse(json);
    if (!root) {
        snprintf(err, err_len, "response is not JSON");
        return nullptr;
    }
    char *out = nullptr;
    cJSON *e = cJSON_GetObjectItem(root, "error");
    cJSON *parts = cJSON_GetObjectItem(
        cJSON_GetObjectItem(cJSON_GetArrayItem(cJSON_GetObjectItem(root, "candidates"), 0), "content"), "parts");
    if (e) {
        cJSON *m = cJSON_GetObjectItem(e, "message");
        snprintf(err, err_len, "%s", cJSON_IsString(m) ? m->valuestring : "API error");
    } else if (!cJSON_IsArray(parts)) {
        cJSON *fr = cJSON_GetObjectItem(cJSON_GetArrayItem(cJSON_GetObjectItem(root, "candidates"), 0), "finishReason");
        snprintf(err, err_len, "no answer (finishReason=%s)", cJSON_IsString(fr) ? fr->valuestring : "?");
    } else {
        size_t total = 1;
        cJSON *p;
        cJSON_ArrayForEach(p, parts)
        {
            cJSON *t = cJSON_GetObjectItem(p, "text");
            if (cJSON_IsString(t) && !cJSON_IsTrue(cJSON_GetObjectItem(p, "thought"))) total += strlen(t->valuestring);
        }
        out = (char *)heap_caps_calloc(1, total, MALLOC_CAP_SPIRAM);
        cJSON_ArrayForEach(p, parts)
        {
            cJSON *t = cJSON_GetObjectItem(p, "text");
            if (out && cJSON_IsString(t) && !cJSON_IsTrue(cJSON_GetObjectItem(p, "thought"))) strlcat(out, t->valuestring, total);
        }
    }
    cJSON_Delete(root);
    return out;
}

// One HTTPS request. Returns the answer (malloc'd) or nullptr with *status / why filled.
static char *gemini_once(const DeskbotSettings &cfg, const char *model, const char *q, int *status, char *why, size_t why_len)
{
    char url[400];
    snprintf(url, sizeof(url),
             "https://generativelanguage.googleapis.com/v1beta/models/%s:generateContent?key=%s", model, cfg.key_gemini);
    char *req = gemini_request_body(cfg, q);
    Body body = {(char *)heap_caps_calloc(1, RESPONSE_MAX, MALLOC_CAP_SPIRAM), 0};
    if (!req || !body.buf) {
        snprintf(why, why_len, "out of memory");
        free(req), free(body.buf);
        return nullptr;
    }

    esp_http_client_config_t hc = {};
    hc.url = url;
    hc.method = HTTP_METHOD_POST;
    hc.timeout_ms = HTTP_TIMEOUT_MS;
    hc.crt_bundle_attach = esp_crt_bundle_attach;
    hc.event_handler = on_http;
    hc.user_data = &body;
    hc.buffer_size = 2048;
    esp_http_client_handle_t c = esp_http_client_init(&hc);
    esp_http_client_set_header(c, "Content-Type", "application/json");
    esp_http_client_set_post_field(c, req, strlen(req));

    ESP_LOGI(TAG, "asking %s ...", model);
    esp_err_t err = esp_http_client_perform(c);
    *status = esp_http_client_get_status_code(c);
    esp_http_client_cleanup(c);
    free(req);

    char *answer = nullptr;
    why[0] = 0;
    if (err != ESP_OK) {
        snprintf(why, why_len, "connection failed: %s", esp_err_to_name(err));
    } else {
        answer = gemini_parse(body.buf, why, why_len);
        if (!answer && !why[0]) snprintf(why, why_len, "HTTP %d", *status);
    }
    free(body.buf);
    return answer;
}

// Speak the answer: Gemini TTS -> WAV (24 kHz mono 16-bit, one long base64 string in the JSON) -> speaker.
// The text is already on the LCD; if anything fails here the answer simply stays silent.
// Measured 2026-11-24 on the robot: the 450 KB download took ~7 s after ~4 s of generation (software AES), so the
// base64 is decoded as it arrives and playback starts after a short lead instead of after the whole download.
#define GEMINI_TTS   "gemini-3.8-flash-lite-tts"
#define TTS_PCM_MAX  (1200 * 1024) // decoded bytes (PSRAM): about 25 s of speech
#define TTS_TEXT_MAX 400           // bytes of answer text sent (longer answers are spoken in part)
#define TTS_STYLE     "" // was "Say in a high, cute ... seven-year-old boy: " - the robot sometimes read it aloud (owner 11/24)
#define TTS_LEAD_MS  1500          // audio buffered before playback starts (the download is a bit slower than real time)

struct TtsRx {
    uint8_t *block;      // decoded bytes (WAV header included)
    size_t bytes;
    char head[300];      // start of the response, for error logs
    int head_len, match; // match: progress through "data"
    int state;           // 0 = looking for "data", 1 = waiting for the opening quote, 2 = in base64, 3 = finished
    uint32_t acc;
    int acc_n, off, rate;
    size_t limit;        // samples in the WAV data chunk (metadata follows it and must not be played)
    bool started;
    int64_t t0;
};

static esp_err_t on_tts(esp_http_client_event_t *e)
{
    if (e->event_id != HTTP_EVENT_ON_DATA) return ESP_OK;
    auto *r = (TtsRx *)e->user_data;
    const char *d = (const char *)e->data;
    for (int i = 0; i < e->data_len; i++) {
        char ch = d[i];
        if (r->head_len < (int)sizeof(r->head) - 1) r->head[r->head_len++] = ch;
        if (r->state == 0) {
            static const char key[] = "\"data\"";
            r->match = ch == key[r->match] ? r->match + 1 : (ch == '"' ? 1 : 0);
            if (r->match == 6) r->state = 1;
        } else if (r->state == 1) {
            if (ch == '"') r->state = 2;
        } else if (r->state == 2) {
            int v = ch >= 'A' && ch <= 'Z' ? ch - 'A' : ch >= 'a' && ch <= 'z' ? ch - 'a' + 26 : ch >= '0' && ch <= '9' ? ch - '0' + 52
                    : ch == '+' ? 62 : ch == '/' ? 63 : -1;
            if (v < 0) { // '=' padding or the closing quote: the last partial group is dropped (under 3 bytes)
                r->state = 3;
                continue;
            }
            r->acc = (r->acc << 6) | v;
            if (++r->acc_n == 4) {
                if (r->bytes + 3 <= TTS_PCM_MAX) {
                    r->block[r->bytes++] = r->acc >> 16, r->block[r->bytes++] = r->acc >> 8, r->block[r->bytes++] = r->acc;
                }
                r->acc = 0, r->acc_n = 0;
            }
        }
    }
    if (r->bytes < 64) return ESP_OK;
    if (!r->off && !r->started) { // WAV: rate from the header, samples after it; raw PCM otherwise
        r->rate = 24000;
        if (memcmp(r->block, "RIFF", 4) == 0) {
            uint32_t data_bytes = 0;
            memcpy(&r->rate, r->block + 24, 4), memcpy(&data_bytes, r->block + 40, 4), r->off = 44;
            // The file ends with a ~7.7 KB metadata chunk: played as samples it is a burst of noise.
            if (memcmp(r->block + 36, "data", 4) == 0 && data_bytes > 0 && data_bytes < TTS_PCM_MAX) r->limit = data_bytes / 2;
        }
        if (r->rate < 8000 || r->rate > 48000) r->rate = 24000;
    }
    size_t samples = (r->bytes - r->off) / 2;
    if (r->limit && samples > r->limit) samples = r->limit;
    if (!r->started && samples >= (size_t)r->rate * TTS_LEAD_MS / 1000) {
        r->started = true;
        ESP_LOGI(TAG, "speech: starts %.1f s after the answer (%s, %d Hz)", (esp_timer_get_time() - r->t0) / 1e6f,
                 audio_voice(), r->rate);
        audio_stream_start(r->block, (const int16_t *)(r->block + r->off), samples, r->rate);
    } else if (r->started) {
        audio_stream_avail(samples);
    }
    return ESP_OK;
}

static void speak(const DeskbotSettings &cfg, const char *text)
{
    if (!audio_say_enabled() || !text || !text[0]) return;
    audio_speak_begin();
    char url[400];
    snprintf(url, sizeof(url), "https://generativelanguage.googleapis.com/v1beta/models/" GEMINI_TTS ":generateContent?key=%s",
             cfg.key_gemini);
    char cut[TTS_TEXT_MAX + 4];
    size_t n = strlen(text);
    if (n > TTS_TEXT_MAX) { // cut on a UTF-8 character boundary
        n = TTS_TEXT_MAX;
        while (n > 0 && ((unsigned char)text[n] & 0xC0) == 0x80) n--;
    }
    memcpy(cut, text, n), cut[n] = 0;
    // No style direction: an English "Say ...:" prefix changed the voice but was sometimes read aloud, a Korean one
    // always was, and system_instruction is refused. The cute tone comes from the player's pitch shift ("@SND pitch").
    char *say = nullptr;
    asprintf(&say, "%s%s", TTS_STYLE, cut);

    cJSON *root = cJSON_CreateObject();
    cJSON *contents = cJSON_AddArrayToObject(root, "contents");
    cJSON *msg = cJSON_CreateObject();
    cJSON *parts = cJSON_AddArrayToObject(msg, "parts");
    cJSON *tp = cJSON_CreateObject();
    cJSON_AddStringToObject(tp, "text", say ? say : cut);
    free(say);
    cJSON_AddItemToArray(parts, tp);
    cJSON_AddItemToArray(contents, msg);
    cJSON *gc = cJSON_AddObjectToObject(root, "generationConfig");
    cJSON *rm = cJSON_AddArrayToObject(gc, "responseModalities");
    cJSON_AddItemToArray(rm, cJSON_CreateString("AUDIO"));
    cJSON *pv = cJSON_AddObjectToObject(cJSON_AddObjectToObject(cJSON_AddObjectToObject(gc, "speechConfig"), "voiceConfig"),
                                        "prebuiltVoiceConfig");
    cJSON_AddStringToObject(pv, "voiceName", audio_voice());
    char *req = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);

    auto *rx = (TtsRx *)heap_caps_calloc(1, sizeof(TtsRx), MALLOC_CAP_SPIRAM);
    if (rx) rx->block = (uint8_t *)heap_caps_malloc(TTS_PCM_MAX, MALLOC_CAP_SPIRAM);
    if (!req || !rx || !rx->block) {
        ESP_LOGW(TAG, "speech: out of memory");
        free(req);
        if (rx) free(rx->block);
        free(rx);
        audio_speak_cancel();
        return;
    }
    rx->t0 = esp_timer_get_time();
    esp_http_client_config_t hc = {};
    hc.url = url;
    hc.method = HTTP_METHOD_POST;
    hc.timeout_ms = 20000;
    hc.crt_bundle_attach = esp_crt_bundle_attach;
    hc.event_handler = on_tts;
    hc.user_data = rx;
    hc.buffer_size = 4096;
    esp_http_client_handle_t c = esp_http_client_init(&hc);
    esp_http_client_set_header(c, "Content-Type", "application/json");
    esp_http_client_set_post_field(c, req, strlen(req));
    esp_err_t err = esp_http_client_perform(c);
    int status = esp_http_client_get_status_code(c);
    esp_http_client_cleanup(c);
    free(req);

    size_t samples = rx->bytes > (size_t)rx->off ? (rx->bytes - rx->off) / 2 : 0;
    if (rx->limit && samples > rx->limit) samples = rx->limit;
    if (!rx->started && samples > 2000) { // short answer: never reached the lead
        rx->started = true;
        audio_stream_start(rx->block, (const int16_t *)(rx->block + rx->off), samples, rx->rate);
    }
    if (rx->started) {
        audio_stream_avail(samples);
        ESP_LOGI(TAG, "speech: %.1f s of audio, download done after %.1f s", samples / (float)rx->rate,
                 (esp_timer_get_time() - rx->t0) / 1e6f);
        if (!audio_stream_done()) free(rx->block); // otherwise the player frees it after the last sample
    } else {
        rx->head[rx->head_len] = 0;
        ESP_LOGW(TAG, "speech failed (HTTP %d, %s): %s", status, esp_err_to_name(err), rx->head);
        free(rx->block);
        audio_speak_cancel();
    }
    free(rx);
}

// Ask with one retry, then the fallback model, when the service is overloaded, rate limited or doesn't answer.
static void grab_photo();

static void ask_gemini(const DeskbotSettings &cfg, const char *q)
{
    const char *model = model_override[0] ? model_override : (cfg.model[0] ? cfg.model : GEMINI_DEFAULT);
    const char *tries[] = {model, model, GEMINI_FALLBACK};
    int64_t t0 = esp_timer_get_time();
    int status = 0;
    char why[200];
    char *answer = nullptr;
    for (int i = 0; i < 3 && !answer; i++) {
        if (i == 2 && strcmp(model, GEMINI_FALLBACK) == 0) break;
        if (i > 0 && search_mode) break; // search refused (e.g. 429: key without search quota): say so right away
        if (i > 0) {
            ESP_LOGW(TAG, "%s (HTTP %d), %s", why, status, i == 1 ? "retrying in 2 s" : "switching to " GEMINI_FALLBACK);
            vTaskDelay(pdMS_TO_TICKS(2000));
        }
        answer = gemini_once(cfg, tries[i], q, &status, why, sizeof(why));
        bool transient = status == 503 || status == 429 || status <= 0; // <= 0: timeout / connection failure
        if (!answer && !transient) break; // bad key, bad model name...: retrying won't help
    }
    float secs = (esp_timer_get_time() - t0) / 1e6f;

    if (!answer) {
        ESP_LOGW(TAG, "FAILED after %.1f s (HTTP %d): %s", secs, status, why);
        if (search_mode) { // the question was heard; only the web search failed
            eye_show("ㅠㅠ", ANSWER_FACE_MS);
            eye_show_text(status == 429 ? "I can't search the web right now, so I don't know. (search quota)" : "I can't search the web right now, so I don't know.", "ㅠㅠ");
            return;
        }
        eye_show("ㅠㅠ", 3000);
        return;
    }
    // structured reply; anything else is shown as plain text (old format fallback)
    cJSON *j = search_mode ? nullptr : cJSON_Parse(answer);
    const char *heard = "", *text = answer, *face = ":)";
    bool need_photo = false, need_search = false;
    if (search_mode) {
        if (audio_wav) heard = q; // the search pass asks with what the first pass heard
    } else if (j) {
        cJSON *h = cJSON_GetObjectItem(j, "heard"), *t = cJSON_GetObjectItem(j, "answer"), *f = cJSON_GetObjectItem(j, "face");
        if (cJSON_IsString(h)) heard = h->valuestring;
        if (cJSON_IsString(t)) text = t->valuestring;
        if (cJSON_IsString(f)) face = f->valuestring;
        need_photo = cJSON_IsTrue(cJSON_GetObjectItem(j, "need_photo"));
        need_search = cJSON_IsTrue(cJSON_GetObjectItem(j, "need_search"));
    } else {
        ESP_LOGW(TAG, "reply is not JSON, showing it as text");
    }
    if (heard[0] && !search_mode) ESP_LOGI(TAG, "HEARD: %s", heard);

    // Flow B: the model asked for a photo -> camera countdown on the LCD, then ask again with voice + photo.
    if (need_photo && audio_wav && !photo) {
        ESP_LOGI(TAG, "model asked for a photo (%.1f s), taking one", secs);
        cJSON_Delete(j);
        free(answer);
        servo_hold(PHOTO_COUNTDOWN_MS + 600); // no face tracking during 3-2-1 and the shot (owner 2026-11-21)
        eye_camera_start(PHOTO_COUNTDOWN_MS);
        vTaskDelay(pdMS_TO_TICKS(PHOTO_COUNTDOWN_MS));
        grab_photo();
        if (photo) {
            eye_show("-_-", 30000);
            ask_gemini(cfg, q); // runs once more: with a photo attached the model can't ask again
        }
        return;
    }
    // Fresh facts: ask again as plain text with Google Search (the thinking face stays up meanwhile).
    if (need_search && !need_photo && !search_mode) {
        char *sq = strdup(heard[0] ? heard : q);
        ESP_LOGI(TAG, "model asked for a web search (%.1f s): %s", secs, sq ? sq : "?");
        cJSON_Delete(j);
        free(answer);
        if (sq) {
            search_mode = true;
            ask_gemini(cfg, sq);
            search_mode = false;
            free(sq);
        }
        return;
    }
    if (!eye_show(face, ANSWER_FACE_MS)) face = ":)";
    // voice questions: what was heard, quoted, then the answer
    size_t cap = strlen(heard) + strlen(text) + 16;
    char *shown = (char *)heap_caps_malloc(cap, MALLOC_CAP_SPIRAM);
    if (shown) {
        if (heard[0]) snprintf(shown, cap, "“%s”\n\n%s", heard, text);
        else strlcpy(shown, text, cap);
        eye_show_text(shown, face);
        free(shown);
    }
    ESP_LOGI(TAG, "ANSWER (%.1f s) [%s]: %s", secs, face, text);
    hist_add(heard[0] ? heard : q, text);
    speak(cfg, text);
    cJSON_Delete(j);
    free(answer);
}

// Ask the camera loop for its next frame as JPEG; also echo it to the host as "@PHOTO <base64>".
static void grab_photo()
{
    photo_wanted = true;
    if (!ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(2000)) || !photo) {
        photo_wanted = false;
        ESP_LOGW(TAG, "no camera frame, asking without a photo");
        return;
    }
    ESP_LOGI(TAG, "photo attached (%u bytes JPEG)", (unsigned)photo_len);
    size_t cap = ((photo_len + 2) / 3) * 4 + 1, n = 0;
    auto *b64 = (unsigned char *)heap_caps_malloc(cap, MALLOC_CAP_SPIRAM);
    if (b64 && mbedtls_base64_encode(b64, cap, &n, photo, photo_len) == 0) {
        flockfile(stdout);
        fputs("@PHOTO ", stdout);
        fwrite(b64, 1, n, stdout);
        fputc('\n', stdout);
        fflush(stdout);
        funlockfile(stdout);
    }
    free(b64);
}

bool llm_photo_wanted() { return photo_wanted; }

void llm_photo_deliver(uint8_t *jpg, size_t len)
{
    photo_wanted = false;
    photo = jpg, photo_len = len;
    xTaskNotifyGive(task_handle);
}

static void llm_task(void *)
{
    while (true) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        const DeskbotSettings &cfg = net_settings();
        ESP_LOGI(TAG, "QUESTION%s: %s", want_photo_for_question ? " (with photo)" : (audio_wav ? " (voice)" : ""), question);
        if (!net_connected()) {
            ESP_LOGW(TAG, "not connected to Wi-Fi");
            eye_show("ㅠㅠ", 3000);
        } else if (strcmp(cfg.provider, "gemini") != 0) {
            ESP_LOGW(TAG, "provider \"%s\" is not supported yet (only gemini)", cfg.provider);
        } else if (!cfg.key_gemini[0]) {
            ESP_LOGW(TAG, "no Gemini API key saved (settings page)");
        } else {
            if (want_photo_for_question) {
                servo_hold(PHOTO_COUNTDOWN_MS + 600); // no face tracking during 3-2-1 and the shot (owner 2026-11-21)
        eye_camera_start(PHOTO_COUNTDOWN_MS); // live mirrored view with a 3-2-1 countdown on the LCD
                vTaskDelay(pdMS_TO_TICKS(PHOTO_COUNTDOWN_MS));
                grab_photo();
            }
            eye_show("-_-", 30000); // thinking; replaced by the answer's tag
            ask_gemini(cfg, question);
        }
        free(photo);
        photo = nullptr, photo_len = 0;
        free(audio_wav);
        audio_wav = nullptr, audio_wav_len = 0;
        busy = false;
    }
}

esp_err_t llm_start()
{
    // TLS + JSON need more stack than usual; keep it off the camera/detection core
    // stack in PSRAM: this task never writes flash, and internal RAM is the scarce resource
    return xTaskCreatePinnedToCoreWithCaps(llm_task, "llm", 10240, nullptr, 3, &task_handle, 1,
                                           MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) == pdPASS
               ? ESP_OK
               : ESP_FAIL;
}

// 44-byte RIFF/WAVE header + PCM, so Gemini gets a self-describing audio file.
static uint8_t *make_wav(const int16_t *pcm, size_t bytes, size_t *out_len)
{
    auto *w = (uint8_t *)heap_caps_malloc(44 + bytes, MALLOC_CAP_SPIRAM);
    if (!w) return nullptr;
    auto put32 = [&](int at, uint32_t v) { memcpy(w + at, &v, 4); };
    auto put16 = [&](int at, uint16_t v) { memcpy(w + at, &v, 2); };
    memcpy(w, "RIFF", 4), put32(4, 36 + bytes), memcpy(w + 8, "WAVEfmt ", 8);
    put32(16, 16), put16(20, 1), put16(22, 1), put32(24, 16000), put32(28, 32000), put16(32, 2), put16(34, 16);
    memcpy(w + 36, "data", 4), put32(40, bytes);
    // The mic sits inside the case: recordings peaked at -27..-36 dBFS and Gemini misheard short questions.
    // Normalise to about -6 dBFS (gain 1..12).
    size_t ns = bytes / 2;
    int peak = 1;
    for (size_t i = 0; i < ns; i++) {
        int a = pcm[i] < 0 ? -pcm[i] : pcm[i];
        if (a > peak) peak = a;
    }
    float gain = 16384.0f / peak;
    gain = gain < 1 ? 1 : gain > 12 ? 12 : gain;
    auto *o = (int16_t *)(w + 44);
    for (size_t i = 0; i < ns; i++) {
        int s = (int)lroundf(pcm[i] * gain);
        o[i] = (int16_t)(s > 32767 ? 32767 : s < -32768 ? -32768 : s);
    }
    ESP_LOGI(TAG, "audio: peak %d, gain x%.1f", peak, gain);
    *out_len = 44 + bytes;
    return w;
}

bool llm_ask_audio(int16_t *pcm, size_t bytes, bool with_photo)
{
    if (!task_handle || !bytes || busy.exchange(true)) return false;
    audio_wav = make_wav(pcm, bytes, &audio_wav_len);
    if (!audio_wav) {
        busy = false;
        return false;
    }
    free(pcm);
    strlcpy(question, "Answer the question in the attached audio.", sizeof(question));
    model_override[0] = 0;
    want_photo_for_question = with_photo; // photo wake word: take it right away (one request)
    xTaskNotifyGive(task_handle);
    return true;
}

bool llm_ask(const char *q, const char *model, bool with_photo)
{
    size_t n = strlen(q);
    if (!task_handle || !n || n > QUESTION_MAX || busy.exchange(true)) return false;
    memcpy(question, q, n + 1);
    strlcpy(model_override, model ? model : "", sizeof(model_override));
    want_photo_for_question = with_photo;
    xTaskNotifyGive(task_handle);
    return true;
}

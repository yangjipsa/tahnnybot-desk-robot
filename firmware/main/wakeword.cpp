// "Tahnny" wake word: TFLM microfrontend features -> streaming microWakeWord model -> smoothed probability.
// The frontend settings must match training (pymicro-features): 30 ms window, 10 ms step, 40 channels,
// 125-7500 Hz, noise reduction + PCAN + log scale; features are uint16 scaled by 1/25.6 before quantizing.
#include "wakeword.hpp"

#include <math.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "frontend.h"
#include "frontend_util.h"
#include "tensorflow/lite/micro/micro_interpreter.h"
#include "tensorflow/lite/micro/micro_mutable_op_resolver.h"
#include "tensorflow/lite/micro/micro_resource_variable.h"
#include "tensorflow/lite/schema/schema_generated.h"

static const char *TAG = "wakeword";

extern const uint8_t model_start[] asm("_binary_tahnny_tflite_start");
extern const uint8_t model_end[] asm("_binary_tahnny_tflite_end");

#define FEATURES      40
#define ARENA_BYTES   (64 * 1024)
#define VAR_ARENA     1024
#define SMOOTH_N      5     // average the last N model outputs (N x 30 ms)
#define CUTOFF        0.70f // default smoothed probability; streaming test: 0 false accepts/h, 17% misses (synthetic voices)
#define NEAR          0.20f // a burst above this that stays under the cutoff is logged ("how close did that call come")
#define REFRACTORY    33    // inferences (~1 s) ignored after a detection or a reset

static FrontendState fe;
static tflite::MicroInterpreter *interp = nullptr;
static tflite::MicroResourceVariables *vars = nullptr;
static TfLiteTensor *in = nullptr, *out = nullptr;
static int stride = 3; // feature frames per inference = model input time dimension
static int frames = 0; // frames placed in the input tensor so far
static float probs[SMOOTH_N];
static float s_cutoff = CUTOFF, burst = 0; // "@WAKE thr x" changes the cutoff (main.cpp keeps it in NVS)
static int prob_i = 0, warmup = REFRACTORY;
static float peak = 0;

static bool frontend_init()
{
    FrontendConfig c;
    FrontendFillConfigWithDefaults(&c);
    c.window.size_ms = 30;
    c.window.step_size_ms = 10;
    c.filterbank.num_channels = FEATURES;
    c.filterbank.lower_band_limit = 125.0f;
    c.filterbank.upper_band_limit = 7500.0f;
    c.pcan_gain_control.enable_pcan = 1;
    return FrontendPopulateState(&c, &fe, 16000);
}

bool ww_init()
{
    if (!frontend_init()) {
        ESP_LOGE(TAG, "frontend init failed");
        return false;
    }
    // copy the model to an aligned buffer: embedded files carry no alignment guarantee
    size_t len = model_end - model_start;
    auto *model_buf = (uint8_t *)heap_caps_aligned_alloc(16, len, MALLOC_CAP_SPIRAM);
    auto *arena = (uint8_t *)heap_caps_aligned_alloc(16, ARENA_BYTES, MALLOC_CAP_SPIRAM);
    auto *var_arena = (uint8_t *)heap_caps_aligned_alloc(16, VAR_ARENA, MALLOC_CAP_SPIRAM);
    if (!model_buf || !arena || !var_arena) return false;
    memcpy(model_buf, model_start, len);
    const tflite::Model *model = tflite::GetModel(model_buf);

    static tflite::MicroMutableOpResolver<20> ops;
    ops.AddCallOnce();
    ops.AddVarHandle();
    ops.AddReadVariable();
    ops.AddAssignVariable();
    ops.AddReshape();
    ops.AddStridedSlice();
    ops.AddConcatenation();
    ops.AddConv2D();
    ops.AddDepthwiseConv2D();
    ops.AddMul();
    ops.AddAdd();
    ops.AddMean();
    ops.AddFullyConnected();
    ops.AddLogistic();
    ops.AddQuantize();
    ops.AddAveragePool2D();
    ops.AddMaxPool2D();
    ops.AddPad();
    ops.AddPack();
    ops.AddSplitV();

    vars = tflite::MicroResourceVariables::Create(tflite::MicroAllocator::Create(var_arena, VAR_ARENA), 20);
    static tflite::MicroInterpreter it(model, ops, arena, ARENA_BYTES, vars);
    if (it.AllocateTensors() != kTfLiteOk) {
        ESP_LOGE(TAG, "AllocateTensors failed");
        return false;
    }
    interp = &it;
    in = interp->input(0);
    out = interp->output(0);
    if (in->type != kTfLiteInt8 || in->dims->size != 3 || in->dims->data[2] != FEATURES || out->type != kTfLiteUInt8) {
        ESP_LOGE(TAG, "unexpected model I/O");
        return false;
    }
    stride = in->dims->data[1];
    ESP_LOGI(TAG, "model %u bytes, arena used %u / %u, input [1,%d,%d], cutoff %.2f x%d", (unsigned)len,
             (unsigned)interp->arena_used_bytes(), ARENA_BYTES, stride, FEATURES, s_cutoff, SMOOTH_N);
    return true;
}

// one frontend frame -> input row; run the model once the input holds `stride` frames
static bool push_frame(const uint16_t *v)
{
    const float scale = in->params.scale;
    const int zp = in->params.zero_point;
    int8_t *row = in->data.int8 + frames * FEATURES;
    for (int i = 0; i < FEATURES; i++) {
        int q = (int)lroundf(v[i] * 0.0390625f / scale) + zp;
        row[i] = (int8_t)(q < -128 ? -128 : q > 127 ? 127 : q);
    }
    if (++frames < stride) return false;
    frames = 0;
    if (interp->Invoke() != kTfLiteOk) return false;

    probs[prob_i] = (out->data.uint8[0] - out->params.zero_point) * out->params.scale;
    prob_i = (prob_i + 1) % SMOOTH_N;
    if (warmup > 0) {
        warmup--;
        return false;
    }
    float sum = 0;
    for (float p : probs) sum += p;
    float avg = sum / SMOOTH_N;
    if (avg > peak) peak = avg;
    if (avg < s_cutoff) {
        if (avg >= NEAR) {
            if (avg > burst) burst = avg;
        } else if (burst > 0) { // the burst is over and never reached the cutoff
            ESP_LOGI(TAG, "near miss: peak %.2f (cutoff %.2f)", burst, s_cutoff);
            burst = 0;
        }
        return false;
    }
    ESP_LOGI(TAG, "detected (%.2f, cutoff %.2f)", avg, s_cutoff);
    burst = 0;
    memset(probs, 0, sizeof(probs));
    warmup = REFRACTORY;
    return true;
}

bool ww_feed(const int16_t *pcm, size_t count)
{
    if (!interp) return false;
    bool hit = false;
    while (count > 0) {
        size_t used = 0;
        FrontendOutput o = FrontendProcessSamples(&fe, pcm, count, &used);
        pcm += used, count -= used;
        if (o.values && o.size == FEATURES && push_frame(o.values)) hit = true;
        if (used == 0) break;
    }
    return hit;
}

void ww_reset()
{
    if (!interp) return;
    FrontendReset(&fe);
    vars->ResetAll();
    frames = 0;
    memset(probs, 0, sizeof(probs));
    warmup = REFRACTORY;
}

float ww_peak()
{
    float p = peak;
    peak = 0;
    return p;
}

void ww_set_cutoff(float c)
{
    if (c > 0.05f && c < 0.99f) s_cutoff = c;
}

float ww_cutoff() { return s_cutoff; }

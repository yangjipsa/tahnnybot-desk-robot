// Smile / neutral from the face crop (2026-11-05).
// Model: tools/expression/smile48_int8.tflite (FER2013 happy vs neutral, 48x48 gray, int8 in/out, 27.8 KB,
// 1.36 M MAC, ops CONV_2D DEPTHWISE_CONV_2D MAX_POOL_2D MEAN FULLY_CONNECTED LOGISTIC). FER2013 has no open
// licence, so the model file is NOT in the public repository: add your own as main/smile48.tflite.
// Crop (preprocessing used for training): rotate so the eye line is level, square side S = 2.5 x (eye distance +
// eye-to-mouth distance) / 2, centre 0.135 S below the eye centre, bilinear to 48x48, gray = (77R+150G+29B)>>8,
// input q = gray - 128, output P = (q + 128) / 256.
#include "expression.hpp"

#include <math.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "tensorflow/lite/micro/micro_interpreter.h"
#include "tensorflow/lite/micro/micro_mutable_op_resolver.h"
#include "tensorflow/lite/schema/schema_generated.h"

static const char *TAG = "expr";

#ifdef HAVE_SMILE_MODEL
extern const uint8_t smile_start[] asm("_binary_smile48_tflite_start");
extern const uint8_t smile_end[] asm("_binary_smile48_tflite_end");
#else
static const uint8_t *const smile_start = nullptr, *const smile_end = nullptr; // no model: expression off
#endif

#define IN    48
#define ARENA (64 * 1024) // README estimate ~57 KB; the real use is logged at init

static tflite::MicroInterpreter *s_it;
static TfLiteTensor *s_in, *s_out;

bool expr_init()
{
    size_t len = smile_end - smile_start;
    if (!len) return false;
    auto *model_buf = (uint8_t *)heap_caps_aligned_alloc(16, len, MALLOC_CAP_SPIRAM); // embedded files aren't aligned
    auto *arena = (uint8_t *)heap_caps_aligned_alloc(16, ARENA, MALLOC_CAP_SPIRAM);
    if (!model_buf || !arena) return false;
    memcpy(model_buf, smile_start, len);
    const tflite::Model *model = tflite::GetModel(model_buf);
    static tflite::MicroMutableOpResolver<6> ops;
    ops.AddConv2D();
    ops.AddDepthwiseConv2D();
    ops.AddMaxPool2D();
    ops.AddMean();
    ops.AddFullyConnected();
    ops.AddLogistic();
    static tflite::MicroInterpreter it(model, ops, arena, ARENA);
    if (it.AllocateTensors() != kTfLiteOk) {
        ESP_LOGE(TAG, "AllocateTensors failed");
        return false;
    }
    s_it = &it;
    s_in = it.input(0);
    s_out = it.output(0);
    ESP_LOGI(TAG, "smile48: %u bytes, arena used %u / %u", (unsigned)len, (unsigned)it.arena_used_bytes(), ARENA);
    return true;
}

static inline float gray_at(const uint8_t *img, int w, int h, int x, int y)
{
    x = x < 0 ? 0 : x >= w ? w - 1 : x; // outside the frame: copy the edge
    y = y < 0 ? 0 : y >= h ? h - 1 : y;
    const uint8_t *p = img + 2 * (y * w + x);
    uint16_t v = (uint16_t)(p[0] << 8 | p[1]); // RGB565 big endian
    int r = (v >> 11) & 31, g = (v >> 5) & 63, b = v & 31;
    r = (r << 3) | (r >> 2); // 5/6 bit -> 8 bit
    g = (g << 2) | (g >> 4);
    b = (b << 3) | (b >> 2);
    return (float)((77 * r + 150 * g + 29 * b) >> 8);
}

float expr_run(const uint8_t *img, int w, int h, const int *kp)
{
    if (!s_it) return -1;
    float lx = kp[0], ly = kp[1], mlx = kp[2], mly = kp[3], rx = kp[6], ry = kp[7], mrx = kp[8], mry = kp[9];
    float ex = (lx + rx) / 2, ey = (ly + ry) / 2;
    float th = atan2f(ry - ly, rx - lx), c = cosf(th), s = sinf(th);
    float d_eye = hypotf(rx - lx, ry - ly);
    float d_em = hypotf((mlx + mrx) / 2 - ex, (mly + mry) / 2 - ey);
    float S = 2.5f * (d_eye + d_em) / 2;
    if (S < 8) return -1; // keypoints collapsed
    int8_t *q = s_in->data.int8;
    for (int v = 0; v < IN; v++) {
        float py = ((v + 0.5f) / IN - 0.5f + 0.135f) * S;
        for (int u = 0; u < IN; u++) {
            float px = ((u + 0.5f) / IN - 0.5f) * S;
            float sx = ex + c * px - s * py, sy = ey + s * px + c * py;
            int x0 = (int)floorf(sx), y0 = (int)floorf(sy);
            float fx = sx - x0, fy = sy - y0;
            float g = (gray_at(img, w, h, x0, y0) * (1 - fx) + gray_at(img, w, h, x0 + 1, y0) * fx) * (1 - fy) +
                      (gray_at(img, w, h, x0, y0 + 1) * (1 - fx) + gray_at(img, w, h, x0 + 1, y0 + 1) * fx) * fy;
            int gi = (int)lroundf(g);
            q[v * IN + u] = (int8_t)(gi - 128);
        }
    }
    if (s_it->Invoke() != kTfLiteOk) return -1;
    return (s_out->data.int8[0] + 128) / 256.0f;
}

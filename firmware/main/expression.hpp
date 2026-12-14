#pragma once
// On-board smile / neutral classifier (tools/expression, smile48_int8.tflite, TFLite Micro).
#include <stdint.h>

// Loads the model (arena in PSRAM). False if it could not be set up; expr_run() then returns a negative value.
bool expr_init();

// rgb565be: the camera frame (w x h, RGB565 big endian). kp: the face detector's 10 keypoint values
// (left eye, left mouth, nose, right eye, right mouth as x,y pairs). Returns P(smile) 0..1, or -1 on error.
float expr_run(const uint8_t *rgb565be, int w, int h, const int *kp);

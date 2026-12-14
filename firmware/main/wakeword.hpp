#pragma once
// Custom "Tahnny" wake word: microWakeWord streaming int8 model (training recipe: wakeword/README.md) run with
// TFLite Micro on the same 16 kHz audio the ESP-SR AFE hands out.
#include <stddef.h>
#include <stdint.h>

bool ww_init();                                 // loads the embedded tahnny.tflite; false if it can't run
bool ww_feed(const int16_t *pcm, size_t count); // true when the wake word was just heard
void ww_reset();                                // forget audio history (call after a recording ends)
float ww_peak();                                // highest smoothed probability since the last call (tuning log)
void ww_set_cutoff(float c);                    // detection threshold on the smoothed probability (0.05..0.99, default 0.70)
float ww_cutoff();

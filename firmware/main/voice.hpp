#pragma once
// Wake words + voice questions (ESP-SR AFE + WakeNet "Jarvis", our microWakeWord "Tahnny", Sense PDM mic).
//   "Tahnny" or "Jarvis" -> record the question until the speaker stops (max 8 s) -> LLM (audio) -> answer on the LCD
#include "esp_err.h"

esp_err_t voice_start();

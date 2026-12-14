#pragma once
// Text questions to the LLM chosen on the settings page (Gemini for now), called directly over HTTPS.
// The answer is logged as "ANSWER: ..." and its trailing emoticon tag (e.g. "[^^]") drives the face.
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

esp_err_t llm_start();
// Queue a question (UTF-8). Returns false if one is already in flight or the text is empty/too long.
// with_photo: attach the next camera frame (JPEG 320x240) so the LLM can answer about what it sees.
bool llm_ask(const char *question, const char *model_override = nullptr, bool with_photo = false);

// Voice question: 16 kHz 16-bit mono PCM (malloc'd; ownership passes on success).
bool llm_ask_audio(int16_t *pcm, size_t bytes, bool with_photo = false);

// Camera hand-off, called from the camera loop with each fresh frame (before anything is drawn on it).
bool llm_photo_wanted();
void llm_photo_deliver(uint8_t *jpg, size_t len); // takes ownership (malloc'd)

// Start SNTP (Korea time) once Wi-Fi has an address; the time goes into the system prompt.
void llm_clock_start();

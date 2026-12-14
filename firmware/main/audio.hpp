#pragma once
// Speaker test sounds through the head board's MAX98357A (I2S1: DIN GPIO4, BCLK GPIO5, LRC GPIO6).
// The I2S channel is enabled only while a sound plays (robot_wiring.md: no I2S clocks into an unpowered amp).

// Creates the I2S channel and the player task. Plays nothing.
void audio_init();

// Host command "@SND ..." (arguments after "@SND"): beep [Hz] [ms] | scale | chirp | vol <0..100> | wake [0..3] | (empty = status).
void audio_cmd(const char *args);

// Short sound effects for firmware events (no-op if audio is off). Non-blocking.
void audio_beep(int hz, int ms);

// Cute "I heard you" sound after the wake word (choice and volume come from NVS). Non-blocking.
void audio_wake();
// Sound when the question has been heard and goes off to the model. Non-blocking.
void audio_think();

// Spoken answers (owner 2026-11-24). The LLM task fetches speech and hands it over; while audio_speaking() is true the
// wake words are ignored so the robot does not answer its own voice.
bool audio_say_enabled();   // "@SND say on|off"
const char *audio_voice();  // "@SND voice <name>"
bool audio_speaking();
void audio_speak_begin();   // speech is on its way (mute the wake words already)
void audio_speak_cancel();  // nothing will come / stop playing
// Streamed playback of mono 16-bit PCM at `rate` Hz from a malloc'd block that is still being filled:
// start (with the samples decoded so far) -> avail (new total) ... -> done. After done the player frees the block
// when it has played everything; done() returns false if playback never started (then the caller frees it).
#include <stddef.h>
#include <stdint.h>
void audio_stream_start(void *block, const int16_t *pcm, size_t samples, int rate);
void audio_stream_avail(size_t samples);
bool audio_stream_done();

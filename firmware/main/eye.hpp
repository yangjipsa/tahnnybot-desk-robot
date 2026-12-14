#pragma once
// Animated face on a GC9A01 240x240 round LCD. Rendering runs in its own task (CPU1).
// Two styles share the same expressions, named after emoticons: "._." ":)" "^^" ";)" "><" "ㅠㅠ" "-_-" ":O" "zZ" ":3" ":~"
#include <stdint.h>

#include "esp_err.h"

// Base state set by the main loop; each maps to a default expression.
enum class EyeMood {
    Idle,    // nobody in view        -> "._."
    Seen,    // face, nobody enrolled -> ":)"
    Known,   // enrolled face         -> "^^"
    Unknown, // face not in DB        -> ":~"
    Sleepy,  // nobody for a while    -> "zZ"
};

esp_err_t eye_init();
// x, y in -1..1: where the face should look (0,0 = straight ahead)
void eye_look(float x, float y);
void eye_set_mood(EyeMood mood);
void eye_blink();
// Show an emoticon expression for duration_ms, then return to the mood's expression.
// Returns false if the name is unknown.
bool eye_show(const char *emoticon, int duration_ms);

// True while an eye_show() expression is still running (listening, thinking, answer...). Ambient reactions
// ("someone appeared") check it so they don't overwrite a conversation face.
bool eye_busy();
// Face style: "night" (black face, glowing yellow eyes, default), "book" (white picture-book face)
// or "retro" (1-bit dot-matrix emoticons).
// Returns false if the name is unknown.
bool eye_set_style(const char *style);
// LCD picture rotation in degrees counter-clockwise (0 / 90 / 180 / 270), saved in NVS. False if the value is not one of them.
// Face zoom about the screen centre (0.8..1.8, default 1.3), saved in NVS.
float eye_zoom();
bool eye_set_zoom(float k);
int eye_rotation();
bool eye_set_rotation(int deg);
// Camera mode for photo questions: live mirrored view with a 3-2-1 countdown ring, a white flash,
// then the captured frame for 1.5 s, then back to the face (all timed by the face task).
void eye_camera_start(int countdown_ms);
// Called by the camera loop with each clean frame (RGB565 big-endian, before anything is drawn on it).
bool eye_camera_wants_frame();
void eye_camera_frame(const uint8_t *rgb565be, int w, int h);
// True while the camera view is live (countdown/flash): the camera loop can skip face detection.
bool eye_camera_live();
// Show UTF-8 text (e.g. an LLM answer) in pages, then the given expression (may be null) for 4 s.
void eye_show_text(const char *utf8, const char *face_after);
// Listening cue while a voice question is recorded: edge ring whose brightness follows the mic level.
void eye_listen(bool on);
void eye_listen_level(float dbfs);
// Space-separated list of supported emoticon names
const char *eye_expressions();
// Diagnostics: stop/resume drawing (to measure its impact on detection fps)
void eye_pause(bool paused);

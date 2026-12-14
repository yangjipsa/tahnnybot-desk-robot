#pragma once
// EM3 servos on the head board bus: body yaw (ID 1) + push-rod neck (ID 2 right, ID 3 left, mirrored).
// Face tracking turns the body and nods the head toward the largest face.

// Starts the servo task (50 Hz SyncWrite stream). Waits for the servos to answer, so the rail can come on later.
void servo_init();

// Called once per camera frame. face: a face is in view; ex, ey: its centre relative to the image centre, -1..1
// (+x = right in the image, +y = down); roll: the eye line's angle in the image in deg (+ = clockwise on screen),
// NAN if the face has no keypoints. The head copies the person's tilt (mirror-like).
void servo_track(bool face, float ex, float ey, float roll);
// Ignore tracking input for this long (photo countdown): the head keeps its pose.
void servo_hold(int ms);

// Host command "@TRACK ..." (arguments after "@TRACK"): on | off | center | yaw -1|1 | pitch -1|1 | roll -1|0|1 |
// gain <0..2> | (empty = status). roll 0 = don't copy head tilts.
void servo_cmd(const char *args);

// Host command "@SERVO ...": scan (which IDs answer) | id N (give the ONE connected servo ID N, saved).
void servo_admin(const char *args);

// A quick double nod on top of tracking (~0.8 s), e.g. when the person smiles.
void servo_nod();

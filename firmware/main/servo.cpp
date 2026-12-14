// EM3 servo bus + face tracking (2026-11-02).
//
// Bus: UART1 1 Mbps half duplex through the head board buffer U1 (TX GPIO43, RX GPIO44, DIR = RTS on GPIO1),
// RS485 half-duplex mode set before the pins, UART ISR in IRAM (the DIR line is dropped by the TX-done ISR).
// Motion follows the nanoDuck rules (answer from the nanoDuck lead, 2026-11-01):
//   - gains in RAM at start: Ki 100, punch 60, deadband 0.3 deg; angle limits first
//   - one SyncWrite per 20 ms frame, speed = |this target - last target| / 20 ms, acceleration 150
//   - start from the present position (no jump at torque-on), >= 3 ms after a broadcast before reading
// Only the servo task touches the bus; servo_track() just moves the targets.
//
// Kinematics (owner model 2026-11-01, neck_sim --preset owner261101): head deg per servo deg = 0.49 for nod
// (both neck servos, opposite commands because they are mounted mirrored), 0.66 for tilt (same commands).
// Tracking (velocity based, 2026-11-02 - the first version moved the target once per camera frame, and with
// 3-10 fps the servos went stop-go): each camera frame stores the face's angular error and the command at that
// moment. At 50 Hz the task takes the part of that error not yet covered (error - command moved since the frame)
// and turns it into a speed (KV x remaining, capped, with an acceleration limit), so the motion stays continuous
// between frames and does not overshoot on a stale error. No face for 3 s -> back to centre the same way.
// Head tilt (2026-11-02): the face detector also gives 5 keypoints (eyes, nose, mouth corners - order from esp-dl
// FeatImagePreprocessor's 112 px template: left eye, left mouth, nose, right eye, right mouth). The eye line's angle
// in the image is the person's tilt relative to the head (the camera tilts with it), so it is followed the same
// relative way, smoothed, with a dead zone. Tilt = both neck servos the same way (0.66 head deg per servo deg); the
// nod + tilt servo sum is kept inside the RAM angle limit.

#include "servo.hpp"
#include "eye.hpp"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <atomic>

#include "driver/gpio.h"
#include "driver/uart.h"
#include "esp_intr_alloc.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "servo";

#define BUS        UART_NUM_1
#define PIN_TX     GPIO_NUM_43 // D6
#define PIN_RX     GPIO_NUM_44 // D7
#define PIN_DIR    GPIO_NUM_1  // D0, R4 pull-down = listen at boot
#define BAUD       1000000
#define RATE_HZ    50

#define ID_YAW     1
#define ID_R       2 // right seen from the front
#define ID_L       3 // left
#define CENTRE     1500 // 0.1 deg

#define NOD_GAIN   0.49f // head deg per servo deg
#define YAW_LIMIT  60    // servo angle limits around the centre, deg (RAM)
#define NECK_LIMIT 60   // 2026-11-02: 40 left no room for tilt once the head looked up (owner model is clear to +-80)
#define YAW_MAX    50.0f // tracking target limits, deg
#define PITCH_UP   22.0f // head up (the owner model reaches ~25 at servo -74)
#define PITCH_DOWN 15.0f
#define HFOV_HALF  33.0f // OV3660 QVGA, approx. half field of view, deg
#define VFOV_HALF  25.0f
#define DEADZONE   0.08f // face within this of the centre: hold ...
#define DEADZONE_OUT 0.13f // ... and only start again beyond this (no chatter at the edge)
#define EX_SMOOTH  0.5f  // face position low-pass per frame (the box jitters a few pixels)
// 2026-11-22 owner: "the abrupt moves should go" -> gentler defaults (were KV 3, 60/45/40 deg/s, 240 deg/s^2);
// "@TRACK speed 0.3..2" scales the speed and acceleration limits live.
#define KV         2.0f   // 1/s: speed = KV x remaining error (x gain)
#define YAW_VMAX   36.0f  // deg/s
#define PITCH_VMAX 28.0f
#define TILT_GAIN  0.66f // head deg per servo deg (tilt)
#define ROLL_MAX   15.0f // head tilt limit, deg
#define ROLL_VMAX  24.0f
#define ROLL_ON    15.0f // the person's tilt must exceed this to be copied ... (owner 2026-11-02: stay upright
#define ROLL_OFF   8.0f  // ... and drop below this to go back upright      unless the tilt is deliberate)
#define SERVO_SUM_MAX 57.0f // |nod| + |tilt| servo deg, inside NECK_LIMIT 60
#define AMAX       110.0f // deg/s^2, speed change limit (smooth starts and stops)
#define STALE_US   700000 // a camera error older than this is not followed any more
#define LOST_US    3000000

#define A_ANGLE_MIN 0x0B
#define A_ANGLE_MAX 0x0D
#define A_DEADBAND  0x18
#define A_PUNCH     0x1A
#define A_KI        0x1D
#define A_TORQUE    0x30
#define A_GOAL      0x35
#define A_POS       0x4A

static std::atomic<bool> s_enabled{true};
static std::atomic<float> s_cmd_yaw{0}, s_cmd_pitch{0};   // commands now (written by the task)
static std::atomic<float> s_err_yaw{0}, s_err_pitch{0};   // face error at the last frame, deg
static std::atomic<float> s_snap_yaw{0}, s_snap_pitch{0}; // commands at that frame
static std::atomic<float> s_cmd_roll{0}, s_err_roll{0}, s_snap_roll{0}; // head tilt, same scheme
static std::atomic<int64_t> s_last_roll_us{0};
static int s_roll_dir = -1;   // 2026-11-02: +1 tilted the wrong way on the robot; "@TRACK roll 1|-1|0" (0 = off)
static std::atomic<int64_t> s_last_face_us{0};
static std::atomic<bool> s_go_centre{false};
static std::atomic<int64_t> s_nod_start_us{0}; // servo_nod(): double nod overlay
#define NOD_AMP 7.0f  // head deg down
#define NOD_US  800000
static float s_speed = 1.0f;  // scales VMAX and AMAX ("@TRACK speed 0.7")
static float s_gain = 1.0f;   // scales KV ("@TRACK gain 0.5" = half speed)
static int s_yaw_dir = -1;    // 2026-11-02: +1 turned the body away from the face on the real robot
static int s_pitch_dir = 1;   // flip with "@TRACK pitch -1" if the head nods away
static bool s_present[4];
static std::atomic<bool> s_ready{false};
static std::atomic<int> s_admin{0}; // "@SERVO ...": 1 = scan, 2 | new ID << 8 = set ID; run by the servo task

// ---- bus ----

static void put(uint8_t *p, int &n, uint8_t id, uint8_t inst, const uint8_t *params, int np)
{
    n = 0;
    p[n++] = 0xFF;
    p[n++] = 0xFF;
    p[n++] = id;
    p[n++] = (uint8_t)(np + 2);
    p[n++] = inst;
    for (int i = 0; i < np; i++) p[n++] = params[i];
    uint32_t sum = 0;
    for (int i = 2; i < n; i++) sum += p[i];
    p[n++] = (uint8_t)~sum;
}

// Send one packet; for a non-broadcast ID read the status reply (params copied to out). Returns false on no reply.
static bool txn(uint8_t id, uint8_t inst, const uint8_t *params, int np, uint8_t *out = nullptr, int nout = 0)
{
    uint8_t p[64];
    int n;
    put(p, n, id, inst, params, np);
    uart_flush_input(BUS);
    uart_write_bytes(BUS, p, n);
    uart_wait_tx_done(BUS, pdMS_TO_TICKS(5));
    if (id == 0xFE) {
        vTaskDelay(pdMS_TO_TICKS(3)); // the first packet after a broadcast gets lost otherwise (nanoDuck)
        return true;
    }
    uint8_t r[32];
    int want = 6 + nout, got = 0;
    int64_t end = esp_timer_get_time() + 5000;
    while (got < want && esp_timer_get_time() < end) {
        int k = uart_read_bytes(BUS, r + got, want - got, pdMS_TO_TICKS(2));
        if (k > 0) got += k;
    }
    if (got < want || r[0] != 0xFF || r[1] != 0xFF || r[2] != id) return false;
    if (out) memcpy(out, r + 5, nout);
    return true;
}

static bool ping(uint8_t id) { return txn(id, 0x01, nullptr, 0); }

static bool write_reg(uint8_t id, uint8_t addr, const uint8_t *data, int len)
{
    uint8_t q[16];
    q[0] = addr;
    memcpy(q + 1, data, len);
    return txn(id, 0x03, q, len + 1);
}

static bool write16(uint8_t id, uint8_t addr, int v)
{
    uint8_t d[2] = {(uint8_t)v, (uint8_t)(v >> 8)};
    return write_reg(id, addr, d, 2);
}

static int read_pos(uint8_t id)
{
    uint8_t q[2] = {A_POS, 2}, d[2];
    if (!txn(id, 0x02, q, 2, d, 2)) return -1;
    return d[0] | d[1] << 8;
}

static void torque_all(bool on)
{
    uint8_t q[2] = {A_TORQUE, (uint8_t)(on ? 1 : 0)};
    txn(0xFE, 0x03, q, 2);
}

// One SyncWrite of 0x35 (pos, speed, acc, dec) for the present servos.
static void sync_goal(const int *pos, int *last)
{
    uint8_t q[2 + 3 * 7];
    int n = 0;
    q[n++] = A_GOAL;
    q[n++] = 6;
    for (int id = 1; id <= 3; id++) {
        if (!s_present[id]) continue;
        int vel = abs(pos[id] - last[id]) * RATE_HZ; // arrive exactly at the next frame
        if (vel < 200) vel = 200;
        if (vel > 7200) vel = 7200;
        q[n++] = (uint8_t)id;
        q[n++] = (uint8_t)pos[id];
        q[n++] = (uint8_t)(pos[id] >> 8);
        q[n++] = (uint8_t)vel;
        q[n++] = (uint8_t)(vel >> 8);
        q[n++] = 150;
        q[n++] = 150;
        last[id] = pos[id];
    }
    if (n > 2) txn(0xFE, 0x83, q, n);
}

static void bus_init()
{
    uart_config_t c = {};
    c.baud_rate = BAUD;
    c.data_bits = UART_DATA_8_BITS;
    c.parity = UART_PARITY_DISABLE;
    c.stop_bits = UART_STOP_BITS_1;
    c.flow_ctrl = UART_HW_FLOWCTRL_DISABLE;
    c.source_clk = UART_SCLK_DEFAULT;
    ESP_ERROR_CHECK(uart_driver_install(BUS, 512, 256, 0, NULL, ESP_INTR_FLAG_IRAM));
    ESP_ERROR_CHECK(uart_param_config(BUS, &c));
    ESP_ERROR_CHECK(uart_set_mode(BUS, UART_MODE_RS485_HALF_DUPLEX)); // before the pins: DIR never pulses high
    ESP_ERROR_CHECK(uart_set_pin(BUS, PIN_TX, PIN_RX, PIN_DIR, UART_PIN_NO_CHANGE));
    uart_set_rx_timeout(BUS, 3);
}

// ---- set-up commands ("@SERVO ...", 2026-12-14) ----
// New EM3 servos all ship as ID 1. "@SERVO id N" gives the ONE servo on the bus a new ID (saved in the servo):
// FLASH_SW (0x2E) is raised around the ID write (0x07), otherwise the servo forgets it at the next power-on.
// Same steps as the nanoDuck EM3 tools that set the IDs of our robot.
#define A_ID       0x07
#define A_FLASH_SW 0x2E

static int scan_bus(int *ids, int max)
{
    int n = 0;
    for (int id = 0; id <= 20; id++)
        if (ping(id)) {
            if (n < max) ids[n] = id;
            n++;
        }
    return n;
}

static bool setup_servos(int *last);

static void flash_sw_off(int id)
{
    uint8_t off = 0;
    for (int k = 0; k < 3; k++)
        if (write_reg(id, A_FLASH_SW, &off, 1)) return;
}

// Runs a pending "@SERVO" request. Returns true if it ran (the caller re-syncs its pose from last[]).
static bool admin_poll(int *last)
{
    int req = s_admin.exchange(0);
    if (!req) return false;
    int what = req & 0xFF, to = req >> 8;
    int ids[8], n = scan_bus(ids, 8);
    char list[48] = "";
    for (int i = 0, k = 0; i < n && i < 8; i++) k += snprintf(list + k, sizeof(list) - k, " %d", ids[i]);
    if (what == 1) {
        ESP_LOGI(TAG, "SERVO scan: %d servo(s) answer, IDs:%s", n, n ? list : " none");
    } else if (n != 1) {
        ESP_LOGW(TAG, "SERVO id %d: %d servos answer (IDs:%s). Connect exactly ONE servo to set its ID.", to, n,
                 n ? list : " none");
    } else if (ids[0] == to) {
        ESP_LOGI(TAG, "SERVO id %d: the servo already has ID %d", to, to);
    } else {
        int from = ids[0];
        uint8_t on = 1, nid = (uint8_t)to;
        if (!write_reg(from, A_FLASH_SW, &on, 1)) { // also releases the torque
            ESP_LOGW(TAG, "SERVO id: ID %d did not accept the save switch - nothing changed, try again", from);
        } else {
            vTaskDelay(pdMS_TO_TICKS(50));
            write_reg(from, A_ID, &nid, 1); // no reply after an ID change
            vTaskDelay(pdMS_TO_TICKS(100));
            bool moved = ping(to);
            flash_sw_off(moved ? to : from); // always close the save switch again
            if (!moved && !ping(from)) flash_sw_off(to);
            vTaskDelay(pdMS_TO_TICKS(20));
            if (moved)
                ESP_LOGI(TAG, "SERVO id: ID %d -> %d done (saved in the servo). Power-cycle and run \"@SERVO scan\" to "
                              "confirm.", from, to);
            else
                ESP_LOGW(TAG, "SERVO id: the change did not take, the servo is still ID %d. Try again.", from);
        }
    }
    setup_servos(last); // refresh which of ID 1..3 answer, hold them where they are
    return true;
}

void servo_admin(const char *a)
{
    while (*a == ' ') a++;
    if (!strncmp(a, "scan", 4)) {
        s_admin = 1;
    } else if (!strncmp(a, "id", 2)) {
        int to = atoi(a + 2);
        if (to < 1 || to > 20) {
            ESP_LOGW(TAG, "SERVO id N: N = 1..20 (TahnnyBot uses 1 yaw, 2 right neck, 3 left neck)");
            return;
        }
        s_admin = 2 | to << 8;
    } else {
        ESP_LOGI(TAG, "SERVO scan | id N   (id: connect exactly one servo)");
    }
}

// ---- servo task ----

static bool setup_servos(int *last)
{
    int n = 0;
    for (int id = 1; id <= 3; id++) {
        s_present[id] = ping(id);
        n += s_present[id];
    }
    if (!n) return false;
    for (int id = 1; id <= 3; id++) {
        if (!s_present[id]) continue;
        int lim = (id == ID_YAW ? YAW_LIMIT : NECK_LIMIT) * 10;
        write16(id, A_ANGLE_MIN, CENTRE - lim);
        write16(id, A_ANGLE_MAX, CENTRE + lim);
        write16(id, A_KI, 100);
        uint8_t punch = id == ID_YAW ? 60 : 40, db[2] = {3, 3}; // neck is light: 40 (nanoDuck advice) - less buzz
        write_reg(id, A_PUNCH, &punch, 1);
        write_reg(id, A_DEADBAND, db, 2);
        int p = read_pos(id);
        last[id] = p > 0 ? p : CENTRE;
        uint8_t g[7] = {A_GOAL, (uint8_t)last[id], (uint8_t)(last[id] >> 8), 200, 0, 150, 150};
        txn(id, 0x03, g, 7); // hold where it is
    }
    torque_all(true);
    ESP_LOGI(TAG, "servos: yaw %s, right(ID2) %s, left(ID3) %s - torque on, tracking %s",
             s_present[1] ? "ok" : "-", s_present[2] ? "ok" : "-", s_present[3] ? "ok" : "-",
             s_enabled ? "on" : "off");
    return true;
}

static float clampf(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; }

static float slew(float cur, float target, float max_step)
{
    float d = target - cur;
    if (d > max_step) d = max_step;
    if (d < -max_step) d = -max_step;
    return cur + d;
}

static volatile int64_t s_hold_until = 0;
void servo_hold(int ms) { s_hold_until = esp_timer_get_time() + (int64_t)ms * 1000; }

static void servo_task(void *)
{
    int last[4] = {0, CENTRE, CENTRE, CENTRE};
    for (int tries = 0; !setup_servos(last); tries++) { // servo rail may come on later
        admin_poll(last); // ID set-up works before any servo answers on 1..3
        if (tries == 3) eye_show_text("No reply from\nthe servos\nCheck SW1 power\nand the cables", "._.");
        vTaskDelay(pdMS_TO_TICKS(2000));
    }
    s_ready = true;

    // Start the commands from where the servos are (no jump), then ease to the targets.
    float yaw = s_present[ID_YAW] ? (last[ID_YAW] - CENTRE) / 10.0f : 0;
    float pitch = 0;
    if (s_present[ID_R] && s_present[ID_L]) {
        float c = ((last[ID_R] - CENTRE) - (last[ID_L] - CENTRE)) / 20.0f; // servo deg, nod part
        pitch = -c * NOD_GAIN * s_pitch_dir;
    }
    float roll = 0; // head tilt, deg
    if (s_present[ID_R] && s_present[ID_L]) roll = ((last[ID_R] - CENTRE) + (last[ID_L] - CENTRE)) / 20.0f * TILT_GAIN;

    bool torque = true;
    int64_t off_since = 0;
    float vy = 0, vp = 0, vr = 0; // deg/s
    const float dt = 1.0f / RATE_HZ;
    s_cmd_yaw = yaw;
    s_cmd_pitch = pitch;
    s_cmd_roll = roll;
    TickType_t wake = xTaskGetTickCount();
    while (true) {
        vTaskDelayUntil(&wake, pdMS_TO_TICKS(1000 / RATE_HZ));
        if (admin_poll(last)) { // servos may have changed: continue from where they are now, no burst, no jump
            yaw = s_present[ID_YAW] ? (last[ID_YAW] - CENTRE) / 10.0f : 0;
            pitch = roll = 0;
            if (s_present[ID_R] && s_present[ID_L]) {
                float c0 = ((last[ID_R] - CENTRE) - (last[ID_L] - CENTRE)) / 20.0f;
                pitch = -c0 * NOD_GAIN * s_pitch_dir;
                roll = ((last[ID_R] - CENTRE) + (last[ID_L] - CENTRE)) / 20.0f * TILT_GAIN;
            }
            vy = vp = vr = 0;
            torque = true; // setup_servos() switched it on
            off_since = 0;
            s_cmd_yaw = yaw;
            s_cmd_pitch = pitch;
            s_cmd_roll = roll;
            wake = xTaskGetTickCount();
            continue;
        }
        int64_t now = esp_timer_get_time();
        float ry = 0, rp = 0, rr = 0; // remaining error to cover, deg
        if (now < s_hold_until) { // photo countdown: freeze (no chasing the last error, no "face lost" recentring)
            s_err_yaw = s_err_pitch = s_err_roll = 0; // drop the stale error
            s_last_face_us = now;
        } else if (!s_enabled || s_go_centre || now - s_last_face_us > LOST_US) {
            ry = -yaw; // back to centre
            rp = -pitch;
            rr = -roll;
            if (fabsf(yaw) < 0.3f && fabsf(pitch) < 0.3f && fabsf(roll) < 0.3f) s_go_centre = false;
        } else {
            if (now - s_last_face_us < STALE_US) {
                ry = s_err_yaw - (yaw - s_snap_yaw);
                rp = s_err_pitch - (pitch - s_snap_pitch);
            }
            if (!s_roll_dir || now - s_last_roll_us > LOST_US) rr = -roll; // no tilt info: straighten up
            else if (now - s_last_roll_us < STALE_US) rr = s_err_roll - (roll - s_snap_roll);
        }
        float k = KV * s_gain;
        const float sp = s_speed, am = AMAX * sp * dt;
        vy = slew(vy, clampf(k * ry, -YAW_VMAX * sp, YAW_VMAX * sp), am);
        vp = slew(vp, clampf(k * rp, -PITCH_VMAX * sp, PITCH_VMAX * sp), am);
        yaw = clampf(yaw + vy * dt, -YAW_MAX, YAW_MAX);
        pitch = clampf(pitch + vp * dt, -PITCH_DOWN, PITCH_UP);
        s_cmd_yaw = yaw;
        s_cmd_pitch = pitch;
        vr = slew(vr, clampf(k * rr, -ROLL_VMAX * sp, ROLL_VMAX * sp), am);
        roll = clampf(roll + vr * dt, -ROLL_MAX, ROLL_MAX);
        s_cmd_roll = roll;

        if (!s_enabled) { // tracking off: centre, then let go
            if (fabsf(yaw) < 0.5f && fabsf(pitch) < 0.5f && fabsf(roll) < 0.5f && torque) {
                if (!off_since) off_since = now;
                if (now - off_since > 1000000) {
                    torque_all(false);
                    torque = false;
                }
            }
        } else {
            off_since = 0;
            if (!torque) {
                torque_all(true);
                torque = true;
            }
        }
        if (!torque) continue;

        float nod = 0; // gesture overlay: two quick dips (sin^2 makes two bumps in NOD_US)
        int64_t nod_t = now - s_nod_start_us;
        if (nod_t >= 0 && nod_t < NOD_US) {
            float sn = sinf(2.0f * (float)M_PI * nod_t / NOD_US);
            nod = -NOD_AMP * sn * sn;
        }
        float c = -(pitch + nod) / NOD_GAIN * s_pitch_dir; // servo deg (nod); + = crank tips up = head down
        float d = roll / TILT_GAIN;                 // servo deg (tilt), both neck servos the same way
        float sum = fabsf(c) + fabsf(d);
        if (sum > SERVO_SUM_MAX) { // share the room: both shrink by the same factor (nod used to take all of it,
            float f = SERVO_SUM_MAX / sum; // so a looking-up head could not tilt at all - 2026-11-02 log)
            c *= f;
            d *= f;
        }
        int pos[4] = {0, CENTRE, CENTRE, CENTRE};
        pos[ID_YAW] = CENTRE + (int)lroundf(yaw * 10);
        pos[ID_R] = CENTRE + (int)lroundf((c + d) * 10);
        pos[ID_L] = CENTRE + (int)lroundf((-c + d) * 10);
        sync_goal(pos, last);
    }
}

// ---- public ----

void servo_init()
{
    bus_init();
    xTaskCreatePinnedToCore(servo_task, "servo", 3072, NULL, 6, NULL, 1);
}

void servo_track(bool face, float ex, float ey, float roll)
{
    if (!face || !s_enabled || !s_ready) return;
    if (esp_timer_get_time() < s_hold_until) return; // photo countdown: keep the pose
    if (!isnan(roll) && s_roll_dir) {
        static float smooth = 0; // the eye keypoints jitter by a few degrees frame to frame
        static bool tilting = false;
        smooth += 0.4f * (roll - smooth);
        // The camera tilts with the head, so the measured angle is relative: the person's own tilt is about the
        // head's tilt plus the measurement. Copy it only when it is clearly deliberate, otherwise stand upright.
        float cmd = s_cmd_roll;
        float person = cmd + s_roll_dir * smooth;
        tilting = fabsf(person) > (tilting ? ROLL_OFF : ROLL_ON);
        s_err_roll = tilting ? s_roll_dir * smooth : -cmd;
        s_snap_roll = cmd;
        s_last_roll_us = esp_timer_get_time();
    }
    static int64_t last_log = 0; // 1 Hz debug: what the camera measures vs what the head does
    int64_t t = esp_timer_get_time();
    if (t - last_log > 1000000) {
        last_log = t;
        ESP_LOGI(TAG, "face ex %+.2f ey %+.2f tilt %s%.0f deg | head yaw %+.1f pitch %+.1f tilt %+.1f",
                 ex, ey, isnan(roll) ? "n/a " : "", isnan(roll) ? 0.0f : roll, (float)s_cmd_yaw,
                 (float)s_cmd_pitch, (float)s_cmd_roll);
    }
    static float sx = 0, sy = 0;     // smoothed face position
    static bool hold_x = true, hold_y = true;
    static int64_t prev_us = 0;
    int64_t t_now = esp_timer_get_time();
    if (t_now - prev_us > 500000) { // face (re)appeared: start from where it is
        sx = ex;
        sy = ey;
    } else {
        sx += EX_SMOOTH * (ex - sx);
        sy += EX_SMOOTH * (ey - sy);
    }
    prev_us = t_now;
    hold_x = fabsf(sx) < (hold_x ? DEADZONE_OUT : DEADZONE); // hysteresis
    hold_y = fabsf(sy) < (hold_y ? DEADZONE_OUT : DEADZONE);
    // error first, then the snapshot: the task reads err - (cmd - snap)
    s_err_yaw = hold_x ? 0.0f : s_yaw_dir * sx * HFOV_HALF;
    s_err_pitch = hold_y ? 0.0f : s_pitch_dir * -sy * VFOV_HALF; // face above centre -> look up
    s_snap_yaw = (float)s_cmd_yaw;
    s_snap_pitch = (float)s_cmd_pitch;
    s_last_face_us = esp_timer_get_time();
}

void servo_nod()
{
    if (s_ready && s_enabled) s_nod_start_us = esp_timer_get_time();
}

void servo_cmd(const char *a)
{
    while (*a == ' ') a++;
    if (!strncmp(a, "on", 2)) {
        s_enabled = true;
    } else if (!strncmp(a, "off", 3)) {
        s_enabled = false;
    } else if (!strncmp(a, "center", 6)) {
        s_go_centre = true;
    } else if (!strncmp(a, "yaw", 3)) {
        s_yaw_dir = atoi(a + 3) < 0 ? -1 : 1;
    } else if (!strncmp(a, "pitch", 5)) {
        s_pitch_dir = atoi(a + 5) < 0 ? -1 : 1;
    } else if (!strncmp(a, "roll", 4)) {
        int v = atoi(a + 4);
        s_roll_dir = v < 0 ? -1 : v > 0 ? 1 : 0;
    } else if (!strncmp(a, "speed", 5)) {
        s_speed = clampf(atof(a + 5), 0.3f, 2.0f);
        ESP_LOGI(TAG, "track speed x%.2f", s_speed);
    } else if (!strncmp(a, "gain", 4)) {
        s_gain = clampf(atof(a + 4), 0.0f, 2.0f);
    }
    ESP_LOGI(TAG, "track %s | yaw dir %+d pitch dir %+d roll dir %+d gain %.2f | now yaw %.1f pitch %.1f roll %.1f "
                  "| servos %s%s%s",
             s_enabled ? "on" : "off", s_yaw_dir, s_pitch_dir, s_roll_dir, s_gain, (float)s_cmd_yaw,
             (float)s_cmd_pitch, (float)s_cmd_roll,
             s_present[1] ? "1" : "-", s_present[2] ? "2" : "-", s_present[3] ? "3" : "-");
}

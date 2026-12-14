// Face on a GC9A01 240x240 round LCD, with emoticon-named expressions in two styles:
//   night: black face with glowing deep-yellow eyes - default (TahnnyBot's black concept)
//   book : white picture-book face; night and book share one renderer, only the palette differs
//   retro: 1-bit dot matrix (20x20 cells of 12 px), upright emoticons
// Each expression is a short list of primitives (filled ellipses and round-capped polylines).
// Rows are rendered in stripes into two DMA buffers: ellipses fill horizontal runs, polylines
// test only pixels inside each segment's bounding box. ~22 ms per frame at 40 MHz, mostly SPI.
// Wiring (XIAO pins):
//   SCL/CLK -> D8 (GPIO7)   SDA/DIN -> D10 (GPIO9)   DC -> D9 (GPIO8)
//   CS -> D2 (GPIO3)   RST -> 3V3 (software reset)   VCC/BL -> 3V3   GND -> GND
// CS must be driven: with CS tied to GND the panel can't re-sync after a clock glitch at boot
// and stays black (seen on the first wiring attempt).
// The LCD uses the microSD SPI pins: no SD card while it's attached.
#include "eye.hpp"

#include <atomic>
#include <math.h>
#include <string.h>

#include "driver/spi_master.h"
#include "esp_attr.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_lcd_gc9a01.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"

static const char *TAG = "eye";

#define LCD_HOST     SPI2_HOST
#define LCD_PIN_SCLK 7
#define LCD_PIN_MOSI 9
#define LCD_PIN_DC   8
#define LCD_PIN_CS   3  // D2, unused on the expansion board
#define LCD_PIN_RST  -1 // tied to 3V3
#define LCD_PCLK_HZ  (40 * 1000 * 1000) // lower to 20 MHz if long jumpers show glitches
#define LCD_INVERT   true               // most GC9A01 modules need inversion
#define LCD_BGR      true               // flip if red and blue are swapped
#define LCD_MIRROR_X true               // this module shows x mirrored by default (countdown digits came out reversed)
// Picture rotation in degrees counter-clockwise relative to the module's native orientation: 0 / 90 / 180 / 270.
// 90 = head board on the first bracket; 0 = case v3 bracket (LCD pin tab down, 2026-11-21: the owner asked for
// "90 deg counter-clockwise", 180 turned out to be the wrong way, 0 is right). "@ROT <deg>" changes it live and saves
// it in NVS (namespace "eye", key "rot"), so a remounted LCD needs no rebuild.
#define LCD_ROT_DEFAULT 0

#define W         240
#define H         240
#define STRIPE    12 // rows per DMA transfer (2 internal DMA buffers of 5.6 KB)
#define FRAME_MS  33 // ~30 fps cap
#define TASK_PRIO 4  // above the USB preview encoder so animation stays smooth

// Face layout
#define EYE_DX   50 // eye center distance from screen center
#define EYE_Y    106
#define EYE_R    20
#define MOUTH_Y  160
#define GAZE_X   22 // eyes shift this far toward where it looks; mouth and cheeks half as far
#define GAZE_Y   14
#define CHEEK_DX 82
#define CHEEK_Y  150

// RGB888 -> RGB565, byte-swapped for SPI (panel expects big endian)
static constexpr uint16_t rgb(uint8_t r, uint8_t g, uint8_t b)
{
    uint16_t c = ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3);
    return (uint16_t)((c >> 8) | (c << 8));
}

// Colors for the drawn (non-retro) faces
struct Palette {
    uint16_t bg, ink, shine, cheek, tear, tongue;
    bool glow;         // soft halo around round eyes
    uint16_t halo[3];  // outer -> inner
};
static const Palette PAL_BOOK = { // white picture-book face
    rgb(250, 248, 240), rgb(34, 34, 40), rgb(255, 255, 255), rgb(255, 172, 188), rgb(110, 180, 245), rgb(235, 105, 125),
    false, {}};
static const Palette PAL_NIGHT = { // black face, glowing deep-yellow eyes
    rgb(6, 6, 8), rgb(255, 186, 20), rgb(255, 248, 225), rgb(130, 52, 64), rgb(110, 180, 245), rgb(235, 105, 125),
    true, {rgb(40, 28, 4), rgb(90, 62, 8), rgb(170, 120, 14)}};

enum Style { STYLE_BOOK, STYLE_NIGHT, STYLE_RETRO };
static const char *const STYLE_NAMES[] = {"book", "night", "retro"};

enum class Expr : uint8_t { Blank, Smile, Happy, Wink, Excited, Sad, Meh, Surprised, Sleepy, Kiss, Wavy, Count };
static const char *const EXPR_NAMES[] = {"._.", ":)", "^^", ";)", "><", "ㅠㅠ", "-_-", ":O", "zZ", ":3", ":~"};
static_assert(sizeof(EXPR_NAMES) / sizeof(EXPR_NAMES[0]) == (int)Expr::Count, "one name per expression");

static Expr expr_for(EyeMood m)
{
    switch (m) {
    case EyeMood::Seen: return Expr::Smile;
    case EyeMood::Known: return Expr::Smile; // calm smile; ^^ / >< are kept for the person smiling (2026-11-05)
    case EyeMood::Unknown: return Expr::Wavy;
    case EyeMood::Sleepy: return Expr::Sleepy;
    case EyeMood::Idle:
    default: return Expr::Blank;
    }
}

// ---- primitives ----
enum PrimType : uint8_t {
    P_ELL,    // filled ellipse
    P_HALF,   // lower half of an ellipse (open mouth)
    P_TONGUE, // ellipse clipped to its lower 3/4 (tongue inside an open mouth)
    P_POLY,   // round-capped polyline
};
#define MAX_PRIMS 24 // night eyes add three halo rings each
#define MAX_PTS   26

struct Prim {
    uint8_t type, n;
    uint16_t color;
    int16_t y0, y1; // rows touched
    float cx, cy, rx, ry;
    float r; // polyline half thickness
    float px[MAX_PTS], py[MAX_PTS];
};

struct Scene {
    Prim p[MAX_PRIMS];
    int n;
    uint16_t bg;
    bool overlay; // draw on top of the row as it is (camera view) instead of clearing it to bg
};

static void add_ell(Scene &s, uint8_t type, float cx, float cy, float rx, float ry, uint16_t c)
{
    if (s.n >= MAX_PRIMS) return;
    Prim &p = s.p[s.n++];
    p.type = type;
    p.color = c;
    p.cx = cx, p.cy = cy, p.rx = rx, p.ry = ry;
    p.y0 = (int16_t)floorf(cy - ry), p.y1 = (int16_t)ceilf(cy + ry);
    if (type == P_HALF) p.y0 = (int16_t)cy;
    if (type == P_TONGUE) p.y0 = (int16_t)(cy - ry / 2);
}

static Prim *begin_poly(Scene &s, float thickness, uint16_t c)
{
    if (s.n >= MAX_PRIMS) return nullptr;
    Prim &p = s.p[s.n++];
    p.type = P_POLY;
    p.color = c;
    p.r = thickness / 2;
    p.n = 0;
    return &p;
}

static void poly_pt(Prim *p, float x, float y)
{
    if (p && p->n < MAX_PTS) {
        p->px[p->n] = x, p->py[p->n] = y;
        p->n++;
    }
}

static void end_poly(Prim *p)
{
    if (!p) return;
    float lo = 1e9f, hi = -1e9f;
    for (int i = 0; i < p->n; i++) lo = fminf(lo, p->py[i]), hi = fmaxf(hi, p->py[i]);
    p->y0 = (int16_t)floorf(lo - p->r), p->y1 = (int16_t)ceilf(hi + p->r);
}

// Arc of radius r from angle a0 to a1 (degrees; 0 = right, 90 = down), appended to p.
static void arc_pts(Prim *p, float cx, float cy, float r, float a0, float a1, int segs, bool skip_first = false)
{
    for (int i = skip_first ? 1 : 0; i <= segs; i++) {
        float a = (a0 + (a1 - a0) * i / segs) * (float)M_PI / 180.f;
        poly_pt(p, cx + r * cosf(a), cy + r * sinf(a));
    }
}

static void add_arc(Scene &s, float cx, float cy, float r, float a0, float a1, float t, uint16_t c)
{
    Prim *p = begin_poly(s, t, c);
    arc_pts(p, cx, cy, r, a0, a1, 10);
    end_poly(p);
}

static void add_line(Scene &s, float x0, float y0, float x1, float y1, float t, uint16_t c)
{
    Prim *p = begin_poly(s, t, c);
    poly_pt(p, x0, y0);
    poly_pt(p, x1, y1);
    end_poly(p);
}

static esp_lcd_panel_handle_t panel = nullptr;
static SemaphoreHandle_t stripe_free; // counts stripe buffers not in flight

// Queue one stripe. If the transfer can't be queued, no done-callback will return the buffer:
// give it back here, otherwise the face task blocks forever and the LCD freezes.
static void draw_stripe(int y0, uint16_t *buf)
{
    esp_err_t err = esp_lcd_panel_draw_bitmap(panel, 0, y0, W, y0 + STRIPE, buf);
    if (err != ESP_OK) {
        static int reported = 0;
        if (reported++ < 3) ESP_LOGW(TAG, "LCD stripe at y=%d not sent: %s", y0, esp_err_to_name(err));
        xSemaphoreGive(stripe_free);
    }
}

#define FACE_CY 130.f              // vertical centre of the face content (eyes 106, mouth 160)
#define FACE_ZOOM_DEFAULT 1.3f
static volatile float s_zoom = FACE_ZOOM_DEFAULT; // "@ZOOM 1.0..1.8", saved in NVS ("eye"/"zoom" x100)
static volatile bool s_zoom_dirty = false;

// ---- expression builder ----
// sx/sy: gaze offset in px. hs: blink openness for round eyes (1 = open).
static void build_scene(Scene &s, const Palette &P, Expr e, int sx, int sy, float hs)
{
    s.n = 0;
    s.bg = P.bg;
    const float ex[2] = {120.f - EYE_DX + sx, 120.f + EYE_DX + sx};
    const float ey = EYE_Y + sy, mx = 120.f + sx / 2, my = MOUTH_Y + sy / 2;

    auto sparkle = [&](float cx, float r) {
        float ry = r * hs;
        if (ry < 4) { // mid-blink: closed-eye line
            add_line(s, cx - r * 0.8f, ey, cx + r * 0.8f, ey, 7, P.ink);
            return;
        }
        if (P.glow) { // halo rings, drawn first so the eye covers their centers
            add_ell(s, P_ELL, cx, ey, r + 9, ry + 9, P.halo[0]);
            add_ell(s, P_ELL, cx, ey, r + 5, ry + 5, P.halo[1]);
            add_ell(s, P_ELL, cx, ey, r + 2, ry + 2, P.halo[2]);
        }
        add_ell(s, P_ELL, cx, ey, r, ry, P.ink);
        if (hs > 0.6f) {
            add_ell(s, P_ELL, cx - 7, ey - 7 * hs, 6, 6 * hs, P.shine);
            add_ell(s, P_ELL, cx + 7, ey + 6 * hs, 3, 3 * hs, P.shine);
        }
    };
    auto happy_eye = [&](float cx) { add_arc(s, cx, ey + 6, 17, 200, 340, 8, P.ink); };
    auto cheeks = [&]() {
        add_ell(s, P_ELL, mx - CHEEK_DX, CHEEK_Y + sy / 2, 19, 17, P.cheek);
        add_ell(s, P_ELL, mx + CHEEK_DX, CHEEK_Y + sy / 2, 19, 17, P.cheek);
    };
    auto open_mouth = [&]() {
        add_ell(s, P_HALF, mx, my - 10, 24, 24, P.ink);
        add_ell(s, P_TONGUE, mx, my + 6, 11, 7, P.tongue);
    };
    auto smile = [&]() { add_arc(s, mx, my - 20, 26, 35, 145, 8, P.ink); };

    switch (e) {
    case Expr::Blank:
        for (float c : ex) sparkle(c, EYE_R);
        add_ell(s, P_ELL, mx, my, 6, 6, P.ink);
        break;
    case Expr::Smile:
        for (float c : ex) sparkle(c, EYE_R);
        smile();
        break;
    case Expr::Happy:
        cheeks();
        for (float c : ex) happy_eye(c);
        open_mouth();
        break;
    case Expr::Wink:
        sparkle(ex[0], EYE_R);
        happy_eye(ex[1]);
        smile();
        break;
    case Expr::Excited: {
        cheeks();
        Prim *l = begin_poly(s, 8, P.ink); // ">"
        poly_pt(l, ex[0] - 13, ey - 13), poly_pt(l, ex[0] + 11, ey), poly_pt(l, ex[0] - 13, ey + 13);
        end_poly(l);
        Prim *r = begin_poly(s, 8, P.ink); // "<"
        poly_pt(r, ex[1] + 13, ey - 13), poly_pt(r, ex[1] - 11, ey), poly_pt(r, ex[1] + 13, ey + 13);
        end_poly(r);
        open_mouth();
        break;
    }
    case Expr::Sad:
        for (float c : ex) {
            add_line(s, c - 17, ey - 4, c + 17, ey - 4, 8, P.ink);
            add_line(s, c - 8, ey + 4, c - 8, ey + 30, 7, P.tear);
            add_line(s, c + 8, ey + 4, c + 8, ey + 30, 7, P.tear);
        }
        add_arc(s, mx, my + 14, 18, 215, 325, 8, P.ink);
        break;
    case Expr::Meh:
        for (float c : ex) add_line(s, c - 16, ey, c + 16, ey, 8, P.ink);
        add_line(s, mx - 12, my, mx + 12, my, 8, P.ink);
        break;
    case Expr::Surprised:
        for (float c : ex) sparkle(c, EYE_R + 3);
        add_ell(s, P_ELL, mx, my, 13, 16, P.ink);
        break;
    case Expr::Sleepy:
        for (float c : ex) add_arc(s, c, ey - 2, 16, 20, 160, 8, P.ink);
        add_ell(s, P_ELL, mx, my + 2, 9, 11, P.ink);
        break;
    case Expr::Kiss: {
        cheeks();
        for (float c : ex) sparkle(c, EYE_R);
        Prim *p = begin_poly(s, 7, P.ink); // sideways "3"
        arc_pts(p, mx - 3, my - 8, 8, -110, 100, 10);
        arc_pts(p, mx - 3, my + 8, 8, -100, 110, 10, true);
        end_poly(p);
        break;
    }
    case Expr::Wavy: {
        for (float c : ex) sparkle(c, EYE_R);
        Prim *p = begin_poly(s, 7, P.ink);
        for (int i = 0; i <= 24; i++) poly_pt(p, mx - 26 + i * 52.f / 24, my + 5 * sinf(i / 24.f * 3 * (float)M_PI));
        end_poly(p);
        break;
    }
    default:
        break;
    }
    // Zoom the whole face about (120, FACE_CY) (owner 2026-11-22: "use the screen without margins").
    // Parts that leave the round screen are simply clipped (cheeks at the sides, halos at full gaze).
    const float k = s_zoom;
    if (k != 1.0f) {
        for (int i = 0; i < s.n; i++) {
            Prim &p = s.p[i];
            if (p.type == P_POLY) {
                for (int j = 0; j < p.n; j++) p.px[j] = 120 + (p.px[j] - 120) * k, p.py[j] = FACE_CY + (p.py[j] - FACE_CY) * k;
                p.r *= k;
                end_poly(&p);
            } else {
                p.cx = 120 + (p.cx - 120) * k, p.cy = FACE_CY + (p.cy - FACE_CY) * k, p.rx *= k, p.ry *= k;
                p.y0 = (int16_t)floorf(p.cy - p.ry), p.y1 = (int16_t)ceilf(p.cy + p.ry);
                if (p.type == P_HALF) p.y0 = (int16_t)p.cy;
                if (p.type == P_TONGUE) p.y0 = (int16_t)(p.cy - p.ry / 2);
            }
            if (p.y0 < 0) p.y0 = 0;
            if (p.y1 > H - 1) p.y1 = H - 1;
        }
    }
}

// ---- retro style: 20x20 dot-matrix cells ----
#define RN 20 // cells per side
#define RC 12 // px per cell (10 px dot + 2 px gap)
static const uint16_t R_BG = rgb(250, 250, 247);
static const uint16_t R_OFF = rgb(234, 234, 229); // unlit dots, faintly visible like an LCD matrix
static const uint16_t R_ON = rgb(22, 22, 26);

struct Grid {
    uint32_t row[RN]; // bit x = cell x lit
};

// ox/oy: gaze shift in cells. blink: close round eyes.
static void build_retro(Grid &g, Expr e, int ox, int oy, bool blink)
{
    memset(&g, 0, sizeof(g));
    auto put = [&](int x, int y) {
        x += ox, y += oy;
        if (x >= 0 && x < RN && y >= 0 && y < RN) g.row[y] |= 1u << x;
    };
    auto rect = [&](int x, int y, int w, int h) {
        for (int j = 0; j < h; j++)
            for (int i = 0; i < w; i++) put(x + i, y + j);
    };
    // cells whose center lies within th of a circle of radius r, between angles a0..a1 (deg, atan2)
    auto arc = [&](float cx, float cy, float r, float a0, float a1, float th = 0.75f) {
        for (int y = 0; y < RN; y++)
            for (int x = 0; x < RN; x++) {
                float dx = x + 0.5f - cx, dy = y + 0.5f - cy;
                float a = atan2f(dy, dx) * 180.f / (float)M_PI;
                if (fabsf(sqrtf(dx * dx + dy * dy) - r) <= th && a >= a0 && a <= a1) put(x, y);
            }
    };
    auto dot_eyes = [&]() {
        if (blink) {
            rect(4, 7, 4, 1), rect(12, 7, 4, 1);
        } else {
            rect(5, 6, 2, 2), rect(13, 6, 2, 2);
        }
    };
    auto caret = [&](int x) { put(x, 7), put(x + 1, 6), put(x + 2, 7); }; // ^
    auto bar = [&](int x, int y) { rect(x, y, 4, 1); };
    auto open_mouth = [&]() {
        for (int y = 12; y < RN; y++)
            for (int x = 0; x < RN; x++)
                if (hypotf(x + 0.5f - 10, y + 0.5f - 12) <= 4.2f) put(x, y);
    };
    auto smile = [&]() { arc(10, 8, 6, 35, 145); };

    switch (e) {
    case Expr::Blank: dot_eyes(), rect(8, 14, 4, 1); break;
    case Expr::Smile: dot_eyes(), smile(); break;
    case Expr::Happy: caret(4), caret(13), open_mouth(); break;
    case Expr::Wink:
        if (blink) rect(4, 7, 4, 1);
        else rect(5, 6, 2, 2);
        caret(13), smile();
        break;
    case Expr::Excited:
        put(5, 5), put(6, 6), put(7, 7), put(6, 8), put(5, 9);       // >
        put(14, 5), put(13, 6), put(12, 7), put(13, 8), put(14, 9);  // <
        open_mouth();
        break;
    case Expr::Sad:
        bar(4, 6), bar(12, 6);
        static const int8_t legs[] = {4, 7, 12, 15}; // ㅠ legs
        for (int x : legs) rect(x, 7, 1, 3);
        arc(10, 17, 4, -150, -30);
        break;
    case Expr::Meh: bar(4, 7), bar(12, 7), rect(8, 14, 4, 1); break;
    case Expr::Surprised: dot_eyes(), arc(10, 14, 2.6f, -180, 180, 0.8f); break;
    case Expr::Sleepy:
        bar(4, 8), bar(12, 8), rect(9, 14, 2, 2);
        rect(14, 2, 4, 1), put(16, 3), put(15, 4), rect(14, 5, 4, 1); // little z
        break;
    case Expr::Kiss:
        dot_eyes();
        for (int i = 0, x = 7; x < 14; i++, x++) put(x, i % 3 == 0 ? 13 : 14); // ω
        break;
    case Expr::Wavy: {
        dot_eyes();
        static const int8_t pts[][2] = {{6, 14}, {7, 13}, {8, 13}, {9, 14}, {10, 14}, {11, 13}, {12, 13}, {13, 14}};
        for (auto &p : pts) put(p[0], p[1]);
        break;
    }
    default: break;
    }
}

static void IRAM_ATTR render_retro_row(uint16_t *row, int y, const Grid &g)
{
    int yy = y % RC;
    uint32_t bits = g.row[y / RC];
    for (int x = 0; x < W; x++) row[x] = R_BG;
    if (yy == 0 || yy == RC - 1) return; // gap between dot rows
    for (int cx = 0; cx < RN; cx++) {
        uint16_t c = (bits >> cx) & 1 ? R_ON : R_OFF;
        uint16_t *p = row + cx * RC + 1;
        for (int i = 0; i < RC - 2; i++) p[i] = c;
    }
}

// ---- rasterizer ----
static inline void IRAM_ATTR fill(uint16_t *row, int x0, int x1, uint16_t c)
{
    if (x0 < 0) x0 = 0;
    if (x1 > W - 1) x1 = W - 1;
    for (int x = x0; x <= x1; x++) row[x] = c;
}

static void IRAM_ATTR render_row(uint16_t *row, int y, const Scene &s)
{
    if (!s.overlay) {
        uint32_t bg2 = ((uint32_t)s.bg << 16) | s.bg, *p32 = (uint32_t *)row;
        for (int i = 0; i < W / 2; i++) p32[i] = bg2;
    }

    for (int k = 0; k < s.n; k++) {
        const Prim &p = s.p[k];
        if (y < p.y0 || y > p.y1) continue;
        if (p.type != P_POLY) {
            float d = (y - p.cy) / p.ry;
            if (d > 1 || d < -1) continue;
            int h = (int)(p.rx * sqrtf(1 - d * d));
            int c = (int)lroundf(p.cx);
            fill(row, c - h, c + h, p.color);
            continue;
        }
        const float r2 = p.r * p.r;
        for (int i = 0; i + 1 < p.n; i++) {
            float ax = p.px[i], ay = p.py[i], bx = p.px[i + 1], by = p.py[i + 1];
            if (y < fminf(ay, by) - p.r || y > fmaxf(ay, by) + p.r) continue;
            float dx = bx - ax, dy = by - ay, len2 = dx * dx + dy * dy;
            int x0 = (int)floorf(fminf(ax, bx) - p.r), x1 = (int)ceilf(fmaxf(ax, bx) + p.r);
            if (x0 < 0) x0 = 0;
            if (x1 > W - 1) x1 = W - 1;
            for (int x = x0; x <= x1; x++) {
                float t = len2 > 0 ? ((x - ax) * dx + (y - ay) * dy) / len2 : 0;
                t = t < 0 ? 0 : (t > 1 ? 1 : t);
                float qx = x - (ax + t * dx), qy = y - (ay + t * dy);
                if (qx * qx + qy * qy <= r2) row[x] = p.color;
            }
        }
    }
}

// ---- panel + task ----
static uint16_t *stripe_buf[2];
EXT_RAM_BSS_ATTR static Scene scene; // big and not DMA'd: keep it out of scarce internal RAM
EXT_RAM_BSS_ATTR static Grid grid;
static std::atomic<int> style{STYLE_NIGHT}; // black face fits the TahnnyBot concept

static std::atomic<float> target_x{0}, target_y{0};
static std::atomic<int> mood{(int)EyeMood::Idle};
static std::atomic<bool> blink_req{false};
static std::atomic<bool> paused{false};
static std::atomic<int> override_expr{-1};
static std::atomic<int64_t> override_until{0};

void eye_look(float x, float y)
{
    target_x = fmaxf(-1.f, fminf(1.f, x));
    target_y = fmaxf(-1.f, fminf(1.f, y));
}
void eye_set_mood(EyeMood m) { mood = (int)m; }
bool eye_busy() { return esp_timer_get_time() < override_until; }
void eye_blink() { blink_req = true; }
void eye_pause(bool p) { paused = p; }

bool eye_show(const char *name, int duration_ms)
{
    for (int i = 0; i < (int)Expr::Count; i++) {
        if (strcmp(name, EXPR_NAMES[i]) == 0) {
            override_until = esp_timer_get_time() + (int64_t)duration_ms * 1000;
            override_expr = i;
            return true;
        }
    }
    return false;
}

bool eye_set_style(const char *name)
{
    for (int i = 0; i < (int)(sizeof(STYLE_NAMES) / sizeof(STYLE_NAMES[0])); i++) {
        if (strcmp(name, STYLE_NAMES[i]) == 0) {
            style = i;
            return true;
        }
    }
    return false;
}

const char *eye_expressions()
{
    static char buf[64];
    if (!buf[0]) {
        for (int i = 0; i < (int)Expr::Count; i++) {
            strlcat(buf, EXPR_NAMES[i], sizeof(buf));
            strlcat(buf, " ", sizeof(buf));
        }
    }
    return buf;
}

static bool IRAM_ATTR on_trans_done(esp_lcd_panel_io_handle_t, esp_lcd_panel_io_event_data_t *, void *)
{
    BaseType_t woken = pdFALSE;
    xSemaphoreGiveFromISR(stripe_free, &woken);
    return woken == pdTRUE;
}

static void edge_ring_row(uint16_t *row, int y, float frac, uint16_t color);

// ---- listening cue ----
static std::atomic<bool> listen_on{false};
static std::atomic<int> listen_level{0}; // 0..4
static const uint16_t LISTEN_COLORS[5] = {rgb(60, 42, 5), rgb(110, 78, 8), rgb(170, 120, 14), rgb(220, 160, 18),
                                          rgb(255, 205, 45)};

void eye_listen(bool on)
{
    listen_level = 0;
    listen_on = on;
}

void eye_listen_level(float dbfs)
{
    listen_level = dbfs < -50 ? 0 : dbfs < -40 ? 1 : dbfs < -32 ? 2 : dbfs < -24 ? 3 : 4;
}

static void render(bool is_retro, int listen)
{
    int buf_i = 0;
    for (int y0 = 0; y0 < H; y0 += STRIPE) {
        xSemaphoreTake(stripe_free, portMAX_DELAY);
        uint16_t *p = stripe_buf[buf_i];
        for (int y = y0; y < y0 + STRIPE; y++, p += W) {
            if (is_retro) {
                render_retro_row(p, y, grid);
            } else {
                render_row(p, y, scene);
            }
            if (listen) edge_ring_row(p, y, 1.f, LISTEN_COLORS[listen - 1]);
        }
        draw_stripe(y0, stripe_buf[buf_i]);
        buf_i ^= 1;
    }
}

// ---- camera mode ----
enum CamState { CAM_OFF, CAM_LIVE, CAM_FLASH, CAM_STILL };
#define CAM_FLASH_MS 120
#define CAM_STILL_MS 3000
#define RING_OUT     119 // countdown / frame ring radii
#define RING_IN      110
static std::atomic<int> cam_state{CAM_OFF};
static std::atomic<int64_t> cam_until{0};
static std::atomic<bool> cam_reading{false};
static std::atomic<bool> cam_fresh{false}; // a new frame is in cam_buf
static std::atomic<int> cam_copies{0}, cam_busy{0}; // diagnostics per live session
static uint16_t *cam_buf = nullptr; // 240x240, same byte order as the panel, PSRAM
EXT_RAM_BSS_ATTR static Scene digit_scene;
static const uint16_t C_RING = rgb(255, 186, 20);
static const uint16_t C_FLASH = rgb(255, 255, 255);
static const uint16_t C_OUTLINE = rgb(0, 0, 0);

void eye_camera_start(int countdown_ms)
{
    cam_until = esp_timer_get_time() + (int64_t)countdown_ms * 1000;
    cam_copies = 0, cam_busy = 0;
    if (cam_buf) memset(cam_buf, 0, W * H * 2); // never show the previous photo while waiting for a frame
    cam_fresh = true;                             // draw the (black) first view + countdown right away
    cam_state = CAM_LIVE;
}

bool eye_camera_wants_frame()
{
    if (!cam_buf || cam_state != CAM_LIVE) return false;
    if (cam_reading) {
        cam_busy++;
        return false;
    }
    return true;
}

// Center 240x240 crop. The raw OV3660 frame already reads like a mirror on this LCD (checked by the user),
// so rows are copied as-is. RGB565BE is also the byte order the panel expects.
void eye_camera_frame(const uint8_t *rgb565be, int w, int h)
{
    if (!eye_camera_wants_frame() || w < W || h < H) return;
    const uint16_t *src = (const uint16_t *)rgb565be;
    const int x0 = (w - W) / 2, y0 = (h - H) / 2;
    for (int y = 0; y < H; y++) {
        memcpy(cam_buf + y * W, src + (y0 + y) * w + x0, W * 2);
    }
    cam_copies++;
    cam_fresh = true;
}

// Big countdown digit (3/2/1) near the top, yellow with a black outline so it reads on any scene.
static void build_digit(int digit)
{
    static const float d3[][2] = {{-8, -12}, {6, -12}, {-1, -1}, {5, 1}, {8, 6}, {5, 11}, {-8, 11}};
    static const float d2[][2] = {{-8, -7}, {-4, -12}, {4, -12}, {8, -7}, {7, -2}, {-8, 12}, {9, 12}};
    static const float d1[][2] = {{-5, -8}, {1, -12}, {1, 12}};
    const float(*pts)[2] = digit == 3 ? d3 : digit == 2 ? d2 : d1;
    int n = digit == 3 ? 7 : digit == 2 ? 7 : 3;
    digit_scene.n = 0;
    digit_scene.overlay = true;
    for (int pass = 0; pass < 2; pass++) { // outline first, then the yellow stroke on top
        Prim *p = begin_poly(digit_scene, pass ? 6 : 11, pass ? C_RING : C_OUTLINE);
        for (int i = 0; i < n; i++) poly_pt(p, 120 + pts[i][0] * 1.4f, 40 + pts[i][1] * 1.4f);
        end_poly(p);
    }
}

// Ring along the screen edge; frac of the circle drawn clockwise from 12 o'clock (1 = full ring).
static void IRAM_ATTR edge_ring_row(uint16_t *row, int y, float frac, uint16_t color)
{
    float dy = y + 0.5f - 120;
    if (dy <= -RING_OUT || dy >= RING_OUT) return;
    int xo = (int)sqrtf(RING_OUT * RING_OUT - dy * dy);
    int xi = fabsf(dy) < RING_IN ? (int)sqrtf(RING_IN * RING_IN - dy * dy) : -1;
    const float limit = frac * 2 * (float)M_PI;
    for (int side = 0; side < 2; side++) {
        int a = side ? 120 + (xi < 0 ? 0 : xi) : 120 - xo, b = side ? 120 + xo : 120 - (xi < 0 ? 0 : xi);
        for (int x = a < 0 ? 0 : a; x <= b && x < W; x++) {
            if (frac < 1) {
                float ang = atan2f(x + 0.5f - 120, -dy); // 0 at top, clockwise
                if (ang < 0) ang += 2 * (float)M_PI;
                if (ang > limit) continue;
            }
            row[x] = color;
        }
    }
}

static void render_camera(int state, float frac, int digit)
{
    if (state == CAM_LIVE) build_digit(digit);
    cam_reading = true;
    int buf_i = 0;
    for (int y0 = 0; y0 < H; y0 += STRIPE) {
        xSemaphoreTake(stripe_free, portMAX_DELAY);
        uint16_t *p = stripe_buf[buf_i];
        for (int y = y0; y < y0 + STRIPE; y++, p += W) {
            if (state == CAM_FLASH) {
                for (int x = 0; x < W; x++) p[x] = C_FLASH;
                continue;
            }
            memcpy(p, cam_buf + y * W, W * 2);
            edge_ring_row(p, y, state == CAM_STILL ? 1.f : frac, C_RING);
            if (state == CAM_LIVE) render_row(p, y, digit_scene);
        }
        draw_stripe(y0, stripe_buf[buf_i]);
        buf_i ^= 1;
    }
    cam_reading = false;
}

// Runs the camera-mode timeline. Returns true while camera mode owns the screen.
static bool camera_step(int64_t now)
{
    int cs = cam_state;
    if (cs == CAM_OFF) return false;
    if (now >= cam_until) { // advance: live -> flash -> still -> face
        cs = cs == CAM_LIVE ? CAM_FLASH : cs == CAM_FLASH ? CAM_STILL : CAM_OFF;
        cam_until = now + (cs == CAM_FLASH ? CAM_FLASH_MS : CAM_STILL_MS) * 1000LL;
        cam_state = cs;
        if (cs == CAM_FLASH) ESP_LOGI(TAG, "viewfinder: %d frames copied, %d skipped (busy)", (int)cam_copies, (int)cam_busy);
        if (cs == CAM_OFF) return false;
        if (cs != CAM_LIVE) render_camera(cs, 1, 0); // flash and still are drawn once
        return true;
    }
    // live: redraw only when a new camera frame arrived, so the camera loop is rarely blocked by a redraw
    if (cs == CAM_LIVE && cam_fresh.exchange(false)) {
        float left_ms = (cam_until - now) / 1000.f;
        render_camera(cs, left_ms / 3000.f, (int)ceilf(left_ms / 1000.f));
    }
    return true;
}

bool eye_camera_live()
{
    int cs = cam_state;
    return cs == CAM_LIVE || cs == CAM_FLASH;
}

// ---- text mode: Korean/ASCII answer text, smooth vertical scroll (font_kr.bin, see tools/make_font.py) ----
extern const uint8_t font_start[] asm("_binary_font_kr_bin_start");
#define TEXT_MAX   800 // codepoints
#define TEXT_LH    26  // line pitch
#define WIN_TOP    58  // text window, below the mini eyes
#define WIN_BOT    214
#define COL_W      164 // column width: lines stay inside the circle over the middle of the window
#define FADE_PX    18  // text fades in/out over this many px at the window edges
#define SCROLL_PX_S 11.f // reading speed (kept slow at the user's request)
#define HOLD_START_MS 1800
#define HOLD_END_MS   2500
#define TEXT_AFTER_MS 4000

struct FontHdr {
    uint16_t count;
    uint8_t height, ascent;
    const uint8_t *index, *bitmaps;
};
struct Line {
    uint16_t start, end; // [start, end) into text_cp
    uint16_t width;
};
static FontHdr font;
EXT_RAM_BSS_ATTR static uint32_t text_cp[TEXT_MAX];
static int text_n = 0;
EXT_RAM_BSS_ATTR static Line text_lines[64];
static int text_nlines = 0;
static int text_top = WIN_TOP; // y of the first line when scroll = 0
static bool text_active = false;
static char text_face[16];
static uint16_t text_lut[16];
EXT_RAM_BSS_ATTR static char text_in[2400]; // hand-off from other tasks
static char text_face_in[16];
static std::atomic<bool> text_req{false};

static void font_init()
{
    const uint8_t *f = font_start;
    if (memcmp(f, "KF01", 4) != 0) {
        ESP_LOGE(TAG, "font_kr.bin missing or bad");
        return;
    }
    font.count = f[4] | (f[5] << 8);
    font.height = f[6];
    font.ascent = f[7];
    font.index = f + 8;
    font.bitmaps = font.index + font.count * 12;
}

// Glyph lookup (binary search); falls back to '?'.
static const uint8_t *glyph(uint32_t cp, int *w, int *adv)
{
    int lo = 0, hi = font.count - 1;
    while (font.count && lo <= hi) {
        int mid = (lo + hi) / 2;
        const uint8_t *e = font.index + mid * 12;
        uint32_t c = e[0] | (e[1] << 8) | (e[2] << 16) | ((uint32_t)e[3] << 24);
        if (c == cp) {
            uint32_t off = e[4] | (e[5] << 8) | (e[6] << 16) | ((uint32_t)e[7] << 24);
            *w = e[8], *adv = e[9];
            return font.bitmaps + off;
        }
        if (c < cp) lo = mid + 1;
        else hi = mid - 1;
    }
    return cp == '?' ? nullptr : glyph('?', w, adv);
}

static int cp_adv(uint32_t cp)
{
    int w = 0, adv = 0;
    glyph(cp, &w, &adv);
    return adv;
}

static int utf8_decode(const char *s, uint32_t *out, int max)
{
    int n = 0;
    const uint8_t *p = (const uint8_t *)s;
    while (*p && n < max) {
        uint32_t c = *p++;
        int extra = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : c >= 0xC0 ? 1 : 0;
        c &= extra == 3 ? 0x07 : extra == 2 ? 0x0F : extra == 1 ? 0x1F : 0x7F;
        for (int i = 0; i < extra && (*p & 0xC0) == 0x80; i++) c = (c << 6) | (*p++ & 0x3F);
        if (c == '\r' || c == '\t') c = ' ';
        out[n++] = c;
    }
    return n;
}

// Word-wrap text_cp into lines of at most COL_W pixels (break at spaces, long words by character).
static void layout_text()
{
    text_nlines = 0;
    int i = 0;
    while (i < text_n && text_nlines < (int)(sizeof(text_lines) / sizeof(text_lines[0]))) {
        while (i < text_n && text_cp[i] == ' ') i++; // no leading spaces
        if (i >= text_n) break;
        int start = i, width = 0, last_space = -1, width_at_space = 0;
        while (i < text_n && text_cp[i] != '\n') {
            int a = cp_adv(text_cp[i]);
            if (width + a > COL_W && i > start) {
                if (last_space > start) { // break at the last space
                    i = last_space;
                    width = width_at_space;
                }
                break;
            }
            if (text_cp[i] == ' ') last_space = i, width_at_space = width;
            width += a;
            i++;
        }
        text_lines[text_nlines++] = {(uint16_t)start, (uint16_t)i, (uint16_t)width};
        if (i < text_n && text_cp[i] == '\n') i++;
    }
}

void eye_show_text(const char *utf8, const char *face_after)
{
    strlcpy(text_in, utf8, sizeof(text_in));
    strlcpy(text_face_in, face_after ? face_after : "", sizeof(text_face_in));
    text_req = true;
}

// One row of the text screen: mini eyes on top, then the column scrolled by `scroll` px,
// fading out near the window's top and bottom edges.
static void IRAM_ATTR render_text_row(uint16_t *row, int y, const Palette &P, int scroll)
{
    for (int x = 0; x < W; x++) row[x] = P.bg;
    for (int e = 0; e < 2; e++) { // mini eyes, the face stays present while talking
        int cx = e ? 136 : 104, dy = y - 36;
        if (dy > -8 && dy < 8) {
            int h = (int)sqrtf((float)(64 - dy * dy));
            for (int x = cx - h; x <= cx + h; x++) row[x] = P.ink;
        }
    }
    if (y < WIN_TOP || y >= WIN_BOT) return;
    int cy = y - text_top + scroll;
    if (cy < 0) return;
    int l = cy / TEXT_LH, gy = cy % TEXT_LH;
    if (gy >= font.height || l >= text_nlines) return;
    int edge = y - WIN_TOP < WIN_BOT - 1 - y ? y - WIN_TOP : WIN_BOT - 1 - y;
    int fade = edge < FADE_PX ? edge * 16 / FADE_PX : 16; // 0..16
    const Line &ln = text_lines[l];
    int x = 120 - ln.width / 2;
    for (int i = ln.start; i < ln.end; i++) {
        int w = 0, adv = 0;
        const uint8_t *g = glyph(text_cp[i], &w, &adv);
        if (g) {
            const uint8_t *r = g + gy * ((w + 1) / 2);
            for (int px = 0; px < w; px++) {
                int a = px & 1 ? r[px >> 1] & 0x0F : r[px >> 1] >> 4;
                a = a * fade / 16;
                int xx = x + px;
                if (a && xx >= 0 && xx < W) row[xx] = text_lut[a];
            }
        }
        x += adv;
    }
}

static void render_text(const Palette &P, int scroll)
{
    int buf_i = 0;
    for (int y0 = 0; y0 < H; y0 += STRIPE) {
        xSemaphoreTake(stripe_free, portMAX_DELAY);
        uint16_t *p = stripe_buf[buf_i];
        for (int y = y0; y < y0 + STRIPE; y++, p += W) render_text_row(p, y, P, scroll);
        draw_stripe(y0, stripe_buf[buf_i]);
        buf_i ^= 1;
    }
}

// Blend table from background to text color in the panel's byte order.
static void make_lut(bool dark_bg)
{
    const uint8_t bg[3] = {dark_bg ? (uint8_t)6 : (uint8_t)250, dark_bg ? (uint8_t)6 : (uint8_t)248, dark_bg ? (uint8_t)8 : (uint8_t)240};
    const uint8_t fg[3] = {dark_bg ? (uint8_t)245 : (uint8_t)34, dark_bg ? (uint8_t)240 : (uint8_t)34, dark_bg ? (uint8_t)228 : (uint8_t)40};
    for (int a = 0; a < 16; a++) {
        uint8_t c[3];
        for (int k = 0; k < 3; k++) c[k] = (uint8_t)(bg[k] + (fg[k] - bg[k]) * a / 15);
        text_lut[a] = rgb(c[0], c[1], c[2]);
    }
}

// Runs the text screen. Returns true while text mode owns the screen.
static bool text_step(int64_t now, int style_now)
{
    static int64_t t0 = 0, t_end = 0;
    static int scroll_max = 0, drawn = -1;
    if (text_req.exchange(false)) {
        text_n = utf8_decode(text_in, text_cp, TEXT_MAX);
        strlcpy(text_face, text_face_in, sizeof(text_face));
        layout_text();
        int total_h = text_nlines * TEXT_LH - (TEXT_LH - font.height), win_h = WIN_BOT - WIN_TOP;
        if (total_h <= win_h) { // fits: centered, no scrolling
            text_top = WIN_TOP + (win_h - total_h) / 2;
            scroll_max = 0;
            int ms = (1500 + text_n * 150) * 3 / 2;
            t_end = now + (ms < 3750 ? 3750 : ms) * 1000LL;
        } else {
            text_top = WIN_TOP + 4;
            scroll_max = total_h - win_h + 8;
            t_end = now + (HOLD_START_MS + (int64_t)(scroll_max / SCROLL_PX_S * 1000) + HOLD_END_MS) * 1000LL;
        }
        t0 = now;
        drawn = -1;
        text_active = text_nlines > 0;
        make_lut(style_now == STYLE_NIGHT);
        ESP_LOGI(TAG, "text: %d chars -> %d lines, scroll %d px, %.1f s", text_n, text_nlines, scroll_max,
                 (t_end - now) / 1e6f);
    }
    if (!text_active) return false;
    if (now >= t_end) {
        text_active = false;
        if (text_face[0]) eye_show(text_face, TEXT_AFTER_MS);
        return false;
    }
    float t = (now - t0) / 1000.f - HOLD_START_MS;
    int scroll = t <= 0 ? 0 : (int)(t / 1000.f * SCROLL_PX_S);
    if (scroll > scroll_max) scroll = scroll_max;
    if (scroll != drawn) { // redraw only when the text moved by a pixel
        render_text(style_now == STYLE_NIGHT ? PAL_NIGHT : PAL_BOOK, scroll);
        drawn = scroll;
    }
    return true;
}

static float approach(float cur, float target, float k) { return cur + (target - cur) * k; }

static volatile int s_rot = LCD_ROT_DEFAULT;
static volatile bool s_rot_dirty = false;

static void apply_rotation(int deg)
{
    bool swap = deg == 90 || deg == 270;
    bool mx = (deg == 0 || deg == 270) ? LCD_MIRROR_X : !LCD_MIRROR_X;
    bool my = deg == 180 || deg == 270;
    esp_lcd_panel_swap_xy(panel, swap);
    esp_lcd_panel_mirror(panel, mx, my);
    ESP_LOGI(TAG, "LCD rotation %d deg ccw (swap %d, mirror x %d y %d)", deg, swap, mx, my);
}

static int load_rotation()
{
    int32_t v = LCD_ROT_DEFAULT;
    esp_err_t err = nvs_flash_init(); // net.cpp does the erase-and-retry later; here a failure just means "default"
    nvs_handle_t h;
    if (err == ESP_OK && nvs_open("eye", NVS_READONLY, &h) == ESP_OK) {
        int32_t z = 0;
        if (nvs_get_i32(h, "zoom", &z) == ESP_OK && z >= 80 && z <= 180) s_zoom = z / 100.0f;
        nvs_get_i32(h, "rot", &v);
        nvs_close(h);
    }
    return (v == 0 || v == 90 || v == 180 || v == 270) ? (int)v : LCD_ROT_DEFAULT;
}

float eye_zoom() { return s_zoom; }

bool eye_set_zoom(float k)
{
    if (!(k >= 0.8f && k <= 1.8f)) return false;
    s_zoom = k;
    s_zoom_dirty = true;
    nvs_handle_t h;
    if (nvs_open("eye", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_i32(h, "zoom", (int32_t)lroundf(k * 100));
        nvs_commit(h);
        nvs_close(h);
    }
    return true;
}

int eye_rotation() { return s_rot; }

bool eye_set_rotation(int deg)
{
    if (deg != 0 && deg != 90 && deg != 180 && deg != 270) return false;
    s_rot = deg;
    s_rot_dirty = true; // applied by the face task between frames (same task as all other panel traffic)
    nvs_handle_t h;
    if (nvs_open("eye", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_i32(h, "rot", deg);
        nvs_commit(h);
        nvs_close(h);
    }
    return true;
}

static void eye_task(void *)
{
    float gx = 0, gy = 0;
    int64_t next_blink = esp_timer_get_time() + 3000000, next_glance = 0, stat_t = esp_timer_get_time();
    int blink_frame = -1; // -1 = not blinking
    float idle_x = 0, idle_y = 0;
    struct Key {
        int retro, expr, sx, sy, hs, listen;
    } last = {-1, -1, 0, 0, 0, 0};
    int frames = 0, rendered = 0;
    int64_t render_us = 0;

    while (true) {
        int64_t now = esp_timer_get_time();
        if (s_zoom_dirty) {
            s_zoom_dirty = false;
            last.expr = -1; // redraw with the new zoom
        }
        if (s_rot_dirty) { // "@ROT": change MADCTL here so it never lands in the middle of a stripe transfer
            s_rot_dirty = false;
            xSemaphoreTake(stripe_free, portMAX_DELAY); // wait until both queued stripes are out
            xSemaphoreTake(stripe_free, portMAX_DELAY);
            apply_rotation(s_rot);
            xSemaphoreGive(stripe_free);
            xSemaphoreGive(stripe_free);
            last.expr = -1; // full redraw
        }
        if (camera_step(now)) {
            last.expr = -1; // redraw the face when camera mode ends
            vTaskDelay(pdMS_TO_TICKS(10)); // poll often for fresh frames
            continue;
        }
        if (text_step(now, style)) {
            last.expr = -1;
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }
        EyeMood m = (EyeMood)mood.load();
        Expr e = expr_for(m);
        int ov = override_expr;
        if (ov >= 0) {
            if (now < override_until) {
                e = (Expr)ov;
            } else {
                override_expr = -1;
            }
        }

        float tx = target_x, ty = target_y;
        if (m == EyeMood::Idle || m == EyeMood::Sleepy) {
            if (now > next_glance) { // wander around
                idle_x = ((int)(esp_random() % 200) - 100) / 100.f * 0.8f;
                idle_y = ((int)(esp_random() % 200) - 100) / 100.f * 0.5f;
                next_glance = now + 1200000 + esp_random() % 2500000;
            }
            tx = idle_x;
            ty = m == EyeMood::Sleepy ? 0.4f : idle_y;
        }
        float k = m == EyeMood::Sleepy ? 0.08f : 0.45f;
        gx = approach(gx, tx, k);
        gy = approach(gy, ty, k);

        // blink (round eyes only): squash vertically for a few frames
        float hs = 1;
        if (blink_frame < 0 && (blink_req.exchange(false) || now > next_blink)) {
            blink_frame = 0;
            next_blink = now + 2500000 + esp_random() % 3500000;
        }
        if (blink_frame >= 0) {
            static const float curve[] = {0.5f, 0.1f, 0.1f, 0.5f, 0.9f};
            hs = curve[blink_frame];
            if (++blink_frame >= (int)(sizeof(curve) / sizeof(curve[0]))) blink_frame = -1;
        }

        int st = style;
        bool is_retro = st == STYLE_RETRO;
        Key key;
        if (is_retro) { // gaze moves the whole emoticon by whole cells
            key = {st, (int)e, (int)lroundf(gx * 3), (int)lroundf(gy * 2), hs < 0.5f, 0};
        } else {
            key = {st, (int)e, (int)lroundf(gx * GAZE_X), (int)lroundf(gy * GAZE_Y), (int)(hs * 20), 0};
        }
        if (listen_on) key.listen = 1 + listen_level; // redraw as the mic level changes
        {
        }
        frames++;
        if (!paused && memcmp(&key, &last, sizeof(key)) != 0) { // skip the transfer when nothing changed
            int64_t t0 = esp_timer_get_time();
            if (is_retro) {
                build_retro(grid, e, key.sx, key.sy, key.hs);
            } else {
                build_scene(scene, st == STYLE_NIGHT ? PAL_NIGHT : PAL_BOOK, e, key.sx, key.sy, hs);
            }
            render(is_retro, key.listen);
            render_us += esp_timer_get_time() - t0;
            rendered++;
            last = key;
        }
        if (now - stat_t > 10000000) {
            ESP_LOGI(TAG, "face: %d/%d frames drawn, avg %.1f ms per frame", rendered, frames,
                     rendered ? render_us / 1000.f / rendered : 0.f);
            frames = rendered = 0;
            render_us = 0;
            stat_t = now;
        }
        vTaskDelay(pdMS_TO_TICKS(FRAME_MS));
    }
}

esp_err_t eye_init()
{
    spi_bus_config_t bus = GC9A01_PANEL_BUS_SPI_CONFIG(LCD_PIN_SCLK, LCD_PIN_MOSI, W * STRIPE * 2);
    ESP_RETURN_ON_ERROR(spi_bus_initialize(LCD_HOST, &bus, SPI_DMA_CH_AUTO), TAG, "spi bus");

    esp_lcd_panel_io_handle_t io = nullptr;
    esp_lcd_panel_io_spi_config_t io_cfg = GC9A01_PANEL_IO_SPI_CONFIG(LCD_PIN_CS, LCD_PIN_DC, on_trans_done, nullptr);
    io_cfg.pclk_hz = LCD_PCLK_HZ;
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)LCD_HOST, &io_cfg, &io), TAG, "panel io");

    esp_lcd_panel_dev_config_t dev = {};
    dev.reset_gpio_num = LCD_PIN_RST;
    dev.rgb_ele_order = LCD_BGR ? LCD_RGB_ELEMENT_ORDER_BGR : LCD_RGB_ELEMENT_ORDER_RGB;
    dev.bits_per_pixel = 16;
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_gc9a01(io, &dev, &panel), TAG, "panel");
    esp_lcd_panel_reset(panel);
    esp_lcd_panel_init(panel);
    esp_lcd_panel_invert_color(panel, LCD_INVERT);
    // MADCTL: swap (MV) + mirrors. Checked on the head board (2026-10-30): MV + MX + MY turned the picture
    // clockwise, so counter-clockwise is MV alone (flipping both mirrors = 180 deg).
    // 0: MX | 90 ccw: MV | 180: MY | 270 ccw: MV + MX + MY   (with LCD_MIRROR_X; see apply_rotation)
    s_rot = load_rotation();
    apply_rotation(s_rot);
    esp_lcd_panel_disp_on_off(panel, true);

    for (auto &b : stripe_buf) {
        b = (uint16_t *)heap_caps_malloc(W * STRIPE * 2, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
        if (!b) {
            return ESP_ERR_NO_MEM;
        }
    }
    stripe_free = xSemaphoreCreateCounting(2, 2);
    cam_buf = (uint16_t *)heap_caps_malloc(W * H * 2, MALLOC_CAP_SPIRAM); // 115 KB viewfinder
    font_init();
    // internal stack: esp_lcd sends command params from this stack by DMA; a PSRAM stack forces an internal
    // bounce buffer per command, which failed during Wi-Fi start and froze the LCD
    xTaskCreatePinnedToCore(eye_task, "eye", 4096, nullptr, TASK_PRIO, nullptr, 1);
    ESP_LOGI(TAG, "GC9A01 ready, expressions: %s", eye_expressions());
    return ESP_OK;
}

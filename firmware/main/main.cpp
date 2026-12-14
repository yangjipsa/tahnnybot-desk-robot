#include "esp_attr.h"
// XIAO ESP32S3 Sense - face detection + recognition
//   - Expansion switch (GPIO1) or BOOT (GPIO0): enroll the face currently in view
//   - Active buzzer (GPIO4): 2 beeps on enroll, 1 beep when a known face appears
//   - GC9A01 round LCD shows an eye that follows the face and reacts (see eye.cpp for wiring)
//   - Wi-Fi + settings portal (net.cpp); hold BOOT/switch 5 s to enter setup mode
//   - Face DB is stored in SPIFFS (/spiffs/face.db), survives reboot
//   - USB preview: host sends 's' (keep-alive) to receive JPEG frames with face boxes
//     as "@JPG <base64>" lines; 'e' = enroll, 'c' = clear all, 'v' = toggle face drawing (diagnostics),
//     "@FACE <emoticon> [ms]\n" = show an expression (e.g. "@FACE ^^ 3000"), "@STYLE retro|book\n",
//     "@SETUP\n" = Wi-Fi setup mode, "@NET\n" = log network status, "@ASK <question>\n" = ask the LLM, "@ASKI <question>\n" = ask with a camera photo. See viewer.py.
#include <atomic>
#include <list>
#include <string.h>
#include <vector>
#include <stdio.h>

#include "driver/gpio.h"
#include "driver/usb_serial_jtag.h"
#include "driver/usb_serial_jtag_vfs.h"
#include "esp_camera.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_spiffs.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"
#include "img_converters.h"
#include "mbedtls/base64.h"

#include "dl_image_draw.hpp"
#include "wakeword.hpp"
#include "nvs.h"
#include <math.h>
#include "eye.hpp"
#include "servo.hpp"
#include "audio.hpp"
#include "expression.hpp"
#include "llm.hpp"
#include "net.hpp"
#include "voice.hpp"
#include "human_face_detect.hpp"
#include "human_face_recognition.hpp"

static const char *TAG = "xiao_face";

// XIAO ESP32S3 Sense camera pins (OV2640 / OV3660 / OV5640)
#define CAM_PIN_PWDN  -1
#define CAM_PIN_RESET -1
#define CAM_PIN_XCLK  10
#define CAM_PIN_SIOD  40
#define CAM_PIN_SIOC  39
#define CAM_PIN_D7    48
#define CAM_PIN_D6    11
#define CAM_PIN_D5    12
#define CAM_PIN_D4    14
#define CAM_PIN_D3    16
#define CAM_PIN_D2    18
#define CAM_PIN_D1    17
#define CAM_PIN_D0    15
#define CAM_PIN_VSYNC 38
#define CAM_PIN_HREF  47
#define CAM_PIN_PCLK  13

#define BOOT_BUTTON GPIO_NUM_0  // on the XIAO module
// Board: 1 = TahnnyBot head board (2026-10 JLCPCB), 0 = old expansion board.
// Head board: GPIO1 = servo bus DIR (R4 pull-down, must not be read as a switch), GPIO2 = SW2 button,
// GPIO4 = amp I2S DIN (no buzzer). Same LCD pins on both.
#define HEAD_BOARD  1
#if HEAD_BOARD
#define SHUTTER_SW  GPIO_NUM_2  // D1, SW2 on the head board (active low, R14 external pull-up)
#define BUZZER      GPIO_NUM_NC // no buzzer: GPIO4 is the amp's I2S DIN
#else
#define SHUTTER_SW  GPIO_NUM_1  // D0, expansion-board switch (active low, external pull-up)
#define BUZZER      GPIO_NUM_4  // D3, expansion-board active buzzer (high = sound)
#endif
#define USER_LED    GPIO_NUM_21 // active low; also microSD CS -> kept high because the LCD uses the SD SPI pins

#define PREVIEW_TIMEOUT_US 5000000 // stop streaming if the host stops sending 's'
#define PREVIEW_JPEG_QUALITY 60

// Gaze direction on the LCD (sign of the face offset). Head board 2026-11-02: the old x mirror looked the wrong way
// with the camera turned 180 and the LCD turned 90 deg, so x is flipped back. "@EYE x -1|1" / "@EYE y -1|1" try it live.
static int s_eye_x = 1, s_eye_y = 1;
#define CAM_ROTATE_180  true     // camera module mounted upside down: flip both axes (a rotation)
#define SLEEPY_AFTER_US 15000000 // nobody in view this long -> sleepy eye

// Smile threshold on the model's P(smile); "@EXPR thr 0.5" changes it until the next reboot.
static float s_smile_thr = 0.72f;

// Handle one "@..." command line from the host.
static void host_line(char *line)
{
    char name[16] = {};
    int ms = 3000;
    if (strncmp(line, "EYE ", 4) == 0) { // "@EYE x -1" / "@EYE y 1": gaze direction on the LCD
        char axis = 0;
        int sign = 1;
        if (sscanf(line + 4, " %c %d", &axis, &sign) == 2) {
            if (axis == 'x') s_eye_x = sign < 0 ? -1 : 1;
            if (axis == 'y') s_eye_y = sign < 0 ? -1 : 1;
        }
        ESP_LOGI(TAG, "EYE x %+d y %+d", s_eye_x, s_eye_y);
    } else if (strncmp(line, "EXPR", 4) == 0) { // "@EXPR thr 0.5" (smile threshold), "@EXPR" = show
        float t;
        if (sscanf(line + 4, " thr %f", &t) == 1 && t > 0 && t < 1) s_smile_thr = t;
        ESP_LOGI(TAG, "EXPR smile threshold %.2f", s_smile_thr);
    } else if (strncmp(line, "SND", 3) == 0) { // "@SND beep [Hz] [ms] | scale | chirp | vol 0..100" (speaker test)
        audio_cmd(line + 3);
    } else if (strncmp(line, "SERVO", 5) == 0) { // "@SERVO scan | id N" (servo ID set-up)
        servo_admin(line + 5);
    } else if (strncmp(line, "TRACK", 5) == 0) { // "@TRACK on|off|center|yaw -1|pitch -1|gain 0.3" (servo face tracking)
        servo_cmd(line + 5);
    } else if (sscanf(line, "FACE %15s %d", name, &ms) >= 1) {
        bool ok = eye_show(name, ms);
        ESP_LOGI(TAG, "FACE %s %d ms -> %s", name, ms, ok ? "ok" : "unknown expression");
    } else if (strncmp(line, "ASKM ", 5) == 0) { // diagnostics: "ASKM <model> <question>"
        char model[64] = {};
        const char *q = strchr(line + 5, ' ');
        if (q && q - (line + 5) < (int)sizeof(model)) {
            memcpy(model, line + 5, q - (line + 5));
            if (!llm_ask(q + 1, model)) ESP_LOGW(TAG, "ASKM ignored");
        }
    } else if (strncmp(line, "SAY ", 4) == 0) { // diagnostics: show text on the LCD
        eye_show_text(line + 4, ":)");
    } else if (strncmp(line, "ASKI ", 5) == 0) { // question about what the camera sees
        if (!llm_ask(line + 5, nullptr, true)) ESP_LOGW(TAG, "ASKI ignored (busy, empty or too long)");
    } else if (strncmp(line, "ASK ", 4) == 0) {
        if (!llm_ask(line + 4)) ESP_LOGW(TAG, "ASK ignored (busy, empty or too long)");
    } else if (strncmp(line, "ZOOM", 4) == 0) { // "@ZOOM 1.4": face size (0.8..1.8), saved; "@ZOOM" = show
        float z;
        if (sscanf(line + 4, " %f", &z) == 1 && !eye_set_zoom(z)) ESP_LOGW(TAG, "ZOOM: 0.8 .. 1.8");
        ESP_LOGI(TAG, "ZOOM %.2f", eye_zoom());
    } else if (strncmp(line, "ROT", 3) == 0) { // "@ROT 180": LCD picture rotation ccw (0|90|180|270), saved; "@ROT" = show
        int deg;
        if (sscanf(line + 3, " %d", &deg) == 1 && !eye_set_rotation(deg)) ESP_LOGW(TAG, "ROT: use 0, 90, 180 or 270");
        ESP_LOGI(TAG, "ROT %d", eye_rotation());
    } else if (strncmp(line, "WAKE", 4) == 0) { // "@WAKE thr 0.55": "Tahnny" cutoff, saved; "@WAKE" = show
        float t;
        if (sscanf(line + 4, " thr %f", &t) == 1) {
            ww_set_cutoff(t);
            nvs_handle_t h;
            if (nvs_open("tune", NVS_READWRITE, &h) == ESP_OK) {
                nvs_set_i32(h, "wake_thr", (int32_t)lroundf(ww_cutoff() * 100));
                nvs_commit(h);
                nvs_close(h);
            }
        }
        ESP_LOGI(TAG, "WAKE cutoff %.2f (near misses are logged as \"wakeword: near miss\")", ww_cutoff());
    } else if (strcmp(line, "MEM") == 0) { // heap now
        ESP_LOGI(TAG, "MEM internal %u (largest %u, min ever %u)  psram %u KB", (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
                 (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL), (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));
    } else if (strcmp(line, "BTN") == 0) { // switch levels (0 = pressed)
        ESP_LOGI(TAG, "BTN BOOT %d SW2 %d", gpio_get_level(BOOT_BUTTON), gpio_get_level(SHUTTER_SW));
    } else if (strcmp(line, "REBOOT") == 0) { // plain restart (normal boot, not setup mode)
        ESP_LOGW(TAG, "REBOOT");
        vTaskDelay(pdMS_TO_TICKS(300));
        esp_restart();
    } else if (strcmp(line, "SETUP") == 0) {
        net_enter_setup();
    } else if (strcmp(line, "UPDATER") == 0) { // reboot into the Wi-Fi updater (tools/ota.py does this over HTTP)
        net_enter_updater();
    } else if (strcmp(line, "NET") == 0) {
        net_log_status();
    } else if (sscanf(line, "STYLE %15s", name) == 1) {
        ESP_LOGI(TAG, "STYLE %s -> %s", name, eye_set_style(name) ? "ok" : "unknown style (night|book|retro)");
    }
}

// esp32-camera delivers RGB565 byte-swapped (big endian). Verified on OV3660.
static const dl::image::pix_type_t CAM_PIX_TYPE = dl::image::DL_IMAGE_PIX_TYPE_RGB565BE;
// Box colors as raw RGB565BE bytes
static const std::vector<uint8_t> COLOR_GREEN = {0x07, 0xE0};
static const std::vector<uint8_t> COLOR_RED = {0xF8, 0x00};
static const std::vector<uint8_t> COLOR_YELLOW = {0xFF, 0xE0};

static esp_err_t camera_init()
{
    camera_config_t c = {};
    c.ledc_channel = LEDC_CHANNEL_0;
    c.ledc_timer = LEDC_TIMER_0;
    c.pin_d0 = CAM_PIN_D0;
    c.pin_d1 = CAM_PIN_D1;
    c.pin_d2 = CAM_PIN_D2;
    c.pin_d3 = CAM_PIN_D3;
    c.pin_d4 = CAM_PIN_D4;
    c.pin_d5 = CAM_PIN_D5;
    c.pin_d6 = CAM_PIN_D6;
    c.pin_d7 = CAM_PIN_D7;
    c.pin_xclk = CAM_PIN_XCLK;
    c.pin_pclk = CAM_PIN_PCLK;
    c.pin_vsync = CAM_PIN_VSYNC;
    c.pin_href = CAM_PIN_HREF;
    c.pin_sccb_sda = CAM_PIN_SIOD;
    c.pin_sccb_scl = CAM_PIN_SIOC;
    c.pin_pwdn = CAM_PIN_PWDN;
    c.pin_reset = CAM_PIN_RESET;
    c.xclk_freq_hz = 20000000;
    c.pixel_format = PIXFORMAT_RGB565;
    c.frame_size = FRAMESIZE_QVGA; // 320x240
    c.jpeg_quality = 12;
    c.fb_count = 2;
    c.fb_location = CAMERA_FB_IN_PSRAM;
    c.grab_mode = CAMERA_GRAB_LATEST;
    esp_err_t err = esp_camera_init(&c);
    if (err == ESP_OK && CAM_ROTATE_180) {
        sensor_t *s = esp_camera_sensor_get();
        s->set_hmirror(s, !s->status.hmirror);
        s->set_vflip(s, !s->status.vflip);
    }
    return err;
}

static esp_err_t storage_init()
{
    esp_vfs_spiffs_conf_t conf = {};
    conf.base_path = "/spiffs";
    conf.partition_label = "storage";
    conf.max_files = 4;
    conf.format_if_mount_failed = true;
    return esp_vfs_spiffs_register(&conf);
}

// Route console through the USB-Serial/JTAG driver so we can also read host commands.
static void usb_console_init()
{
    usb_serial_jtag_driver_config_t cfg = {};
    cfg.tx_buffer_size = 16 * 1024;
    cfg.rx_buffer_size = 2048; // long "@SAY"/"@ASK" lines (Korean = 3 bytes/char) overflowed 256 and stalled input
    ESP_ERROR_CHECK(usb_serial_jtag_driver_install(&cfg));
    usb_serial_jtag_vfs_use_driver();
    setvbuf(stdin, NULL, _IONBF, 0);
}

static void beep(int count, int ms = 80)
{
    if (BUZZER == GPIO_NUM_NC) return;
    for (int i = 0; i < count; i++) {
        gpio_set_level(BUZZER, 1);
        vTaskDelay(pdMS_TO_TICKS(ms));
        gpio_set_level(BUZZER, 0);
        if (i + 1 < count) {
            vTaskDelay(pdMS_TO_TICKS(ms));
        }
    }
}

static void draw_box(const dl::image::img_t &img, const dl::detect::result_t &f, const std::vector<uint8_t> &color)
{
    int x1 = std::max(f.box[0], 0), y1 = std::max(f.box[1], 0);
    int x2 = std::min(f.box[2], img.width - 1), y2 = std::min(f.box[3], img.height - 1);
    if (x2 - x1 > 4 && y2 - y1 > 4) {
        dl::image::draw_hollow_rectangle(img, x1, y1, x2, y2, color, 2);
    }
}

// Preview runs on CPU1 so JPEG encoding + USB transfer don't slow down recognition.
// The main loop copies an annotated frame into preview_buf only when the task is idle.
static uint8_t *preview_buf = nullptr;
static size_t preview_len = 0;
static uint16_t preview_w = 0, preview_h = 0;
static std::atomic<bool> preview_busy{false};
static TaskHandle_t preview_task_handle = nullptr;

// Encode the RGB565 frame as JPEG and send it as one base64 line.
static void send_preview()
{
    uint8_t *jpg = nullptr;
    size_t jpg_len = 0;
    if (!fmt2jpg(preview_buf, preview_len, preview_w, preview_h, PIXFORMAT_RGB565, PREVIEW_JPEG_QUALITY, &jpg,
                 &jpg_len)) {
        return;
    }
    size_t b64_cap = ((jpg_len + 2) / 3) * 4 + 1, b64_len = 0;
    auto *b64 = (unsigned char *)heap_caps_malloc(b64_cap, MALLOC_CAP_SPIRAM);
    if (b64 && mbedtls_base64_encode(b64, b64_cap, &b64_len, jpg, jpg_len) == 0) {
        flockfile(stdout); // keep log lines from other tasks out of the frame line
        fputs("@JPG ", stdout);
        fwrite(b64, 1, b64_len, stdout);
        fputc('\n', stdout);
        fflush(stdout);
        funlockfile(stdout);
    }
    free(b64);
    free(jpg);
}

static void preview_task(void *)
{
    while (true) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        send_preview();
        preview_busy = false;
    }
}

// Hand a frame to the preview task if it's free; drops the frame otherwise.
static void submit_preview(const camera_fb_t *fb)
{
    if (preview_busy || fb->len > preview_len) {
        return;
    }
    memcpy(preview_buf, fb->buf, fb->len);
    preview_w = fb->width;
    preview_h = fb->height;
    preview_busy = true;
    xTaskNotifyGive(preview_task_handle);
}

static void log_mem(const char *stage)
{
    ESP_LOGI(TAG, "mem %-18s internal %6u (largest %5u)  psram %5u KB", stage,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL), (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));
}

extern "C" void app_main(void)
{
    log_mem("boot");
    usb_console_init();

    gpio_config_t io = {};
    io.pin_bit_mask = (1ULL << BOOT_BUTTON) | (1ULL << SHUTTER_SW);
    io.mode = GPIO_MODE_INPUT;
    io.pull_up_en = GPIO_PULLUP_ENABLE;
    gpio_config(&io);
    gpio_reset_pin(USER_LED);
    gpio_set_direction(USER_LED, GPIO_MODE_OUTPUT);
    if (BUZZER != GPIO_NUM_NC) {
        gpio_reset_pin(BUZZER);
        gpio_set_direction(BUZZER, GPIO_MODE_OUTPUT);
        gpio_set_level(BUZZER, 0);
    }
    gpio_set_level(USER_LED, 1);

    ESP_ERROR_CHECK(storage_init());
    log_mem("spiffs");
    ESP_ERROR_CHECK(camera_init());
    ESP_LOGI(TAG, "camera ready");
    log_mem("camera");
    if (eye_init() != ESP_OK) {
        ESP_LOGW(TAG, "eye display init failed, continuing without it");
    }
    log_mem("lcd");
#if HEAD_BOARD
    audio_init(); // MAX98357A on I2S1 (clocks only while a sound plays)
    servo_init(); // EM3 bus + face tracking (waits for the servo rail)
#endif
    net_set_cmd_handler(host_line); // Wi-Fi console (tools/tlog.py)
    if (net_start() != ESP_OK) {
        ESP_LOGW(TAG, "network init failed, continuing without it");
    }
    log_mem("wifi");
    llm_start();

    preview_len = 320 * 240 * 2;
    preview_buf = (uint8_t *)heap_caps_malloc(preview_len, MALLOC_CAP_SPIRAM);
    xTaskCreatePinnedToCoreWithCaps(preview_task, "preview", 6144, nullptr, 3, &preview_task_handle, 1,
                                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT); // internal RAM is scarce

    ESP_LOGI(TAG, "psram free before face models: %u KB", (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));
    HumanFaceDetect *detect = new HumanFaceDetect();
    HumanFaceRecognizer *recognizer = new HumanFaceRecognizer("/spiffs/face.db");
    ESP_LOGI(TAG, "models loaded, enrolled faces: %d", recognizer->get_num_feats());
    if (!expr_init()) ESP_LOGW(TAG, "smile model not loaded - expression off");
    // OTA rollback: a new image counts as good once it has run 30 s with the models loaded. If it resets before
    // that, the bootloader starts the updater again (tools/ota.py can send a fixed image).
    {
        static esp_timer_handle_t t;
        esp_timer_create_args_t a = {};
        a.callback = [](void *) {
            esp_ota_img_states_t st;
            if (esp_ota_get_state_partition(esp_ota_get_running_partition(), &st) == ESP_OK &&
                st == ESP_OTA_IMG_PENDING_VERIFY) {
                esp_ota_mark_app_valid_cancel_rollback();
                ESP_LOGI(TAG, "ota: this image is marked valid");
            }
        };
        a.name = "ota_valid";
        if (esp_timer_create(&a, &t) == ESP_OK) esp_timer_start_once(t, 30 * 1000000LL);
    }
    ESP_LOGI(TAG, "app %s, built %s %s, running from %s", esp_app_get_description()->version,
             esp_app_get_description()->date, esp_app_get_description()->time, esp_ota_get_running_partition()->label);
    log_mem("face models");
    ESP_LOGI(TAG, "psram free after face models: %u KB", (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));
    // voice after the face models: the recognizer's feature model needs ~1.3 MB of PSRAM in one piece
    if (net_setup_boot()) {
        ESP_LOGI(TAG, "setup boot: wake words off (RAM is kept for the setup AP)");
    } else if ([] {
                   // Join Wi-Fi BEFORE the voice stack takes its internal RAM (2026-11-21, head board: with voice running
                   // first the driver could not allocate probe/auth frames - "wifi:m f probe req" - and every normal boot
                   // fell back to setup mode after 30 s, where wake words are off).
                   int64_t t0 = esp_timer_get_time();
                   while (!net_connected() && esp_timer_get_time() - t0 < 15000000) vTaskDelay(pdMS_TO_TICKS(100));
                   ESP_LOGI(TAG, "Wi-Fi %s after %lld ms, starting voice", net_connected() ? "connected" : "NOT connected",
                            (esp_timer_get_time() - t0) / 1000);
                   if (net_connected()) llm_clock_start();
                   log_mem("before voice");
                   return voice_start();
               }() != ESP_OK) {
        ESP_LOGW(TAG, "voice init failed, continuing without wake words");
    }
    log_mem("voice");
    ESP_LOGI(TAG, "psram free after voice: %u KB (largest %u KB)", (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024),
             (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM) / 1024));
    ESP_LOGI(TAG, "Look at the camera. Press the switch (or BOOT) to enroll.");
    audio_beep(880, 70); // quiet two-note start sound: the speaker works (volume 30 of the capped range)
    audio_beep(1320, 110);
    beep(1, 40);

    int64_t last_fps_us = esp_timer_get_time(), last_log_us = 0, preview_until_us = 0;
    int frames = 0, last_id = -1;
    int64_t last_face_us = 0;

    while (true) {
        // Host commands (non-blocking)
        bool host_enroll = false;
        uint8_t cmd[256];
        EXT_RAM_BSS_ATTR static char line[700]; // "@ASK <question>" can be long (UTF-8 Korean = 3 bytes/char)
        static int line_len = -1; // -1 = not inside an "@..." line
        int n = usb_serial_jtag_read_bytes(cmd, sizeof(cmd), 0);
        for (int i = 0; i < n; i++) {
            if (line_len >= 0) { // collecting "@..." until newline
                if (cmd[i] == '\n' || cmd[i] == '\r') {
                    line[line_len] = 0;
                    host_line(line);
                    line_len = -1;
                } else if (line_len < (int)sizeof(line) - 1) {
                    line[line_len++] = (char)cmd[i];
                }
            } else if (cmd[i] == '@') {
                line_len = 0;
            } else if (cmd[i] == 's') {
                preview_until_us = esp_timer_get_time() + PREVIEW_TIMEOUT_US;
            } else if (cmd[i] == 'e') {
                host_enroll = true;
            } else if (cmd[i] == 'v') {
                static bool eye_paused = false;
                eye_paused = !eye_paused;
                eye_pause(eye_paused);
                ESP_LOGI(TAG, "face drawing %s", eye_paused ? "PAUSED" : "resumed");
            } else if (cmd[i] == 'c') {
                recognizer->clear_all_feats();
                last_id = -1;
                ESP_LOGI(TAG, "CLEARED all enrolled faces");
                eye_show_text("All enrolled\nfaces deleted", "._.");
            }
        }

        camera_fb_t *fb = esp_camera_fb_get();
        if (!fb) {
            ESP_LOGW(TAG, "frame grab failed");
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }
        if (eye_camera_wants_frame()) { // live viewfinder on the LCD during a photo question
            eye_camera_frame(fb->buf, fb->width, fb->height);
        }
        if (eye_camera_live()) { // countdown: skip detection + preview so the viewfinder runs at camera speed
            if (llm_photo_wanted()) {
                uint8_t *jpg = nullptr;
                size_t jpg_len = 0;
                if (frame2jpg(fb, 75, &jpg, &jpg_len)) llm_photo_deliver(jpg, jpg_len);
            }
            esp_camera_fb_return(fb);
            vTaskDelay(1);
            continue;
        }
        if (llm_photo_wanted()) { // clean frame (no boxes yet) for a question about what we see
            uint8_t *jpg = nullptr;
            size_t jpg_len = 0;
            if (frame2jpg(fb, 75, &jpg, &jpg_len)) llm_photo_deliver(jpg, jpg_len);
        }
        dl::image::img_t img = {};
        img.data = fb->buf;
        img.width = fb->width;
        img.height = fb->height;
        img.pix_type = CAM_PIX_TYPE;

        auto &faces = detect->run(img);
        bool pressed = gpio_get_level(BOOT_BUTTON) == 0 || gpio_get_level(SHUTTER_SW) == 0;
        // A switch that is already down at boot and never comes up is stuck (case plunger pressing SW2, 2026-11-21:
        // the robot kept rebooting into setup mode, where wake words are off). Ignore it until it is released once.
        static bool btn_ok = false, btn_warned = false;
        if (!pressed) {
            if (!btn_ok && btn_warned) ESP_LOGI(TAG, "switch released - buttons work again");
            btn_ok = true;
        } else if (!btn_ok) {
            if (!btn_warned && esp_timer_get_time() > 6000000) {
                btn_warned = true;
                ESP_LOGW(TAG, "switch held down since boot (BOOT %d, SW2 %d; 0 = pressed): ignored - check the head-switch plunger",
                         gpio_get_level(BOOT_BUTTON), gpio_get_level(SHUTTER_SW));
            }
            pressed = false;
        }
        static bool was_pressed = false;
        bool press_edge = pressed && !was_pressed; // enroll once per press (holding used to enroll every 0.8 s)
        was_pressed = pressed;
        bool enroll_req = host_enroll || press_edge;
        int64_t now = esp_timer_get_time();
        static int64_t pressed_since = 0;
        if (!pressed) {
            pressed_since = 0;
        } else if (!pressed_since) {
            pressed_since = now;
        } else if (now - pressed_since > 5000000) { // long press -> Wi-Fi setup mode
            pressed_since = INT64_MAX / 2;
            eye_show_text("Switching to\nWi-Fi setup", ":O");
            ESP_LOGW(TAG, "switch held 5 s (BOOT %d, SW2 %d) -> Wi-Fi setup mode", gpio_get_level(BOOT_BUTTON), gpio_get_level(SHUTTER_SW));
            net_enter_setup();
        }
        bool log_now = now - last_log_us > 1000000;

        // Recognition applies to the largest face; that one gets the colored box.
        const dl::detect::result_t *main_face = nullptr;
        for (auto &f : faces) {
            if (!main_face || f.box_area() > main_face->box_area()) {
                main_face = &f;
            }
        }
        std::vector<uint8_t> main_color = COLOR_YELLOW; // yellow = detected, nobody enrolled

        if (!main_face) {
            if (enroll_req) eye_show_text("I can't see a face\nLook at the camera", "._.");
            last_id = -1;
            eye_set_mood(now - last_face_us > SLEEPY_AFTER_US ? EyeMood::Sleepy : EyeMood::Idle);
        } else {
            if (now - last_face_us > 2000000 && !eye_busy()) {
                eye_show(":O", 1200); // someone (re)appeared - but never over a conversation face
            }
            last_face_us = now;
            // Face center relative to image center, -1..1. Also the future servo tracking error.
            float ex = ((main_face->box[0] + main_face->box[2]) / 2.f - img.width / 2.f) / (img.width / 2.f);
            float ey = ((main_face->box[1] + main_face->box[3]) / 2.f - img.height / 2.f) / (img.height / 2.f);
            eye_look(s_eye_x * ex, s_eye_y * ey);
#if HEAD_BOARD
            // Head tilt from the eye keypoints (0 = left eye, 3 = right eye in image coordinates).
            float roll = NAN;
            if (main_face->keypoint.size() >= 8) {
                const auto &k = main_face->keypoint;
                roll = atan2f((float)(k[7] - k[1]), (float)(k[6] - k[0])) * 57.29578f;
            }
            servo_track(true, ex, ey, roll);
#endif
            // Smile / neutral (tools/expression): every 3rd frame, "3 of the last 5" above s_smile_thr = smiling.
            // A new smile shows >< (excited) + a double nod unless a conversation face is on screen; a known face
            // alone is a calm :) now, so the two read differently (owner 2026-11-05).
            if (main_face->keypoint.size() >= 10) {
                static int frame_n = 0, votes = 0, hist[5] = {}, hi = 0;
                static bool smiling = false;
                static int64_t last_expr_log = 0;
                if (++frame_n % 3 == 0) {
                    int64_t t0 = esp_timer_get_time();
                    float p = expr_run(img.data ? (const uint8_t *)img.data : nullptr, img.width, img.height,
                                       main_face->keypoint.data());
                    int64_t us = esp_timer_get_time() - t0;
                    if (p >= 0) {
                        votes -= hist[hi];
                        hist[hi] = p > s_smile_thr;
                        votes += hist[hi];
                        hi = (hi + 1) % 5;
                        bool was = smiling;
                        smiling = votes >= 3;
                        if (smiling && !was && !eye_busy()) { // the person smiles: excited face + a happy double nod
                            eye_show("><", 2500);
#if HEAD_BOARD
                            servo_nod();
#endif
                        }
                        if (smiling != was || now - last_expr_log > 1000000) {
                            ESP_LOGI(TAG, "expr: smile p=%.2f votes %d/5 -> %s (%lld ms)", p, votes,
                                     smiling ? "SMILE" : "neutral", (long long)(us / 1000));
                            last_expr_log = now;
                        }
                    }
                }
            }
            EyeMood mood = EyeMood::Seen;
            if (enroll_req) {
                esp_err_t r = recognizer->enroll(img, faces);
                ESP_LOGI(TAG, "ENROLL -> %s (total enrolled: %d)", r == ESP_OK ? "ok" : "failed",
                         recognizer->get_num_feats());
                char msg[64];
                if (r == ESP_OK) {
                    snprintf(msg, sizeof(msg), "Face enrolled\n%d in total", recognizer->get_num_feats());
                    eye_show_text(msg, ":3");
                    beep(2);
                } else {
                    eye_show_text("Enrolment failed\nPlease try again", "ㅠㅠ");
                }
                vTaskDelay(pdMS_TO_TICKS(800)); // debounce / avoid enrolling many times
            } else if (recognizer->get_num_feats() > 0) {
                // Who it is is checked once a second (or when a face re-appears) and held in between: recognising every
                // frame cut detection to 2.5-4 fps with one enrolled face and made the servo tracking slow and jittery.
                static int64_t last_rec_us = 0;
                static int held_id = 0;
                static float held_sim = 0;
                bool rec_now = now - last_rec_us > 1000000 || last_id < 0;
                if (rec_now) {
                    auto res = recognizer->recognize(img, faces);
                    held_id = res.empty() ? 0 : res.front().id;
                    held_sim = res.empty() ? 0 : res.front().similarity;
                    last_rec_us = now;
                }
                int id = held_id;
                main_color = id ? COLOR_GREEN : COLOR_RED;
                mood = id ? EyeMood::Known : EyeMood::Unknown;
                if (id && id != last_id) {
                    beep(1);
                }
                if (log_now || id != last_id) {
                    if (id) {
                        ESP_LOGI(TAG, "faces=%d -> id=%d similarity=%.2f", (int)faces.size(), id, held_sim);
                    } else {
                        ESP_LOGI(TAG, "faces=%d -> unknown", (int)faces.size());
                    }
                    last_log_us = now;
                }
                last_id = id;
            } else if (log_now) {
                ESP_LOGI(TAG, "faces=%d score=%.2f err=(%.2f,%.2f) (no one enrolled yet)", (int)faces.size(),
                         main_face->score, ex, ey);
                last_log_us = now;
            }
            eye_set_mood(mood);
        }

        if (now < preview_until_us && !preview_busy) {
            for (auto &f : faces) {
                draw_box(img, f, &f == main_face ? main_color : COLOR_YELLOW);
            }
            submit_preview(fb);
        }
        esp_camera_fb_return(fb);
        vTaskDelay(1); // let IDLE0 run (task watchdog)

        frames++;
        if (now - last_fps_us > 5000000) {
            ESP_LOGI(TAG, "fps=%.1f preview=%s", frames * 1e6 / (now - last_fps_us),
                     now < preview_until_us ? "on" : "off");
            frames = 0;
            last_fps_us = now;
        }
    }
}

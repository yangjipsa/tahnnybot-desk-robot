#pragma once
// Wi-Fi + settings portal.
//   - No saved Wi-Fi, or no IP within 20 s -> setup mode: open AP "TahnnyBot-Setup-XXXX" with a
//     captive portal (every DNS name resolves to the board, every URL shows the settings page).
//   - Connected -> the same settings page at http://tahnnybot-xxxx.local (mDNS) or the board IP.
// Settings live in NVS (namespace "deskbot", the project's original name). Saving reboots the board.
#include "esp_err.h"

struct DeskbotSettings {
    char ssid[33];  // Wi-Fi slot 1
    char pass[65];
    char ssid2[33]; // slots 2 and 3 (optional): the board joins the strongest saved network it can see
    char pass2[65];
    char ssid3[33];
    char pass3[65];
    char provider[12]; // "gemini" | "claude" | "openai"
    char key_gemini[256];
    char key_claude[256];
    char key_openai[256];
    char model[64]; // empty = provider default (chosen when LLM calls are implemented)
    char prompt[1024];
};

esp_err_t net_start();
// Setup mode reboots the board into a setup boot (AP + portal only; voice stays off to leave RAM for the AP).
void net_enter_setup();
bool net_setup_boot();
const DeskbotSettings &net_settings();
bool net_connected();
void net_log_status();
// Remote console over Wi-Fi (tools/tlog.py): GET /log streams the ESP_LOG output kept in a 32 KB ring,
// POST /cmd runs one host command line (same as "@..." over USB, without the "@").
void net_set_cmd_handler(void (*fn)(char *line));
// Reboot into the updater (factory partition) so a new app can be sent over Wi-Fi (tools/ota.py).
void net_enter_updater();

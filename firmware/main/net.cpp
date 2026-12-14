// Wi-Fi station + setup AP with captive portal, settings page, NVS storage, mDNS.
#include "net.hpp"
#include "eye.hpp"

#include <stdio.h>
#include <string.h>

#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_attr.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_ota_ops.h"
#include "esp_app_desc.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "mdns.h"
#include "nvs.h"
#include "nvs_flash.h"

static const char *TAG = "net";

#define NVS_NS          "deskbot" // original project name; kept so saved settings survive the rename
#define CONNECT_WAIT_MS 30000 // several saved networks are tried in turn
#define AP_IP           "192.168.4.1"
#define BODY_MAX        12288 // settings form (Korean prompt is ~9 bytes/char once url-encoded)
#define PAGE_MAX        16384

static DeskbotSettings cfg;
static char suffix[5];   // last 2 MAC bytes, hex: tells boards apart
static char hostname[20]; // tahnnybot-xxxx
static EventGroupHandle_t events;
static const int GOT_IP = BIT0;
static volatile bool setup_mode = false;
static char ip_str[16] = "";
// Setup mode runs in its own boot: with voice + camera + LCD running there's not enough internal RAM
// left to start the AP (Wi-Fi crashed allocating beacon buffers). The flag survives a software reset.
#define SETUP_BOOT_MAGIC 0x5E7B0071u
RTC_NOINIT_ATTR static uint32_t setup_boot_flag;
static bool setup_boot = false;
#define SETUP_TIMEOUT_US (10 * 60 * 1000000LL) // retry the saved Wi-Fi after 10 min of nobody configuring
static esp_netif_t *sta_netif = nullptr;

// A deliberate restart (settings saved, setup mode) proves the app works: confirm a fresh OTA image first, or the
// bootloader would roll it back to the updater.
static void ota_confirm()
{
    esp_ota_img_states_t st;
    if (esp_ota_get_state_partition(esp_ota_get_running_partition(), &st) == ESP_OK && st == ESP_OTA_IMG_PENDING_VERIFY)
        esp_ota_mark_app_valid_cancel_rollback();
}

// ---------------- remote console: log ring + command line ----------------
#define LOG_RING (32 * 1024)
static char *log_ring;            // PSRAM
static volatile uint32_t log_head; // total bytes ever written; ring index = head % LOG_RING
static SemaphoreHandle_t log_mtx;
static vprintf_like_t log_prev;
static void (*cmd_handler)(char *);

static int log_hook(const char *fmt, va_list ap)
{
    va_list ap2;
    va_copy(ap2, ap);
    int r = log_prev(fmt, ap); // USB console as before
    if (log_ring && xPortCanYield() && xSemaphoreTake(log_mtx, 0) == pdTRUE) { // never block a logging task
        static char line[256];
        int n = vsnprintf(line, sizeof(line), fmt, ap2);
        if (n > (int)sizeof(line) - 1) n = sizeof(line) - 1;
        for (int i = 0; i < n; i++) log_ring[(log_head + i) % LOG_RING] = line[i];
        log_head += n > 0 ? n : 0;
        xSemaphoreGive(log_mtx);
    }
    va_end(ap2);
    return r;
}

void net_set_cmd_handler(void (*fn)(char *line)) { cmd_handler = fn; }

// Keep the end of this boot's log across a restart (NVS blob "last_log", printed and erased at the next boot):
// a boot that falls back to setup mode has no Wi-Fi, so nobody can read its /log (2026-11-21).
static void save_last_log()
{
    if (!log_ring) return;
    const size_t CAP = 3600;
    char *buf = (char *)heap_caps_malloc(CAP + 300, MALLOC_CAP_SPIRAM);
    if (!buf) return;
    size_t n = 0;
    xSemaphoreTake(log_mtx, portMAX_DELAY);
    uint32_t head = log_head, from = head > LOG_RING ? head - LOG_RING : 0;
    char line[256];
    size_t ll = 0;
    for (uint32_t i = from; i < head; i++) {
        char c = log_ring[i % LOG_RING];
        if (ll < sizeof(line) - 1) line[ll++] = c;
        if (c != '\n') continue;
        line[ll] = 0;
        // drop the per-second chatter so the Wi-Fi / memory lines fit
        if (!strstr(line, "servo:") && !strstr(line, "faces=") && !strstr(line, "expr:") && !strstr(line, "wifi:Init")) {
            if (n + ll > CAP) { // keep the newest text
                size_t drop = n + ll - CAP;
                memmove(buf, buf + drop, n - drop);
                n -= drop;
            }
            memcpy(buf + n, line, ll);
            n += ll;
        }
        ll = 0;
    }
    xSemaphoreGive(log_mtx);
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_blob(h, "last_log", buf, n);
        nvs_commit(h);
        nvs_close(h);
    }
    free(buf);
}

static void print_last_log()
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) return;
    size_t n = 0;
    if (nvs_get_blob(h, "last_log", nullptr, &n) == ESP_OK && n > 0 && n < 8000) {
        char *buf = (char *)heap_caps_malloc(n + 1, MALLOC_CAP_SPIRAM);
        if (buf && nvs_get_blob(h, "last_log", buf, &n) == ESP_OK) {
            buf[n] = 0;
            ESP_LOGW(TAG, "---- end of the previous boot's log (%u bytes) ----", (unsigned)n);
            for (char *p = strtok(buf, "\n"); p; p = strtok(nullptr, "\n")) ESP_LOGW(TAG, "prev| %s", p);
            ESP_LOGW(TAG, "---- end of previous log ----");
        }
        free(buf);
        nvs_erase_key(h, "last_log");
        nvs_commit(h);
    }
    nvs_close(h);
}

// GET /log?from=N -> text after byte N (or the oldest kept), header X-Next = N for the next call
static esp_err_t log_get(httpd_req_t *req)
{
    char q[32], v[16];
    uint32_t from = 0;
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK && httpd_query_key_value(q, "from", v, sizeof(v)) == ESP_OK)
        from = strtoul(v, nullptr, 10);
    EXT_RAM_BSS_ATTR static char out[LOG_RING];
    uint32_t head, n = 0;
    xSemaphoreTake(log_mtx, portMAX_DELAY);
    head = log_head;
    if (from > head) from = 0; // board restarted
    if (head - from > LOG_RING) from = head - LOG_RING;
    for (uint32_t i = from; i < head; i++) out[n++] = log_ring[i % LOG_RING];
    xSemaphoreGive(log_mtx);
    char nx[16];
    snprintf(nx, sizeof(nx), "%lu", (unsigned long)head);
    httpd_resp_set_hdr(req, "X-Next", nx);
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    return httpd_resp_send(req, out, n);
}

static esp_err_t cmd_post(httpd_req_t *req)
{
    char line[512] = {};
    int len = req->content_len < (int)sizeof(line) - 1 ? req->content_len : sizeof(line) - 1, got = 0;
    while (got < len) {
        int r = httpd_req_recv(req, line + got, len - got);
        if (r <= 0) break;
        got += r;
    }
    line[got] = 0;
    char *l = line[0] == '@' ? line + 1 : line;
    for (char *e = l + strlen(l); e > l && (e[-1] == '\n' || e[-1] == '\r'); *--e = 0) {}
    ESP_LOGI(TAG, "cmd (Wi-Fi): @%s", l);
    if (cmd_handler) cmd_handler(l);
    return httpd_resp_sendstr(req, "ok");
}

// ---------------- saved networks (3 slots) ----------------
static char *slot_ssid(int i) { return i == 0 ? cfg.ssid : i == 1 ? cfg.ssid2 : cfg.ssid3; }
static char *slot_pass(int i) { return i == 0 ? cfg.pass : i == 1 ? cfg.pass2 : cfg.pass3; }
static bool any_wifi() { return cfg.ssid[0] || cfg.ssid2[0] || cfg.ssid3[0]; }
static int cur_slot = 0; // slot being tried / connected

static void use_slot(int i)
{
    cur_slot = i;
    wifi_config_t sta = {};
    strlcpy((char *)sta.sta.ssid, slot_ssid(i), sizeof(sta.sta.ssid));
    strlcpy((char *)sta.sta.password, slot_pass(i), sizeof(sta.sta.password));
    esp_wifi_set_config(WIFI_IF_STA, &sta);
}

static void next_slot()
{
    for (int k = 1; k <= 3; k++) {
        int i = (cur_slot + k) % 3;
        if (slot_ssid(i)[0]) {
            if (i != cur_slot) use_slot(i);
            return;
        }
    }
}

// Pick the strongest saved network in a scan (Wi-Fi must be started). Falls back to the first saved slot.
static void pick_slot()
{
    int best = -1, best_rssi = -1000;
    wifi_scan_config_t sc = {};
    if (esp_wifi_scan_start(&sc, true) == ESP_OK) {
        uint16_t n = 20;
        EXT_RAM_BSS_ATTR static wifi_ap_record_t recs[20];
        esp_wifi_scan_get_ap_records(&n, recs);
        for (int r = 0; r < n; r++)
            for (int i = 0; i < 3; i++)
                if (slot_ssid(i)[0] && !strcmp(slot_ssid(i), (const char *)recs[r].ssid) && recs[r].rssi > best_rssi)
                    best = i, best_rssi = recs[r].rssi;
    }
    if (best < 0) {
        cur_slot = 2; // next_slot() starts after this -> first saved slot
        next_slot();
        if (!slot_ssid(cur_slot)[0]) return;
        best = cur_slot;
    }
    ESP_LOGI(TAG, "Wi-Fi slot %d \"%s\"%s", best + 1, slot_ssid(best), best_rssi > -1000 ? " (strongest seen)" : " (none seen)");
    use_slot(best);
}

// ---------------- settings ----------------
static void load_str(nvs_handle_t h, const char *key, char *out, size_t len, const char *def)
{
    size_t n = len;
    if (nvs_get_str(h, key, out, &n) != ESP_OK) {
        strlcpy(out, def, len);
    }
}

static void settings_load()
{
    memset(&cfg, 0, sizeof(cfg));
    nvs_handle_t h;
    bool ok = nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK;
    if (!ok) {
        strlcpy(cfg.provider, "gemini", sizeof(cfg.provider));
        strlcpy(cfg.prompt, "You are TahnnyBot, a small robot on a desk. Reply in the language the user speaks, in two or three short, friendly sentences.",
                sizeof(cfg.prompt));
        return;
    }
    load_str(h, "ssid", cfg.ssid, sizeof(cfg.ssid), "");
    load_str(h, "pass", cfg.pass, sizeof(cfg.pass), "");
    load_str(h, "ssid2", cfg.ssid2, sizeof(cfg.ssid2), "");
    load_str(h, "pass2", cfg.pass2, sizeof(cfg.pass2), "");
    load_str(h, "ssid3", cfg.ssid3, sizeof(cfg.ssid3), "");
    load_str(h, "pass3", cfg.pass3, sizeof(cfg.pass3), "");
    load_str(h, "provider", cfg.provider, sizeof(cfg.provider), "gemini");
    load_str(h, "key_gemini", cfg.key_gemini, sizeof(cfg.key_gemini), "");
    load_str(h, "key_claude", cfg.key_claude, sizeof(cfg.key_claude), "");
    load_str(h, "key_openai", cfg.key_openai, sizeof(cfg.key_openai), "");
    load_str(h, "model", cfg.model, sizeof(cfg.model), "");
    load_str(h, "prompt", cfg.prompt, sizeof(cfg.prompt), "");
    nvs_close(h);
}

static esp_err_t settings_save()
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    nvs_set_str(h, "ssid", cfg.ssid);
    nvs_set_str(h, "pass", cfg.pass);
    nvs_set_str(h, "ssid2", cfg.ssid2);
    nvs_set_str(h, "pass2", cfg.pass2);
    nvs_set_str(h, "ssid3", cfg.ssid3);
    nvs_set_str(h, "pass3", cfg.pass3);
    nvs_set_str(h, "provider", cfg.provider);
    nvs_set_str(h, "key_gemini", cfg.key_gemini);
    nvs_set_str(h, "key_claude", cfg.key_claude);
    nvs_set_str(h, "key_openai", cfg.key_openai);
    nvs_set_str(h, "model", cfg.model);
    nvs_set_str(h, "prompt", cfg.prompt);
    err = nvs_commit(h);
    nvs_close(h);
    return err;
}

const DeskbotSettings &net_settings() { return cfg; }
bool net_connected() { return (xEventGroupGetBits(events) & GOT_IP) != 0; }

void net_log_status()
{
    ESP_LOGI(TAG, "mode=%s ssid=\"%s\" ip=%s host=%s.local provider=%s keys:g=%s c=%s o=%s",
             setup_mode ? "SETUP" : "STA", slot_ssid(cur_slot), net_connected() ? ip_str : "-", hostname, cfg.provider,
             cfg.key_gemini[0] ? "set" : "-", cfg.key_claude[0] ? "set" : "-", cfg.key_openai[0] ? "set" : "-");
    ESP_LOGI(TAG, "heap: internal free %u (largest %u), psram free %u",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL), (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
}

// ---------------- captive DNS: answer every A query with the AP address ----------------
static void dns_task(void *)
{
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(53);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    if (sock < 0 || bind(sock, (sockaddr *)&addr, sizeof(addr)) < 0) {
        ESP_LOGE(TAG, "dns bind failed");
        vTaskDelete(nullptr);
    }
    uint8_t buf[512];
    const uint8_t ip[4] = {192, 168, 4, 1};
    while (true) {
        sockaddr_in from;
        socklen_t fl = sizeof(from);
        int n = recvfrom(sock, buf, sizeof(buf) - 16, 0, (sockaddr *)&from, &fl);
        if (n < 12) continue;
        // find end of the first question (QNAME labels + QTYPE + QCLASS)
        int p = 12;
        while (p < n && buf[p]) p += buf[p] + 1;
        p += 5;
        if (p > n) continue;
        uint16_t qtype = (buf[p - 4] << 8) | buf[p - 3];
        buf[2] = 0x81, buf[3] = 0x80;              // response, recursion available, no error
        buf[4] = 0, buf[5] = 1;                    // 1 question
        buf[6] = 0, buf[7] = qtype == 1 ? 1 : 0;   // 1 answer for A queries
        buf[8] = buf[9] = buf[10] = buf[11] = 0;
        int len = p;
        if (qtype == 1) {
            const uint8_t ans[] = {0xC0, 0x0C, 0, 1, 0, 1, 0, 0, 0, 60, 0, 4, ip[0], ip[1], ip[2], ip[3]};
            memcpy(buf + p, ans, sizeof(ans));
            len += sizeof(ans);
        }
        sendto(sock, buf, len, 0, (sockaddr *)&from, fl);
    }
}

// ---------------- Wi-Fi ----------------
static void on_wifi(void *, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        // net_start() picks a saved network and connects
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_CONNECTED) {
        // IPv6 link-local lets mDNS answer AAAA queries; without it macOS waits 5 s for an AAAA reply
        // before falling back to IPv4 on every new .local lookup.
        esp_netif_create_ip6_linklocal(sta_netif);
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        xEventGroupClearBits(events, GOT_IP);
        auto *d = (wifi_event_sta_disconnected_t *)data;
        ESP_LOGW(TAG, "wifi disconnected (reason %d)", d->reason);
        // in setup mode, stop retrying: channel hopping would drop the phone from the AP
        if (!setup_mode && any_wifi()) {
            vTaskDelay(pdMS_TO_TICKS(2000));
            next_slot(); // try the next saved network (same one if only one is saved)
            esp_wifi_connect();
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        auto *e = (ip_event_got_ip_t *)data;
        snprintf(ip_str, sizeof(ip_str), IPSTR, IP2STR(&e->ip_info.ip));
        xEventGroupSetBits(events, GOT_IP);
        ESP_LOGI(TAG, "WIFI connected ssid=\"%s\" ip=%s  settings: http://%s.local", slot_ssid(cur_slot), ip_str, hostname);
        static bool shown = false; // status on the LCD once per boot (reconnects stay quiet)
        if (!shown) {
            shown = true;
            char msg[96];
            snprintf(msg, sizeof(msg), "Wi-Fi connected\n%s", slot_ssid(cur_slot));
            eye_show_text(msg, ":)");
        }
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_AP_STACONNECTED) {
        ESP_LOGI(TAG, "a device joined the setup AP");
    }
}

bool net_setup_boot() { return setup_boot; }

static void start_setup_ap()
{
    if (setup_mode) return;
    setup_mode = true;
    wifi_config_t ap = {};
    snprintf((char *)ap.ap.ssid, sizeof(ap.ap.ssid), "TahnnyBot-Setup-%s", suffix);
    ap.ap.ssid_len = strlen((char *)ap.ap.ssid);
    ap.ap.channel = 1;
    ap.ap.max_connection = 2;
    ap.ap.authmode = WIFI_AUTH_OPEN;
    esp_wifi_set_mode(WIFI_MODE_APSTA);
    esp_wifi_set_config(WIFI_IF_AP, &ap);
    xTaskCreatePinnedToCore(dns_task, "dns", 3072, nullptr, 3, nullptr, 1);
    ESP_LOGI(TAG, "SETUP mode: join Wi-Fi \"%s\" (no password) with a phone, the settings page opens; "
                  "or browse http://" AP_IP,
             (char *)ap.ap.ssid);
    char msg[128];
    snprintf(msg, sizeof(msg), "Wi-Fi setup\nJoin\n%s\nwith a phone, open " AP_IP, (char *)ap.ap.ssid);
    eye_show_text(msg, "._.");
    if (any_wifi()) { // saved Wi-Fi exists (maybe just out of range): try it again later
        static esp_timer_handle_t t;
        esp_timer_create_args_t a = {};
        a.callback = [](void *) { esp_restart(); };
        a.name = "setup_timeout";
        if (esp_timer_create(&a, &t) == ESP_OK) esp_timer_start_once(t, SETUP_TIMEOUT_US);
    }
}

void net_enter_setup()
{
    if (setup_mode) return;
    if (setup_boot) {
        start_setup_ap();
        return;
    }
    ESP_LOGW(TAG, "rebooting into setup mode (free internal %u, largest %u)", (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    save_last_log();
    {
        nvs_handle_t h;
        if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
            nvs_set_u8(h, "setup_req", 1);
            nvs_commit(h);
            nvs_close(h);
        }
    }
    ota_confirm();
    esp_restart();
}

// ---------------- HTTP ----------------
static void html_escape(char *out, size_t len, const char *in)
{
    size_t o = 0;
    for (; *in && o + 7 < len; in++) {
        const char *r = nullptr;
        switch (*in) {
        case '&': r = "&amp;"; break;
        case '<': r = "&lt;"; break;
        case '>': r = "&gt;"; break;
        case '"': r = "&quot;"; break;
        case '\'': r = "&#39;"; break;
        }
        if (r) {
            o += strlcpy(out + o, r, len - o);
        } else {
            out[o++] = *in;
        }
    }
    out[o] = 0;
}

// "…abcd" for a stored key, "" if none (the full key is never sent back)
static void key_hint(char *out, size_t len, const char *key)
{
    size_t n = strlen(key);
    if (!n) {
        out[0] = 0;
    } else {
        snprintf(out, len, "saved (…%s)", n > 4 ? key + n - 4 : "");
    }
}

static const char PAGE_HEAD[] = R"(<!doctype html><html lang="en"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1"><title>TahnnyBot settings</title><style>
:root{--bg:#000;--fg:#f2f2f2;--card:#0c0c0c;--mut:#8c8c8c;--acc:#fff;--acc-fg:#000;--bd:#262626;color-scheme:dark}
*{box-sizing:border-box}body{margin:0;background:var(--bg);color:var(--fg);font:16px/1.45 -apple-system,system-ui,sans-serif}
main{max-width:520px;margin:0 auto;padding:16px}h1{font-size:24px;margin:4px 0 2px;letter-spacing:.5px}.sub{color:var(--mut);font-size:14px;margin-bottom:14px}
fieldset{background:var(--card);border:1px solid var(--bd);border-radius:12px;padding:12px 14px;margin:0 0 14px}
legend{font-weight:600;padding:0 4px}label{display:block;font-size:14px;color:var(--mut);margin:10px 0 4px}
input,select,textarea{width:100%;font:inherit;padding:9px 10px;border:1px solid var(--bd);border-radius:8px;background:var(--bg);color:var(--fg)}
textarea{min-height:90px}.hint{font-size:13px;color:var(--mut);margin-top:3px}
.row{display:flex;gap:8px}.row>*{flex:1}button{font:inherit;padding:11px;border-radius:10px;border:0;background:var(--acc);color:var(--acc-fg);width:100%;font-weight:600}
.ghost{background:transparent;color:var(--acc);border:1px solid var(--bd);width:auto;padding:9px 12px;flex:0 0 auto}
</style></head><body><main>)";

static const char PAGE_SCRIPT[] = R"(<script>
async function scan(){const s=document.getElementById('scanbtn');s.textContent='Scanning…';
try{const r=await fetch('/scan');const l=await r.json();const d=document.getElementById('ssids');d.innerHTML='';
l.forEach(a=>{const o=document.createElement('option');o.value=a.ssid;d.appendChild(o)});
s.textContent='Found '+l.length;document.getElementById('ssid').focus()}catch(e){s.textContent='Scan again'}}
</script></main></body></html>)";

static esp_err_t page_get(httpd_req_t *req)
{
    char *page = (char *)heap_caps_malloc(PAGE_MAX, MALLOC_CAP_SPIRAM);
    char *esc = (char *)heap_caps_malloc(3200, MALLOC_CAP_SPIRAM);
    if (!page || !esc) {
        free(page), free(esc);
        return httpd_resp_send_500(req);
    }
    char hg[48], hc[48], ho[48];
    key_hint(hg, sizeof(hg), cfg.key_gemini);
    key_hint(hc, sizeof(hc), cfg.key_claude);
    key_hint(ho, sizeof(ho), cfg.key_openai);
    int o = snprintf(page, PAGE_MAX, "%s<h1>TahnnyBot</h1><div class=\"sub\">%s · %s</div>"
                                     "<form method=\"post\" action=\"/save\">",
                     PAGE_HEAD, hostname,
                     net_connected() ? "Wi-Fi connected" : (setup_mode ? "Setup mode (Wi-Fi not connected)" : "Connecting to Wi-Fi"));
    o += snprintf(page + o, PAGE_MAX - o, "<fieldset><legend>Wi-Fi (up to 3; the strongest one in range is used)</legend>");
    for (int i = 0; i < 3; i++) {
        static const char *sn[] = {"ssid", "ssid2", "ssid3"}, *pn[] = {"pass", "pass2", "pass3"};
        html_escape(esc, 3200, slot_ssid(i));
        o += snprintf(page + o, PAGE_MAX - o,
                      "<label for=\"%s\">Network %d name (2.4 GHz only)</label><div class=\"row\"><input id=\"%s\" "
                      "name=\"%s\" list=\"ssids\" maxlength=\"32\" value=\"%s\" autocomplete=\"off\">%s</div>"
                      "<label for=\"%s\">Network %d password</label><input id=\"%s\" name=\"%s\" type=\"password\" "
                      "maxlength=\"64\" placeholder=\"%s\">",
                      sn[i], i + 1, sn[i], sn[i], esc,
                      i == 0 ? "<button type=\"button\" id=\"scanbtn\" class=\"ghost\" onclick=\"scan()\">Scan</button>" : "",
                      pn[i], i + 1, pn[i], pn[i], slot_pass(i)[0] ? "(keep the saved password)" : "");
    }
    o += snprintf(page + o, PAGE_MAX - o,
                  "<datalist id=\"ssids\"></datalist><div class=\"hint\">Leave the password empty to keep the saved one for the same network. "
                  "Clear the name to remove a network.</div></fieldset>");
    o += snprintf(page + o, PAGE_MAX - o,
                  "<fieldset><legend>LLM</legend><label for=\"provider\">LLM provider</label>"
                  "<select id=\"provider\" name=\"provider\">"
                  "<option value=\"gemini\"%s>Gemini (Google)</option>"
                  "<option value=\"claude\"%s>Claude (Anthropic)</option>"
                  "<option value=\"openai\"%s>ChatGPT (OpenAI)</option></select>",
                  strcmp(cfg.provider, "gemini") == 0 ? " selected" : "",
                  strcmp(cfg.provider, "claude") == 0 ? " selected" : "",
                  strcmp(cfg.provider, "openai") == 0 ? " selected" : "");
    struct {
        const char *id, *label, *hint;
    } keys[] = {{"key_gemini", "Gemini API key", hg}, {"key_claude", "Claude API key", hc}, {"key_openai", "OpenAI API key", ho}};
    for (auto &k : keys) {
        o += snprintf(page + o, PAGE_MAX - o,
                      "<label for=\"%s\">%s</label><input id=\"%s\" name=\"%s\" type=\"password\" maxlength=\"255\" "
                      "autocomplete=\"off\" placeholder=\"%s\">",
                      k.id, k.label, k.id, k.id, k.hint[0] ? k.hint : "none");
    }
    html_escape(esc, 3200, cfg.model);
    o += snprintf(page + o, PAGE_MAX - o,
                  "<div class=\"hint\">Leave a key empty to keep the saved one. Enter a single <code>-</code> to delete it. "
                  "A key with a spending limit is recommended.</div>"
                  "<label for=\"model\">Model name (empty = default)</label><input id=\"model\" name=\"model\" maxlength=\"63\" "
                  "value=\"%s\" autocomplete=\"off\">",
                  esc);
    html_escape(esc, 3200, cfg.prompt);
    o += snprintf(page + o, PAGE_MAX - o,
                  "<label for=\"prompt\">Personality (system prompt)</label><textarea id=\"prompt\" name=\"prompt\" "
                  "maxlength=\"1000\">%s</textarea></fieldset><button type=\"submit\">Save and restart</button></form>%s",
                  esc, PAGE_SCRIPT);
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t r = httpd_resp_send(req, page, o < PAGE_MAX ? o : PAGE_MAX - 1);
    free(page), free(esc);
    return r;
}

// Decode one url-encoded form field into out. Returns true if the field is present.
static bool form_field(const char *body, const char *name, char *out, size_t len)
{
    size_t nl = strlen(name);
    for (const char *p = body; p && *p;) {
        if (strncmp(p, name, nl) == 0 && p[nl] == '=') {
            p += nl + 1;
            size_t o = 0;
            while (*p && *p != '&' && o + 1 < len) {
                if (*p == '+') {
                    out[o++] = ' ', p++;
                } else if (*p == '%' && p[1] && p[2]) {
                    char hex[3] = {p[1], p[2], 0};
                    out[o++] = (char)strtol(hex, nullptr, 16), p += 3;
                } else {
                    out[o++] = *p++;
                }
            }
            out[o] = 0;
            return true;
        }
        p = strchr(p, '&');
        if (p) p++;
    }
    return false;
}

static void reboot_cb(void *)
{
    ota_confirm();
    esp_restart();
}

static esp_err_t save_post(httpd_req_t *req)
{
    if (req->content_len <= 0 || req->content_len >= BODY_MAX) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "form too large");
    }
    char *body = (char *)heap_caps_calloc(1, BODY_MAX, MALLOC_CAP_SPIRAM);
    char *val = (char *)heap_caps_malloc(1100, MALLOC_CAP_SPIRAM);
    int got = 0;
    while (body && got < req->content_len) {
        int r = httpd_req_recv(req, body + got, req->content_len - got);
        if (r <= 0) break;
        got += r;
    }
    if (!body || !val || got != req->content_len) {
        free(body), free(val);
        return httpd_resp_send_500(req);
    }

    for (int i = 0; i < 3; i++) {
        static const char *sn[] = {"ssid", "ssid2", "ssid3"}, *pn[] = {"pass", "pass2", "pass3"};
        char old_ssid[33];
        strlcpy(old_ssid, slot_ssid(i), sizeof(old_ssid));
        if (form_field(body, sn[i], val, 33)) strlcpy(slot_ssid(i), val, 33);
        if (form_field(body, pn[i], val, 65)) {
            // blank keeps the stored password only when the network didn't change (else: open network)
            if (val[0] || strcmp(old_ssid, slot_ssid(i)) != 0) strlcpy(slot_pass(i), val, 65);
        }
        if (!slot_ssid(i)[0]) slot_pass(i)[0] = 0;
    }
    if (form_field(body, "provider", val, 12) &&
        (!strcmp(val, "gemini") || !strcmp(val, "claude") || !strcmp(val, "openai"))) {
        strlcpy(cfg.provider, val, sizeof(cfg.provider));
    }
    struct {
        const char *name;
        char *dst;
    } keys[] = {{"key_gemini", cfg.key_gemini}, {"key_claude", cfg.key_claude}, {"key_openai", cfg.key_openai}};
    for (auto &k : keys) {
        if (form_field(body, k.name, val, 256) && val[0]) {
            strlcpy(k.dst, strcmp(val, "-") == 0 ? "" : val, 256);
        }
    }
    if (form_field(body, "model", val, 64)) strlcpy(cfg.model, val, sizeof(cfg.model));
    if (form_field(body, "prompt", val, 1024)) strlcpy(cfg.prompt, val, sizeof(cfg.prompt));
    free(body), free(val);

    esp_err_t err = settings_save();
    ESP_LOGI(TAG, "settings saved (%s), rebooting", esp_err_to_name(err));
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    EXT_RAM_BSS_ATTR static char msg[sizeof(PAGE_HEAD) + 600]; // static: bigger than the httpd task needs on its stack
    snprintf(msg, sizeof(msg),
             "%s<h1>Saved</h1><p>The board restarts and connects to <b>%s</b>.</p>"
             "<p>On the same Wi-Fi you can change the settings again at <b>http://%s.local</b>.</p></main></body></html>",
             PAGE_HEAD, any_wifi() ? "the saved Wi-Fi" : "(no Wi-Fi)", hostname);
    httpd_resp_sendstr(req, msg);

    static esp_timer_handle_t t;
    esp_timer_create_args_t a = {};
    a.callback = reboot_cb;
    a.name = "reboot";
    if (esp_timer_create(&a, &t) == ESP_OK) esp_timer_start_once(t, 1500000);
    return ESP_OK;
}

static esp_err_t scan_get(httpd_req_t *req)
{
    wifi_scan_config_t sc = {};
    esp_wifi_scan_start(&sc, true);
    uint16_t n = 20;
    wifi_ap_record_t recs[20];
    esp_wifi_scan_get_ap_records(&n, recs);
    char out[1400];
    int o = snprintf(out, sizeof(out), "[");
    char esc[70];
    for (int i = 0, k = 0; i < n && o < (int)sizeof(out) - 120; i++) {
        const char *s = (const char *)recs[i].ssid;
        bool dup = !s[0];
        for (int j = 0; j < i && !dup; j++) dup = !strcmp(s, (const char *)recs[j].ssid);
        if (dup) continue;
        int e = 0; // JSON-escape quotes and backslashes
        for (const char *c = s; *c && e < 66; c++) {
            if (*c == '"' || *c == '\\') esc[e++] = '\\';
            esc[e++] = *c;
        }
        esc[e] = 0;
        o += snprintf(out + o, sizeof(out) - o, "%s{\"ssid\":\"%s\",\"rssi\":%d}", k++ ? "," : "", esc, recs[i].rssi);
    }
    snprintf(out + o, sizeof(out) - o, "]");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, out);
}

static esp_err_t status_get(httpd_req_t *req)
{
    char out[400];
    const esp_app_desc_t *d = esp_app_get_description();
    snprintf(out, sizeof(out),
             "{\"app\":\"main\",\"version\":\"%s\",\"built\":\"%s %s\",\"mode\":\"%s\",\"connected\":%s,\"ip\":\"%s\","
             "\"host\":\"%s.local\",\"provider\":\"%s\"}",
             d->version, d->date, d->time, setup_mode ? "setup" : "sta", net_connected() ? "true" : "false", ip_str,
             hostname, cfg.provider);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, out);
}

void net_enter_updater()
{
    const esp_partition_t *f = esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_FACTORY, nullptr);
    if (!f) {
        ESP_LOGE(TAG, "no updater partition");
        return;
    }
    nvs_handle_t h; // tells the updater to wait for an upload instead of starting this app again
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u8(h, "ota_req", 1);
        nvs_commit(h);
        nvs_close(h);
    }
    esp_err_t err = esp_ota_set_boot_partition(f);
    ESP_LOGW(TAG, "rebooting into the updater (%s)", esp_err_to_name(err));
    eye_show_text("Update mode\nOne moment", "._.");
    static esp_timer_handle_t t;
    esp_timer_create_args_t a = {};
    a.callback = reboot_cb;
    a.name = "to_updater";
    if (esp_timer_create(&a, &t) == ESP_OK) esp_timer_start_once(t, 800000);
}

static esp_err_t updater_post(httpd_req_t *req)
{
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"ok\":true,\"next\":\"updater\"}");
    net_enter_updater();
    return ESP_OK;
}

// Captive portal: any other URL (phone connectivity checks included) goes to the settings page.
static esp_err_t redirect_get(httpd_req_t *req)
{
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", setup_mode ? "http://" AP_IP "/" : "/");
    return httpd_resp_send(req, nullptr, 0);
}

static void http_start()
{
    httpd_handle_t srv = nullptr;
    httpd_config_t c = HTTPD_DEFAULT_CONFIG();
    c.max_uri_handlers = 12;
    c.stack_size = 8192;
    c.core_id = 1;
    c.lru_purge_enable = true;
    c.uri_match_fn = httpd_uri_match_wildcard;
    if (httpd_start(&srv, &c) != ESP_OK) {
        ESP_LOGE(TAG, "http server failed");
        return;
    }
    httpd_uri_t routes[] = {
        {"/", HTTP_GET, page_get, nullptr},
        {"/save", HTTP_POST, save_post, nullptr},
        {"/scan", HTTP_GET, scan_get, nullptr},
        {"/status", HTTP_GET, status_get, nullptr},
        {"/updater", HTTP_POST, updater_post, nullptr},
        {"/log", HTTP_GET, log_get, nullptr},
        {"/cmd", HTTP_POST, cmd_post, nullptr},
        {"/*", HTTP_GET, redirect_get, nullptr}, // must stay last
    };
    for (auto &r : routes) httpd_register_uri_handler(srv, &r);
}

// ---------------- start ----------------
esp_err_t net_start()
{
    log_mtx = xSemaphoreCreateMutex();
    log_ring = (char *)heap_caps_malloc(LOG_RING, MALLOC_CAP_SPIRAM);
    log_prev = esp_log_set_vprintf(log_hook);
    uint32_t rtc_flag = setup_boot_flag; // diagnostics only (2026-11-21: every boot came up as a setup boot)
    setup_boot_flag = 0;
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        err = nvs_flash_init();
    }
    if (err != ESP_OK) return err;
    {   // the "next boot is a setup boot" request lives in NVS (one-shot): the RTC flag read back as set on every boot
        nvs_handle_t h;
        uint8_t req = 0;
        if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
            nvs_get_u8(h, "setup_req", &req);
            if (req) {
                nvs_set_u8(h, "setup_req", 0);
                nvs_commit(h);
            }
            nvs_close(h);
        }
        setup_boot = req != 0;
        ESP_LOGI(TAG, "boot: reset reason %d, setup request %d (rtc flag 0x%08x, now 0x%08x)", (int)esp_reset_reason(), req,
                 (unsigned)rtc_flag, (unsigned)setup_boot_flag);
    }
    print_last_log();
    settings_load();
    if (!any_wifi()) setup_boot = true; // nothing to connect to: this boot is a setup boot

    uint8_t mac[6];
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    snprintf(suffix, sizeof(suffix), "%02X%02X", mac[4], mac[5]);
    snprintf(hostname, sizeof(hostname), "tahnnybot-%02x%02x", mac[4], mac[5]);

    events = xEventGroupCreate();
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    sta_netif = esp_netif_create_default_wifi_sta();
    esp_netif_create_default_wifi_ap();
    wifi_init_config_t wc = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&wc));
    esp_wifi_set_storage(WIFI_STORAGE_RAM); // credentials live in our own NVS namespace
    esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_wifi, nullptr);
    esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_wifi, nullptr);

    esp_wifi_set_mode(WIFI_MODE_STA);
    ESP_ERROR_CHECK(esp_wifi_start());
    esp_wifi_set_ps(WIFI_PS_NONE); // USB powered: modem sleep made the first requests from a laptop time out
    if (any_wifi()) {
        pick_slot();
        esp_wifi_connect();
    }

    if (mdns_init() == ESP_OK) {
        mdns_hostname_set(hostname);
        mdns_instance_name_set("TahnnyBot");
        mdns_service_add(nullptr, "_http", "_tcp", 80, nullptr, 0);
        mdns_service_add(hostname, "_tahnny", "_tcp", 80, nullptr, 0); // tools/ota.py finds boards by this
    }
    http_start();

    if (setup_boot) {
        ESP_LOGI(TAG, "%s", any_wifi() ? "setup boot" : "no Wi-Fi saved");
        start_setup_ap();
    } else {
        ESP_LOGI(TAG, "connecting to \"%s\"...", slot_ssid(cur_slot));
        // fall back to setup mode if we don't get an IP in time (wrong password, out of range...)
        xTaskCreatePinnedToCore(
            [](void *) {
                if (!(xEventGroupWaitBits(events, GOT_IP, false, true, pdMS_TO_TICKS(CONNECT_WAIT_MS)) & GOT_IP)) {
                    ESP_LOGW(TAG, "no IP after %d s", CONNECT_WAIT_MS / 1000);
                    net_enter_setup();
                }
                vTaskDelete(nullptr); // short-lived: plain internal stack is fine
            },
            "net_wait", 3072, nullptr, 2, nullptr, 1);
    }
    return ESP_OK;
}

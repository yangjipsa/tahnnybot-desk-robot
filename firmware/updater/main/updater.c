// TahnnyBot updater (factory partition, 2026-11-08).
// The main app (xiao_face, 5.5 MB) is too big for two OTA slots in 8 MB flash, so this small app receives it
// over Wi-Fi into ota_0 and boots it. tools/ota.py drives it; http://tahnnybot-xxxx.local/ has an upload form too.
//
// When it runs:
//   - the main app asked for it (POST /updater or "@UPDATER": NVS deskbot/ota_req = 1)  -> waits up to 10 min
//   - the head button was held 5 s at power-on (bootloader factory reset)              -> waits up to 10 min
//   - a new main image reset before marking itself valid (rollback), or ota_0 is empty  -> waits up to 10 min
//   - otherwise (first boot after a USB flash)                                         -> 30 s, then the main app
// After the wait it starts the main app if ota_0 holds a valid image (a rolled-back one gets another try).
// Wi-Fi: the main app's saved networks (NVS "deskbot": ssid/pass, ssid2/pass2, ssid3/pass3), same mDNS name.
#include <string.h>

#include "bootloader_common.h"
#include "esp_app_desc.h"
#include "esp_event.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "mdns.h"
#include "nvs.h"
#include "nvs_flash.h"

static const char *TAG = "updater";

#define NVS_NS        "deskbot"
#define MAIN_PROJECT  "xiao_face"
#define SHORT_WAIT_US (30 * 1000000LL)
#define LONG_WAIT_US  (10 * 60 * 1000000LL)

static char ssid[3][33], pass[3][65];
static int cur = 0;
static char hostname[20], ip_str[16] = "-";
static const esp_partition_t *ota0;
static esp_timer_handle_t wait_timer;
static volatile bool uploading = false;
static char why[96] = "";

// ---------------- main app slot ----------------
static bool main_valid(esp_app_desc_t *d)
{
    esp_app_desc_t tmp;
    if (!d) d = &tmp;
    return ota0 && esp_ota_get_partition_description(ota0, d) == ESP_OK && !strcmp(d->project_name, MAIN_PROJECT);
}

static void start_main(void *arg)
{
    if (uploading) return;
    if (!main_valid(NULL)) {
        ESP_LOGW(TAG, "no valid main app in ota_0 - staying in the updater");
        return;
    }
    esp_err_t err = esp_ota_set_boot_partition(ota0);
    ESP_LOGI(TAG, "starting the main app (%s)", esp_err_to_name(err));
    vTaskDelay(pdMS_TO_TICKS(200));
    esp_restart();
}

// ---------------- Wi-Fi ----------------
static void use_slot(int i)
{
    cur = i;
    wifi_config_t c = {0};
    strlcpy((char *)c.sta.ssid, ssid[i], sizeof(c.sta.ssid));
    strlcpy((char *)c.sta.password, pass[i], sizeof(c.sta.password));
    esp_wifi_set_config(WIFI_IF_STA, &c);
}

static void next_slot(void)
{
    for (int k = 1; k <= 3; k++) {
        int i = (cur + k) % 3;
        if (ssid[i][0]) {
            if (i != cur) use_slot(i);
            return;
        }
    }
}

static void on_event(void *a, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        strcpy(ip_str, "-");
        vTaskDelay(pdMS_TO_TICKS(1000));
        next_slot();
        esp_wifi_connect();
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *e = (ip_event_got_ip_t *)data;
        snprintf(ip_str, sizeof(ip_str), IPSTR, IP2STR(&e->ip_info.ip));
        ESP_LOGI(TAG, "Wi-Fi \"%s\" ip %s - upload at http://%s.local/ (tools/ota.py)", ssid[cur], ip_str, hostname);
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_CONNECTED) {
        esp_netif_create_ip6_linklocal(esp_netif_get_handle_from_ifkey("WIFI_STA_DEF"));
    }
}

static void wifi_start(void)
{
    esp_netif_init();
    esp_event_loop_create_default();
    esp_netif_create_default_wifi_sta();
    wifi_init_config_t wc = WIFI_INIT_CONFIG_DEFAULT();
    esp_wifi_init(&wc);
    esp_wifi_set_storage(WIFI_STORAGE_RAM);
    esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_event, NULL);
    esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_event, NULL);
    esp_wifi_set_mode(WIFI_MODE_STA);
    esp_wifi_start();
    esp_wifi_set_ps(WIFI_PS_NONE);

    // strongest saved network in view, else the first saved one
    int best = -1, best_rssi = -1000;
    wifi_scan_config_t sc = {0};
    if (esp_wifi_scan_start(&sc, true) == ESP_OK) {
        uint16_t n = 20;
        static wifi_ap_record_t recs[20];
        esp_wifi_scan_get_ap_records(&n, recs);
        for (int r = 0; r < n; r++)
            for (int i = 0; i < 3; i++)
                if (ssid[i][0] && !strcmp(ssid[i], (const char *)recs[r].ssid) && recs[r].rssi > best_rssi)
                    best = i, best_rssi = recs[r].rssi;
    }
    for (int i = 0; best < 0 && i < 3; i++)
        if (ssid[i][0]) best = i;
    if (best < 0) {
        ESP_LOGW(TAG, "no Wi-Fi saved - set it up in the main app first");
        return;
    }
    use_slot(best);
    esp_wifi_connect();

    if (mdns_init() == ESP_OK) {
        mdns_hostname_set(hostname);
        mdns_instance_name_set("TahnnyBot updater");
        mdns_txt_item_t txt[] = {{"app", "updater"}};
        mdns_service_add(hostname, "_tahnny", "_tcp", 80, txt, 1);
        mdns_service_add(NULL, "_http", "_tcp", 80, NULL, 0);
    }
}

// ---------------- HTTP ----------------
static const char PAGE[] =
    "<!doctype html><html lang=en><head><meta charset=utf-8><meta name=viewport content='width=device-width'>"
    "<title>TahnnyBot update</title><style>body{background:#000;color:#eee;font:16px system-ui;max-width:480px;"
    "margin:auto;padding:16px}button{padding:10px;width:100%%;font:inherit}</style></head><body>"
    "<h2>TahnnyBot update mode</h2><p>%s<br>Current main firmware: %s</p>"
    "<input type=file id=f accept='.bin'><p><button onclick=up()>Upload</button></p><p id=s></p>"
    "<script>async function up(){const f=document.getElementById('f').files[0],s=document.getElementById('s');"
    "if(!f)return;s.textContent='Uploading… ('+(f.size/1048576).toFixed(1)+' MB)';"
    "try{const r=await fetch('/ota',{method:'POST',body:f});s.textContent=await r.text()}"
    "catch(e){s.textContent='Failed: '+e}}</script></body></html>";

static esp_err_t page_get(httpd_req_t *req)
{
    esp_app_desc_t d;
    char ver[64] = "none";
    if (main_valid(&d)) snprintf(ver, sizeof(ver), "%s (%s)", d.version, d.date);
    static char out[sizeof(PAGE) + 160];
    snprintf(out, sizeof(out), PAGE, why, ver);
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    return httpd_resp_sendstr(req, out);
}

static esp_err_t status_get(httpd_req_t *req)
{
    esp_app_desc_t d;
    bool ok = main_valid(&d);
    char out[256];
    snprintf(out, sizeof(out), "{\"app\":\"updater\",\"reason\":\"%s\",\"main_version\":\"%s\",\"ip\":\"%s\",\"host\":\"%s.local\"}",
             why, ok ? d.version : "", ip_str, hostname);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, out);
}

static esp_err_t fail(httpd_req_t *req, esp_ota_handle_t h, const char *msg)
{
    if (h) esp_ota_abort(h);
    uploading = false;
    ESP_LOGE(TAG, "upload failed: %s", msg);
    httpd_resp_set_status(req, "400 Bad Request");
    return httpd_resp_sendstr(req, msg);
}

static esp_err_t ota_post(httpd_req_t *req)
{
    int total = req->content_len;
    if (total <= 0 || total > (int)ota0->size) return fail(req, 0, "size out of range");
    uploading = true;
    esp_timer_stop(wait_timer);
    ESP_LOGI(TAG, "receiving %d bytes into %s", total, ota0->label);
    esp_ota_handle_t h = 0;
    if (esp_ota_begin(ota0, OTA_WITH_SEQUENTIAL_WRITES, &h) != ESP_OK) return fail(req, 0, "ota begin failed");
    static char buf[4096];
    int got = 0, last_pct = -10;
    bool checked = false;
    while (got < total) {
        int r = httpd_req_recv(req, buf, sizeof(buf));
        if (r == HTTPD_SOCK_ERR_TIMEOUT) continue;
        if (r <= 0) return fail(req, h, "connection lost");
        if (!checked && got == 0) { // header 24 + segment header 8, then esp_app_desc_t
            const esp_app_desc_t *d = (const esp_app_desc_t *)(buf + 32);
            if (r < 32 + (int)sizeof(esp_app_desc_t) || (uint8_t)buf[0] != 0xE9 || d->magic_word != ESP_APP_DESC_MAGIC_WORD ||
                strcmp(d->project_name, MAIN_PROJECT) != 0)
                return fail(req, h, "not a TahnnyBot main app (xiao_face.bin)");
            ESP_LOGI(TAG, "image: %s %s (%s %s)", d->project_name, d->version, d->date, d->time);
            checked = true;
        }
        if (esp_ota_write(h, buf, r) != ESP_OK) return fail(req, h, "flash write failed");
        got += r;
        int pct = (int)(100LL * got / total);
        if (pct >= last_pct + 10) ESP_LOGI(TAG, "%d %%", last_pct = pct);
    }
    esp_err_t err = esp_ota_end(h);
    if (err != ESP_OK) {
        uploading = false;
        httpd_resp_set_status(req, "400 Bad Request");
        return httpd_resp_sendstr(req, "image check failed");
    }
    err = esp_ota_set_boot_partition(ota0);
    ESP_LOGI(TAG, "upload ok, boot main (%s)", esp_err_to_name(err));
    httpd_resp_sendstr(req, "Upload complete - restarting");
    vTaskDelay(pdMS_TO_TICKS(500));
    esp_restart();
    return ESP_OK;
}

static esp_err_t run_post(httpd_req_t *req) // leave the updater without uploading
{
    httpd_resp_sendstr(req, "starting the main app");
    vTaskDelay(pdMS_TO_TICKS(300));
    start_main(NULL);
    return ESP_OK;
}

static void http_start(void)
{
    httpd_handle_t srv = NULL;
    httpd_config_t c = HTTPD_DEFAULT_CONFIG();
    c.stack_size = 8192;
    c.recv_wait_timeout = 10;
    if (httpd_start(&srv, &c) != ESP_OK) return;
    httpd_uri_t routes[] = {
        {.uri = "/", .method = HTTP_GET, .handler = page_get},
        {.uri = "/status", .method = HTTP_GET, .handler = status_get},
        {.uri = "/ota", .method = HTTP_POST, .handler = ota_post},
        {.uri = "/run", .method = HTTP_POST, .handler = run_post},
    };
    for (int i = 0; i < 4; i++) httpd_register_uri_handler(srv, &routes[i]);
}

// ---------------- start ----------------
void app_main(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGE(TAG, "nvs needs erasing - not touching the main app's settings");
    }
    bool requested = false;
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        static const char *sk[] = {"ssid", "ssid2", "ssid3"}, *pk[] = {"pass", "pass2", "pass3"};
        for (int i = 0; i < 3; i++) {
            size_t n = sizeof(ssid[i]);
            if (nvs_get_str(h, sk[i], ssid[i], &n) != ESP_OK) ssid[i][0] = 0;
            n = sizeof(pass[i]);
            if (nvs_get_str(h, pk[i], pass[i], &n) != ESP_OK) pass[i][0] = 0;
        }
        uint8_t req = 0;
        if (nvs_get_u8(h, "ota_req", &req) == ESP_OK && req) {
            requested = true;
            nvs_erase_key(h, "ota_req");
            nvs_commit(h);
        }
        nvs_close(h);
    }

    uint8_t mac[6];
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    snprintf(hostname, sizeof(hostname), "tahnnybot-%02x%02x", mac[4], mac[5]);

    ota0 = esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_0, NULL);
    esp_ota_img_states_t st = ESP_OTA_IMG_UNDEFINED;
    bool st_ok = ota0 && esp_ota_get_state_partition(ota0, &st) == ESP_OK;
    bool rolled_back = st_ok && (st == ESP_OTA_IMG_INVALID || st == ESP_OTA_IMG_ABORTED);
    bool button = bootloader_common_get_rtc_retain_mem_factory_reset_state();
    esp_app_desc_t d;
    bool valid = main_valid(&d);

    int64_t wait = LONG_WAIT_US;
    if (requested) strcpy(why, "the main firmware asked for an update");
    else if (button) strcpy(why, "powered on with the button held (recovery)");
    else if (rolled_back) strcpy(why, "the new firmware stopped right away and was rolled back");
    else if (!valid) strcpy(why, "no main firmware");
    else strcpy(why, "first boot after a USB flash"), wait = SHORT_WAIT_US;
    ESP_LOGI(TAG, "TahnnyBot updater %s: %s; main app %s; waiting %d s for an upload", esp_app_get_description()->version,
             why, valid ? d.version : "(none)", (int)(wait / 1000000));

    wifi_start();
    http_start();
    esp_timer_create_args_t a = {.callback = start_main, .name = "wait"};
    esp_timer_create(&a, &wait_timer);
    esp_timer_start_once(wait_timer, wait);
}

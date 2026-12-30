// Wi-Fi through the on-board ESP32-C6.
//
// The network name and password live in NVS (seeded from the build the first
// time) and can be changed from the web page. New details are tried first and
// only kept if they work; otherwise the previous ones are restored. If the
// recorder cannot get onto any network for a minute it also opens its own setup
// hotspot, so it can be fixed from a phone without a USB cable.
#include "events.h"
#include "net.h"

#include <string.h>
#include "esp_check.h"
#include "esp_event.h"
#include "esp_hosted.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_random.h"
#include "esp_wifi.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "mdns.h"
#include "nvs.h"

static const char *TAG = "net";

#define HOTSPOT_AFTER_S   60      // open the setup hotspot after this long with no network
#define HOTSPOT_LINGER_S  30      // close it this long after the network is back
#define TRIAL_S           30      // how long new Wi-Fi details get to prove themselves
#define RETRY_S           15      // rejoin attempts while the hotspot is up

typedef struct {
    char ssid[33], pass[65];
} creds_t;

static creds_t s_creds, s_previous;
static char s_hotspot_pass[16];
static char s_ip[16];
static volatile bool s_has_ip, s_hold_down, s_hotspot;
static volatile unsigned s_disconnects;
static volatile net_trial_t s_trial = NET_TRIAL_NONE;
static int s_trial_left;
static volatile bool s_trial_apply;

// ---- stored settings ----------------------------------------------------------

static void load_settings(void)
{
    nvs_handle_t nvs;
    size_t len = sizeof(s_creds);
    bool have = false;
    if (nvs_open("net", NVS_READWRITE, &nvs) != ESP_OK) {
        return;
    }
    have = nvs_get_blob(nvs, "creds", &s_creds, &len) == ESP_OK && len == sizeof(s_creds);
    if (!have) {
        memset(&s_creds, 0, sizeof(s_creds));
        strlcpy(s_creds.ssid, CONFIG_SHED_WIFI_SSID, sizeof(s_creds.ssid));
        strlcpy(s_creds.pass, CONFIG_SHED_WIFI_PASSWORD, sizeof(s_creds.pass));
    }
    len = sizeof(s_hotspot_pass);
    if (nvs_get_str(nvs, "hotspot", s_hotspot_pass, &len) != ESP_OK) {
        // A random password the first time; it is shown on the web page's settings.
        static const char alphabet[] = "abcdefghjkmnpqrstuvwxyz23456789";
        for (int i = 0; i < 10; i++) {
            s_hotspot_pass[i] = alphabet[esp_random() % (sizeof(alphabet) - 1)];
        }
        s_hotspot_pass[10] = 0;
        nvs_set_str(nvs, "hotspot", s_hotspot_pass);
        nvs_commit(nvs);
    }
    nvs_close(nvs);
}

static void save_creds(void)
{
    nvs_handle_t nvs;
    if (nvs_open("net", NVS_READWRITE, &nvs) == ESP_OK) {
        nvs_set_blob(nvs, "creds", &s_creds, sizeof(s_creds));
        nvs_commit(nvs);
        nvs_close(nvs);
    }
}

// ---- joining a network ------------------------------------------------------------

static void apply_creds(void)
{
    wifi_config_t wc = { 0 };
    strlcpy((char *)wc.sta.ssid, s_creds.ssid, sizeof(wc.sta.ssid));
    strlcpy((char *)wc.sta.password, s_creds.pass, sizeof(wc.sta.password));
    // A network with several access points under one name (a mesh): look on every
    // channel and join the strongest, not the first to answer, which can be the
    // farthest one.
    wc.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    wc.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
    esp_wifi_set_config(WIFI_IF_STA, &wc);
}

static void on_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        if (s_creds.ssid[0]) {
            esp_wifi_connect();
        }
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t *d = data;
        if (s_has_ip) {
            s_disconnects++;
            event_note("Wi-Fi connection lost");
            ESP_LOGW(TAG, "wifi disconnected (reason %d)", d->reason);
        }
        s_has_ip = false;
        s_ip[0] = 0;
        // With the hotspot up, constant rejoin attempts would keep kicking phones
        // off it, so the supervisor retries at a gentler pace instead.
        if (!s_hold_down && !s_hotspot && s_creds.ssid[0]) {
            esp_wifi_connect();
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *e = data;
        snprintf(s_ip, sizeof(s_ip), IPSTR, IP2STR(&e->ip_info.ip));
        s_has_ip = true;
        int rssi = 0;
        esp_wifi_sta_get_rssi(&rssi);
        ESP_LOGI(TAG, "RESULT wifi connected: ip %s, signal %d dBm", s_ip, rssi);
        event_note("Wi-Fi connected");
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_AP_STACONNECTED) {
        ESP_LOGI(TAG, "a device joined the setup hotspot");
    }
}

// ---- setup hotspot ----------------------------------------------------------------

static void hotspot(bool on)
{
    if (on == s_hotspot) {
        return;
    }
    if (on) {
        wifi_config_t ap = { .ap = { .max_connection = 2, .authmode = WIFI_AUTH_WPA2_PSK, .channel = 1 } };
        strlcpy((char *)ap.ap.ssid, NET_HOTSPOT_NAME, sizeof(ap.ap.ssid));
        strlcpy((char *)ap.ap.password, s_hotspot_pass, sizeof(ap.ap.password));
        ap.ap.ssid_len = strlen(NET_HOTSPOT_NAME);
        if (esp_wifi_set_mode(WIFI_MODE_APSTA) != ESP_OK || esp_wifi_set_config(WIFI_IF_AP, &ap) != ESP_OK) {
            ESP_LOGE(TAG, "could not open the setup hotspot");
            esp_wifi_set_mode(WIFI_MODE_STA);
            return;
        }
        ESP_LOGW(TAG, "RESULT setup hotspot open: \"%s\", page at https://192.168.4.1", NET_HOTSPOT_NAME);
    } else {
        esp_wifi_set_mode(WIFI_MODE_STA);
        ESP_LOGI(TAG, "setup hotspot closed");
    }
    s_hotspot = on;
}

// Once a second: run the trial of new details, and open or close the hotspot.
#define WEAK_SIGNAL_DBM (-75)
#define STRONGER_BY_DB  12

// The strongest signal on offer from the network we are on, or 0 if none was seen.
static int best_signal_on_offer(void)
{
    uint16_t n = 20;
    int best = 0;
    wifi_ap_record_t *aps = calloc(n, sizeof(wifi_ap_record_t));
    if (aps && esp_wifi_scan_start(NULL, true) == ESP_OK && esp_wifi_scan_get_ap_records(&n, aps) == ESP_OK) {
        for (int i = 0; i < n; i++) {
            if (strcmp((char *)aps[i].ssid, s_creds.ssid) == 0 && (!best || aps[i].rssi > best)) {
                best = aps[i].rssi;
            }
        }
    }
    free(aps);
    return best;
}

static void supervisor_task(void *arg)
{
    int offline_s = 0, online_s = 0, retry_s = 0, weak_s = 0;
    int64_t next_look_us = 0;
    while (true) {
        vTaskDelay(pdMS_TO_TICKS(1000));

        if (s_trial == NET_TRIAL_TRYING) {
            if (s_trial_apply) {
                // Switch a moment after the request, so the web page gets its answer first.
                s_trial_apply = false;
                s_has_ip = false;
                apply_creds();
                esp_wifi_disconnect();
                esp_wifi_connect();
            } else if (s_hotspot && !s_has_ip && s_trial_left % 8 == 0) {
                esp_wifi_connect();                    // nothing else retries while the hotspot is up
            }
            if (s_has_ip) {
                save_creds();
                s_trial = NET_TRIAL_OK;
                ESP_LOGI(TAG, "RESULT new wifi details work and are saved");
            } else if (--s_trial_left <= 0) {
                s_creds = s_previous;
                apply_creds();
                esp_wifi_disconnect();
                if (s_creds.ssid[0]) {
                    esp_wifi_connect();
                }
                s_trial = NET_TRIAL_FAILED;
                ESP_LOGW(TAG, "RESULT new wifi details did not work, previous ones restored");
            }
            continue;
        }

        if (s_has_ip) {
            offline_s = 0;
            if (s_hotspot && ++online_s >= HOTSPOT_LINGER_S) {
                hotspot(false);
            }
            // Stuck on a weak access point (the board does not move between them by
            // itself): after a minute of it, see whether the same network has a clearly
            // stronger one and, if so, rejoin, which picks the strongest. Looked into at
            // most every ten minutes, since looking briefly interrupts the connection.
            int now = net_rssi();
            weak_s = now && now < WEAK_SIGNAL_DBM && !s_hotspot ? weak_s + 1 : 0;
            if (weak_s >= 60 && esp_timer_get_time() >= next_look_us) {
                // The ten minutes run from the last look whatever the signal does in
                // between: one better reading must not bring the next look forward.
                weak_s = 0;
                next_look_us = esp_timer_get_time() + 600 * 1000000LL;
                int best = best_signal_on_offer();
                if (best && best >= now + STRONGER_BY_DB) {
                    ESP_LOGW(TAG, "RESULT signal %d dBm, but %d dBm is on offer: moving to the stronger access point", now, best);
                    event_notef("Wi-Fi signal weak (%d dBm): moving to a stronger access point (%d dBm)", now, best);
                    esp_wifi_disconnect();                 // the disconnect handler rejoins
                }
            }
        } else {
            online_s = 0;
            if (!s_creds.ssid[0] || ++offline_s >= HOTSPOT_AFTER_S) {
                hotspot(true);
            }
            // s_hold_down is a deliberate outage (a test): count it as offline but don't rejoin yet.
            if (s_hotspot && !s_hold_down && s_creds.ssid[0] && ++retry_s >= RETRY_S) {
                retry_s = 0;
                esp_wifi_connect();
            }
        }
    }
}

// ---- public -----------------------------------------------------------------------

esp_err_t net_init(void)
{
    ESP_RETURN_ON_ERROR(esp_netif_init(), TAG, "netif");
    ESP_RETURN_ON_ERROR(esp_event_loop_create_default(), TAG, "event loop");
    esp_netif_create_default_wifi_sta();
    esp_netif_create_default_wifi_ap();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_RETURN_ON_ERROR(esp_wifi_init(&cfg), TAG, "wifi init (is the C6 firmware running?)");

    esp_hosted_coprocessor_fwver_t v = { 0 };
    if (esp_hosted_get_coprocessor_fwversion(&v) == ESP_OK) {
        ESP_LOGI(TAG, "C6 firmware: ESP-Hosted %u.%u.%u", (unsigned)v.major1, (unsigned)v.minor1, (unsigned)v.patch1);
    }
    return ESP_OK;
}

esp_err_t net_start(void)
{
    load_settings();
    esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_event, NULL);
    esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_event, NULL);

    ESP_RETURN_ON_ERROR(esp_wifi_set_storage(WIFI_STORAGE_RAM), TAG, "storage");
    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_STA), TAG, "sta mode");
    apply_creds();
    ESP_RETURN_ON_ERROR(esp_wifi_start(), TAG, "wifi start");
    // The recorder is mains powered, so the radio has no reason to doze between
    // packets. Dozing made the page slow to answer and downloads slower.
    wifi_ps_type_t ps_before = WIFI_PS_NONE;
    esp_wifi_get_ps(&ps_before);
    esp_err_t ps = esp_wifi_set_ps(WIFI_PS_NONE);
    ESP_LOGI(TAG, "RESULT wifi power saving was mode %d, switched off: %s", (int)ps_before, esp_err_to_name(ps));
    if (!s_creds.ssid[0]) {
        ESP_LOGW(TAG, "no wifi network configured yet");
    }

    // Reachable as http://sound.local on the home network.
    if (mdns_init() == ESP_OK) {
        mdns_hostname_set(NET_HOSTNAME);
        mdns_instance_name_set("Shed sound recorder");
        mdns_service_add(NULL, "_http", "_tcp", 80, NULL, 0);
        mdns_service_add(NULL, "_https", "_tcp", 443, NULL, 0);
    }
    xTaskCreate(supervisor_task, "net_super", 4096, NULL, 4, NULL);
    return ESP_OK;
}

bool net_has_ip(void) { return s_has_ip; }
unsigned net_disconnect_count(void) { return s_disconnects; }
const char *net_ip(void) { return s_ip; }
const char *net_ssid(void) { return s_creds.ssid; }
bool net_hotspot_open(void) { return s_hotspot; }
const char *net_hotspot_password(void) { return s_hotspot_pass; }
net_trial_t net_trial(void) { return s_trial; }

int net_rssi(void)
{
    int rssi = 0;
    if (!s_has_ip || esp_wifi_sta_get_rssi(&rssi) != ESP_OK) {
        return 0;
    }
    return rssi;
}

esp_err_t net_set_wifi(const char *ssid, const char *pass)
{
    if (!ssid[0] || strlen(ssid) > 32 || strlen(pass) > 64 || (pass[0] && strlen(pass) < 8)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_trial == NET_TRIAL_TRYING) {
        return ESP_ERR_INVALID_STATE;
    }
    s_previous = s_creds;
    memset(&s_creds, 0, sizeof(s_creds));
    strlcpy(s_creds.ssid, ssid, sizeof(s_creds.ssid));
    strlcpy(s_creds.pass, pass, sizeof(s_creds.pass));
    s_trial_left = TRIAL_S;
    s_trial_apply = true;
    s_trial = NET_TRIAL_TRYING;
    ESP_LOGW(TAG, "trying new wifi details");
    return ESP_OK;
}

esp_err_t net_set_hotspot_password(const char *pass)
{
    if (strlen(pass) < 8 || strlen(pass) >= sizeof(s_hotspot_pass)) {
        return ESP_ERR_INVALID_ARG;
    }
    strlcpy(s_hotspot_pass, pass, sizeof(s_hotspot_pass));
    nvs_handle_t nvs;
    if (nvs_open("net", NVS_READWRITE, &nvs) == ESP_OK) {
        nvs_set_str(nvs, "hotspot", s_hotspot_pass);
        nvs_commit(nvs);
        nvs_close(nvs);
    }
    return ESP_OK;
}

int net_scan(net_ap_t *out, int max)
{
    uint16_t n = 20;
    wifi_ap_record_t *aps = calloc(n, sizeof(wifi_ap_record_t));
    int count = 0;
    if (aps && esp_wifi_scan_start(NULL, true) == ESP_OK && esp_wifi_scan_get_ap_records(&n, aps) == ESP_OK) {
        for (int i = 0; i < n && count < max; i++) {
            bool seen = !aps[i].ssid[0];
            for (int j = 0; j < count && !seen; j++) {
                seen = strcmp(out[j].ssid, (char *)aps[i].ssid) == 0;
            }
            if (!seen) {                               // results come strongest first
                strlcpy(out[count].ssid, (char *)aps[i].ssid, sizeof(out[count].ssid));
                out[count++].rssi = aps[i].rssi;
            }
        }
    }
    free(aps);
    return count;
}

void net_drop_for(int hold_ms)
{
    ESP_LOGW(TAG, "dropping Wi-Fi on purpose for %d ms", hold_ms);
    s_hold_down = true;
    esp_wifi_disconnect();
    vTaskDelay(pdMS_TO_TICKS(hold_ms));
    s_hold_down = false;
    esp_wifi_connect();
}

#pragma once
#include <stdbool.h>
#include "esp_err.h"

#define NET_HOSTNAME      "sound"                  // the recorder answers at http://sound.local
#define NET_HOTSPOT_NAME  "Sound Recorder Setup"   // fallback hotspot, page at http://192.168.4.1

typedef enum { NET_TRIAL_NONE, NET_TRIAL_TRYING, NET_TRIAL_OK, NET_TRIAL_FAILED } net_trial_t;

typedef struct {
    char ssid[33];
    int rssi;
} net_ap_t;

// Bring up the Wi-Fi co-processor link.
esp_err_t net_init(void);
// Join the stored network and keep rejoining; opens the setup hotspot if that fails for a minute.
esp_err_t net_start(void);

bool net_has_ip(void);
const char *net_ip(void);                  // "" when not connected
const char *net_ssid(void);                // the network the recorder is set to use
// Signal strength of the current Wi-Fi link in dBm (about -50 strong, -80 weak); 0 if not connected.
int net_rssi(void);
unsigned net_disconnect_count(void);

// Try new network details. They are kept only if the recorder gets online with
// them within 30 seconds; otherwise the previous details come back. Watch net_trial().
esp_err_t net_set_wifi(const char *ssid, const char *pass);
net_trial_t net_trial(void);

bool net_hotspot_open(void);
const char *net_hotspot_password(void);
esp_err_t net_set_hotspot_password(const char *pass);   // 8 to 15 characters

// Nearby networks, strongest first, duplicates removed. Returns how many were written.
int net_scan(net_ap_t *out, int max);
// Deliberately drop the link for hold_ms, then rejoin (used by the card stress test).
void net_drop_for(int hold_ms);

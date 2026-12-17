#include "events.h"
#include "clock.h"

#include <stdlib.h>
#include <time.h>
#include "esp_log.h"
#include "esp_netif_sntp.h"

static const char *TAG = "clock";
static volatile bool s_synced;

static void on_sync(struct timeval *tv)
{
    if (!s_synced) {
        event_note("clock set from the network");            // only the first time; it re-checks hourly
    }
    s_synced = true;
    struct tm tm;
    char buf[40];
    localtime_r(&tv->tv_sec, &tm);
    strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S %z", &tm);
    ESP_LOGI(TAG, "RESULT time synced: %s", buf);
}

void clock_set_timezone(void)
{
    setenv("TZ", "ACST-9:30ACDT,M10.1.0,M4.1.0/3", 1);
    tzset();
}

void clock_start(void)
{
    esp_sntp_config_t cfg = ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
    cfg.sync_cb = on_sync;
    esp_netif_sntp_init(&cfg);
}

bool clock_is_synced(void)
{
    // The chip keeps its clock running through a restart (not through a power cut),
    // so a plausible time counts as known even before NTP answers again.
    return s_synced || time(NULL) > 1767225600;   // 2026-01-01
}

#include "events.h"
#include "clock.h"

#include <stdlib.h>
#include <sys/time.h>
#include <time.h>
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_rtc_time.h"
#include "esp_netif_sntp.h"

static const char *TAG = "clock";
static volatile bool s_synced;

// The chip carries its clock through a restart (not a power cut) on a slow internal
// timer that is only roughly right: about 0.4% fast, which after 40 hours of running
// was 9.7 minutes, and the first recording after that restart was named accordingly.
// So the time is noted here every few seconds, in memory that survives a restart,
// together with that timer's reading. After a restart the time is the last note plus
// what the timer has counted since: the timer's error then applies to a few seconds,
// not to the whole time the board has been running.
#define CARRY_MAGIC 0x434c4b31
static RTC_NOINIT_ATTR struct {
    uint32_t magic;
    int64_t wall_us;             // time of day when noted, in microseconds since 1970
    uint64_t rtc_us;             // the slow timer's reading at that moment
    uint32_t check;
} s_carry;
static bool s_trusted;           // the time is known well enough to note

static uint32_t carry_check(void)
{
    return (uint32_t)(s_carry.wall_us ^ (s_carry.wall_us >> 32) ^ s_carry.rtc_us ^ (s_carry.rtc_us >> 32) ^ 0x5a5a1234);
}

void clock_checkpoint(void)
{
    if (!s_trusted) {
        return;
    }
    struct timeval tv;
    gettimeofday(&tv, NULL);
    s_carry.magic = 0;                                       // never half-written if a reset lands here
    s_carry.wall_us = (int64_t)tv.tv_sec * 1000000 + tv.tv_usec;
    s_carry.rtc_us = esp_rtc_get_time_us();
    s_carry.check = carry_check();
    s_carry.magic = CARRY_MAGIC;
}

static void carry_restore(void)
{
    uint64_t rtc = esp_rtc_get_time_us();
    if (s_carry.magic != CARRY_MAGIC || s_carry.check != carry_check() || rtc < s_carry.rtc_us ||
        rtc - s_carry.rtc_us > 3600ULL * 1000000 || s_carry.wall_us < 1767225600LL * 1000000) {
        s_carry.magic = 0;                                   // a power cut, or nothing usable: wait for the network
        return;
    }
    int64_t now_us = s_carry.wall_us + (int64_t)(rtc - s_carry.rtc_us);
    struct timeval was, tv = { .tv_sec = now_us / 1000000, .tv_usec = now_us % 1000000 };
    gettimeofday(&was, NULL);
    settimeofday(&tv, NULL);
    s_trusted = true;
    ESP_LOGW(TAG, "RESULT clock carried through the restart (%.0f s since it was last noted); the chip's own figure was %+.0f s out",
             (rtc - s_carry.rtc_us) / 1e6, (double)(was.tv_sec - tv.tv_sec));
}

static void on_sync(struct timeval *tv)
{
    if (!s_synced) {
        event_note("clock set from the network");            // only the first time; it re-checks hourly
    }
    s_synced = true;
    s_trusted = true;
    clock_checkpoint();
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
    carry_restore();
}

void clock_start(void)
{
    esp_sntp_config_t cfg = ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
    cfg.sync_cb = on_sync;
    esp_netif_sntp_init(&cfg);
}

bool clock_is_synced(void)
{
    // The time is known once the network has given it, or when it was carried through
    // a restart (see above). The chip's own carried-over figure is not trusted: it can
    // be minutes out, and a recording named by it keeps the wrong name.
    return s_synced || s_trusted;
}

#include "events.h"
#include "board.h"
#include "clock.h"

#include <fcntl.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#define LOG_FILE    SD_MOUNT_POINT "/events.log"
#define LOG_OLD     SD_MOUNT_POINT "/events.old"
#define LOG_MAX     (64 * 1024)          // then the file becomes events.old and a new one starts
#define RING        48
#define REPEAT_US   (600 * 1000000LL)
#define NO_CLOCK_US (600 * 1000000LL)    // without a clock for this long, write it anyway, timed from start-up

typedef struct {
    int64_t us;                          // time since start-up when it happened
    bool written;
    char text[90];
} event_t;

static event_t *s_ring;
static unsigned s_count;                 // events ever noted; the newest is s_ring[(s_count - 1) % RING]
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;   // the ring itself: held for moments only
static SemaphoreHandle_t s_file_lock;    // the file and the copy below: one writer or reader at a time
typedef struct { unsigned n; event_t e; } copy_t;
static copy_t *s_copy;                   // unwritten events, copied out so the card is never touched under s_lock

// Its own task, so that a card that has stopped answering can hold up nothing else:
// above all not the health task, whose watchdog exists for exactly that case.
static void events_task(void *arg)
{
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(5000));
        events_flush();
    }
}

void events_start(void)
{
    s_file_lock = xSemaphoreCreateMutex();
    s_copy = heap_caps_calloc(RING, sizeof(copy_t), MALLOC_CAP_SPIRAM);
    event_t *ring = heap_caps_calloc(RING, sizeof(event_t), MALLOC_CAP_SPIRAM);
    if (!s_file_lock || !s_copy || !ring) {
        return;                                            // no history; everything else carries on
    }
    s_ring = ring;
    xTaskCreatePinnedToCoreWithCaps(events_task, "events", 6144, NULL, 2, NULL, 0, MALLOC_CAP_SPIRAM);
}

// Copy out the events not yet on the card. With due_only, leaves out those still
// waiting for the clock. Call with s_file_lock held.
static int copy_unwritten(bool due_only)
{
    int64_t now = esp_timer_get_time();
    bool synced = clock_is_synced();
    int n = 0;
    portENTER_CRITICAL(&s_lock);
    for (unsigned i = s_count > RING ? s_count - RING : 0; i < s_count; i++) {
        const event_t *e = &s_ring[i % RING];
        if (!e->written && !(due_only && !synced && now - e->us < NO_CLOCK_US)) {
            s_copy[n].n = i;
            s_copy[n++].e = *e;
        }
    }
    portEXIT_CRITICAL(&s_lock);
    return n;
}

void event_note(const char *text)
{
    if (!s_ring) {
        return;
    }
    int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&s_lock);
    event_t *last = s_count ? &s_ring[(s_count - 1) % RING] : NULL;
    if (!last || strncmp(last->text, text, sizeof(last->text) - 1) != 0 || now - last->us > REPEAT_US) {
        event_t *e = &s_ring[s_count % RING];
        e->us = now;
        e->written = false;
        strlcpy(e->text, text, sizeof(e->text));
        s_count++;
    }
    portEXIT_CRITICAL(&s_lock);
}

void event_notef(const char *fmt, ...)
{
    char text[90];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text, sizeof(text), fmt, ap);
    va_end(ap);
    event_note(text);
}

// "2026-12-17 12:27:30", or how long after start-up if the clock was never set.
static void stamp(const event_t *e, char *out, size_t len)
{
    if (clock_is_synced()) {
        time_t when = time(NULL) - (time_t)((esp_timer_get_time() - e->us) / 1000000);
        struct tm tm;
        localtime_r(&when, &tm);
        strftime(out, len, "%Y-%m-%d %H:%M:%S", &tm);
    } else {
        int s = (int)(e->us / 1000000);
        snprintf(out, len, "no clock, %d:%02d:%02d after start", s / 3600, s / 60 % 60, s % 60);
    }
}

void events_flush(void)
{
    // A flush already under way will do; so will the next one if the card is slow.
    if (!s_ring || xSemaphoreTake(s_file_lock, pdMS_TO_TICKS(2000)) != pdTRUE) {
        return;
    }
    int n = copy_unwritten(true);
    if (n) {
        struct stat st;
        if (stat(LOG_FILE, &st) == 0 && st.st_size > LOG_MAX) {
            unlink(LOG_OLD);
            rename(LOG_FILE, LOG_OLD);
        }
        int fd = open(LOG_FILE, O_WRONLY | O_APPEND | O_CREAT, 0664);
        bool ok = fd >= 0;                                 // no card, or it is failing: they wait for next time
        for (int k = 0; ok && k < n; k++) {
            char line[140], when[44];
            stamp(&s_copy[k].e, when, sizeof(when));
            int len = snprintf(line, sizeof(line), "%s\t%s\n", when, s_copy[k].e.text);
            ok = write(fd, line, len) == len;
        }
        if (fd >= 0) {
            ok = fsync(fd) == 0 && ok;
            ok = close(fd) == 0 && ok;
        }
        if (ok) {
            // Only now are they counted as written, and only if the ring has not moved on.
            portENTER_CRITICAL(&s_lock);
            for (int k = 0; k < n; k++) {
                event_t *e = &s_ring[s_copy[k].n % RING];
                if (s_count - s_copy[k].n <= RING && e->us == s_copy[k].e.us) {
                    e->written = true;
                }
            }
            portEXIT_CRITICAL(&s_lock);
        }
    }
    xSemaphoreGive(s_file_lock);
}

size_t events_recent(char *out, size_t len)
{
    size_t n = 0;
    out[0] = 0;
    if (!s_ring || xSemaphoreTake(s_file_lock, pdMS_TO_TICKS(5000)) != pdTRUE) {
        return 0;
    }
    // The end of the file, from the first whole line.
    int fd = open(LOG_FILE, O_RDONLY);
    if (fd >= 0) {
        struct stat st;
        size_t want = len > 1200 ? len - 1200 : 0;         // leave room for what has not been written yet
        if (fstat(fd, &st) == 0 && want) {
            off_t from = st.st_size > (off_t)want ? st.st_size - want : 0;
            lseek(fd, from, SEEK_SET);
            ssize_t got = read(fd, out, want);
            n = got > 0 ? got : 0;
            out[n] = 0;
            if (from > 0) {
                char *nl = strchr(out, '\n');
                n = nl ? strlen(nl + 1) : 0;
                memmove(out, nl ? nl + 1 : out, n + 1);
            }
        }
        close(fd);
    }
    int waiting = copy_unwritten(false);
    for (int k = 0; k < waiting && n + 140 <= len; k++) {
        char when[44];
        stamp(&s_copy[k].e, when, sizeof(when));
        n += snprintf(out + n, len - n, "%s\t%s\n", when, s_copy[k].e.text);
    }
    xSemaphoreGive(s_file_lock);
    return n;
}

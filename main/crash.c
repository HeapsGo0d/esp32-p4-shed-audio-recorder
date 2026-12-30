// What the last crash was. When the software crashes, the chip writes a record of it to
// its own flash (the "coredump" partition) before restarting. At the next start-up this
// reads that record, puts one line in the event history, appends the detail to
// /sdcard/crash.log, and clears the record so the next crash has room.
#include "crash.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

#include "esp_core_dump.h"
#include "esp_heap_caps.h"
#include "esp_log.h"

#include "events.h"
#include "ota.h"
#include "board.h"

static const char *TAG = "crash";
#define CRASH_LOG SD_MOUNT_POINT "/crash.log"

// The chip's cause number in words, for the common ones.
static const char *cause_words(uint32_t mcause)
{
    switch (mcause) {
    case 1:  return "tried to run code at a bad address";
    case 2:  return "illegal instruction";
    case 5:  return "read from a bad address";
    case 7:  return "wrote to a bad address";
    case 27: return "stack overflow";
    default: return NULL;
    }
}

// Call from the main task (its stack is in internal memory, which reading flash needs).
void crash_report(void)
{
    if (esp_core_dump_image_check() != ESP_OK) {
        return;                                               // no record: the last start was not after a crash
    }
    esp_core_dump_summary_t *s = heap_caps_calloc(1, sizeof(*s), MALLOC_CAP_SPIRAM);
    char *reason = heap_caps_calloc(1, 200, MALLOC_CAP_SPIRAM);
    if (!s || !reason) {
        free(s);
        free(reason);
        return;                                               // left in place for the next start-up
    }
    bool have = esp_core_dump_get_summary(s) == ESP_OK;
    if (esp_core_dump_get_panic_reason(reason, 200) != ESP_OK) {
        reason[0] = 0;
    }
    if (!have) {
        event_note("the software crashed; its record could not be read");
    } else {
        // The reason, when the chip gives one in words (a stack overflow names its task
        // there), otherwise the task and the address it was running at.
        ESP_LOGE(TAG, "RESULT last crash: task %s, pc 0x%08x, ra 0x%08x, cause %u, reason '%s'", s->exc_task,
                 (unsigned)s->exc_pc, (unsigned)s->ex_info.ra, (unsigned)s->ex_info.mcause, reason);
        char cause[24];
        snprintf(cause, sizeof(cause), "cause %u", (unsigned)s->ex_info.mcause);
        const char *why = reason[0] ? reason : cause_words(s->ex_info.mcause) ? cause_words(s->ex_info.mcause) : cause;
        // Both addresses: the first is often inside a library routine, the second is who called it.
        event_notef("crash in task %.15s at 0x%08x (from 0x%08x): %.34s", s->exc_task, (unsigned)s->exc_pc,
                    (unsigned)s->ex_info.ra, why);
        FILE *f = fopen(CRASH_LOG, "a");
        if (f) {
            char when[32] = "time unknown";
            time_t now = time(NULL);
            struct tm tm;
            if (now > 1767225600 && localtime_r(&now, &tm)) {  // 2026-01-01
                strftime(when, sizeof(when), "%Y-%m-%d %H:%M:%S", &tm);
            }
            // The time is when it was read, a few seconds after the crash itself.
            fprintf(f, "crash read %s, running build %s\n", when, ota_build());
            fprintf(f, "  firmware that crashed (ELF SHA-256): %.64s\n", (const char *)s->app_elf_sha256);
            fprintf(f, "  reason: %s\n  task: %s\n", why, s->exc_task);
            fprintf(f, "  pc 0x%08x  ra 0x%08x  sp 0x%08x\n", (unsigned)s->exc_pc, (unsigned)s->ex_info.ra, (unsigned)s->ex_info.sp);
            fprintf(f, "  mcause 0x%08x  mtval 0x%08x  mstatus 0x%08x\n", (unsigned)s->ex_info.mcause,
                    (unsigned)s->ex_info.mtval, (unsigned)s->ex_info.mstatus);
            fprintf(f, "  a0-a7:");
            for (int i = 0; i < 8; i++) {
                fprintf(f, " 0x%08x", (unsigned)s->ex_info.exc_a[i]);
            }
            // The top of the crashing task's stack: return addresses in it show the calls
            // that led here (look them up with addr2line against that firmware's .elf).
            fprintf(f, "\n  stack (%u bytes from sp):", (unsigned)s->exc_bt_info.dump_size);
            for (uint32_t i = 0; i + 4 <= s->exc_bt_info.dump_size && i < sizeof(s->exc_bt_info.stackdump); i += 4) {
                uint32_t w;
                memcpy(&w, s->exc_bt_info.stackdump + i, 4);
                fprintf(f, "%s%08x", i % 32 ? " " : "\n   ", (unsigned)w);
            }
            bool ok = fprintf(f, "\n\n") > 0;
            ok = fclose(f) == 0 && ok;
            ESP_LOGI(TAG, "RESULT crash detail %s " CRASH_LOG, ok ? "appended to" : "could not be written to");
        } else {
            ESP_LOGW(TAG, "RESULT crash detail could not be written to " CRASH_LOG);
        }
    }
    free(s);
    free(reason);
    esp_core_dump_image_erase();
}

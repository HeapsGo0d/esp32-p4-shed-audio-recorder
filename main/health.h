#pragma once

// Board health figures for the web page, sampled every few seconds.
typedef struct {
    float temp_c, temp_max_c;        // chip temperature now and the highest since start; below -100 = no reading
    int cpu_pct[2];                  // how busy each processor core was over the last sample, -1 = not known yet
    unsigned free_kb, min_free_kb;   // memory free now and the least it has been since start
    unsigned internal_free_kb;       // the fast on-chip part of that
    unsigned internal_min_kb;        // the least on-chip memory there has been since start
    unsigned internal_block_kb;      // the largest single piece of on-chip memory free now
    unsigned alloc_fails;            // memory requests refused since start
} health_t;

void health_start(void);
// If the last restart was the recording watchdog's doing, a sentence saying so; otherwise NULL.
const char *health_restart_note(void);
void health_test_set_attempts(unsigned n);   // test builds only
void health_get(health_t *out);

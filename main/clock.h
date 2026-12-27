#pragma once
#include <stdbool.h>

// Adelaide local time via NTP. The board has no battery clock, so time is
// unknown from power-up until the first sync.
void clock_set_timezone(void);   // call once at boot, before any file is named
void clock_checkpoint(void);     // note the time so it survives a restart; call every few seconds
void clock_start(void);          // start NTP; needs the network stack up
bool clock_is_synced(void);

#pragma once
#include <stdbool.h>

// Call once at start-up. If this firmware was just installed it is on trial: it is kept
// only if recording works, otherwise the previous firmware returns.
void ota_confirm_when_healthy(bool card_mounted);

#pragma once
// Update the on-board C6 to the embedded ESP-Hosted firmware if its version differs.
// Restarts the P4 after a successful update. No-op when CONFIG_SHED_C6_UPDATE is off.
void c6_update_if_needed(void);

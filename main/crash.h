#pragma once

// If the last restart followed a software crash, note what crashed in the event history
// and append the detail to /sdcard/crash.log. Call once at start-up, from the main task,
// after the card is mounted.
void crash_report(void);

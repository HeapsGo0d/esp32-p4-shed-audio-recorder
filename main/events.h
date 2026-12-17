#pragma once
#include <stddef.h>

// A short history of things worth knowing after the fact: restarts and why, Wi-Fi
// drops, card faults, lost audio, settings changes. Kept in /sdcard/events.log (about
// the last thousand) so it survives restarts; shown on the page under Recent events.
void events_start(void);
// Safe from any task, cheap, never touches the card. The same text again within ten
// minutes is ignored, so a fault that repeats does not flood the history.
void event_note(const char *text);
void event_notef(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
// Write what is waiting to the card. Done every few seconds by the history's own task,
// and called directly before a restart asked for from the page or by an update. Gives
// up rather than wait long for the card.
void events_flush(void);
// The most recent events as lines of "when<TAB>what", oldest first. Returns the length.
size_t events_recent(char *out, size_t len);

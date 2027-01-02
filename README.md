# ESP32-P4 shed audio recorder

A standalone recorder for a shed: it records continuously to a microSD card and serves a password-protected web page on the local network for listening, downloading and settings. No cloud, no app.

**Status (16 December 2026):** work in progress. Recording, the web page, live listening and firmware updates over Wi-Fi all work on the bench, with the two external microphones recording in stereo. It has passed an overnight soak and a real power-cut test. The speech-enhancement experiments are still to come.

## Hardware

- **Board:** DFRobot FireBeetle 2 ESP32-P4 (DFR1237). ESP32-P4 rev 1.3, 16 MB flash, 32 MB PSRAM, with an on-board ESP32-C6 for Wi-Fi (2.4 GHz only).
- **Storage:** microSD, formatted FAT32 (exFAT is not supported). A 128 GB card holds about a week of 48 kHz 16-bit stereo WAV.
- **Microphones:** two Adafruit ICS-43434 I2S breakouts, 50 mm apart, on GPIO20 (BCLK), GPIO21 (WS) and GPIO22 (DIN). SEL is tied to GND on the left mic and 3V on the right. The on-board MSM261DGT003 mic can be selected instead from the web page.

## What it does

- **Records** 48 kHz stereo WAV in 15-minute files, named by local date and time, in one folder per day. Recording starts about two seconds after power-on and does not depend on Wi-Fi.
- **Survives power loss:** an interrupted file is repaired on the next start, normally losing about the last five seconds.
- **Survives a misbehaving card:** failed writes are retried, the file is closed at the last good sample, and the page shows a card warning. Old recordings are never deleted on an unreliable free-space reading.
- **Manages space:** deletes the oldest unprotected recordings when the card fills.
- **Web page** at `https://sound.local`: status, play or download any recording (seeking works, including on iPhone), jump to a time of day, download a clip between two times, protect or delete files one at a time or in bulk, and listen live.
- **Loudness timeline:** a strip for each day showing when it was quiet and when something happened; tap it to play from that time.
- **Pause and marks:** pause for a set time or until resumed (survives a restart), and mark a moment with a note, which protects that recording.
- **Recording hours:** optionally record only between two times each day.
- **Sound level meters:** one per microphone, with a warning if one mic goes silent or much quieter than the other.
- **Controller settings:** choose the microphones and their gain, change Wi-Fi network, restart, and update firmware from the browser. A new firmware is kept only if it starts recording; otherwise the previous one returns.
- **Setup hotspot:** if the recorder can't reach Wi-Fi for a minute it opens "Sound Recorder Setup" (page at `https://192.168.4.1`) so the Wi-Fi details can be fixed from a phone.

## Building

Needs ESP-IDF v5.5 (developed on v5.5.6).

1. Create `wifi.local` in the project folder with two lines. It is ignored by git and only used the first time a blank board starts; after that the details live on the board.
   ```
   SSID=your network
   PASSWORD=your password
   ```
2. Build: `tools/build.sh`
   - `tools/build.sh testauth` adds developer endpoints and a fixed test login from a local, uncommitted `sdkconfig.testauth`. Never leave that build on a recorder in use.
   - **Do not use `tools/build.sh test` on a card with recordings you want:** it keeps only the five newest files and deletes the rest.
3. Flash over USB: `tools/flash.sh`. The scripts assume building in WSL and flashing through Windows `esptool.exe` on COM10; on other setups use `idf.py flash`.
4. Open `https://sound.local` and choose a password on the first visit.

Later updates can go over Wi-Fi: on the web page, Controller > Firmware update, and choose `build/shed_recorder.bin`.

New firmware starts on trial. It is kept once it has saved audio to the card (about 22
seconds after start-up on the board), and if it is not recording the previous firmware
returns by itself. Tested on the board on 2 January 2027 by sending files to
`/api/update` as the page does:

| Sent | What happened | Recording missed |
|---|---|---|
| Good firmware (three times) | Restarted into it, on trial 20 to 24 s, then "new firmware is recording: kept" | About 4 s each |
| Firmware built never to record | Restarted into it, judged at 20 s, "new firmware was not recording: going back to the previous one", restarted into the previous firmware, recording again | About 40 s |

Each upload took about 33 seconds, during which recording carried on. The page waits
for the trial to finish before it says which firmware is running, and tells two
firmwares apart by a checksum (`fw_id` in the status), since two builds can carry the
same date and time. Not tested: choosing the file and watching the messages in a
browser (the page's own part), an upload cut off part-way, and new firmware that cannot
mount the card.

The on-board ESP32-C6 must run ESP-Hosted firmware matching the host (3.1.0). `c6_firmware/` builds it, and `tools/build.sh c6update` makes a host build that installs it over the internal link.

## Speech enhancement (experiment)

Under Recordings, "Speech enhancement (experiment)" takes the audio between the From and
to times (5 seconds to 2 minutes, within one recording) and makes nine versions of it for
comparing by ear: the original, rumble removed, both microphones added, neural noise
reduction (Espressif nsnet3), a neural two-microphone beamformer with and without its
clean-up stage, and an adaptive beamformer with and without noise reduction. They are
16 kHz mono files under `/sdcard/enh/` on the card, all set to the same loudness. The
recordings themselves are never changed, and the work runs at low priority on the web
side's processor so recording is unaffected. A 40-second piece takes about three and a
half minutes.

Notes for anyone changing it: both microphones are raised by the same amount before
processing because shed audio is far quieter than the library expects; each method is
warmed up on the first two seconds because the beamformer's first second is unusable;
and `main/CMakeLists.txt` links `libnn_beamforming.a` itself because esp-sr 2.6.2 ships
it without linking it.

## Speech marking

A low-priority task listens to a copy of the audio as it is recorded and notes, for every
10 seconds, how much of it a neural speech detector (Espressif vadnet) called speech. The
day's loudness chart draws those stretches in a second colour, with Previous speech and
Next speech buttons to step through them. The marks are `rec/<day>/speech.bin` on the card
(one byte per 10 seconds: 0 = not listened to, otherwise 1 + the percentage that was
speech). Audio is marked as it is recorded. For recordings made before that (or while
marking was off) the chart offers "Look for speech in them", a scan of that day's unmarked
pieces, newest first, taking about a quarter of their length; it can be stopped and keeps
what it has done. Playing a recording also shows a close-up of its 15 minutes with the
same marks; tap it to move within the recording. The player has a speed setting (up to
3x, remembered on the device) and "Speech only", which skips everything outside the
marked stretches and carries on into later recordings until the day's speech runs out.

The detector and the enhancement models live in the `model` flash partition, which is
written when flashing over USB. A firmware update over Wi-Fi does not carry it; without it
the recorder works as before and speech marking simply stays off.

A scan that a restart interrupts carries on by itself a minute after start-up.

### Brief sounds marked as speech

With the gain at 12 dB, a hard drive ticking near the microphones was marked as speech
all night (30 to 31 December 2026): 130 to 210 ten-second pieces an hour had some
"speech" in them, against almost none at 0 dB. A test build (`/dev/vad`) replayed three
15-minute recordings through the detector with other settings; figures are ten-second
pieces at least 10% speech, of 90:

| Setting | Speech (30 Dec 10:26) | Ticks (31 Dec 03:20) | Evening (30 Dec 21:21) |
| --- | --- | --- | --- |
| sound must last 96 ms (the library's figure, as before) | 43 | 5 | 23 |
| 320 ms (now) | 38 | 0 | 7 |
| 480 ms | 34 | 0 | 1 |
| 96 ms, threshold 0.9 instead of 0.5 | 36 | 0 | 3 |
| 320 ms, threshold 0.8 | 32 | 0 | 1 |
| 96 ms, mode 3 | 47 | 37 | 55 |

So the detector now wants 320 ms (`MIN_SPEECH_MS` in `main/speech.c`). The "speech"
recording was chosen because its marks were strong (up to 97%); nobody has listened to
any of the three, and what the evening one holds is not known. Marks already on the
card were made with the old setting and are not remade. Higher modes lower the
threshold (mode 3 uses 0.2): they mark more, not less.

For marks already made, the page's "Speech marks" choice sets how much of a ten-second
piece must be speech before it is shown (5, 10, 20 or 40%; 10% as before). It re-reads
the marks on the card, so nothing is scanned again. At 20%, last night's 155 tick
pieces between midnight and 07:00 become 7.

## Loud moments and Boost

Both are on the page only: nothing on the board or in the recordings changes.

**Loud moments** are ten-second pieces whose loudest instant reaches a level chosen
under the day chart ("Loud is": -40 to -6 dB, or off; -20 dB to begin with). They are
drawn as a second row of ticks under the speech ticks, with their own Previous and Next
buttons, and come from the loudness figures the chart already has, so nothing is
scanned. Speech does not come into it: this is for a bang, a door or an engine, which
the speech marks are now set to ignore. Pieces up to 30 seconds apart count as one
moment. On 31 December 2026 (gain 0 dB, a quiet shed, the loudest instant -19 dB)
there were 41 moments at -30 dB, 2 at -20 dB and none at -12 dB; the level that suits
depends on the gain, so expect to set it once.

**Boost** (in the player: +6 to +30 dB) makes playback and live listening louder in
that browser, through a limiter so that a boosted bang is held down instead of
distorting. It is the reason to record at a low gain: a quiet recording can be turned
up afterwards, but one recorded too loud has lost what clipped, and at 12 dB the
detector marked a ticking disk drive as speech all night.

Tested in a headless desktop browser against the board: the moments match a count made
by hand from the same figures, Next and Previous play from two seconds before each one
across recordings, and the level after the gain rose by about 20 dB between +6 and
+24 dB (18 expected; the sound itself was changing). Not yet heard by a person, and not
tried on a phone.

## Recent events

The page's "Recent events" list is a short history of things worth knowing afterwards:
each start and why (power, a requested restart, a crash, the recording watchdog), Wi-Fi
lost and regained, card faults, lost audio, repaired recordings, pauses, firmware updates
and password changes. It is kept in `/sdcard/events.log` (about the last thousand; the
previous file is `events.old`), so it survives restarts. A fault that repeats is noted
once every ten minutes rather than every time.

Recent events shows the latest part. The whole history, and the crash details, can be
downloaded from links under it (`/api/log?which=events` or `which=crash`); do that
before formatting the card, which erases both.

### Slow card writes on a full, fragmented card

On 31 December 2026 to 2 January 2027 four single writes took about 6 seconds each,
all while recordings were being written in pieces. Nothing was lost (the buffer holds
43 seconds and peaked at 1.4 MB of 8). The likely cause, from the figures and not from
a direct measurement: a growing file needs a new free cluster, the card library looks
for one from where it last found one, and on a nearly full card that can mean reading
the whole allocation table (7.6 MB on a 128 GB card with 64 KB clusters). That takes the
same 6.6 seconds as the failed search for unbroken space, which reads the same table.
Recordings made in one reserved piece do not allocate as they go, so a freshly
formatted card should not show it.

### Crashes

If the software crashes, the chip writes a record of it to its own flash (the 1 MB
`coredump` partition; a record is about 30 KB) before restarting. At the next start-up
`main/crash.c` reads it and adds a line to Recent events such as

    crash in task crashtest at 0x4fc1a028 (from 0x4000f036): stack overflow

and appends the detail (registers and the top 1 KB of the crashing task's stack) to
`/sdcard/crash.log`, then clears the record. The two addresses become function names
with the `.elf` of the firmware that crashed, so keep `build/shed_recorder.elf` for
whatever is on the board:

    riscv32-esp-elf-addr2line -f -e build/shed_recorder.elf 0x4fc1a028 0x4000f036

The first address is often inside a library routine; the second is what called it.

This was added after a crash on 30 December 2026 that left nothing but "software
crash". It followed saving a microphone setting, and the likely cause (not reproduced
before the fix) is that the task which restarts the board wrote the event history to
the card on a 2 KB stack; it now has 6 KB. Tested on 31 December with a test build: a
restart asked for from the page is logged as "restart requested", and a deliberate
stack overflow and a deliberate write to a bad address were each recorded, shown in
Recent events and decoded to the right function. Adding the partition changes the
flash layout, so a board flashed before this needs flashing over USB once; a firmware
update from the page does not add it (not tested; the crash line should then simply
be absent).

### Internal memory

The chip's internal memory is what the card and the Wi-Fi link depend on, and only part
of what the status page calls "fast memory" can be used for their buffers (requests start
being refused with about 45 KB still showing free). The speech library is therefore kept
out of it: its models are created with small requests steered to external memory
(`enhance_prefer_external`), download tasks have their stacks in external memory, and the
one step that takes internal memory regardless (the neural beamformer, 78 KB) holds new
downloads off until it has finished. Tasks whose stacks are in external memory must not
read flash (that is why the models are loaded at start-up on the main task).

The recorder's 64 KB card-write buffer is in internal memory. The chip can also write
to the card straight from external memory, and the two were timed side by side on the
board (31 December 2026, 1200 writes each, alternating, on the 128 GB card):

| Buffer | Copy in | Write | Slowest |
|---|---|---|---|
| Internal | 0.72 ms | 14.07 ms | 151.6 ms (once; otherwise 18.5 ms) |
| External | 1.28 ms | 16.55 ms | 48.0 ms |

External memory costs about 3 ms more for each 64 KB, three times a second, which is
of no consequence, and 196 blocks of the recording made during the test (half from each)
showed no empty or repeated block and no step at the joins. The buffer stays internal,
since internal memory is not short at present (107 to 133 KB at its lowest, no refused
requests) and that path has months of running behind it; but if internal memory cannot
supply it at start-up, the recorder now takes it from external memory and says so in
Recent events, where before it would not have started.

## Not yet tested

These behaviours are written but have not been exercised on the hardware:

- Retrying the rename of an undated recording after a failed attempt (needs a real power cut with a rename failure injected).
- Rolling back a firmware update that can no longer mount the card (needs the card removed during an update).
- A successful password change from the page (refusals are tested).
- Marks and protection markers surviving a power cut at the moment they are written.
- The recording watchdog's 15-minute and 6-hour steps (the 3 and 5 minute steps, and the count clearing after ten healthy minutes, are tested).
- Protection following a recording through a rename (a second marker is made under the new name before the move; needs a protected, undated recording and an injected failure).
- The marks list refusing changes when its recovery fails, and a recording that could not be closed properly at a pause or failed write being repaired at the next start (both need card faults injected).
- The notes of recordings still to be repaired and the refusal to overwrite an existing recording: tested on the PC (see "Tests on the PC"), never exercised on the board, as they need card faults or a failed update.
- A repair noted only in memory is lost at a restart (settings memory and card both refusing the note at once); the recording then claims its full length. Recent events gives its name and true byte count.
- If start-up fails after the microphones have been started (no memory for a task), they are left running unread until the next restart.
- Moving to a stronger access point while running (when the signal stays below -75 dBm and one 12 dB stronger is on offer). Joining the strongest at start-up is tested.
- Stereo live listening has been measured with a script (both channels, real time) but not heard in a browser.
- The event history under a failing card (it has its own task so that it cannot hold up the watchdog).
- The page is tested in a headless desktop browser against replayed answers from the board (speech navigation, speed, speech only, day switching, a failed refresh, Recent events). It has not been tested this way on a phone, nor with real audio through the speech-only skipping.
- Speech enhancement on real speech: it runs and the outputs are sane, but nobody has yet listened to judge which version is best.
- A card full of protected recordings, and a day folder holding more than 256 protected recordings (the search then asks the card about each one, which is slower).
- A download that stalls, retries for 30 seconds and then gives up.

## Tests on the PC

`tools/host_tests.sh` builds the real `main/recorder.c` and `main/ota_confirm.c` for
the PC, with stand-ins for the chip's libraries (`test/host/stubs`) and a temporary
folder for the card, and runs 37 cases against them. No board or card is involved, and
each "restart" in a case is a fresh process, so only the files and the settings memory
carry over. They cover what cannot safely be provoked on the recording card:

- **An existing recording is never overwritten or removed** (1a to 1e). A new recording
  is created with the card's own "only if it does not exist" check, so a name that is
  taken moves on to `...-1.wav`, and only a file made by that attempt is ever tidied away.
- **Recordings are deleted only on a fresh reading that the card is short of room**
  (2a to 2f). Nothing is removed because space could not be reserved in one piece, nor
  on a reading that failed.
- **The true length of a recording that could not be closed survives** (3a to 3i): noted
  in the settings memory, or failing that in `rec/repairs.txt` on the card, or failing
  that in memory with the name and byte count in Recent events. A recording waiting for
  repair is not renamed until it is repaired, and a note made for one card is not applied
  to another.
- **New firmware is kept only on evidence of recording** (4a to 4l): audio written and
  saved with its journal in that start-up, judged between 20 and 120 seconds after
  start-up. If going back fails, the firmware is left unapproved, not approved.
- **Start-up fails cleanly without its memory or tasks** (5a to 5e), and takes the
  card-write buffer from external memory when the internal memory is short.

Against the code as it stood at commit 610d7bf, 24 of the first 36 fail; all pass now. These
are simulations: they show the logic is right given how the card library is documented
to behave. What is still unproven on the hardware is listed below.

## When the card is full

The card is kept nearly full: before each new 15-minute recording the oldest
unprotected one is deleted if there is not room for two more. A week-long run on a
128 GB card (19 to 26 December 2026) showed what that costs. Until the card filled,
no audio was lost. Once it had, about 13 seconds were lost at many of the changes
from one recording to the next, 15 minutes in three days, because finding the oldest
recording asked the card about the protection marker of every recording it held
(7 seconds for 700 of them, and it ran twice) while only 21 seconds of audio could
wait in the buffer.

Now the search reads only the oldest day's folder and learns which recordings are
protected from the folder listing (56 ms on the same card), it is skipped when the
card has room, and the buffer holds 43 seconds. One slower case remains: when the
free space is in pieces (recordings cut short by restarts leave gaps), looking for an
unbroken stretch takes about 7 seconds and finds none.

When that happens the recorder stops looking for 6 hours and writes ordinary growing
files, which fit into the pieces. A 50-hour run (28 to 30 December 2026) showed why:
the recordings then being removed had themselves been written in pieces a week
earlier, so removing them never left an unbroken stretch, and every change for
5 hours spent 14 seconds on two failed searches (no audio was lost; 2.7 MB of the
8 MB buffer was the most waiting). Recordings written in pieces leave pieces behind
in their turn, so a card in this state stays in it for days or longer; the look
every 6 hours costs one 7-second search. Recent events notes when the state begins
and ends. Growing files play and repair the same way; card writes were no slower
(605 ms at most). Formatting the card is the only quick way back to whole files.

`max_change_ms` in `/api/status` is the
longest change since start-up. A card write over 2 seconds, or a change over 10, is
noted in Recent events with its time.

## When the clock is unknown

The board has no battery clock. From power-up until it reaches a time server over Wi-Fi
(usually a few seconds, but indefinitely if Wi-Fi is down) it does not know the time or
date. A restart without a power cut keeps the time: the recorder notes it every few
seconds in memory that survives a restart, because the chip's own carried-over clock
runs about 0.4% fast (9.7 minutes after 40 hours, which once misnamed a recording).
While the clock is unknown:

- **Recording carries on.** Files go to `rec/unsynced/` named by start-up count and
  sequence (`b0214_0001.wav`). Once the time is known they are renamed to their proper
  date and time and moved to that day's folder; a rename that fails is retried each
  minute. Files left undated when power is lost stay in `unsynced` (shown as their own
  "day" on the page), because the next start-up cannot tell when they were made.
- **Recording hours are ignored: it records regardless.** This is deliberate. Missing
  audio that was wanted is worse than keeping audio outside the chosen hours, so the
  hours only take effect once the time is known. If recording outside the chosen hours
  must never happen, this is the behaviour to change (`recorder.c`, where the schedule
  is checked).
- **A timed pause stays paused** until the time is known, then ends when it should. A
  new timed pause cannot be started; "pause until resumed" still works.
- **No loudness or speech marks** are kept for that audio, since both are filed by time
  of day, and the loudness chart stays empty for that stretch. Once the files are
  renamed, the page offers a speech scan for them like any other unmarked recording.
- **Marks cannot be added**, as a mark is a moment in time.
- **Events are still noted.** If the time arrives within ten minutes they are written
  with their real times; otherwise they are written as "no clock" with the time since
  start-up.

A battery-backed clock module (DS3231) would remove all of this and is the planned fix
if the shed's Wi-Fi proves unreliable.

The time zone is fixed to Adelaide (`ACST-9:30ACDT`, in `main/clock.c`); change it there for anywhere else.

## Layout

| Path | What |
| --- | --- |
| `main/recorder.c` | Capture, buffering, file writing, repair after power loss, retention |
| `main/web.c`, `main/www/index.html` | Web server, login, file serving, the page itself |
| `main/live.c` | Live listening over WebSocket |
| `main/net.c` | Wi-Fi, setup hotspot, `sound.local` |
| `main/ota.c` | Firmware update with automatic fall-back |
| `main/events.c`, `main/crash.c` | Event history; the record of the last crash |
| `main/sdcard.c`, `main/audio_src.c`, `main/clock.c` | Card, microphone input, time |
| `main/stress.c` | Card write test and outage rehearsal (developer use) |
| `c6_firmware/` | Firmware for the on-board Wi-Fi chip |

## Know before you record

The page is served over HTTPS with a certificate the recorder makes for itself on first start (the private key never leaves the board). Browsers warn about it until the device is told to trust it: download it from `http://sound.local/cert`, install it, and on an iPhone also switch on full trust under Settings > General > About > Certificate Trust Settings. Plain HTTP only redirects to HTTPS. The certificate covers `sound.local` and the setup hotspot address, not the board's IP address.

Recording other people's private conversations can be an offence even on your own property (in South Australia, the Surveillance Devices Act 2016). Check the law where you live, and aim the microphones accordingly.

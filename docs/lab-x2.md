# Hotaru Lab X2 · 1.0.5

Local diagnostic build for [#55](https://github.com/renjfk/hotaru-webos/issues/55), based on
[Lab X](lab-x.md) at `7393a84ea536d820df3fab8aff5b35a205b5f04d`.

## Before updating

This IPK updates `com.renjfk.hotaru` in place. End the stream and keep the previous IPK.
Uninstalling or clearing data can erase the pairing and the local backup. An update can still
require pairing again. On first launch with a saved configuration, X2 makes and checks a private
copy named `hotaru.conf.before-x2` beside it. The copy includes pairing and account secrets.
Keep both files on the TV. The copy is never uploaded, refreshed or automatically restored. It can still contain old credentials after a console is forgotten or an account is signed out.

## Stream presets and navigation

In **Settings > Stream**, try **Balanced** for 1080p60 at 10 Mbps, **High quality**
for 1080p60 at 20 Mbps or **720p60** for H.264 at 10 Mbps. These are targets.
A still scene may use much less bandwidth and cannot establish how well a preset handles motion.
Existing settings stay in place. See the [user guide](user-guide.md) for Custom and pacing options.

Changing Settings panels now applies the tint immediately. Drag the icons to scroll and
release to snap to a panel. The Log panel lays out queued entries when opened.

## UI performance and monitoring

Select **Settings > Lab > Optimize** to preview two profiles. Press OK or tap a
profile to save it. Back or Cancel leaves everything unchanged. Both profiles
enable **Adaptive menu refresh** and **Adaptive idle sleep**.

- **Normal** uses Lite UI and turns off Single framebuffer and Improved frame
  scheduling. Start here if you want shorter transitions with two draw buffers.
- **Aggressive** uses Minimal UI and turns both options on. Quit and reopen
  Hotaru after changing Single framebuffer. If the UI flickers, select Normal
  and reopen the app. Improved frame scheduling needs smoothing.

These profiles only set the five values above. Your pairing, selected engine,
stream quality, network settings, monitoring and logging stay unchanged. You can
still adjust individual switches.

The separate **UI performance** setting starts at **Normal** on a fresh install.
Try **Lite** to reduce shadows and shorten transitions, or **Minimal** to switch
panels instantly. All three allow dragging and snapping. This setting affects menus
independently of the stream preset and engine.

The five **Performance options** on the right of Lab start off, including after
**Restore Lab defaults**. Try one at a time with the same game and stream settings.

- **Single framebuffer** saves one full UI draw buffer (about 7.9 MiB at 1080p).
  Quit and reopen Hotaru to apply either change. Turn it off if the UI flickers.
- **Adaptive menu refresh** slows the periodic fullscreen repaint of the menu over
  video from 30 ms to 100 ms after 500 ms of inactivity. UI changes can redraw sooner.
- **Adaptive idle sleep** lets the main loop sleep for up to 16 ms after two seconds
  on an idle, unobstructed Consoles screen. Settings and play keep the 5 ms sleep.
- **Improved frame scheduling** adjusts the playback clock after four similar,
  slower frame intervals. Enable manual or adaptive smoothing for it to take effect.
  The benchmark keeps this option constant across its comparisons.
- **Extended performance stats** requires **Log stream metrics**. Every ten seconds
  during play it records sampled app CPU (100% per core), peak one-second CPU, current
  and peak sampled RSS in KiB, thread count and zone 0 in thousandths of a degree C.
  A negative reading means unavailable. These readings include benchmark streams.
  Video wait measures time from enqueue to the start of the feeder callback. Separate
  maxima cover video and audio queue queries. The two capacity readings in bytes
  include reserved packet storage. This option increases local log volume.

**UI monitor** starts off. Enable it, then repeat the same navigation for at least
five seconds per mode. Compare similar numbers of redraws. The overlay updates about
every five seconds on Home and Settings, hides during play and writes no log.

- **UI avg** is the mean time for iterations that redraw. **UI p95** is the 95th
  percentile and needs at least 20 samples. **Slow >33 ms** counts slow redraws.
  Missing readings show as **--**. Idle periods can have no redraws.
- **LVGL incl. present** includes **SDL present**. Count presentation time only once.
  **App tick** covers the app update. **SDL to next draw** times an accepted SDL key or gesture
  to the next UI presentation within one second. A concurrent redraw can count.
  Physical controller and panel latency are outside it.
- **App CPU** uses one core as 100%. **System CPU** covers the device. **RSS** is
  resident memory. **Zone 0** is a thermal sensor where available. Its identity and
  the cause of a slowdown cannot be determined from a single reading.

## Log size and diagnostics

**Settings > Log** shows the most recent 240 events with elapsed minutes and seconds.
The two sizes fit about 14 or 19 single-line entries at 1080p. Longer messages wrap.
Select **Use compact text** or **Use larger text**, or press OK or Cross inside the
panel. The view follows new events when you are at the bottom. Scroll up to pause
following. Changing size keeps your place as long as that event still fits in the history.
Larger text returns at launch.

The local file `/tmp/hotaru-labx.log` is separate from this list. It records selected
diagnostics with local timestamps. It starts fresh on launch and when the next record
would exceed 1 MiB. Rollover keeps a generation marker and the build identifier.
Save any needed excerpt before restarting. Review it before sharing.
**Log stream metrics** in Lab controls measurements. Basic build, route, connection
and error markers can still appear when it is off.

With **Extra diagnostics** enabled in About, input records group sampled key, axis
and pointer events into counts, normally over one to two seconds. These are event
counts after input filtering. A press and release can count as two. No key values
or coordinates are recorded. Five-second UI samples are combined for about 30 seconds
when redraws stay at or below two per second, the longest LVGL pass takes at most
33 ms, reported CPU stays below 10% of a core or is unavailable, and RSS stays
unchanged. The first sample and busy intervals are separate. The summary retains
the peak and reports the elapsed span. Closing normally or disabling diagnostics
flushes pending counts and completed samples.

For analysis, only records marked `sparse=1` omit exact integer zeros for the
following counters. Readers may restore those counters as zero for the given group.
Preserve missing readings elsewhere, availability masks, negative values, sample IDs
and nonzero counters. The overlay and benchmark receive the original measurements.

| Group | Counters that can be omitted when zero |
|---|---|
| cc | different, clamped, old_lost_no_wrap, new_lost |
| sources | zero_fec, multi, wrap |
| audio | packet_dup, packet_old, packet_gap, missing, pending, recovered, fec, conceal, resync |
| frames | fec_ok, fec_fail, idr_sent, idr_wait_drop, ref_failed |
| reorder | old, ahead, skipped, late_returns |

## Controller touchpad

Choose **Settings > Controller > Touch mode**. Every mode forwards physical
touchpad clicks when the controller reports them. Finger positions depend on
the controller, TV and selected mode. The TV touchscreen controls Hotaru separately.

| Mode | What reaches the streaming engine |
|---|---|
| **Native** | All reported finger contacts, including light taps and resting fingers. Try this for two-finger gestures. |
| **Smart** | Finger positions during a physical press or a confirmed swipe. Light taps are ignored. |
| **On press** (default) | Finger positions only while the pad is pressed down. Releasing the button ends contact even mid-swipe. |
| **Click only** | The physical button alone. The game gets no finger positions to distinguish the left and right sides. |

**Smart** checks each finger separately. A swipe starts when a finger moves
at least 24 units from its starting point on a 1920 × 1080 scale and stays
that far away in roughly the same direction for at least 16 ms.
A physical press sends the current positions immediately.
Both engines accept up to two contacts. The game decides how to interpret a
left or right swipe, a click on either side or a two-finger gesture.

Upgrading from 1.0.3 with **Ignore light taps** on selects **On press**.
Choose **Smart** if you also want swipes without pressing. If **Ignore light
taps** was off, you get **Native**. A saved **Touchpad** switch set to off
takes precedence and selects **Click only**.

### Check a gesture

1. Before connecting, try **Touchpad check** in Controller settings. Swipe
   across the pad with **On press** selected. **Pad gesture** can show **Swipe
   left** or **Swipe right** while **Current input preview** says **Ignored**.
   Lift between tests, press each side and try two fingers. The preview sends
   nothing to the console.
   **Unavailable** means the TV is reporting no finger positions.
2. During play, open the stream menu. Select **Controller** with OK or Cross,
   or tap the card above **Feedback**. Use Left/Right or L1/R1 to highlight a
   mode and OK or Cross to select it, or tap a card. **Done** returns to the
   menu. Back or Circle returns to the game. Lift your fingers and release the
   button before trying the new mode. Changing touch mode alone keeps the session open.
3. Enable **Touchpad Debug** in either location to compare the physical input
   with the data sent to the engine while playing. Look for the click state,
   finger positions and recent gesture. A reported click without a deliberate
   press points to a button event reaching Hotaru. The display cannot confirm
   what the game received or did. Hotaru saves the switch and mode, but writes
   no touchpad samples to the log.

## Stream benchmark

Select a local, PIN-paired PS5 on Home. Turn it on, sign in and prepare a safe
single-player scene. Open **Settings > Lab > Stream benchmark**, select a mode
and use its **Start** button. Each run establishes a separate LAN session with the
same PS5. The test never requests PSN fallback, wake or rest mode.

| Test | Video requests at 60 fps SDR | Runs | Time before connections and retries |
|---|---|---:|---:|
| Latency | 1080p H.265 at 20 Mbps, smoothing off | 2 | 1 min 32 s |
| Quick | 1080p H.265 at 20 Mbps | 10 | 8 min 28 s |
| Full | 720p and 1080p, H.264 and H.265, 10 and 20 Mbps | 80 | 69 min 8 s |
| Extended | Full with additional 150 and 200 ms manual caps | 144 | 124 min 36 s |
| Preset | 720p H.264 at 10 Mbps, 1080p H.265 at 10 or 20 Mbps | 6 | 5 min |
| Preset Repeat | Same six profiles in three passes with rotating order | 18 | 15 min 24 s |

Each test alternates Lab X and Core #54. Latency requests Off on both engines.
Off means zero extra smoothing. Network, decoding, display and controller delays
still apply. With smoothing off, #49 has no effect, so the test skips that duplicate.
Quick and Full also test manual 100 ms and Auto with #49 both off and on.
Auto starts at 150 ms and can adjust up to 200 ms. Extended adds each manual
150 and 200 ms cap with #49 off and on. Preset and Preset Repeat use #49 on and
manual 100 ms. Profiles are temporary. Durations include 40 seconds per run and
12 seconds between runs. Allow extra time for each connection and any retries.

### Control the game during a test

You can play during warm-up and measurement. Both automatic movement switches
start off. Your controller and automated movement can trigger game actions.
Avoid online play, menus and unsafe locations. Confirm the camera actually
turns before trusting a motion comparison.

- In every test, **Right stick (Pan)** starts after warm-up. The right stick holds 80%
  right for 15 seconds, then 80% left for 15 seconds and returns to centre.
  The status strip shows direction and seconds remaining in the current turn.
- **Left stick (Move)** centres for 0.5 s, moves left
  for 2 s, centres for 0.5 s and moves right for 2 s at half travel. This repeats
  six times without changing Pan. Leave Move off to isolate the camera.
- Move either stick to take over that stick alone. Its dead zone extends from
  −3,200 to +3,200 on each axis. Move either axis outside that range to take
  control and release the stick to resume the scheduled movement. The test clock
  keeps running. For example, moving the left stick leaves automatic Pan active.
- A short **Circle** press reaches the game when you release it. To stop the
  test, hold **Circle**, the TV remote's **Back** or the on-screen **Hold to cancel**
  button continuously for **1.2 seconds**, including during retry countdowns.
  Watch the bar fill. Sliding off the button or adding a second finger
  interrupts a touchscreen hold.

Losing focus or moving to the background stops the test immediately. Both
switches reset when testing ends. During automatic movement, if no decoder
submission succeeds for 500 ms, the control loop stops that movement and fails
the run. A blocked loop can delay the check. Stay nearby.

A run warms up for 10 seconds and measures three 10-second windows. There is a
12-second wait between runs. If Remote Play is busy, Hotaru retries the same
profile after 12 seconds, then 24 seconds, warming up again each time.
A third busy response fails the profile. Three consecutive failed profiles or a
console passcode request end the test.

### Reading the results

**View last results** keeps the report until you start another test or quit.
A complete comparison requires all profiles on both engines with valid measurements.
A gap over 500 ms, a measurement window below 50 accepted fps or over 1% video
rejections invalidates a run. With Pan on, the measured phase must finish within
30.5 seconds. Each direction must also come within 0.5 seconds of its 15-second
target unless you took over the right stick.
Incomplete reports keep test order and failure reasons. They offer no recommendation.

- **Gaps/min** counts gaps of at least 50 ms between successful decoder submissions,
  times 60 divided by measured seconds. **Gap ms** sums their durations. P95 and P99
  describe the distribution of submission intervals. **250+** means at least 250 ms.
- **Accepted fps** counts successful decoder submissions per second and may include
  headers. **Min fps** is the lowest rate in a measured 10-second window. Displayed
  frames, input latency and visual detail require separate observation.
- **RX Mbps** is received video bytes times eight divided by measured seconds and
  one million. **Motion details** estimates traffic for each 15-second half and
  shows how long automatic Pan actually ran in that direction. **Likely
  motion** requires a rise over warm-up of at least 25% and 0.5 Mbps in either
  direction. The warm-up must average at least 50 accepted submissions per second
  with no submission gap over 500 ms. Otherwise the comparison is unknown.
  Other activity can change traffic. **Low RX** adds the duration of
  5-second intervals below 1 Mbps. Try a detailed moving scene if variation is low.
- **Preset Repeat** uses the middle actual run of each profile in Performance order.
  **FPS range** is highest minus lowest accepted fps across the three runs.
  Select **All runs** to inspect individual measurements.

**Run metrics** shows each trial in test order. The values cover the three
measurement windows after warm-up. `--` means a missing or unused reading.
`*` marks a failed or cancelled run. **M** after a completed run number means
you took over an automatic stick. **Motion details** calls this **Manual override**.
The run can still qualify for a recommendation. Repeat with both sticks centred
for a fair comparison.

- **Wait** divides time spent sleeping for smoothing by video submissions,
  including those requiring no sleep. It includes late wake-ups, excludes time
  in the feeder queue and decoder, and cannot measure end-to-end latency.
- **CPU** uses the app's user and system time divided by elapsed time. 100% is
  one CPU core. **RSS** is the process's resident memory in MiB. The app samples
  about once a second. A short spike can exceed the largest sampled value.
- **Pan** counts only automatic right-stick commands sent by Hotaru. A complete turn normally
  shows about 15 seconds per side, 80% peak travel, one reversal and zero early
  returns to centre. A manual takeover can shorten those times. Only the game
  can show how the camera responded.
- With **Log stream metrics** on, one numeric `HL bench` summary per trial also
  includes the signed axis extremes, update count and peak thermal zone 0 reading
  in thousandths of a degree Celsius. A negative temperature means unavailable.
  The summary includes only automated stick commands.

**Audio rejects** shows rejected PCM submissions divided by all PCM submission
attempts. More than 1% in any measured 10-second window excludes that profile from
recommendations, including all three runs in Preset Repeat. Other profiles stay eligible.
If all are excluded, the report offers no Apply action. **Audio unknown** means some
windows lack submission data. Complete audio measurements rank first. When all eligible
profiles have unknown audio, the recommendation uses video only. **Drop / skip** counts
audio packets refused by the feeder and packets skipped to catch up, respectively.

Within each eligible audio group **Lowest buffering** first chooses the smallest
measured mean smoothing wait, skipping unknown waits. Ties use Performance order.
The other goals first favour fewer long gaps, less time in them,
lower P99 and P95 intervals, fewer video rejects, then higher minimum and average
accepted fps in fixed 0.3 fps bands capped at 60. For measured audio the next criteria
are rejection rate, drops and skips. Playback clock resets are diagnostic only.
**Performance** then compares average app CPU rounded to a whole percentage
point, then average RSS rounded to a whole MiB, before buffer delay, resolution
and maximum gap. **Balanced** and **Quality** first break stability ties by preferring 1080p,
then a 10 Mbps target or the higher target respectively. Exact ties keep test order.
The table follows Performance order even when the highlighted recommendation changes.

To use a result, select a goal, choose **Apply settings**, review the changes and
choose **Save settings**. Cancel is preselected. Saving changes the engine, video
(including SDR), pacing and smoothing for future streams. Pairing and the saved route
preference stay intact. Core uses LAN only. If saving fails, Hotaru restores the
previous settings in memory. Check your choice in a normal session long enough
to reproduce any blurring that usually takes several minutes to appear.

## Controller and startup diagnostics

Enable **Settings > Lab > Stream Health** to check controller status in either
layout. Release held buttons and the D-pad when prompted. If a stick has yet to
report its centre, move it once and let both sticks return to rest. A preferred
controller waiting to take over can leave the previous controller active.

Hotaru checks a waiting controller about every 150 ms using its open descriptor.
It discards queued input and checks the current button and axis state at capture.
Device discovery still uses its slower schedule. A failed grab never counts as
a ready controller.

With **Log stream metrics** enabled, the local log includes the following entries.

- `HL pad` records capture state changes with elapsed milliseconds. State 0 means no
  pad, 1 means waiting for buttons or D-pad, 2 means waiting for centred sticks,
  3 means captured, and 4 means unavailable. The compatibility entry
  `gamepad grabbed` is emitted only on successful activation.
- `HL startup` covers the first 60 complete one-second windows after the engine
  connects, or fewer for short sessions. The two engines use the same counters.
  RX Mbps is payload bytes times eight divided by one million per second. RX fps
  counts incoming video samples. Accepted and rejected counts measure submissions
  to the TV decoder. Gap is the largest interval in milliseconds between accepted
  submissions ending in that second. A gap of -1 means no usable pair. Pad is the
  last capture state observed that second, or -1 if the main loop missed it.
- These entries contain no button identities, stick values, addresses or credentials.
  They cannot establish physical button latency or whether a submitted frame appeared
  on the screen. Turning logging off suppresses both entries. Stream Health and test
  scoring remain available.

## Changes in 0.5.4

On the StanbyME, both saved files were found with mode 0775 after previously being
private. The startup guard now checks the owner, type, link count and identity of
both files at the default location before reducing that specific mode to 0600.
It reads settings from the checked descriptor. It does not replace the backup,
change directory permissions or repair an unrecognized shared mode.

- A saved hardware ID takes priority over a reused network address during discovery.
  An unsaved PIN pairing can be saved again from the result screen. A failed Forget
  keeps the entries available and asks before retrying. A file in temporary storage
  can disappear on reboot. Temporary writes reject linked files before truncation.
- Both sticks must be centred at controller takeover. A change of controller clears
  the previous battery warning. The optional log counts evdev queue overruns without
  recording button values. It does not reconstruct lost button state.
- If the TV refuses to open audio or video, Hotaru releases the media resources and
  shows a connection error. It keeps the requested decoder size. A successful video
  submission cancels a pending recovery request for earlier rejected submissions.
- App-managed PSN account replies are limited to 64 KiB. Authenticated requests
  do not follow redirects. An unsupported profile endpoint may leave an avatar blank.
  The Core LAN adapter, stored configuration schema and Lab defaults are unchanged.

## Touch controls

Tap a console tile to focus it, then tap Start to connect. Tap Settings and a panel tile to open
its controls. Tap either column in Lab to change a setting. Use the remote or controller for
console registration and account entry. StanbyME uses [full touch](https://webostv.developer.lge.com/develop/guides/stanbyme-touch-screen)
for continuous gestures. The app also accepts left-button mouse input.
Drag the console or Settings icons horizontally and release to snap to a tile. Their order is fixed.
Under Stream choose Custom, then drag the bitrate bar and release to save. Drag vertically inside Log
to scroll. Drag a visible Stream Health panel to move it for this launch. With the menu open,
the panel stays above the controls.

During playback tap the video to open the menu. Tap the left or right side of a value to adjust it.
The bottom rows on Resume and Disconnect control Stream Health and the rest mode preference.
On Controller, tap above Feedback to open [touch modes and Debug](#check-a-gesture).
The Feedback row still controls rumble and supported trigger effects.
Tap Resume or the video above the menu to close it. Disconnect opens a confirmation with Cancel selected.
Touches control Hotaru only. They do not emulate a DualSense touchpad or send commands to games.

Turning off Log stream metrics also pauses Extra diagnostics until logging resumes. Core reports
unavailable FEC and IDR counts as n/a in the log. Pacing resets count restarts of the playback clock.

## One Lab screen

Open **Settings > Lab** and press Down. The bottom row contains Optimize,
Stream benchmark, UI performance and UI monitor. Use the arrows to move between rows
and columns. Press OK on the remote or Cross on the controller to cycle a value or toggle a switch.
The upper card explains the selected setting. Back returns to the Lab tile.

- The left column selects the engine, playback timing, Stream Health presentation and local logging.
- The right column keeps the six Lab X network and recovery preferences. With Core selected, edits
  here are saved for the next Lab X connection.
- **Restore Lab defaults** asks for confirmation and affects both columns. It selects Lab X,
  turns logging on, hides Stream Health, restores Normal and switches off UI monitor.
  Pairings, accounts and manual stream values are preserved.

## A/B test

1. In Settings → Lab, leave Streaming engine on **Lab X**. For a fair comparison use LAN
   on both runs. Keep resolution, codec, frame rate, bitrate and smoothing unchanged.
2. Enable **Stream Health** in Settings → Lab. **Compact view** and **Transparent
   background** start enabled. Both work independently. In the stream menu highlight Resume
   and press R1 to show or L1 to hide. Without a controller use Down or Up respectively.
3. Try the same scene with camera movement for at least as long as the usual time to blurring.
   Record the elapsed time, Video RX, Console target and fps before and after the change.
4. Disconnect, select **Core #54**, then reconnect to the same saved console. Changes take
   effect on the next connection. The adapter uses an existing local PIN pairing in memory.
   Use Lab X for PSN, discovery and registration. Core has no PSN credential migration or
   silent fallback to Lab X. If the local connection fails, switch back without deleting the console.

Set is the requested rate. Video RX is the smoothed received video payload rate, measured
from byte differences × 8 / elapsed seconds / 1,000,000. Console target is an estimate from
the latest console quality report divided by 1,000,000. A missing or 15-second-old report
shows --. Low RX alone can reflect a static scene. Compare similar motion. System CPU is
system load and Zone 0 is a sensor reading if available. Neither establishes thermal throttling.

Turn **Compact view** off to inspect the last completed interval (about 10 s).
**NDL max gap** is the longest interval between two accepted video submissions to
the TV. **Gaps 50+ ms** counts intervals of at least 50 ms, about three frame periods
at 60 fps. Neither measures what reached the panel. A gap counts in the window of
the second submission. A missing interval or a sample older than 15 seconds shows --.
On Core, **Audio packets skipped** counts local catch-up skips, not network loss.
**Last submit attempt** includes rejected attempts. Both engines can log the window
in HL decoder records. Compare these with RX, target and pacing resets for the same scene.

## Independent controls

- Lab → Precise UDP drops [#46](https://github.com/renjfk/hotaru-webos/pull/46)
  (on) matches the Lab X stream socket. A TV socket drop is only one possible source of loss.
  Unsupported measurements and Lab X-only statistics on Core show --.
- Lab → Improved frame pacing [#49](https://github.com/renjfk/hotaru-webos/pull/49)
  (on) changes frame scheduling when smoothing is enabled.
- Lab → Adaptive smoothing [#52](https://github.com/renjfk/hotaru-webos/pull/52)
  (off) starts at 150 ms and can increase to 200 ms. Extra buffering can delay controls.
  Turn it off to return to the saved manual setting. Both playback options work with either engine.
- The LAN adapter combines the optional module design from [#53](https://github.com/renjfk/hotaru-webos/pull/53)
  and Core integration from [#54](https://github.com/renjfk/hotaru-webos/pull/54).
  X2 adds its own module ABI, read-only console target monitoring, private startup snapshot,
  saved engine selection and session-specific statistics.

## Build on Linux

Use the webOS SDK and ares-package described in the [README](../README.md).
Initialize the pinned submodules and obtain the local [Core repository](https://github.com/chiaki-ng/chiaki-ng-core)
including commit `4e685d3f1cf3fc4cf0e1dcb80d5bafe230bd0d94`.
The script exports this commit and applies the telemetry patch in the build directory only.
Use Zig 0.17.1 for the ARM soft-float C++23 adapter.

```sh
git submodule update --init --recursive
bash scripts/chiaki-lib-build-webos.sh
CHIAKI_CORE_SOURCE=/path/to/chiaki-ng-core ZIG_DIR=/path/to/ziglang BUILD_TESTING=ON \
  bash scripts/chiaki-core-build-webos.sh
HOTARU_CORE_STAGING="$PWD/out/chiaki-core-webos/staging" bash build.sh
```

Check that the IPK contains both `hotaru` and `libhotaru-core.so`.
The ARM bridge test in `out/chiaki-core-webos/hotaru-core-test` uses simulated sessions.
Run it with an ARM EABI runtime. It does not test a live console, Wi-Fi or hardware decoding.

# Hotaru Lab X2 · 0.5.7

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

## Stream benchmark in 0.5.7

Select a local, PIN-paired PS5 on Home. Turn it on, sign in and prepare a safe
single-player scene. Open **Settings > Lab > Stream benchmark** below Log stream
metrics. Nothing connects until you select **Start quick test** or **Start full test**.
Each run establishes a separate LAN session with the same PS5. No PSN fallback, wake
request or rest-mode request is made by the test. Allow extra time for reconnects.

| Test | Video requests | Runs | Time before connection overhead |
|---|---|---:|---:|
| Quick | 1080p60, H.265, 20 Mbps | 8 | about 7 min |
| Full | 720p60 and 1080p60, H.264 and H.265, 10 and 20 Mbps | 64 | about 55 min |

For each video request, the two engines alternate across all combinations of improved
frame pacing off/on and fixed 100 ms/automatic 150–200 ms smoothing. Other Lab options
stay as configured where supported. The benchmark uses temporary settings. It never
overwrites your chosen engine, saved stream profile or preferred connection route.

**Optional movement**. Left stick (Move) and Right stick (Pan) are independent and
start off. Games can assign different actions to these sticks. Avoid online play,
menus and unsafe locations. For camera testing, try the right stick alone first.
In **Full test**, enable **Right stick (Pan)** and leave **Left stick (Move)** off.
During each 30-second measurement the right stick holds half travel to the right for
15 seconds, then to the left for 15 seconds before returning to centre. Confirm that
the view actually changes in your game. A stick command alone cannot verify camera movement.

In Quick or with Move enabled, each enabled stick centres for 0.5 s, moves left at half
travel for 2 s, centres for 0.5 s and moves right for 2 s. The cycle repeats six times.
The app sends no game buttons or vertical stick movement. Back or **Cancel test** ends
the run and releases the sticks. App focus loss also cancels the test. Both switches
reset when testing ends.

The first complete 10-second interval warms up playback. Three more intervals supply
the measurements. Hotaru waits 12 seconds after disconnecting before the next run.
A full set takes 40 seconds per run plus 12 seconds between runs, before connection
time. If the PS5 reports Remote Play in use, Hotaru waits 12 seconds and tries the
same profile again. A second busy response extends that wait to 24 seconds. Each
retry starts with a fresh warm-up. A third busy response counts as one failed profile.
Three failed profiles in a row or a console passcode request stop the test.
Back also cancels during a retry countdown.

**Results** appear automatically. Left and Right change pages. Back returns to setup.
**View last results** keeps the most recent report available until you start a new test
or quit the app. The recommendation is advisory and never changes settings.
A recommendation requires all 8 or 64 requested profiles with three valid windows
each, including a matching run on both engines for every setting. Partial results
show completed measurements and failure reasons in test order without a ranking.

- Gaps/min counts intervals of at least 50 ms between successful submissions to the
  TV's decoder, multiplied by 60 and divided by measured seconds. Fewer wins.
- Ties favour more accepted submissions per second, then 1080p and a smaller
  maximum gap. Exact ties keep test order. Incomplete attempts have no rank.
- RX Mbps is received video bytes times eight divided by measured seconds and one
  million. The requested settings and received payload can differ. Accepted fps counts
  decoder input and may include headers. Neither figure measures displayed frames,
  input latency or visual detail. Scene changes and varying Wi-Fi conditions can
  influence a comparison. Verify the recommendation in a normal extended session,
  especially if blur usually takes several minutes to appear.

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
Tap Resume or the video above the menu to close it. Disconnect opens a confirmation with Cancel selected.
Touches control Hotaru only. They do not emulate a DualSense touchpad or send commands to games.

Turning off Log stream metrics also pauses Extra diagnostics until logging resumes. Core reports
unavailable FEC and IDR counts as n/a in the log. Pacing resets count restarts of the playback clock.

## One Lab screen

Open **Settings > Lab** and press Down. The 14 controls and the Stream benchmark button fit on one screen. Use the arrows to move between rows
and columns. Press OK on the remote or Cross on the controller to cycle a value or toggle a switch.
The upper card explains the selected setting. Back returns to the Lab tile.

- The left column selects the engine, playback timing, Stream Health presentation and local logging.
- The right column keeps the six Lab X network and recovery preferences. With Core selected, edits
  here are saved for the next Lab X connection.
- **Restore Lab defaults** asks for confirmation and affects both columns. It selects Lab X,
  turns logging on and hides Stream Health. Pairings, accounts and manual stream values are preserved.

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

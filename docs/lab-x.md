# Hotaru Lab X

This is an unofficial diagnostic build for [issue #55](https://github.com/renjfk/hotaru-webos/issues/55).
The original symptom was a clear PS5 picture that became blocky during camera movement after several minutes.

**Installing this IPK replaces Hotaru.** Both use `com.renjfk.hotaru` and the same configuration file.
Keep a copy of the previous installer. Avoid uninstalling first, since that can erase your pairings.
A same-ID update can still require pairing again. Automatic release checks are disabled in this build.

## Reproduce the packet accounting bug

The pinned submodule stays unchanged. The TV build applies
[`chiaki-lab-x.patch`](../patches/chiaki-lab-x.patch) to its build copy.
After [building the library](../README.md#building-from-source), run the following from the repository root
with a native C compiler. This test uses the real packet counter with single-threaded mutex stubs.

```sh
set -e
for tree in chiaki-ng out/chiaki-lib-build/chiaki-src; do
    cc -std=gnu11 -Wall -Wextra -Werror -I"$tree/lib/include" tests/lab/packetstats.c \
        "$tree/lib/src/packetstats.c" -o out/lab-packetstats
    HOTARU_LAB_FEEDBACK=1 ./out/lab-packetstats
done
```

After establishing index 100, send 101 through 120 and repeat 120. The pinned code reports
`received=21 lost=20` before the loss cap. Lab X reports `received=20 lost=0`.
The test also checks a real gap with a duplicate, a delayed arrival across a reporting boundary and 16-bit wrap.
The corrected estimator allows one extra feedback interval for a gap to fill. It counts each new audio datagram
once. With varying numbers of source units per packet, the remaining missing unit count is an upper bound.

## Compare two sessions on the TV

1. Keep the game, scene, camera motion, codec, resolution, frame rate, requested bitrate and smoothing the same.
   Use **Settings > Lab > Connection > LAN only** if you have a local PIN pairing. Otherwise keep the same
   available route for both sessions and check the LAN or PSN indicator. **Auto** can fall back to PSN.
   **Prefer LAN** can retry locally and asks before switching to PSN.
2. Leave **Packet reordering** on Auto. Longer fixed waits can recover late packets but increase delay.
   Keep **Audio recovery** and **Extra video recovery** fixed. The latter can request a fresh keyframe after
   three decoder rejections or a stall after video submission has started.
3. Start with **Corrected loss reports** on. To compare the legacy estimator, change only that switch and
   reconnect. Lab options apply to the next connection. Switch corrected reports back on after the comparison.
4. **Settings > Lab > Stream Health** takes effect immediately. With **Resume** selected in the
   stream menu, R1 shows it and L1 hides it. Without a controller, use Down and Up. **Set** is the requested
   bitrate. **Video RX** measures incoming video payload over time, which varies with scene content.
   A missing sensor reads `--`. Zone 0 may represent a sensor other than the CPU.
5. **Restore Lab defaults** selects Lab X, resets both columns, enables logging and turns off Stream Health
   and Auto smoothing. It keeps accounts, pairings and manual stream settings.

## Read the results

**Log stream metrics** is on by default. The local file `/tmp/hotaru-labx.log` starts over at 2 MiB.
Turning logging off retains basic build, route, connection, logging status and error markers.
**About > Extra diagnostics** adds input categories and frame timing while logging is on.
Review excerpts before sharing. Never upload the configuration, pairing keys, login details or raw logs.

- `HL cc` compares two estimates on the same input. `a_lost` and `b_lost` are the legacy and corrected
  counts after applying the same cap. Only one version is sent. Check `sent_lost` and `failures` as well.
  These counts describe feedback to the console. They cannot measure Wi-Fi loss independently.
- `HL quality` records the console's reported target when available. Compare its trend with received Mbps,
  `HL audio` and `HL sources`. Check decoder rejections, frame gaps and queue drops separately.
- The initial LG StanbyME observations used an instrumented v0.5.0 build. The comparison also changed routes
  and recovery settings, so it cannot isolate the cause of the bitrate decline. This branch additionally
  includes the later upstream DualSense trigger changes. A new TV comparison is needed for this revision.

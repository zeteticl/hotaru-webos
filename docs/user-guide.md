# User guide

- [Before you start](#before-you-start)
- [Installing](#installing)
- [Preparing the console](#preparing-the-console)
- [Adding a console](#adding-a-console)
- [Playing](#playing)
- [Settings](#settings)
- [Troubleshooting](#troubleshooting)
- [Uninstalling](#uninstalling)

## Before you start

Hotaru is not in the LG Content Store, so the TV has to accept apps from elsewhere. Either:

- **Developer Mode**: install LG's [Developer Mode app](https://webostv.developer.lge.com/develop/getting-started/developer-mode-app)
  from the Content Store, sign in with a free LG developer account, and turn on **Dev Mode Status** (the TV
  restarts) and **Key Server**. A Developer Mode session runs for a limited time: the app shows what is left, and
  **Extend** adds more. If it runs out, Developer Mode turns off and the apps installed with it are uninstalled,
  pairings and all, so extend it in time.
- **Root**: on a rooted TV, the [Homebrew Channel](https://github.com/webosbrew/webos-homebrew-channel) installs and
  keeps apps without Developer Mode's time limit.

You also need a PS5 or PS4, and for playing, a DualShock 4 paired with the TV over Bluetooth (in the TV's Bluetooth
settings; hold Share and PS on the controller until its light flashes). The TV remote drives everything except the
game itself.

## Installing

Download `com.renjfk.hotaru_<version>_arm.ipk` from the
[latest release](https://github.com/renjfk/hotaru-webos/releases/latest), then either:

- **webOS Dev Manager**: install [Dev Manager](https://github.com/webosbrew/dev-manager-desktop) on a computer, add
  the TV with the passphrase shown in its Developer Mode app, and install the `.ipk` from the Apps tab.
- **From this repository** (macOS or Linux with `ssh` and `curl`):

  ```bash
  WEBOS_HOST=<the TV's address> scripts/tv.sh key <passphrase>
  WEBOS_HOST=<the TV's address> scripts/tv.sh install com.renjfk.hotaru_<version>_arm.ipk
  ```

Hotaru then shows up among the TV's apps. Installing a newer `.ipk` the same way updates it.

## Preparing the console

On a **PS5**:

- Settings > System > Remote Play: turn on **Enable Remote Play**
- To start it from Hotaru while it is in rest mode: Settings > System > Power Saving > Features Available in
  Rest Mode: turn on **Stay Connected to the Internet** and **Enable Turning On PS5 from Network**

On a **PS4**:

- Settings > Remote Play Connection Settings: turn on **Enable Remote Play**
- For rest mode: Settings > Power Save Settings > Set Features Available in Rest Mode: turn on **Stay Connected to
  the Internet** and **Enable Turning On PS4 from Network**

## Adding a console

Open Hotaru and choose **Add a console** (the + tile on Home). There are two ways in; a console added both
ways for the same PSN account stays one console that uses the local network first. A console is paired per PSN
account, so two players on one console get a tile each.

**With the console's PIN** (on the same network as the TV):

1. Pick the console kind.
2. The account to pair it with: with none stored the app asks for your PSN account ID, which pairing needs, and
   you sign in with your phone (below) or type it. With two or more accounts stored, choose one on the account
   step, or add another.
3. The address: when the app finds the console on the network it is filled in already; otherwise the start of it
   is (most homes are one network) and you type the rest. The console shows it under Settings > Network > Connection
   Status.
4. On the console, open Settings > System > Remote Play > **Link Device** and type the 8-digit PIN it shows, with
   the number pad or the remote's number keys. The PIN is valid for 5 minutes.

**With your PSN account** (works from anywhere and finds every console on the account):

1. Scan the QR code with your phone and sign in to PlayStation Network.
2. The last page stays blank: its address bar holds `...redirect?code=...`. Type the part after `code=` into the
   field (the on-screen keyboard, or a USB keyboard plugged into the TV) and choose **Link**. On the on-screen
   keyboard, **L2** or **R2** switches between capitals and small letters, like its **ABC** key.
3. The consoles on the account are added. A console you also paired with its PIN for that same account joins it.

## Two players, one console

A console is paired per PSN account. To let someone else play on the same console, sign their account in under
Settings > PSN account > **Add a PSN account**, then pair the console again with its PIN while their account is
chosen. Home then has a tile for each account, with that account's PSN avatar on it (its initials until the picture
has been fetched). The picture is fetched when the account signs in; after a change on PSN, Settings > PSN account >
**Refresh consoles** fetches it again. Start Remote Play on a tile starts the session as that player. Signing out of
one account drops only its PSN-found consoles: pairings made with a PIN keep their keys.

## Playing

Pick a console on Home: the line under its name says whether it is **ready**, in **rest mode** (Start Remote Play
wakes it first), or **not on this network** (it then plays over PSN if it has that route). Choose **Start Remote
Play**.

While playing, open the stream menu with the TV remote's **Back** or the controller's **Share + Options**.
Use **Create + Options** on a DualSense, **Select + Start** on a DualShock 3 or **Capture + Plus** on a
Switch Pro Controller. Back or Circle closes the menu.

- Under the console name, check the session clock, received video rate and frame rate.
  Left/Right moves between cards. L1/R1 changes a value. Without a controller, use Up/Down on the remote.
  Changing video quality restarts the stream when you close the menu.
- Select **Controller** with OK or Cross, or tap above **Feedback**. Highlight a touch mode or
  **Touchpad Debug** with Left/Right and press OK or Cross, or tap the card. **Done** returns to the
  stream menu. Back or Circle returns to the game. Release the touchpad before trying the new mode.
  The **Feedback** row controls rumble and supported trigger effects.
- Press Cross on **Resume** to keep playing. On **Disconnect**, check whether the console will stay on
  or enter rest mode before pressing Cross. Hotaru remembers that preference.

A console that asks for its user's login passcode shows a 4-digit passcode sheet while connecting.

On Home, the D-pad or the left stick moves, Cross selects, Circle goes back, and L1/R1 switch between Consoles and
Settings. The TV remote's arrows, OK and Back do the same.

## Settings

- **Stream** offers three SDR presets based on the StanbyME Full Test. Each selects 60 fps, **Smooth playback**
  at 100 ms, **Improved frame pacing #49** on and **Adaptive smoothing #52** off. Your streaming engine and
  connection route stay as selected in Lab. The bitrate is a target. Actual traffic varies with the scene.
  - **720p60** uses H.264 at 10 Mbps. It replaces Data saver and has the same target as Balanced.
  - **Balanced** uses H.265 at 1080p60 and 10 Mbps. This is the default on a new installation.
  - **High quality** keeps 1080p60 and H.265, raising the target to 20 Mbps for fast motion.
    If playback stutters, try Balanced.
  - **Custom** adds Quality and Bitrate below Smooth playback. Preset, Codec and Smooth playback stay
    in place when you edit values. Selecting a preset replaces the
    video and pacing settings, including HDR. Older 8, 15 and 30 Mbps configurations keep their values and
    appear as Custom until you choose a preset. To keep a target below 10 Mbps, set it in Custom.
  - **Codec** also offers HDR on a compatible PS5 and TV. A PS4 always sends H.264 SDR. On a TV with only the
    older media API, all three presets use H.264 SDR. You can adjust Smooth playback separately or choose
    Auto to adapt the buffering up to 200 ms. Turning smoothing off disables adaptive smoothing and
    leaves frame pacing #49 inactive until buffering resumes.
- **Controller** shows the active pad, rumble and touchpad settings. Enabling rumble gives a short buzz.
  Under **Touch mode**, choose **Native** to send all touches, **Smart** for swipes and presses without
  light taps, **On press** (default) for finger positions only while pressing down, or **Click only** for
  the physical button alone. An older **Touchpad** setting of off becomes **Click only**.
  Try **Touchpad check** before connecting. A supported pad can report two fingers, left and right swipes
  and the position of a click. Each game decides how to use them.
  A DualSense works for every stick and trigger and every button but Mute. On webOS 6 it cannot
  rumble and only its touchpad click reaches the console; on webOS 11 it rumbles, and its touches, its click and its
  motion (gyro aiming, in games that offer it) reach the console too. On webOS 11 a PS5 game's adaptive trigger effects
  (the resistance in L2 and R2) play on the DualSense too, over Bluetooth and USB; on webOS 6 they do not, as the
  TV gives the app no way to send them. The Rumble setting turns them off with the rumble, and the PS5's own
  trigger effect intensity (Settings > Accessories > Controllers) applies: Off turns them off, Weak and Medium
  make them softer. A DualShock 4 rumbles and its touchpad works. A DualShock 3 plays with every button, both sticks,
  its D-pad and its analog L2/R2, but it has no touchpad and no rumble, and Select + Start opens the menu over the game.
  A Switch Pro Controller works too, mapped by position as on a PlayStation pad (B is Cross, A Circle, Y Square, X
  Triangle); ZL and ZR count as fully pressed triggers, Minus is the touchpad click and Capture + Plus opens the menu
  over the game. Its battery shows as a rough level (its driver reports Full, High, Normal or Low, not a percentage).
  During a game, a pill at the top of the picture shows the controller's battery level when it reaches 20% and
  10%, and again every 2 minutes below 10%; not while the controller charges. A DualShock 4 reports its level in
  steps of 10%, a DualSense in steps of 10% from 5%.
  With two controllers on, a PlayStation one is used and the other waits; it takes over when the first is
  turned off, also during a game, and hands back when that one is on again.
  A PS5 sends its vibration as DualSense haptics; Hotaru plays them on the controller's rumble motors, so they feel
  coarser than on the console.
- **PSN account**: one row per linked account, with how many consoles each has. Cross on one opens **Refresh
  consoles** (lists that account's consoles again, adding the new ones to Home, and fetches its avatar again) and
  **Sign out**; **Add a PSN account** signs in another one next to it.
- **Log** keeps up to 240 recent events. Times show minutes and seconds since launch.
  Drag, move the right stick, or use Up and Down to scroll. Tap **Use compact text** to see more lines
  or **Use larger text** to read from further away. With the Log panel focused, OK or Cross changes
  the size. The app opens with larger text on each launch.
- **About** shows the version, the network and **Extra diagnostics**. When **Log stream metrics** is
  enabled, this adds [input counts and frame timing](lab-x2.md#log-size-and-diagnostics) on the TV.
- **Lab** puts engine selection, playback options, Stream Health and Lab X networking on one screen.
  Use arrows to move through the grid, then press OK or Cross to change the highlighted value.
  Try [UI performance and monitoring](lab-x2.md#ui-performance-and-monitoring) for menu lag and
  [Stream benchmark](lab-x2.md#stream-benchmark) to compare PS5 profiles on LAN.
  Use a safe single-player scene. You can play during the test. Move either stick to override its
  automatic movement and release it to resume. A short Circle press reaches the game on release.
  Hold **Circle**, the remote's **Back** or **Hold to cancel** for **1.2 seconds** to stop the test.
  Switching away from Hotaru stops the test immediately.
  Test runs are temporary. Only confirm **Save settings** to replace your stream settings.

## Troubleshooting

- **The console is not found**: the TV and the console must be on the same network for the PIN way; check the
  console's Remote Play setting. Away from home, add it with your PSN account.
- **The same console appears twice**: it is paired for two PSN accounts. Each tile plays as the account on it;
  forget the one you do not need from its options button.
- **It does not wake up**: check the rest mode settings above. A console that is fully off cannot be woken.
- **"Remote Play is already in use"**: the console keeps a finished session for a few seconds; the app retries on
  its own.
- **The picture stutters**: connect the TV with an Ethernet cable if you can: TV Wi-Fi can pause for a moment
  several times a second, which no setting fully hides. On Wi-Fi, raise Smooth playback or lower the bitrate.
- **A controller's buttons are wrong**. Report the controller model, connection type and which actions
  you expected and saw. Extra diagnostics records input categories without raw key values.
- **The touchpad triggers an unexpected action**. Enable [Touchpad Debug](lab-x2.md#check-a-gesture)
  in **Settings > Controller** or the stream menu's **Controller** card. Compare what the TV reports
  with the clicks and finger positions Hotaru sends to the engine. The overlay writes no touch data
  to the log. If the TV reports no finger positions, changing modes cannot add them.
- **Reporting a stream issue**. Enable **Settings > Lab > Log stream metrics** and reproduce the problem.
  `scripts/tv.sh save` copies `/tmp/hotaru-labx.log` from the TV. Review the
  [diagnostic fields](lab-x.md#read-the-results) and share only relevant, redacted measurements.

## Uninstalling

Remove Hotaru from the TV's app list (or from Dev Manager). Its settings, pairings and PSN sign-in go with it.

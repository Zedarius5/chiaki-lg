# chiaki-lg (Danny's fork) — handoff notes

PS5 Remote Play on an LG webOS TV. This is a native C app that wraps the
**chiaki-ng** protocol library (`lib/` from https://github.com/streetpea/chiaki-ng)
and uses **SS4S** (https://github.com/mariotaku/ss4s) for hardware decoding
through LG's NDL. Fork: `Zedarius5/chiaki-lg`. Upstream: `TacticalBill/chiaki-lg`.

All work so far is on branch **`connection-fixes`**. Nothing is merged to `main`.

## Danny's setup

- **TV:** LG webOS, Developer Mode + Homebrew Channel, not rooted. IP `192.168.2.140`.
  Dev Manager's terminal runs as user `prisoner`.
- **PS5:** "Zedstation 5", IP `192.168.2.137`, registered through chiaki-ng on a Mac.
  chiaki-ng on the Mac streams fine.
- **Controller:** DualSense paired to the TV over Bluetooth. The TV kernel has
  no `hid-playstation`, so it goes through **generic HID with gamepad
  numbering**. In the log it appears as a Sony device (054c:0ce6) whose buttons
  start at BTN_GAMEPAD (0x130) in Sony report order. The app reads it through
  `/dev/input/event*` and grabs it exclusively (EVIOCGRAB).
- **Raw HID:** confirmed open read/write from inside the app:
  `/dev/hidraw1 "DualSense Wireless Controller" bus=5 (BT) 054c:0ce6`.
  (`/dev/hidraw0` is the LG Magic Remote, "LGE MR20".)
- **Config:** `/media/developer/apps/usr/palm/applications/org.homebrew.chiaki/config.json`
  holds the PS5 keys. Never print or log the key values.
  Danny's config asked for 3840x2160. 1080p is recommended.
- **Log:** `/tmp/chiaki.log`, recreated on every launch.
  Useful greps: `INPUT`, `HIDRAW`, `Session quit`, `WAKEUP`.

## Building

GitHub Actions builds the `.ipk` on every push (`.github/workflows/build.yml`).
Get it from the run's **Artifacts** (`chiaki-lg-ipk`, which includes
SHA256SUMS). Pushing a `v*` tag also publishes a GitHub Release.

- The workflow installs `protoc` (chiaki-ng needs it; upstream's README doesn't
  say so), nanopb/protobuf from pip, `@webos-tools/cli` (ares-package), and the
  webOS toolchain
  (`openlgtv/buildroot-nc4 .../arm-webos-linux-gnueabi_sdk-buildroot-x86_64.tar.gz`
  followed by `relocate-sdk.sh`).
- Dependencies are cached in `/tmp/webos-staging`, and the cache is saved even
  when a build fails.
- `build-webos.sh` falls back to GitHub when miniupnp.tuxfamily.org is down.
- A build takes about 3 minutes with a warm cache and about 4 minutes cold.

**Local install from the Mac (the reason for switching to Claude Code):**
install ares-cli (`npm i -g @webos-tools/cli`), run `ares-setup-device` with
the TV at `192.168.2.140`, then
`ares-install --device <name> org.homebrew.chiaki_*.ipk`. Read the log with
`ares-shell --device <name> -- "grep INPUT /tmp/chiaki.log"`.
Danny should back up `config.json` before reinstalling, because webOS may
clear the app folder.

## What has been changed on `connection-fixes` (oldest first)

1. **Import bug:** `parse_qt_bytearray` stopped at the first `)`, but random
   key bytes can contain a raw `)`. It now reads to the last `)` and accepts
   values that Qt wrapped in quotes. Keys are no longer logged, only their
   lengths.
2. **Reconnect loop:** connections that the PS5 refuses (RP in use, ctrl
   refused, version mismatch, regist failed, session request unknown) no
   longer retry forever. Attempts that never produce video are capped at 3,
   and a plain-language message is shown with `ui_render_message()`.
   Back/Home work on every screen. Wakeup is skipped when port 9295 is
   already open, because PSN cloud wakeup opens its own RP session and then
   collides with ours ("already in use").
3. **Security:** PSN HTTPS calls had certificate verification turned off.
   They now verify and pass `CURLOPT_CAINFO` explicitly (libcurl ignores
   `CURL_CA_BUNDLE`). PSN response bodies and per-session key material are
   no longer logged.
4. **CI workflow** plus version bump to 0.1.3.
5. **Controller layouts** (`src/input.c`, `PadLayout`):
   - `STANDARD`: hid-sony / hid-playstation / xpad. Right stick on RX/RY,
     L2/R2 on Z/RZ.
   - `XBOX_WEBOS`: the original author's Xbox controller. Right stick on
     Z/RZ, triggers on ABS_GAS/ABS_BRAKE.
   - `SONY_GENERIC`: generic HID with `btn_base` 0x130 (gamepad numbering,
     detected by Sony vendor + BTN_C/BTN_Z) or 0x120 (joystick numbering).
     Buttons in Sony report order: Square, Cross, Circle, Triangle, L1, R1,
     L2, R2, Create, Options, L3, R3, PS, Touchpad, Mute. Right stick on
     Z/RZ, L2/R2 on RX/RY. **Danny confirmed this mapping works.**
   - Every device is always logged with the reason it was accepted or skipped.
6. **Input path:** all queued evdev events are drained on each wakeup, and
   the hidraw access probe is logged (`[HIDRAW]`).
7. **Connection errors:** any remote or controller button closes the
   message, and the app returns to the launcher instead of exiting. The video
   decoder is reopened and the connect info rebuilt, so settings changes take
   effect. Outside a stream the gamepad drives the menus (D-pad = arrows,
   Cross = Enter, Circle = Escape) via `SDL_PushEvent` from the input thread.
8. **Latest commit, `02cff3f`, NOT tested on the TV yet:**
   - **Sticky sticks fix:** the change in step 6 also sent only one state per
     SYN_REPORT, and Danny then saw the stick "stay held" after release.
     The likely cause: chiaki's feedback sender sends stick state as
     unconfirmed packets and only resends every 200 ms
     (`FEEDBACK_STATE_TIMEOUT_MAX_MS`), so losing the single "released"
     packet leaves the PS5 steering. The fix goes back to sending after
     every event, keeping the drain.
   - Controller rescans now happen on inotify events for `/dev/input`, not
     every 2 s on the input thread, which could stall input.
   - `input_init()` moved before the first launcher, so the controller works
     in the menus from launch.
   - Remote Back, or **L1+R1+L3+R3**, during a stream ends it and returns to
     the main menu without putting the PS5 to sleep. Home closes the app.

**First thing to do:** check that `02cff3f` built (GitHub Actions), install it,
and have Danny confirm three things: sticks no longer stick, the controller
works in the menus from launch, and Back / L1+R1+L3+R3 return to the menu.

## Next feature: adaptive triggers and rumble (planned, not started)

Why the triggers don't work now: `ChiakiConnectInfo.enable_dualsense` is
never set, so the PS5 thinks the pad is a DS4 and sends no trigger effects.
`CHIAKI_EVENT_RUMBLE` is also ignored in `session_event_cb`.

Plan:
- Set `info.enable_dualsense = true` when a DualSense hidraw device is
  present. Leave it off for Xbox pads.
- Handle these events (copy chiaki-ng `gui/src/streamsession.cpp` around the
  `CHIAKI_EVENT_HAPTIC_INTENSITY` case):
  - `TRIGGER_EFFECTS`: `type_left/right` plus 10 bytes each. Ignore while
    trigger intensity is Off.
  - `TRIGGER_INTENSITY`: Off → -1, Strong → 0x00, Medium → 0x60, Weak → 0x90.
  - `HAPTIC_INTENSITY`: rumble multiplier 0 / 1.0 / 0.5 / 0.33.
  - `RUMBLE`: left = low-frequency motor, right = high-frequency.
  - `LED_COLOR` and `PLAYER_INDEX`: optional.
  - Intensity byte = trigger_intensity | rumble_intensity. It goes in
    effects-state byte 36, with valid_flag1 |= 0x40.
- **Haptics:** `chiaki_session_set_haptics_sink`. Frames are stereo int16.
  chiaki-ng's BT fallback averages abs(sample)*2 per channel, ignores values
  under 100, and uses the result as 16-bit rumble. Rate-limit output reports
  (for example ≥30 ms apart, only on change) so Bluetooth isn't flooded.
- **Output report (Bluetooth), 78 bytes:**
  - `[0]=0x31`, `[1]=seq<<4`, `[2]=0x10` (tag), then the 47-byte "common"
    block, 24 reserved bytes, and a CRC32 (little-endian) in the last 4 bytes.
  - The CRC is standard CRC32 over a seed byte `0xA2` followed by bytes 0..73.
  - Common block offsets (same as SDL's `DS5EffectsState_t`, without the
    report id):
    - 0 valid_flag0 (0x01 rumble compat, 0x02 haptics select, 0x04 right
      trigger, 0x08 left trigger)
    - 1 valid_flag1
    - 2 right motor, 3 left motor
    - 10..20 right trigger effect (type + 10), 21..31 left trigger effect
    - 38 valid_flag2 (0x04 = compatible vibration v2)
    - 44..46 lightbar RGB
  - To clear the triggers, send type 0x05 with zeros. Do this on stream end
    and app exit.
- **BIG CAVEAT:** writing a 0x31 report, or reading feature report 0x05,
  switches the DualSense to "enhanced" Bluetooth reports. The kernel's
  generic HID driver can't parse those, so **evdev input will go silent**.
  Input then has to be read from hidraw as well:
  - BT input report 0x31, payload from byte 2: x, y, rx, ry, z(L2), rz(R2),
    seq, buttons[4]
  - buttons[0] low nibble = hat (8 = neutral), bits 4–7 Square/Cross/Circle/Triangle
  - buttons[1]: L1, R1, L2, R2, Create, Options, L3, R3
  - buttons[2]: PS, Touchpad, Mute
  - Then gyro/accel/touch, if wanted later.

  Keep the evdev node grabbed (so webOS ignores it) but ignore its events
  while the hidraw path is active. Put the hidraw fd into the existing
  `select()` in `evdev_reader`. On disconnect, reset the triggers.
- References:
  - chiaki-ng `gui/src/controllermanager.cpp` (`SetTriggerEffects`,
    `SetDualSenseRumble`, `DS5EffectsState_t`)
  - Linux `drivers/hid/hid-playstation.c`
  - SDL `src/joystick/hidapi/SDL_hidapi_ps5.c`

## Other notes and known issues

- **Lag:** the biggest wins are outside the code. Use TV Game Mode / Game
  Optimizer, 1080p instead of 4K, and a wired PS5. The in-app stats overlay
  (UP on the remote) shows video latency.
- **PSN cloud wakeup** (`psn_refresh_token`) is optional. Local UDP wakeup
  works. Danny was advised to leave the token empty.
- Built-in UI font is 5x7 ASCII only, so no Unicode in on-screen text.
- Local syntax check without the toolchain: headers for SDL 2.30, json-c 0.17,
  curl 8.7.1, ss4s and chiaki-ng `lib/include` plus small OpenSSL stubs are
  enough for `gcc -fsyntax-only`. `input.c` has unit-style tests that
  `#include` it with stubbed chiaki/SDL functions (mapping, batching, menu keys).
- Pre-existing compiler warnings (not ours): COL_* comma macros in `ui.c`,
  misleading indentation near main.c:651, unused `rc`, the
  `chiaki_base64_decode` sign mismatch, and the
  `chiaki_session_set_video_sample_cb` pointer type.
- Possible later step: open a PR from `connection-fixes` to `TacticalBill/chiaki-lg`.

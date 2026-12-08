# chiaki-lg (Danny's fork) — handoff notes

PS5 Remote Play on an LG webOS TV. This is a native C app that wraps the
**chiaki-ng** protocol library (`lib/` from https://github.com/streetpea/chiaki-ng)
and uses **SS4S** (https://github.com/mariotaku/ss4s) for hardware decoding
through LG's NDL. Fork: `Zedarius5/chiaki-lg`. Upstream: `TacticalBill/chiaki-lg`.

All work so far is on branch **`connection-fixes`**. Nothing is merged to `main`.

## Danny's setup

- **TV:** LG webOS, Developer Mode + Homebrew Channel, not rooted. IP `192.168.2.147` (was .140 before Dec 2026; DHCP can move it - update with `ares-setup-device --modify lgtv --info "host=<ip>"`).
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

**Local install from the Mac:** the ares device `lgtv`
(`prisoner@192.168.2.147:9922`) is set up. Download the CI artifact with
`gh run download <id> --name chiaki-lg-ipk --dir build-artifacts`, check it
against `SHA256SUMS.txt`, then `ares-install --device lgtv <ipk>`. The config
has survived every install so far; a backup is in `tv-backup/` (local only,
holds keys, excluded via `.git/info/exclude`).

If the TV's IP changes, run `tools/find-tv.sh`: it scans the Mac's /24 for
port 9922, recognises the TV by its SSH host key (saved in
`tv-backup/tv_hostkey`), and updates the ares device and known_hosts.
`tools/tv.sh '<cmd>'` runs a command on the TV at the ares device's address.

`ares-shell` and `ares-pull` do NOT work with the TV profile. Read logs over
ssh instead: `ssh -o HostKeyAlgorithms=+ssh-rsa -o PubkeyAcceptedAlgorithms=+ssh-rsa
-p 9922 prisoner@192.168.2.147 "grep CONNECT /tmp/chiaki.log"` with key
`~/.ssh/lgtv_webos`. The key has a passphrase: Danny runs
`ssh-add -t 8h ~/.ssh/lgtv_webos` himself, then BatchMode ssh works.
The prisoner jail can't see the controller's hidraw node, so DualSense
probing has to happen inside the app.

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
8. `02cff3f`: sticky-sticks fix, inotify rescans, controller in menus from
   launch, Back / L1+R1+L3+R3 return to the menu. **Confirmed on the TV.**
9. webOS Back key: the app sets `SDL_WEBOS_ACCESS_POLICY_KEYS_BACK` before
   `SDL_Init` (otherwise webOS closes the app), and Back arrives as scancode
   482 (`ui_is_back_key()` in `ui.h`). Exit from the main screen needs a
   second Back press. The keyboard pop-up came from `SDL_StartTextInput`.
   **Confirmed working.**
10. DualSense rumble / adaptive triggers (`src/dualsense.c`, DualSense
    section of `src/input.c`): BT output report 0x31, writer thread,
    feature reads 0x20 + 0x05 to switch the pad to full reports, input then
    parsed from hidraw. **Behind the "DualSense Effects (beta)" setting, off
    by default**, because on the TV it froze controls/video once rumble
    started. `f756c7d` contains it (no blocking in the haptics callback, no
    syscalls under the mutex, rumble at most every 60 ms and only on change)
    but is NOT confirmed. Next: get a log with the setting on
    (`grep DS /tmp/chiaki.log`; the stats line has writes, slowest write
    and dropped haptics frames). Suspect: Bluetooth traffic starving the
    TV's shared Wi-Fi/BT radio.
11. `f756c7d`, **connection checklist** (NOT tested on the TV yet):
    `src/discover.c` finds the console by MAC (chiaki discovery service,
    broadcast on every interface) and saves a new IP to config.json. The
    connect screen is now a checklist (`ui_render_steps`): Find, Wake,
    Remote Play ready, Log in, Receive video, each with a real status. Every
    change is logged as `[CONNECT]`.

12. **Rumble test** (Settings > DualSense Rumble Test, `ui_run_rumble_test()` in
    `ui.c`, `DS_TESTS` in `input.c`): runs one pattern at a time (light bar,
    one rumble, rumble at 1/4/16/60 per second, same strength, Linux-driver
    layout without the 0x40 intensity flag, old-firmware layout) for 30 s or
    until the controller goes silent. Logs `[RTEST]`, the last 8 reports sent
    before a freeze (relative to the last input report), and whether the
    controller still answers a feature request afterwards. Driven by the
    remote; the controller doesn't move the menus while the screen is open.
    **Results (7 Dec 2026, TV kernel 4.4.84, MediaTek btmtk_usb):**
    - No report ever had a visible effect: no light bar colour, no rumble,
      at any rate, in any layout. Writes "succeed" in 0-1 ms. The feature
      reads 0x20/0x05 work and switch the pad to full reports.
    - Reports close together kill the controller: 60/s froze it within
      about a second; two reports 1 ms apart (the test's last report and
      its "motors off" report) froze it right after tests that had passed
      at 1/s and 4/s. Afterwards it doesn't answer a feature request
      either (EIO after 5 s), so the link to it is dead until it is turned
      off and on. 1/s and 4/s on their own survived 30 s.
    - Likely cause: the TV's Bluetooth stack mangles or drops the 78-byte
      output reports (no effect) and chokes when they come fast. Not
      fixable from the app as far as we know. Keep "DualSense Effects" off.
    - Known test-screen quirk: the "motors off" report is sent 1 ms after
      the last test report, which itself freezes the pad; the "same
      strength" and "old firmware" runs started on an already frozen pad.

**First thing to do:** install `f756c7d`, check the checklist against a
wrong saved IP and a sleeping PS5, then retest DualSense effects with the
setting on and read the `[DS]` lines.

DualSense protocol references: chiaki-ng `gui/src/controllermanager.cpp`,
Linux `drivers/hid/hid-playstation.c`, SDL `SDL_hidapi_ps5.c`. Writing a
0x31 report or reading feature 0x05 switches the pad to full reports that
the TV's generic HID driver can't parse, so evdev goes quiet and input must
come from hidraw.

## Wanted later: 5.1 surround

Danny would like 5.1 (or whatever the TV can output). chiaki-ng already asks
for it: the LaunchSpec in the log says `"audioChannels":"5.1"`. Not yet known
what the PS5 actually sends: `src/audio.c` logs the header
(`[AUDIO/SS4S] Header: ... ch=`) only at log level info or above. Next steps:
log that line always, check the channel count, then check SS4S/NDL multichannel
output and Opus multistream decoding.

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

# AGENTS.md — Cayin N3Pro (Rockbox hosted port)

This repository is **not** a Rockbox fork. It contains only the files a Rockbox
checkout needs in order to build for the **Cayin N3Pro** DAP (HiByOS / Ingenic
X1000, Linux 3.10.14), plus a `n3pro_port.patch` that applies them to a pristine
tree, and `n3pro_patcher.sh` which builds the flashable `.upt` image.

Base commit the patch was generated against: **`82361230bd`** (Rockbox master,
2026-12-06; `lvgl-ui` merged it on 2026-12-08, commit `38a9b8b41c`).  See "Applying to a newer master" below.

---

## Branch model

Three release lines share this repository:

- **`n3pro-rockbox`** (formerly `main`) — the clean hardware port: target
  drivers, config, keymaps, WPS assets and hardware-level fixes only.  It
  stays minimal — pure hardware porting, no feature work.  **`v1.x` releases
  are tagged from `n3pro-rockbox`.**
- **`n3pro-custom`** (formerly `n3pro`) — the feature integration line:
  everything `n3pro-rockbox` has, plus the Bluetooth work (output, A2DP
  input, menu, reset) and future features built on the ported hardware.
  **`v2.x` releases are tagged from `n3pro-custom`.**  It is always a
  superset of `n3pro-rockbox`.
- **`main`** (formerly `n3pro-lvgl`) — the modern-UI line: everything
  `n3pro-custom` has, with the classic renderer replaced by the touch-first
  LVGL shell (`apps/gui/lvglui/`, `HAVE_LVGL_UI`).  **`v3.x` releases are
  tagged from `main`.**  It is always a superset of `n3pro-custom`.  The
  architecture and the mandatory backend boundary are documented in
  **`docs/lvgl-ui.md`** — read it before touching any `ui_*` file.  Its
  patch adds the `lib/lvgl` submodule as a gitlink only: a tree rebuilt
  from `n3pro_port.patch` needs `git submodule update --init lib/lvgl`
  (v8.4.0) before building.

All code changes are made in a separate rockbox checkout (the working tree),
never directly in this repository — this repo only holds overlay files plus
`n3pro_port.patch`.  The overlay branches are synced per change rather than
merged, so a line's commits here need not descend from the line below it;
the superset statements describe the content, and hold by ancestry between
the rockbox-tree branches in the table below.  Branch mapping:

| rockbox working tree                               | this repository |
|----------------------------------------------------|-----------------|
| `port-newbase` = upstream base + the port commit   | `n3pro-rockbox` |
| `n3pro-newbase` = `port-newbase` + feature work    | `n3pro-custom`  |
| `lvgl-ui` = `n3pro-newbase` + LVGL UI + upstream `82361230bd` | `main`          |

Landing changes on a line (same procedure for both branches):

1. Modify, build (`tools/configure --target=n3pro --type=N && make`) and
   verify on the device in the rockbox tree, on the matching branch.
2. Regenerate the patch: a `# rockbox-base: <commit>` header line (the
   upstream commit the diff is against) followed by
   `git diff --binary origin/master <branch>` → `n3pro_port.patch`.
3. Copy the changed files from the rockbox tree into this repository on the
   matching branch (overlays only — this repo is never a full tree sync).
4. Roundtrip-check the patch: apply it to a pristine checkout of the base
   commit, `git add -A && git write-tree`, and compare the resulting tree
   hash with the rockbox branch's tree.
5. Commit and push the branch here.

Flow rules:

1. **One-way merging**: `n3pro-rockbox` merges INTO `n3pro-custom`; never
   merge or wholesale cherry-pick `n3pro-custom` into `n3pro-rockbox`.  The
   same applies from `n3pro-custom` into `main`.  To promote a general
   improvement (one with no BT-file dependencies) back to `n3pro-rockbox`,
   extract a clean hunk in the rockbox tree, land it on `n3pro-rockbox`, and
   let it flow into `n3pro-custom` with the next merge.
2. **Ownership**: hardware-related fixes (volume model, wheel, power, USB,
   display) belong on `n3pro-rockbox` and must be merged down promptly; code
   that depends on the Bluetooth feature files (`apps/bluetooth.c`,
   `apps/menus/bluetooth_menu.c`, the `n3pro-bluetooth.c` /
   `n3pro-bt-input.c` target drivers, `firmware/export/bt_input.h`,
   BT-aware tube logic) stays on `n3pro-custom` only.
3. **Merge `n3pro-rockbox` into `n3pro-custom` after every `n3pro-rockbox`
   release** — do not let the lines diverge, or the shared files
   (`hibylinux_codec.c`, `cayin-n3pro.c`, `apps/lang/*.lang`) accumulate
   conflicts.

Working procedure for a `n3pro-rockbox` → `n3pro-custom` merge (the real
merge happens in the rockbox tree, not here):

1. In the rockbox tree, bring `port-newbase` (= `n3pro-rockbox`'s content
   on the upstream base) up to date, then `git merge` it into
   `n3pro-newbase` and resolve the conflicts there once.
2. Rebuild (`tools/configure --target=n3pro --type=N && make`) and verify
   on the device.
3. Land `n3pro-newbase` here with the "Landing changes" procedure above.

Releases: CI builds whatever commit a release tag points at (it reads the
patch header for the rockbox base).  It runs only when a release is
published or via a manual `workflow_dispatch` — pushing a branch does not
build.  Artifacts go to the triggering release and to that line's rolling
channel (`n3pro-rockbox` → `v1.x`, `n3pro-custom` → `v2.x`, `main` →
`v3.x`).  Upgrading v1 → v2 (or v2 → v2) is replacing the `.rockbox`
folder; the bootloader is unchanged.

---

## Layout

```
firmware/export/config/n3pro.h                     target config (the only model header)
firmware/target/hosted/cayin/n3pro/                 the N3Pro target driver
    button-n3pro.c / button-target.h                keys, touch, scroll wheel, HOME
    lcd-n3pro.c                                     full framebuffer driver (32bpp panel,
                                                      beam-chased tear-free updates)
    usb-n3pro.c                                     full USB driver (vendor android_usb gadget,
                                                      mass storage / charge / ADB / USB-DAC)
    powermgmt-n3pro.c                               battery curves (see "Battery")
    led-n3pro.c                                     RGB LED (LP5562 pattern engine)
    cayin-n3pro.c/.h                                tube / output routing housekeeping
    n3pro-bluetooth.c / n3pro-bt-input.c            BT output route + A2DP receive
                                                      (+ n3pro-bt-pcm*.h ALSA hooks)
    n3pro-usb-out.c                                 USB DAC *output* route (uevent listener
                                                      + executor, see the routing section)
    n3pro-usb-pcm.h / n3pro-usb-pcm-hooks.h         USB route contract + ALSA backend hooks
                                                      (private-config open, link-lost)
    n3pro_patcher.sh                                unpack + inject + pack a .upt
apps/keymaps/keymap-n3pro.c                         keymap (scroll wheel + HOME)
apps/gui/lvglui/                                     the LVGL UI (main line only):
                                                     screens (ui_shell/ui_library/ui_player/
                                                     ui_control), the stock-UI bridge
                                                     ui_stock.c, shell + job API
                                                     (lvgl_ui.{c,h}), theme, widgets, icons,
                                                     display/input ports, and the backend
                                                     boundary ui_backend.{c,h} (machine-
                                                     checked by tools/n3pro-lvgl-boundary.sh)
                                                     — see docs/lvgl-ui.md before editing
lib/lvgl, lib/lvgl.make, .gitmodules                 LVGL v8.4.0 submodule + build glue
docs/lvgl-ui.md                                      LVGL architecture and the
                                                     backend call-layer rules
apps/wifi_menu.{c,h}, apps/menus/wifi_menu.c         WiFi menu — generic UI over the
                                                      `firmware/export/wifi_hal.h` HAL contract
                                                      (incl. the `HAVE_WIFI_SSH` toggle row:
                                                      label from a per-refresh `pidof sshd`
                                                      cache, never a popen per row draw)
apps/web_control.{c,h}                              web control server (HTTP + WebSocket,
                                                      entered from the WiFi menu)
firmware/target/hosted/cayin/n3pro/n3pro-wifi.c      the n3pro wifi HAL (wpa_cli + vendor scripts)
                                                      + SSH toggle: sets a precomputed SHA-512
                                                      hash of "Rockbox" on the locked root
                                                      account in /etc/shadow, then starts the
                                                      vendor `/bin/sshd -o PermitRootLogin=yes
                                                      -o PasswordAuthentication=yes`
                                                      (ssh-keygen -A first); stop = SIGTERM all
                                                      sshd pids; sshd is also killed on WiFi
                                                      off / reset
web/control/                                        web control frontend; `make zip/fullzip`
                                                      ships it to `.rockbox/web/control`
                                                      (n3pro hook in `tools/buildzip.pl`)
wps/cabbiev2.360x480x16.wps, wps/cabbiev2/*-360x480x16.bmp
tools/…                                             configure/builds.pm entries (patch only)
n3pro_port.patch                                    ALL of the port as a unified diff
```

The LCD and USB drivers are **standalone per-target files**, selected in
`firmware/SOURCES` (the shared `lcd-linuxfb.c` / `usb-hiby.c` are excluded for
`CAYIN_N3PRO` there, exactly like the R1/R3ProII exclusions) — the
`CAYIN_N3PRO` blocks those shared files still carry are dead here (the
standalone drivers provide the symbols) and compile out for every other
target.  The generic debug screen and the
`lcd-target.h` / `system-target.h` / `adc-target.h` headers come from the shared
HiBy directory (`tools/configure` adds `-I target/hosted/hiby` for this target,
like the existing `game_console` include-path precedent).

Everything outside `firmware/target/hosted/cayin/n3pro/`, `n3pro.h`,
`keymap-n3pro.c` and the WPS assets is a **change to shared Rockbox code** and
must obey the rules below.

---

## Golden rules

1. **Never modify shared code without a compile guard.**
   Every change to a file used by other targets must be wrapped in
   `#if defined(CAYIN_N3PRO) … #else … #endif` (or
   `#if (AUDIOHW_CAPS & TUBE_MODE_CAP)` for the tube setting), with the `#else`
   branch byte-identical to upstream.  Shared files touched so far include
   (small, in-place guards following the per-target precedent already in
   those files; the LVGL UI hooks guard the same way with `HAVE_LVGL_UI`):
   `firmware/usb.c`, `firmware/SOURCES`,
   `firmware/target/hosted/hiby/hibylinux_codec.c` / `.h`,
   `firmware/target/hosted/hiby/usb-dac-hiby.c`, `apps/recorder/keyboard.c`,
   `apps/settings{,_list}.c`, `apps/settings.h`, `apps/menus/{sound,settings}_menu.c`,
   `firmware/{sound.c,export/sound.h,export/audiohw.h,export/audiohw_settings.h,export/config.h}`,
   `bootloader/hibyos_linux.c`.
   Bigger subsystems must **not** grow `CAYIN_N3PRO` blocks inside shared
   files: implement them as standalone files under
   `firmware/target/hosted/cayin/n3pro/` and exclude the shared file for
   `CAYIN_N3PRO` in `firmware/SOURCES` — `lcd-n3pro.c` and `usb-n3pro.c` are
   the templates; the `CAYIN_N3PRO` blocks left inside the shared
   `lcd-linuxfb.c` / `usb-hiby.c` are dead code here, and every other
   target still compiles the byte-identical upstream path.
   `usb-dac-hiby.c` is also compiled for
   R1/R3ProII/AP80Max, so breaking its `#else` path is the easiest way to
   regress other players.
   The device runtime is **old**: never call a libm/glibc entry point that
   binds to a newer symbol version than the one shipped.  `powf@GLIBC_2.27`
   (and other 2.27 float libm versions) is **not** on the device; using it
   makes `exec` fail and the launcher turns that into a reboot loop.  Use the
   double `exp`/`log` (old symbols) and check any new math with
   `mipsel-rockbox-linux-gnu-readelf --dyn-syms -W build-n3pro/rockbox.n3pro | grep GLIBC_2.2`.
   The plugin set is enabled for this target by adding `CAYIN_N3PRO` to the
   existing keypad exception in `apps/plugins/SOURCES.app_build` and
   `SUBDIRS.app_build` (next to R1 / R3ProII / AP80Max), which builds the full
   `SOURCES` list plus the sub-directory plugins (games/demos/viewers, Simon
   Tatham's puzzles, ...).  `apps/plugins/lib/keymaps.h` also needs
   `CAYIN_N3PRO_PAD` in the `HAVE_TOUCHSCREEN` `BTN_*` exclusion list, and the
   new 360×480 resolution assets are in `apps/plugins/bitmaps/{native,mono}/SOURCES`
   with small layout blocks in `rockblox.c`, `bubbles.c`, `invadrox.c` and
   `wormlet.c` (`superdom`/`jewels` only needed the bitmap condition).
2. **Reuse upstream, never reinvent.**  Filters use `LANG_FILTER_*`; USB uses the
   stock `usb_audio` setting (`LANG_USB_DAC`) and USB-modes; the wheel uses the
   `HAVE_SCROLLWHEEL`/`BUTTON_SCROLL_FWD|BACK` mechanism (same as AP80Max); the
   LED uses `HAVE_GENERAL_PURPOSE_LED` + `led_hw_*()`.  New identifiers get the
   `N3PRO_*` / `CAYIN_*` / `LANG_TUBE_*` prefix.
3. **Never touch the kernel or the bootloader image.**  The port is hosted: only
   `/usr/bin/hiby_player.sh` (rewritten) and `/usr/bin/bootloader.n3pro` (added)
   change in the rootfs; the stock `hiby_player` binary stays and remains
   selectable from the boot menu.  Flash failures can therefore always be undone
   by flashing the stock `update.upt`.
4. **Keep the model ids consistent** (bump them if upstream claims one):
   `MODEL_NUMBER 126` (`n3pro.h`), configure menu entry `303|n3pro`
   (`target_id 126`), `CAYIN_N3PRO_PAD 81` (`firmware/export/config.h`),
   `TUBE_MODE_CAP (1 << 13)` in `audiohw.h`.
5. **Language ids are positional.**  Inserting/removing entries in
   `apps/lang/english.lang` shifts every later id.  The `.lng` files shipped in
   `rockbox-full.zip` must therefore always match the app; a card with stale
   `.lng` shows wrong menu labels (the classic symptom: the USB / LED entries
   "disappear" because they are mislabelled).  When in doubt, replace the whole
   `.rockbox` from the matching zip.
6. **No dynamic memory allocation unless absolutely necessary.**  This is an
   embedded player, not a desktop: prefer static/global buffers (or `buflib`
   where the rest of Rockbox already uses it) sized at compile time.
   `malloc`/`calloc`/`realloc`/`free` fragment the heap, can fail at runtime
   and are easy to leak where the code never frees — on the device that shows
   up as an unbootable player or a slow death.  Only reach for the heap when an
   API you must use forces it, keep it out of hot paths, and free it
   deterministically.
7. **LVGL screens talk to `ui_backend.c` only.**  On `main`, the screens
   (`ui_shell.c`, `ui_library.c`, `ui_player.c`, `ui_control.c` and the
   house-style `ui_theme.c` / `ui_widgets.c` / `ui_icons.c`) must not
   include Rockbox core headers — engine access goes through `be_*` calls,
   and `sh tools/n3pro-lvgl-boundary.sh` machine-checks the include lists.
   `ui_backend.c` must not include LVGL; `ui_stock.c` is the stock-UI
   bridge (do_menu / option_screen / EQ on LVGL) and, like the
   `lvgl_port_*` files, is the one place the two worlds meet.  Blocking
   stock calls run through `lvgui_run_job()`, and nothing but the GUI
   thread may touch LVGL.  The full contract, recipes and review checklist
   are in `docs/lvgl-ui.md`.

---

## Audio output ownership (exclusive)

**At most one audio output owner may run at a time.**  The shared DSP chain
(`CODEC_IDX_AUDIO`) is single-owner — two decoders calling `dsp_process()`
concurrently crash the player — so every source is mutually exclusive.  The
rule is: *whichever screen you enter owns the output; it stops the others.*
Sources that cannot be stopped safely are refused instead of preempted.

### Owners

- **USB-DAC** — the only fully hard owner: it cannot be stopped from
  software, so every other entry **refuses** (splash) while it is active
  (`usb_audio_get_active()`), and plugging it in **stops** everything else.
- **Bluetooth receive** (`bt_input_active()`) — a hard owner *for the other
  sources* (they refuse rather than tear down the A2DP sink), but *entering*
  it preempts the soft sources.
- **Soft (preemptable) sources** — local playback (*including* the web
  remote, which just drives local playback), the network radio
  (`apps/netfm_stream.c`) and the DLNA renderer (`apps/dlna/`): all have a
  non-blocking stop and preempt each other.

### Matrix (row = starting, column = already running → action)

| start \ running | local | radio | DLNA | BT-in | USB-DAC |
|---|---|---|---|---|---|
| **local / web**  | — | stop radio | refuse | refuse | refuse |
| **radio**        | stop local | — | stop DLNA | refuse | refuse |
| **DLNA**         | stop local | stop radio | — | refuse | refuse |
| **BT-in**        | stop local | stop radio | stop DLNA | — | refuse |
| **USB-DAC plug-in (event)** | stop | stop | stop | stop | — |

Notes:

- *Stop then enter is still exclusive.*  local, radio and DLNA all have a
  non-blocking stop (`audio_stop()`, `netfm_stream_stop()`,
  `dlna_stream_stop()`), so they **preempt each other freely** (whoever starts
  last owns the output).  Only one runs at a time.
- **USB-DAC is the only source that cannot be preempted** (pure hardware):
  while it is active every other entry **refuses** (splash), and plugging it
  in **stops** local / radio / DLNA / BT receive.
- **BT receive** is refused by the others (stopping it means tearing down the
  A2DP sink), but *entering* BT receive stops the soft sources.
- Local playback / web remote preempts the radio but **refuses** DLNA (the
  renderer owns the output while it plays) and the hard inputs
  (BT receive / USB-DAC).

### Bluetooth input vs output (unchanged)

BT receive and BT output are mutually exclusive at the vendor-stack level
(the receive PCM cannot be opened while the earphone-output PCM is routed):
`bt_rx_screen` **refuses** when `bt_audio_output_active()`, and
`bt_output_menu` **refuses** when `bt_input_active()`.  The output-ownership
work above does not touch this.

### Bluetooth output is a FIXED-RATE sink — read this before touching rates

The stock plugin (`btvol` -> `type plug` -> `type softvol` ->
`libasound_module_pcm_bluetooth.so`) is configured **once, when it is
opened**, and rejects later reconfiguration.  `pcm_sink_fixed_rate()`
therefore returns that rate and `pcm_set_frequency()` clamps every request to
it; the DSP is expected to resample everything else.  Every one of the
following has already cost a debugging session:

1. **Never let the engine switch sample rate on this route.**
   `audio_auto_change_frequency()` (HAVE_PLAY_FREQ) posts
   `Q_AUDIO_REMAKE_AUDIO_BUFFER` and sets `filling = STATE_STOPPED` whenever
   the guessed track rate differs from the mixer rate.  With the clamp the
   two can never agree, so the first track change to a different rate (e.g. a
   48 kHz FLAC after a 44.1 kHz one) ends in an endless "stop buffering /
   remake" loop: no `bufopen`, no sound, the audio thread spinning between
   `audio_load_track()` and `buffer_event_finished`.  The guard in
   `apps/playback.c` returns false when `pcm_sink_fixed_rate() != 0`.
   **The wired route has no such clamp**, which is why the symptom is exactly
   "works on the wired output, dies on bluetooth at a track change".
2. **Never route with sample rate 0.**  On a fresh boot nothing has configured
   a rate yet; `n3pro_pcm_reapply_nolock(0)` fails, so both the requested
   device and the fallback stay unconfigured, the router retries every few
   seconds and the status-bar bluetooth icon blinks.  The guard lives in
   `pcm_alsa_switch_playback_device()` (`hw_freq_sampr[HW_FREQ_DEFAULT]`).
3. **The plugin's PCM state is not the link state.**  It reports
   `SND_PCM_STATE_DISCONNECTED` whenever the A2DP stream is idle (and
   `RUNNING` while a dead transport consumes nothing).  Never derive "link
   lost" from `snd_pcm_state()`: doing that makes the router fall back to the
   wired output and auto-route back every couple of seconds.  Use
   `bt_peer_linked()` (kernel ACL / AVRCP input node) and, where money is on
   it, the vendor stack (`/usr/bin/bt-device -i <mac>`, `BT:LIST`).

Working checks, in order, when bluetooth playback misbehaves:

```
aplay -D btvol /tmp/tone.wav        # stock player: proves plugin+transport
/usr/bin/bt-device -i <mac>         # vendor stack's own Connected flag
hcitool con                         # kernel ACL (a ghost can survive here)
ls -l /proc/$(pidof rockbox.n3pro)/fd   # pcmC0D0p = wired, plugin sockets = bt
```

`Slave PCM not usable` in `rblog.txt` (the app's stdout/stderr) means the
vendor transport cannot be configured — the port cannot fix that, and neither
can `aplay`; reconnect / re-pair the earpiece.  Keep in mind that each
`pcm_alsa_bt_probe()`/route attempt opens and closes the vendor PCM, so
retry loops hammer the stack: probe once, not in a loop.

### USB DAC output route (event-driven, automatic)

A USB sound card on the OTG port becomes the wired output automatically --
no setting, no UI.  Kernel uevents (`NETLINK_KOBJECT_UEVENT`, filtered on
`/sound/card`) drive the switch: a raw listener pthread only bumps a
sequence counter, and a Rockbox thread performs the route change exactly
like `bt_route_to_*` (pause -> re-open -> resume), because
`pcm_alsa_switch_playback_device()` must stay off the audio threads.

Routing table (output only; BT input/netfm/DLNA only *use* the wired
output, they are not routing events):

| current | event | target |
|---|---|---|
| INT | USB card add (BT route not active) | **USB** |
| USB | USB card remove | **INT** |
| INT / USB | BT earphones connect | **BT** (preempts) |
| BT | BT link gone | `wired()` = USB when present, else INT |
| USB | PCM `DISCONNECTED` (uevent lost; pump backstop) | **INT** |
| boot | card already plugged | **USB** |

- Card discovery parses `/proc/asound/cards` for the first `USB-Audio`
  driver line and takes its bracketed id; **no DAC name is hardcoded**.
  The bracket field is fixed width, so the padding **must be trimmed** --
  a padded name makes `snd_card_get_index()` fail with
  `pcm_hw.c:...(_snd_pcm_hw_open) Invalid value for card` (-ENODEV).
- `n3pro_usb_write_conf()` (re)generates `/etc/asound-usb.conf` containing
  `pcm.usbvol = type plug -> type hw card <id>`.  The handle is opened with
  `snd_pcm_open_lconf()` against a private config tree (alsa-lib caches the
  global config), so the chain may only use plugin *types*: named PCMs such
  as `plughw:CARD=x` do not resolve in a bare tree.
- Volume: independent domain `global_settings.usb_volume` /
  `usb_volume_set` (same swap model as `bt_volume`), applied entirely by
  the shared 32-bit digital gain (`pcm_set_mixer_volume()`, 50 dB window)
  in `hibylinux_codec.c` -- no softvol control (its registration through
  the private tree proved unreliable).  While the route is active the
  AK4493 hardware volume is bypassed (the register write stays but is
  inert) and that gain carries the whole curve.
- Tube: `cayin_tube_tick()` powers the tube off (`tube_off_now()`) while
  the USB route is active, exactly like the bluetooth route.
- Jack detection: `headphones_inserted()` (button-n3pro.c) reports
  "present" while the USB route is active, so the core never fires
  plug/unplug events and never pauses.  On USB unplug,
  `usb_route_to_internal()` resumes only when a jack is inserted (the
  analogue output needs a load), otherwise playback stays paused.

### Where it lives

- `apps/playback.c` `audio_start_playback` — local playback **stops** the
  radio (`netfm_stream_stop_async()`); **refuses** DLNA / BT / USB (the DLNA
  refusal is mirrored by the `be_playback_allowed()` splash in
  `apps/gui/lvglui/ui_backend.c`).
- `apps/web_control.c` `web_local_playback` — stops the radio;
  **refuses** DLNA / BT / USB.
- `apps/netfm.c` `netfm_play_screen` — stops DLNA + local; **refuses** BT/USB.
- `apps/dlna/dlna.c` `dlna_menu` — stops radio + local (on *every* entry, even
  when the renderer is already up); **refuses** BT/USB.
- `apps/bluetooth.c` `bt_rx_screen` — stops radio + DLNA + local; **refuses**
  USB.  `bt_output_menu` **refuses** only `bt_input_active()` (the vendor stack
  cannot run the receive PCM and the earphone-output PCM at once): Bluetooth
  output is a *route*, so any source — local playback, the radio, DLNA, the
  USB DAC — may connect its audio to the earphones; disconnecting falls back
  to `wired()` — the USB DAC route when a card is present, else `plughw:0,0`.
- USB DAC *output* route (`n3pro-usb-out.c` + `n3pro-usb-pcm-hooks.h`) — a
  route like the bluetooth output, driven by uevents; see the dedicated
  subsection above.
- USB-DAC driver (`firmware/target/hosted/hiby/usb-dac-hiby.c` and the N3Pro
  gadget path) — on plug-in stops local / radio / DLNA / BT.
- Backstop: the netfm and DLNA monitors yield to `bt_input_active()` /
  `usb_audio_get_active()` (e.g. USB-DAC plugged in mid-stream).

The DLNA renderer is a standalone feature under `apps/dlna/` (`dlna_stream.c`
stream engine, `dlna_output.c` GMediaRender output backend, `dlna_playback.c`
decoder host on its own `PCM_MIXER_CHAN_DLNA`); `netfm_playback.c` and
`netfm_stream.c` are **not** modified by it.

---

## Building

The port needs the **MIPS hosted Rockbox toolchain** (`mipsel-rockbox-linux-gnu`,
gcc 9.x + glibc 2.27 sysroot + alsa-lib), built with `tools/rockboxdev.sh`.

```sh
export PATH=$HOME/rockbox-toolchain/bin:$PATH

mkdir build-n3pro build-n3pro-bl
( cd build-n3pro    && ../tools/configure --target=n3pro --type=N && make -j$(nproc) )
( cd build-n3pro-bl && ../tools/configure --target=n3pro --type=B && make -j$(nproc) )

# SD-card payload (app + fonts + langs + theme)
( cd build-n3pro && make fullzip )        # -> rockbox-full.zip
#                                          (also packs web/control -> .rockbox/web)
```

- app output: `rockbox.n3pro`, bootloader output: `bootloader.n3pro`.
- `make zip` (without `full`) omits the fonts — do not ship that one.
- If a hosted build ever fails to link sub-directory plugins (e.g. the
  `sgt-*.rock` puzzles) with `cannot open map file …` or `undefined reference to
  plugin_start`, a stale `build-n3pro/make.dep` is shadowing the sub-dir pattern
  rules: `rm build-n3pro/make.dep` and rebuild.  A fresh build directory is not
  affected.

## Packaging the firmware image

```sh
firmware/target/hosted/cayin/n3pro/n3pro_patcher.sh stock.upt build-n3pro-bl/bootloader.n3pro
# -–unpack / --inject-app / --pack modes are also available
```

Requires `7z`, `genisoimage`, `mtd-utils` (mkfs.ubifs) and
`ubireader_extract_files`.  The patcher preserves the stock kernel md5, rebuilds
the UBIFS rootfs with the N3Pro geometry (`-m 2048 -e 126976 -c 480`) and emits
`<name>_rb.upt` with a corrected `update.txt`.

## Installing (end user)

1. Card formatted **exFAT** (or FAT32 that the updater accepts); extract
   `rockbox-n3pro.zip` to the card root → `.rockbox/`.
2. **Rename the image to `update.upt`** and copy it to the card root — the
   updater only looks for that exact name.
3. Power off, hold **PLAY** while pressing **POWER** → updater v1.1 flashes and
   reboots.  Boot menu: `ROCKBOX` / `TOOLS` / `CAYIN PLAYER` (stock).

## Deploying during development

```sh
adb shell "mount -t vfat /dev/mmcblk0p1 /mnt/sd_0"      # the card is NOT
adb push rockbox.n3pro /mnt/sd_0/.rockbox/rockbox.n3pro # mounted while the
adb shell "sync; reboot"                                # UMS gadget is up
```

- Mounting first matters: without it the push lands in the rootfs shadow
  directory and nothing changes.
- On Windows `adb` may need the libusb backend (`set ADB_LIBUSB=1`), and
  sometimes `adb kill-server` + replug.  The USB-DAC/ADB composite binds the
  ADB interface to generic WinUSB, which the classic backend does not always
  pick up.
- If ADB is unavailable, the bootloader **TOOLS → ADB start** gives a root
  shell, or edit the card from a card reader (`E:\.rockbox\`).

---

### Reading a crash on the device

The LVGL build leaves no readable panic page; the record is the app's stderr
(`/mnt/sd_0/rblog.txt`): `FATAL signal 11 ... pc=... sp=... addr=...` and a
one-frame backtrace that says nothing. To find the caller, temporarily
extend `sig_handler()` (firmware/target/hosted/system-hosted.c) to print
`uc->uc_mcontext.gregs[31]` (ra) and the words above the saved sp that look
like code addresses, deploy, reproduce, then symbolise them with
`$HOME/rockbox-toolchain/bin/mipsel-rockbox-linux-gnu-addr2line -f -e
build-n3pro/rockbox.elf` - the deployed rockbox.n3pro has no local symbols.
Reading `/proc/<pid>/mem` over adb fails and there is no `sendevent`. Remove
the diagnostic before committing.

Trap that cost a day: a static array sized for one key too few (`g_btn_t[3]`
behind four toggle keys in ui_control.c) wrote its press stamp over the next
static, a timer pointer, and the panel then crashed on close deep inside
LVGL (`lv_timer_del` is not NULL/stale safe). When a crash points into one
of LVGL's lists, look for a neighbour write before blaming LVGL.

## Hardware notes (recovered from the stock firmware + kernel)

- **SoC / OS**: Ingenic X1000, Linux 3.10.14, HiByOS.
- **Display**: 360×480 panel.  `/dev/fb0` is **32bpp XRGB8888** with a
  1440-byte stride and the panel is mounted **rotated 180°**.  Rockbox keeps
  its internal 16bpp RGB565 framebuffer and converts/rotates on update
  (`fb_blit_n3pro()` in `lcd-n3pro.c`).  The panel is scanned straight out
  of the framebuffer at **60 Hz with no blanking interval** (pixclock 96450
  ps, zero sync margins), and the kernel fbdev can neither page-flip
  (`yres_virtual` is clamped to `yres`; `FBIOPAN_DISPLAY` is a no-op) nor
  `FBIO_WAITFORVSYNC`.  Writing the visible buffer therefore tears unless it
  is synchronised: the panel TE signal is wired to a GPIO that the kernel
  counts as the **`slcd_vsync` interrupt (~60 Hz)**, so `lcd-n3pro.c` locks
  onto that counter via `/proc/interrupts` (sleep until the predicted edge,
  then a ~1 ms tight poll) and blits **in scan order**, which runs ahead of
  the beam (~9 ms/frame vs 35 µs/row) — tear-free.  Only updates ≥ 1/8 of
  the screen are synchronised; without the sync source the code falls back
  to unsynchronised writes.  The framebuffer may read as all zeros once the
  backlight is off (the panel latches the image), so idle screenshots are
  unreliable.
- **Audio**: dual AK4493 on ALSA card 0 (`n3pro-ak4493-i2s`).  Digital filter:
  ALSA `AK4493 Digital Filter` (5 modes) + `Digital Filter`.  The output stage
  carries **two JAN6418 subminiature tubes**; *Tube Mode* is the operating mode
  of those tubes — transistor (tubes off), triode or ultra-linear (the two
  wiring/tap configurations).  It is a **two-step** operation: power the tubes
  via sysfs `timbre_select` first, then select triode/ultra-linear with the gated
  ALSA control `Timbre Tube Mode`.  `cayin-n3pro.c` powers the tubes only while
  playing **on the 3.5 mm single-ended headphone output** and switches them off
  10 s after pause (via the button tick); line out and the 4.4 mm balanced output
  force the transistor stage, exactly like the stock firmware.
- **Jacks / output routing**: the N3Pro has three separate output jacks, each
  with its own `/sys/class/switch/{headset,lineout,balance}/state` switch.
  `hiby_has_valid_output()` (`hibylinux_codec.c`) reads all three and returns the
  value written to the AK4493 `Output Port Switch` mixer control, using the stock
  player's own mapping: `0 spdif, 1 lineout, 2 headset, 3 balance, 4 i2s`
  (recovered from the routing table embedded in `hiby_player`).  Priority:
  balanced > headset > line out.  Note the kernel's `get` for that control always
  returns 0, so it can only be verified by routing/looking at the mute GPIOs.
- **Volume**: rotary encoder `sa-ring-keys` emitting `KEY_LEFT`/`KEY_RIGHT`; each
  detent is a press+release ~20 µs apart, so it is wired to the scroll wheel
  (`HAVE_SCROLLWHEEL`), not to plain buttons.
- **Touch**: GT9XX (type B multitouch); the bottom-front HOME key reports
  `KEY_MENU` and maps to `BUTTON_HOME`.
- **LED**: TI LP5562 behind a custom kernel pattern engine.  The per-channel
  `/sys/class/leds/{R,G,B,W}/brightness` files do nothing; write a preset to
  `/sys/bus/i2c/devices/1-0030/led_pattern`:
  `0 off, 1 yellow-green, 2 green, 3 blue, 4 purple, 5 white, 6 red breathing,
  7 red solid`.  Charge = 6 → 7; playback colour by sample rate.
- **USB**: the vendor `android_usb` sysfs gadget (`/sys/class/android_usb/android0`),
  *not* configfs (configfs only exposes `ecm.0` on this kernel).  Host-PCM goes
  through the vendor char device `/dev/uac_sa` (`functions=uac_sa`, or the
  composites `uac_sa,mass_storage` / `uac_sa,adb`; `uac_sa` must be first, its
  audio interfaces are hard-coded 0/1).  `enable=0 → write functions → enable=1`
  is mandatory.  Two vendor daemons interfere and are dealt with:
  `sys_server` drives the same gadget (`killall` on init) and `adbd` must be
  restarted after every function-list change (the vendor `adbserver.sh` loop
  respawns it).  A dumb charger never enumerates, so `state` containing
  `CONFIGURED` distinguishes a host from a charger.
- **Battery**: the gauge percentage comes from the kernel fuel gauge
  (`/sys/class/power_supply/battery/capacity`, `PERCENTAGE_MEASURE`) — it needs
  **no calibration**; `powermgmt-n3pro.c` only supplies voltage curves for the
  voltage readout / runtime estimate.
- **No cpufreq**: the SoC runs at a fixed frequency, so the device idles warm;
  `/proc/stat`'s idle counter is not maintained and will look like 100 % system.
- **Backlight**: `pwm-backlight.0` does **not** use the X1000 TCU PWM (all TCU
  registers read zero).  Writing `brightness` sends a panel command over the
  LCD MCU bus and **blocks the kernel 12–30 ms per write** (worse with the
  bluetooth PCM active); a stock software fade therefore stalls the whole
  system ~50×30 ms per fade — this was the root cause of the DLNA/BT-input
  stutter on screen blank/unblank (only chains with <1 s of audio slack broke:
  DLNA ring 370 ms, BT-in ring 200 ms; local playback's pcmbuf and the 200 ms
  ALSA period added for the X1000 smart-LCD stalls survive).  `bl_power`
  (0=on, 1=powerdown-equivalent gate) is a **fast** path (~0.1–0.3 ms write),
  so the N3Pro fades by duty-cycling `bl_power` at 200 Hz from a bare thread
  (`BACKLIGHT_FADING_TARGET`, engine in `backlight-unix.c`; visually smooth,
  ~4 % CPU during the fade only, steady state untouched because bl_power=0
  restores the driver's parked duty).  `gpio-89 (BL PWR)` is an **input**
  (feedback/sense line), not the control.
- **GPIO map** (from `debugfs` on the stock kernel; base for a native port;
  X1000 GPIO phys 0x10010000, +0x100 per bank, `cat9555` = I2C1 addr 0x20):

  | Bank | Pin | Label | Dir | Function |
  |---|---|---|---|---|
  | A | 16 | lcd rst | out | panel reset |
  | A | 17 | usb-insert-detect | in | USB host detect |
  | A | 18 | hp mute | out | headphone mute |
  | B | 32/35 | ring1/ring2_gpio | in | scroll wheel rings |
  | B | 37 | AK4493_PDN | out | DAC power-down |
  | B | 38 | mmc_detect | in | SD detect |
  | B | 39–42 | GPIO_HBC2500_PIN_{RES,SDO,CS,CLK} | out | BT module (HBC2500) SPI |
  | B | 43 | bal 4.4 mute | out | 4.4 balanced mute |
  | B | 44–47 | JTAG_GPIO_PORT_{TDO,TMS,TDI,TCK} | — | JTAG |
  | B | 48 | lcd rd | out | LCD MCU bus |
  | B | 51 | lcd vsync | in | panel TE/vsync (~60 Hz, slcd_vsync) |
  | B | 53/54/60/63 | next/ok/prev/power key | in | keys |
  | B | 57 | drvvbus_pin | out | USB VBUS drive |
  | B | 58 | rtc32k | in | 32 kHz clock |
  | C | 72 | lp5562_en | out | RGB LED driver enable |
  | C | 80 | oob_irq | in | WiFi/BT OOB interrupt |
  | C | 81 | wifi_reset | out | WiFi reset |
  | C | 82 | bt_reg_on | out | BT power |
  | C | 83/84 | host_wake_bt / bt_wake_host | out/in | BT wakeup handshake |
  | C | 85 | GTP_INT_IRQ | in | touch interrupt (GT9XX) |
  | C | 86 | pca9539_irq | out | I2C expander IRQ |
  | C | 88 | tube led en | out | tube glow LED |
  | C | 89 | BL PWR | **in** | backlight power **sense** |
  | D | 98 | otg-id-detect | in | OTG ID |
  | D | 99 | GTP_RST_PORT | in | touch reset |
  | D | 100 | lo mute | out | line-out mute |
  | axp | 128–132 | (none claimed) | — | AXP PMIC pins |
  | cat9555 | 160 | amp pwr en | out | amplifier power |
  | cat9555 | 161 | dac 3v3 en | out | DAC 3.3 V rail |
  | cat9555 | 162 | timber sel | out | transistor/tube stage select |
  | cat9555 | 163 | bal po sel | out | balanced output select |
  | cat9555 | 164/165/166 | headphone / lineout / balance | in | jack detects |
  | cat9555 | 167 | earpods_wire | in | headset mic wire detect |
  | cat9555 | 168 | tube pwr en | out | JAN6418 tube supply |
  | cat9555 | 169 | pcm dad sel | out | PCM data-path select |
  | cat9555 | 172/173 | tube mode a1 / a0 | out | triode/ultra-linear wiring |

---

## Applying to a newer master

```sh
git clone git://git.rockbox.org/rockbox && cd rockbox
git checkout 82361230bd          # patch base (safest)
git apply /path/to/n3pro_port.patch
# on a much newer tree: git apply --3way … , or --reject and fix the .rej
```

Last merged upstream: master `82361230bd` (2026-12-06, 849 commits past the
old base `98a55f623b`), rockbox commit `38a9b8b41c` on `lvgl-ui` (2026-12-08).
The rollback point is the tag `pre-merge-upstream-20261208` (= `a1d558b8df`,
released as v3.0.2).

What that merge actually conflicted on (38 files, 36 hunks) and how it was
resolved - expect the same list next time:

- the 16 `apps/lang/*.lang`: both sides append phrases at the end. Keep
  upstream's block, then the port's. Git treats the closing `</voice></phrase>`
  of the last phrase as a common tail, so upstream's last new phrase comes out
  unclosed; count the tags afterwards (`genlang` dies with "Can't use an
  undefined value as a HASH reference").
- `firmware/export/config.h`: the port's keypad id was taken by a new target;
  `CAYIN_N3PRO_PAD` is now 83 (PSP 81, iRiver E150 82).
- `apps/plugin.h`: take upstream's `PLUGIN_API_VERSION`.
- `tools/configure`, `tools/builds.pm`, `apps/SOURCES`: keep every target and
  keymap arm. The port's menu number in `configure` is 305 (303 is PSP
  upstream). `target_id` / `MODEL_NUMBER` 126 is shared with upstream's
  `hibyr1native` and was left alone: it is part of the firmware checksum.
- plugin keymaps and bitmap `SOURCES`: upstream added a `PSP_PAD` arm and
  dropped `CAYIN_N3PRO_PAD` from the shared line - re-add it.
- `apps/settings_list.c`, `apps/menus/eq_menu.c`, `apps/debug_menu.c`,
  `firmware/target/mips/ingenic_x1000/debug-x1000.c`,
  `apps/plugins/pictureflow/pictureflow.c`: keep both sides.
- the classic-UI files the port deleted (`apps/playlist_viewer.c`,
  `apps/gui/skin_engine/*`) stay deleted.
- afterwards `make clean` once: upstream's `root.make` refuses a build dir that
  still has `make.dep`. And `apps/dlna/dlna_jpeg_mem.c`, a second
  instantiation of the core JPEG decoder, has to rename any new file-scope
  symbol of `apps/recorder/jpeg_load.c` (`JPEG_DECODE_MIN_OVERHEAD` collided
  at link time).

## Known gaps

- USB Audio in the mass-storage/ADB composites is verified on Windows only.
- Battery voltage curves are inherited from R1; the gauge itself is exact.
- `BUTTON_LEFT`/`BUTTON_RIGHT` intentionally mirror `BUTTON_PREV`/`BUTTON_NEXT`
  (affects simulator/plugins only).

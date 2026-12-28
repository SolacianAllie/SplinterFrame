![SplinterFrame](assets/header.png)

# SplinterFrame

**Turn a Valve Steam Frame into a set of "cheap" night-vision gear.**

SplinterFrame keeps the Steam Frame's built-in IR Room View Night Vision reliably on and adds a curved side-camera mirror overlay using the Steam Frame's upper tracking cameras. Night Vision is not a new passthrough mode — the headset already has it, but often randomly kicks you out of it or refuses to enter it, so SplinterFrame keeps it consistently active. If an Arcturus Vision colour passthrough module is attached, SplinterFrame also keeps SteamVR on the built-in IR camera source instead of letting the colour module take over. It is named after the night-vision goggles from *Splinter Cell*.

It runs entirely in user space on the Steam Frame's `steamos` account, keeps SteamVR settings backed up/restored, and does not require editing `/opt/steamvr` or `/persist`.

> Unofficial community project. Not affiliated with Valve or Ubisoft.

## What it does

- **Night Vision / IR Room View**
  - Keeps the Steam Frame's existing built-in IR Room View Night Vision consistently active instead of letting it randomly drop out or fail to start.
  - Uses the built-in IR tracking cameras and scene IR emitter, and applies the headset passthrough tint.
  - Hides boundary visuals while leaving SteamVR's Chaperone System intact.
  - Forces XRService's IR emitter mode to **Enabled** (`driver_cv.infraredEmittersMode=1`) while Night Vision is active, instead of SteamVR's default **Auto** mode. Auto varies the emitter pulse width with camera exposure demand, shuts the floods off next to a bright IR source, and in a dark rotation-only fallback can leave the emitters off altogether; Enabled keeps the IR illumination steady and lets the headset recover tracking when light returns. Side cameras do not touch the emitter mode.
  - **Arcturus-aware:** if an Arcturus Vision colour module is attached (detected read-only via its `led_status` sysfs `present=1` field), snapshots the current passthrough camera source selection and forces SteamVR to use the built-in IR camera source while Night Vision is active. Turning Night Vision off restores the saved source selection.
  - Snapshots the affected SteamVR settings/config and the pre-activation IR emitter mode, restoring the live settings/emitter mode and the config byte-for-byte when disabled, even if side cameras remain active.
  - Runs a user-systemd watchdog while active to reassert the mode, settings, emitter mode, and built-in IR camera source after SteamVR drops it or rewrites its config. The dashboard panel also reasserts the emitter mode while Night Vision is active.

- **IR flood brightness and switch**
  - A **FLOODS ON / FLOODS OFF** toggle next to the brightness slider disables or re-enables the scene IR illuminators while Night Vision stays active. The saved preference lives in `~/.config/frame-nightvision/ir-floods` (default ON), is reasserted by the watchdog, and is honored by both the panel and `frame-nightvision ir on|off`. Turning the switch off uses the verified mp3317 disable order and keeps the forced-Enabled emitter mode; turning Night Vision off still restores the normal pre-activation LED state.
  - Controls the scene IR illuminators (both sides, all four populated IR flood LEDs) from **5 mA to 75 mA**; SteamVR's default is 50 mA. The mp3317 driver itself maps its 12-bit current code up to 160 mA, but sustained forced-Enabled operation at 125 mA and above trips its cycle-by-cycle current/over-voltage protection (and the threshold drops as battery voltage falls), which produces rapid LED hiccups and an audible pop. The 75 mA continuous cap leaves margin across the battery discharge range; saved settings above the new cap are clamped to 75 mA automatically.
  - Flood control is Night Vision-only: the saved brightness is applied while Night Vision is active, and the Night Vision watchdog reasserts it if SteamVR resets the LED current. Together with the forced Enabled emitter mode, changing the slider changes the steady IR output instead of only capping Auto-mode pulses. The side-camera mirrors do not enable or control the floods because the scene IR LEDs face forward and are not useful for the peripheral cameras.
  - Turning Night Vision off restores the normal LED state, including the original current when the emitters were already on, restores the pre-activation IR emitter mode live, and restores the original `steamvr.vrsettings` byte-for-byte — even while side cameras remain active. If XRService turned the emitters on or off while Night Vision was active (for example when the headset was put on after activation), that latest XRService request is honoured so hardware and XRService stay in sync. Side cameras never modify the IR emitter state or SteamVR config.

- **Manual tracking-camera exposure**
  - Optional Night Vision-only manual exposure for all four tracking cameras, adjustable from **1.00 ms to 22.00 ms** in 0.01 ms steps (default 8.33 ms) through the dashboard toggle/slider or the CLI.
  - While manual exposure is on and Night Vision is active, the preloaded XRService hook temporarily redirects two read-only `DeckardCaptureSource` vtable entries to small wrappers. Every camera set receives the same exposure value (`cameraSet=0`), and gain, LCG, and gamma are latched at activation so automatic exposure cannot cancel the manual exposure choice. XRService's own per-streaming-mode sensor timing limits still apply and may cap the effective value.
  - The override is reversible: the panel and Night Vision watchdog refresh a short-lived `/dev/shm/frame-nightvision-exposure` lease, and the saved preference lives in `~/.config/frame-nightvision/manual-exposure`. Turning manual exposure off, turning Night Vision off, or losing the lease (for example if the hook stops refreshing for ~3 s) restores the original vtable entries and normal automatic exposure; the saved exposure value is preserved for the next activation. Side cameras are unaffected, and no SteamVR config or `/opt/steamvr` file is changed.

- **Dashboard app**
  - Adds a **Splinter Frame** app to the SteamVR dashboard / quick launch.
  - Toggles Night Vision and side cameras independently.
  - Controls IR flood ON/OFF and brightness (5–75 mA; active only while Night Vision is on), manual tracking-camera exposure (AUTO/MANUAL toggle plus exposure slider; active while Night Vision is on), and side-mirror edge inset, vertical position, and size (50–200%).
  - Keeps SteamVR's System menu and the side mirrors reachable in darkness: when low IR illumination leaves the headset in rotation-only 3DoF tracking fallback, the panel asks the preloaded compositor hook to let SteamVR's own system-UI dashboard transform, normal relatch logic, and scene-graph visibility keep running for the whole fallback while either Night Vision or the side mirrors are active. The lease is intentionally independent of dashboard visibility, so the side mirrors stay visible with the menu closed and the compositor is already in fallback-capable state before the menu is opened or relatched. Normal world-locked dashboard behavior returns automatically when tracking recovers or both camera views are turned off.
  - No SSH required during normal use.

- **Side-camera mirrors**
  - Uses the Steam Frame's `upper_left` and `upper_right` tracking cameras (`/dev/video13`, `/dev/video9`).
  - A dormant `LD_PRELOAD` hook (loaded into `XRService` and `vrcompositor`) copies XRService frames into `/dev/shm/frame-sidecam` and provides the guarded dashboard fallback bridge; SteamVR files and configuration are untouched.
  - A native Vulkan/OpenVR viewer renders two upright mirrors on a curved head-locked overlay.
  - Selects the long-exposure half of the tracking camera's alternating exposure pairs.
  - Suppresses LED PWM flicker with per-frame brightness normalization while preserving a bright, high-contrast image.
  - Area-averages the full sensor footprint into the preview (instead of point sampling) and applies a light 3×3 edge-preserving bilateral denoise before tone mapping, cutting dark-room sensor grain while preserving texture and sharpness without adding motion ghosting.
  - Copies the live passthrough monochrome tint hue and keeps mirror positions/scale persistent.

Night Vision and the side cameras can be used together or independently. Side cameras do not control the IR floods; turning Night Vision off restores normal IR behavior even if the mirror view stays on. Turning side cameras off does not kill SteamVR UI or dashboard helpers.

## Repository layout

| Path | Purpose |
| --- | --- |
| `src/frame-nightvision` | Python CLI/backend: Night Vision, Room View/IR LED brightness and manual exposure control, config snapshots/restore, viewer management, side-mirror position state |
| `src/frame_nightvision_panel.cpp` | C++ OpenVR dashboard panel and action bridge |
| `src/frame-nightvision-camera-source.cpp` | Guarded helper that switches SteamVR's private passthrough camera source for Arcturus-equipped headsets |
| `src/sidecam_hook.c` | Dormant preload hook (`libsidecam-hook.so`): captures upper side-camera frames in `XRService`, provides the guarded `vrcompositor` dashboard fallback bridge, and provides the leased manual-exposure override |
| `src/sidecam_shm.h` | Shared-memory layouts between the hook, viewer, and panel (fallback lease, side-camera frames, manual-exposure lease) |
| `src/sidecam_viewer.cpp` | Vulkan curved-overlay side-camera viewer |
| `assets/` | SteamVR app manifest, desktop entry, and generated icons |
| `install.sh` | One-command build, user-space install, preload setup, and dashboard registration |
| `uninstall.sh` | Restore saved state, unregister the dashboard app, and remove installed files |
| `Makefile` | Build and user-space install targets |

## Requirements

- Valve Steam Frame running SteamVR on ARM64 Linux (`steamos` user).
- A C/C++ toolchain: `gcc`, `g++`, `make`, `pkg-config`.
- FreeType 2, zlib, and Vulkan development headers.
- OpenVR headers (`openvr.h`) and `libopenvr_api.so` for building the panel and viewer. You can use the OpenVR SDK headers and the runtime library from the SteamVR installation.
- Python 3 for the CLI.

On the Steam Frame, the runtime library is typically available from SteamVR; for building, point `OPENVR_INC` at the directory containing `openvr.h` and `OPENVR_LIBDIR` at the directory containing `libopenvr_api.so`.

## Install

From the repository checkout on the Steam Frame, run as `steamos` (not with `sudo`):

```sh
./install.sh
```

The installer auto-detects OpenVR's headers and runtime library under `/opt/steamvr`, builds with `make`, and installs into `~/.local`. It also creates the dormant `LD_PRELOAD` drop-in and, when SteamVR is running, registers the dashboard app and enables auto-launch. Restart SteamVR once after installing (and after updating `libsidecam-hook.so`) so `XRService` and `vrcompositor` start with the new hook loaded. The manual-exposure feature requires the matching hook in `XRService`; without it, automatic exposure stays untouched. After that, toggling side cameras, IR floods, or manual exposure does not restart SteamVR.

Installer options:

- `./install.sh --restart-steamvr` — restart `steamvr.service` automatically after installing (when it is running).
- `./install.sh --no-register` — install files and the preload drop-in without registering the dashboard app.
- `OPENVR_INC=/path/to/headers OPENVR_LIBDIR=/path/to/lib ./install.sh` — override OpenVR path detection.

If SteamVR was not running during installation, start it and register the dashboard app:

```sh
~/.local/lib/frame-nightvision-app/frame-nightvision-panel --register
```

The preload drop-in was already installed before SteamVR started, so the hook loads on that start.

### Manual build and install

```sh
make OPENVR_INC=/path/to/openvr/headers OPENVR_LIBDIR=/path/to/openvr/lib
make install OPENVR_INC=/path/to/openvr/headers OPENVR_LIBDIR=/path/to/openvr/lib
```

Build outputs go to `build/`: `frame-nightvision-panel`, `frame-nightvision-camera-source`, `sidecam_viewer`, and `libsidecam-hook.so`.

`make install` installs into the user's `~/.local` tree:

- `~/.local/bin/frame-nightvision`
- `~/.local/lib/frame-nightvision-app/frame-nightvision-panel`
- `~/.local/lib/frame-nightvision-app/frame-nightvision-camera-source`
- `~/.local/lib/frame-nightvision-app/libsidecam-hook.so`
- `~/.local/lib/frame-sidecam/sidecam_viewer`
- `~/.local/share/frame-nightvision-app/` (manifest and icons)
- `~/.local/share/applications/frame-nightvision.desktop`

If `OPENVR_LIBDIR` contains `libopenvr_api.so`, it is copied next to the binaries as well. The binaries use `$ORIGIN` as an RPATH so they find it there.

Register the dashboard app with SteamVR and create the permanent dormant preload drop-in:

```sh
~/.local/lib/frame-nightvision-app/frame-nightvision-panel --register
# or, to create the drop-in without registering:
~/.local/bin/frame-nightvision side status
```

The drop-in lives at `~/.config/systemd/user/steamvr.service.d/sidecam.conf`. `install.sh` does both steps automatically.

## Uninstall

From the repository checkout, run as `steamos` (not with `sudo`):

```sh
./uninstall.sh
```

The uninstaller stops the dashboard panel and background units, runs `frame-nightvision off` and `side off` to restore saved Night Vision/SteamVR state, unregisters the dashboard app, removes the preload drop-in, and deletes the installed binaries, assets, state/snapshots, and saved config. If the backend reports a restore error, it aborts before deleting state/snapshots so settings can be recovered. Use `./uninstall.sh --keep-config` to keep `~/.config/frame-nightvision` and `~/.config/frame-sidecam`, or `--restart-steamvr` to restart SteamVR automatically after uninstalling.

If SteamVR is left running after uninstall, restart it once to unload the preload hook from `XRService` and `vrcompositor`:

```sh
systemctl --user restart steamvr.service
```

## Usage

```sh
frame-nightvision on              # enable Night Vision / IR Room View
frame-nightvision off             # restore pre-activation state/settings
frame-nightvision toggle
frame-nightvision status

frame-nightvision side on          # enable side-camera mirrors
frame-nightvision side off
frame-nightvision side toggle
frame-nightvision side status

frame-nightvision side position status
frame-nightvision side position reset
frame-nightvision side position left <x> <y>
frame-nightvision side position right <x> <y>
frame-nightvision side position scale <50-200>

frame-nightvision ir status      # saved IR flood switch/brightness and live LED state
frame-nightvision ir on          # enable IR floods while Night Vision stays active
frame-nightvision ir off         # disable IR floods while Night Vision stays active
frame-nightvision ir toggle
frame-nightvision ir brightness 75
frame-nightvision ir reset       # back to 50 mA default

frame-nightvision exposure status        # saved preference + live lease/patch status
frame-nightvision exposure on [ms]       # enable manual exposure (optional 1.00-22.00 ms)
frame-nightvision exposure off           # disable; restore automatic exposure
frame-nightvision exposure toggle
frame-nightvision exposure set 8.33      # 1.00-22.00 ms in 0.01 ms steps
frame-nightvision exposure reset         # saved value back to 8.33 ms
```

The dashboard app exposes the same Night Vision and side-camera toggles plus the IR flood ON/OFF toggle and brightness slider, manual exposure (AUTO/MANUAL toggle and exposure slider), and mirror placement/size sliders. The IR flood controls are active only while Night Vision is on; manual exposure controls are active only while Night Vision is on and not busy, and the exposure slider is active in MANUAL mode. `exposure set`/`reset` apply live only when manual exposure is already enabled and Night Vision is on. Settings are stored in the user's config/state directories under `~/.config/frame-sidecam`, `~/.config/frame-nightvision`, and `~/.local/state/frame-nightvision`.

## Notes and limitations

- **Tracking-camera shutter/anti-flicker:** the upper tracking cameras alternate long/short exposures and lack the hardware strobe/anti-flicker setup of the passthrough cameras. SplinterFrame avoids the dark exposure half and normalizes brightness per frame to suppress LED PWM flicker. Extreme PWM lighting can still leave some rolling-shutter banding.
- **Night Vision brightness matching:** the side mirrors use a high exposure anchor and high-contrast tone curve so highlights/flares approach white while dark areas stay dark; the image is matched as closely as practical to passthrough rather than being a calibrated photometric match.
- **Dark-room clarity:** the main IR Room View is rendered by SteamVR/XRService from the tracking cameras, so SplinterFrame cannot post-process it without modifying SteamVR. Its grain in a dark room is set by camera gain and by how much IR returns from the scene; more IR illumination (for example an external IR flood filling the darker side of the room) is the effective way to improve the main view. The side-camera mirrors run in SplinterFrame's own viewer, which averages the full camera frame and applies edge-preserving denoise to suppress sensor grain. Neither improves motion blur from long exposure or rolling-shutter banding.
- **Arcturus Vision module:** SteamVR has no public API for choosing between the Arcturus colour feed and the Frame's built-in IR feed. SplinterFrame detects the module through sysfs without opening camera devices, then uses a small helper with SteamVR's private `IVRCameraPassthroughInternal_001` interface to flip only the RGB-source byte while Night Vision is active. The helper verifies the SteamVR `GetConfig`/`SetConfig` method code before calling it; if a SteamVR update changes that interface, it refuses to call it and `frame-nightvision status` reports the error. Night Vision still works in that case, but Arcturus colour may take over. The non-Arcturus path is tested on a Steam Frame; the Arcturus switching path should be verified on a module-equipped headset. Do not run another camera-source switcher (such as frame-autopass in automatic mode) alongside Night Vision, or the tools may fight over the source.
- **Manual exposure:** manual exposure sets one exposure time for all four tracking cameras and freezes gain, LCG, and gamma at activation rather than exposing separate controls for them; only the exposure slider is adjustable. The preloaded XRService hook verifies the known `DeckardCaptureSource` vtable slots and setter prologues before patching two 8-byte function pointers, and restores the cached pointers when the lease is disabled, expires (~3 s without a fresh heartbeat), or Night Vision turns off. The XRService hook and watchdog keep the lease alive while Night Vision is on, so closing the dashboard does not drop manual exposure; `exposure status` shows the live lease and whether the XRService patch is active. If a SteamVR update changes XRService, the hook logs a signature mismatch and leaves automatic exposure untouched. The saved preference persists across reboots; it is applied when both Night Vision and manual exposure are on.
- **Snapshots:** Night Vision activation saves the relevant SteamVR config/settings and Arcturus camera-source selection before changing them, and turning Night Vision off restores that saved state (even if side cameras remain active). Side-camera activation only manages the viewer and preload hook and does not take or restore SteamVR config/IR snapshots. If SteamVR was upgraded or settings were changed manually, review `frame-nightvision status` before toggling.
- **IR emitter:** Night Vision turns on the scene IR illuminator, the FLOODS button can switch the LEDs off and back on without leaving Night Vision, and the brightness control supports 5–75 mA (up to 1.5× SteamVR's 50 mA default) in forced-Enabled continuous operation. This cap avoids the mp3317 boost converter's over-current/over-voltage protection hiccups and resulting loud rapid popping at high current or low battery voltage. A quiet high-frequency ticking/whine near the front of the headset can still be heard at normal continuous currents (including 50 mA), fading with distance; that is normal boost-converter/MLCC acoustic noise, not a protection fault. The side cameras do not use or control the floods. Higher current increases IR output, heat, and power draw; use it responsibly and avoid pointing emitters at people's eyes or optical equipment. SplinterFrame forces XRService's emitter mode to Enabled while Night Vision is active and restores the previous mode (normally Auto) plus the original config when Night Vision is turned off, even if side cameras remain on; if another tool edits `steamvr.vrsettings` or the emitter settings live at the same time it may fight that override.
- **Dark-room System menu fallback:** When the room is too dark for SLAM and the headset drops to rotation-only 3DoF tracking, SteamVR's compositor normally stops updating the dashboard transform and skips its scene-graph visibility pass, so the System menu and overlays can vanish. While Night Vision or the side-camera mirrors are active, the panel detects OpenVR's `TrackingResult_Fallback_RotationOnly` state and keeps a short-lived lease in `/dev/shm/frame-nightvision-fallback` for the whole fallback, regardless of whether the dashboard is open. The preloaded `vrcompositor` hook sees the lease and lets SteamVR's own system-UI dashboard transform, normal relatch logic, and scene-graph visibility keep running during the fallback instead of skipping the system-UI pass or hiding its scene-graph children. This keeps the side mirrors visible with the menu closed and keeps the dashboard path ready when the menu is opened. The patch is in memory only and is restored byte-for-byte as soon as tracking recovers, both camera views are off, or the lease expires (including if the panel crashes). No SteamVR config or `/opt/steamvr` file is changed. The hook verifies the compositor instruction signature first; if a SteamVR update changes that code, it logs a mismatch and leaves normal SteamVR behavior untouched.
- **Platform:** built and tested for the Valve Steam Frame's ARM64 SteamVR environment and the `steamos` user account. The install paths in the manifest/desktop entry are rewritten to `$HOME` by `make install`.

## AI assistance

Reverse engineering of SteamVR interfaces and headset behavior was handled entirely by AI. The code is AI-assisted, with human supervision.

## License

SplinterFrame is free software licensed under the **GNU General Public License, version 3 or later** (`GPL-3.0-or-later`) — see [LICENSE](LICENSE).

You may use, study, modify, and share it. If you distribute a fork or modified version, you must also keep it open source under the same license and make the corresponding source available, so improvements remain open and can be pulled back upstream. Pull requests and forks are welcome.

Third-party notices are in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).

# steam-frame-mcp

[![Version](https://img.shields.io/badge/version-0.2.0-blue)](https://github.com/purnell-dev/steam-frame-mcp)
[![License: MIT](https://img.shields.io/badge/license-MIT-green)](LICENSE)

A **tiny, lightweight, bloat-free** [Model Context Protocol (MCP)](https://modelcontextprotocol.io/) server and host-native C++ OpenVR spatial daemon for **stock, vanilla OEM Valve Steam Frame** (SteamOS ARM64, SteamVR, Gamescope `PerAppId`). No custom OS hacks, no containers, no root, and no game-engine bloat — yet **remarkably flexible and capable**: give any MCP agent mixed-reality vision, real metric depth, floating native Linux/KDE/web windows, interactive 3D models, spatial callout cards, and a live 3D cursor avatar directly in your room.

<table>
  <tr>
    <td width="25%" align="center"><img src="docs/images/demo-kitchen.png" alt="Kitchen recipe card, 3D lobster bisque bowl, and cursor bubbles" width="100%" /></td>
    <td width="25%" align="center"><img src="docs/images/demo-chemistry-desk.png" alt="Chemistry study card with 3D caffeine, DNA helix, and NaCl models" width="100%" /></td>
    <td width="25%" align="center"><img src="docs/images/demo-bike-hud.png" alt="First-person bike HUD with floating YouTube and Google Maps windows" width="100%" /></td>
    <td width="25%" align="center"><img src="docs/images/demo-kde-workstation.png" alt="2x2 KDE Wayland virtual desktop workstation floating above desk" width="100%" /></td>
  </tr>
</table>

<p align="center"><em>Screenshots of real Frame MCP visualizations over simulated backdrops</em></p>

**Design philosophy:** Zero containers, zero Flatpak/Distrobox/Docker, zero root required, and zero game-engine bloat. The server layer is built on **FastMCP**, the lightweight Python MCP framework, alongside the host-native C++ OpenVR daemon. `steam-frame-mcp` talks directly to SteamVR's own OpenVR runtime, `IVRMailbox_002` SceneGraph compositor, Gamescope Wayland/X11 overlays, and `libei` input socket so any MCP-capable agent can see your mixed-reality FOV, measure real metric depth, launch floating windows, and place interactive, grab-and-throwable 3D objects directly in your room.

**Privacy: capture toast:** Every successful capture of the user's view (`capture_fov`, `capture_spatial_snapshot`, `capture_screen`, `record_clip`) shows an in-headset toast by default so the user knows their view was captured. Agents should keep it on and pass `toast=false` only for a real reason.

---

## Install

```sh
git clone https://github.com/purnell-dev/steam-frame-mcp.git && cd steam-frame-mcp && ./scripts/install-on-frame.sh
```

## Architecture

```
  MCP Client (stdio  or  streamable-http on 127.0.0.1:8770)
         |
         v
  steam-frame-mcp (Python FastMCP, 46 tools)
    |-- Windows / Screen / Launch : xprop, gamescopectl, xwd, vrcmd, ffmpeg
    |-- Audio (wpctl)             : speaker sink + mic source volume/mute
    |-- Performance profile       : Steam CEF Playtime/Performance + steamosctl fallback
    |-- Input (on-demand)         : frame-ei-input  -->  gamescope-0-ei (libei)
    |-- Depth & FOV Projection    : 85° pinhole projection + stereo-disparity depth
    |-- Frozen Spatial Snapshots  : shutter-time pose + stereo depth, 2D→3D world unproject
    |-- Mesh Conversion           : .glb / .gltf / .stl --> .obj + .mtl + .png
    |
    |  Unix JSON-RPC 2.0 ($XDG_RUNTIME_DIR/steam-frame-mcp.sock)
    v
  frame-vr-daemon (C++17, ARM64 OpenVR + IVRMailbox_002 SceneGraph)
    |-- HMD & controller poses, tip-pose laser rays, overlay ray-hits, Chaperone
    |-- IVRScreenshots mixed-reality capture (with optional stereo pair retention)
    |-- Native SceneGraph rendermodels, tint, .obj AABB bounds, pivot-aware physics
    |-- Freeze lock (pose + physics/drag) on models and callouts via set_frozen
    |-- 30–60 Hz rigid-body simulation, grip/trigger grab-and-throw + haptics
    |-- Tabletop surface registry (on-demand mark_surface; passive detection opt-in)
    |-- Free-floating 3D AI cursor avatar, messenger-style bubbles, and 2D/3D overlay callouts
```

---

## Key Capabilities

- **Floating Wayland/X11 Windows:** Launch any GUI binary on `DISPLAY=:0` and automatically float its `gamescope.gamescope-0.window.<id>` overlay into world space (`dock_location="world"`, or `"dashboard"` to leave docked). `dock_window` docks or undocks any already-open Gamescope window via Valve's `vrcmd --dock-overlay` (`world` / `lefthand` / `righthand` / `dashboard`). `toggle_curvature` invokes SteamVR's native three-dot-menu `frame.curvature.ToggleCurvature()` on both docked dashboard-tab windows and floating windows (`curved=None` toggles; `True`/`False` is idempotent; `reset=True` restores the dock-location default). Optional `position` (`right`/`left`/`above`/`below`) or explicit standing-space `x,y,z` places the floated window via SteamVR's loopback `vrwebhelper` DevTools (`127.0.0.1:8089`) and restores the previously docked desktop on the dashboard tab. `follow="hmd"` (and `"hmd_lazy"`, an alias) welds a floated window to the headset with one dashboard CDP `setState` of `sParentDevice: "/user/head"` plus a head-space `xfTransform` (always including `scale`). SteamVR parents the overlay natively at display rate; grabbing/dragging the window releases it. `follow="world"` clears `sParentDevice`. Inspect `GAMESCOPE_FOCUSABLE_WINDOWS`, capture the Gamescope screen, and close windows cleanly.
- **SteamVR Dashboard Dock (`control_dashboard`):** Open, close, or toggle the dashboard dock through the same `vrwebhelper` DevTools path (`window.Dashboard.showOrHideDashboardOrFrameInternal`) — the exact equivalent of the Steam/guide button. `action="recenter"` (and `open` with `recenter=true`) forces the dock to relatch in front of the wearer even if it is already open behind them. `action="status"` reads `DashboardStore.isFullyVisible` without changing anything.
- **OEM Performance Profile (`performance_mode`):** Read or set Steam Frame's native Quick Access **Playtime** (`Powersave`) and **Performance** modes through Steam CEF DevTools (`SteamClient.Settings.SetSetting` field 22010 on SharedJSContext at `127.0.0.1:8080`) so hardware clocks, Gamescope timing, Wi-Fi PM, OpenVR, and the applet UI all move together. `playtime` is accepted as an alias for Playtime. `Balanced` and other custom notches fall back to `/usr/bin/steamosctl`. Live state is read from CEF, then OpenVR `steamvr.performanceProfile` plus sysfs clocks matched to `steam-frame.toml` — not `steamosctl get-performance-profile`, which is broken in steamos-manager 26.4.1-5 (always reports `Performance`). ARM64 Steam Frame has no continuous TDP watt slider (`TdpLimit1`).
- **Mixed-Reality FOV, Aligned 85° Laser Ray & Metric Depth (`capture_fov`):**
  - Primary capture uses SteamVR's `IVRScreenshots` (~220 ms), falling back to a visible `system.HeadsetView` or V4L2 (`/dev/video99`).
  - `record_clip` records an MP4 of that same headset mirror with on-headset `ffmpeg`/`libx264` (optional Pulse/PipeWire audio). Opening `/dev/video99` briefly shows SteamVR's `system.HeadsetView` overlay; it auto-hides ~2s after the device is closed.
  - Projects the controller's live `/user/hand/{left,right}/pose/tip` pointer ray into the screenshot using SteamVR's symmetric **85° screenshot FOV** so the annotated ray aligns with the OEM pointer. Raw frames remain completely unannotated when `annotate_laser=false`.
  - Pure-Python **stereo-disparity depth** (`measure_depth=true`) computes real metric depth at the laser reticle directly from `TakeStereoScreenshot`'s side-by-side stereo PNG (`960×1080` per eye, calibrated IPD baseline) with zero extra camera contention.
- **Frozen Spatial Snapshots (`capture_spatial_snapshot`):** Freeze what the wearer is looking at — stereo still, 85° screenshot intrinsics, shutter-time HMD 6DoF pose, and a cached stereo depth grid — under a `snapshot_id`. The wearer can walk away or turn their head while the model thinks. `project_snapshot_points` unprojects any 2D pixel (normalized `[0,1]` or pixels) through that frozen pose into SteamVR Standing `(x, y, z)`. `project_snapshot_region` samples a 2D box or polygon, fits a RANSAC plane, and returns world center, surface normal, axes, physical size, and 3D corners for persistent overlays. Snapshots (and any 3D markers placed from them) stay until `delete_spatial_snapshot` / `clear_drawings` / `remove_3d_model` — never auto-removed on head movement.
- **Native 3D Models with Automatic `.obj` AABB & Pivot-Aware Placement:**
  - Spawns stock SteamVR rendermodels, custom `.obj` meshes, or auto-converted `.glb`/`.gltf`/`.stl` files natively into SteamVR's `IVRMailbox_002` SceneGraph with general `tint` support.
  - Scans `.obj` vertex bounds once on spawn to compute exact scaled `half_extents` and `bottom_offset_y` (falling back cleanly to `scale * 0.5` if unreadable). Both center-pivoted meshes (origin at center) and bottom-pivoted meshes (origin at base) rest flush on desks and floors regardless of `scale`.
  - Pass `surface_id="nearest"` (or an explicit surface ID) on `spawn_3d_model` to place any model directly on top of a registered surface without manual height math.
- **30–60 Hz Rigid-Body Physics & Grab-and-Throw:**
  - Cached Chaperone bounds, delta-only SceneGraph publishing, and stationary-controller sleep preservation eliminate idle compositor spam.
  - Squeeze **grip** or **trigger** near any physics-enabled model to grab it, carry it smoothly with the controller pose, and release to throw it with smoothed controller velocity and haptic feedback on grab/release.
  - HMD/controller-anchored models (`anchor="hmd"` / `"hmd_lazy"` / `"left_controller"` / `"right_controller"`) are parented in the SceneGraph (`parent-path`) so `vrcompositor` tracks them at display rate. Grabbing one detaches it to `anchor="world"` at its current world pose. Physics is rejected on non-world anchors.
- **Tabletop Surfaces (created on demand with `mark_surface`):**
  - Surfaces exist only when created with `mark_surface`, which registers a persisted horizontal tabletop surface with optional outline and 4 draggable corner handles. Newest wins: a new surface replaces surfaces within ~15 cm of its footprint at a similar height.
  - The resting-controller surface is off by default, so resting controllers do no surface work. `STEAM_FRAME_MCP_RESTING_SURFACES=1` is the initial default; `set_resting_surface(enabled)` turns it on or off at runtime without a restart and saves the choice as `resting_surface` in `settings.json`, which then overrides the env var. `list_surfaces` reports the current state.
  - When on, there is exactly one resting surface, `surface-rest` (session-only, never written to disk). The first qualifying rest creates it; later rests move that same surface in place, so its id, outline pieces, and scene-graph ids stay the same. A rest within about 3 cm and 5 degrees of the current pose is ignored, so jitter causes no updates. Resting never shows or flashes the outline; the outline appears only through `show_surface_outline` or a grab.
  - `mark_surface` surfaces are separate: a nearby `mark_surface` never replaces `surface-rest`. `remove_surface("surface-rest")` works, and the next rest recreates it with the same id. Hide-all and the inert rules apply to it, and turning the switch off removes it.
  - Scene-graph updates are batched: each tick or command publishes at most once, and nothing is sent when the published scene is unchanged. Outline fades update the opacity of the existing pieces in place.

- **Messenger-Style Cursor Bubbles:**
  - `cursor_bubble` shows up to 3 reply / thought / typing pills on a single companion overlay tethered beside the cursor, with distance-aware width, HMD billboarding, and TTL fade-out (no per-frame texture uploads).
  - `cursor_glide(thought=...)` can narrate a thought bubble in the same round-trip as a glide. Spatial mutation tools accept an optional `status` string that piggybacks a thought bubble; when omitted, `auto_bubble` (default on) emits a short default such as `"Spawning model"`.
  - The cursor orb, name/status label, and thought/reply bubbles draw on top of callout cards and other MCP overlays. Aim either controller laser at the cursor (or its label/bubble) and hold trigger to drag it out of the way; thumbstick Y adjusts depth along the ray. Releasing parks it (cancels any in-flight glide). `get_spatial_state` reports `cursor.dragging` / `cursor.dragged_by`.
- **Speaker & Mic Volume (`audio_output_volume` / `mic_input_volume`):** Two independent tools wrapping OEM `wpctl` (`@DEFAULT_AUDIO_SINK@` / `@DEFAULT_AUDIO_SOURCE@`). Read-only get with no args; absolute `volume_percent` (0–100), relative `delta_percent`, and mute/unmute/`toggle`. No polling. When the default mic is a PipeWire ALSA loopback wrapper, `mic_input_volume` follows `node.driver-id` so mute/volume hit the physical ALSA capture node live apps actually read.
- **On-Demand `libei` Input & Shutter Cues:**
  - `frame-ei-input` connects to `gamescope-0-ei` for a single pointer/click/scroll/key/text action and disconnects immediately so no lingering virtual input devices remain.
  - Configurable capture shutter sound, controller haptic feedback, automatic 3D cursor, and automatic thought bubbles via `set_capture_preferences` (`auto_cursor` / `auto_bubble`, both default on). When `auto_bubble` is on, every MCP tool call also shows an immediate in-flight 3D cursor bubble (e.g. `Launching firefox…`, `Checking spatial state…`) the moment the call arrives, before the tool runs; explicit cursor, bubble, and preference tools are skipped.

---

## Tool Reference (46 MCP Tools)

### Spatial State & Health
| Tool | Description |
| --- | --- |
| `health_check` | Check daemon Unix socket, SteamVR, Gamescope `PerAppId`, `gamescope-0-ei`, and `DISPLAY=:0`. |
| `get_battery_status` | Read headset (and any peripheral) battery status from Linux `/sys/class/power_supply` — percent, charging, voltage/current/power, and estimated minutes remaining or to full. Pure sysfs, no polling. |
| `toggle_arcturus_vision` | Switch Arcturus Vision between color passthrough (default, `enabled=false`) and night vision / black-and-white IR camera mode (`enabled=true`). Omit `enabled` to toggle. Returns `enabled` and `mode` (`passthrough` or `night_vision`). Calls the Camera Switch app's own `set-color-passthrough` D-Bus action (`com.arcturusvision.CameraPreview`); reads the live mode from the exclusive camera lock Camera Switch holds only in night vision. Like a manual switch in the Camera Switch UI, it pauses Auto night vision for 2 hours. |
| `get_spatial_state` | Return HMD pose, left/right controller laser rays & overlay hits, Chaperone bounds, overlays, cursor (`dragging` / `dragged_by` while a trigger-laser grab is held), surfaces, and Gamescope windows. |
| `performance_mode` | Get or set Steam Frame's native Playtime (`Powersave`) / Performance profile via Steam CEF SharedJSContext, falling back to `/usr/bin/steamosctl` for Balanced and when CEF is unreachable. Omit `mode` to read live state (`profile`, `playtime_active`, `method`, `hardware_profile`, `clocks`). `playtime` is an alias for Playtime. ARM64 Steam Frame has no continuous TDP slider. Mutations piggyback a cursor thought bubble (`"Setting performance mode"` by default); pure reads skip auto-bubble unless `status` is passed. |
| `kde_monitors` | Native multi-monitor KDE Desktop Mode, zero shims. `status` (default) lists live nested-Plasma outputs from `kscreen-doctor -o` plus the configured `output_count` and whether a Desktop Mode restart is pending. `configure` / `set_count` (`count` 1..4) writes a user-space XDG override (`~/.local/share/applications/deckard-nested-desktop.desktop` -> `~/.local/bin/steamos-nested-desktop-multi`, adding `--output-count N` to Valve's shadowed `kwin_wayland_wrapper`; no rootfs changes, survives SteamOS updates); `count=1` removes it. Applies on the next Desktop Mode start and returns `restart_required` with a warning that restarting closes desktop apps and may drop the MCP client connection. `enable` / `disable` (`output` like `X11-1` or monitor index `2`, optional `side` `right`/`left` of `X11-0`) toggles an existing output live; if it does not exist yet, returns `restart_required` (writes the override when `auto_configure=True`). Never restarts or kills the running nested KDE session. |

### Windows & Floating Apps
| Tool | Description |
| --- | --- |
| `list_windows` | List `GAMESCOPE_FOCUSABLE_WINDOWS` matched to Gamescope SteamVR overlay keys. |
| `launch_floating_app` | Launch a GUI command on `DISPLAY=:0` and float its overlay into `world` (default) or `dashboard`. Optional `position` / `x,y,z` place it in standing space; `restore_previous_window` (default true) brings the prior docked desktop back on the dashboard tab. `follow="hmd"` (alias `"hmd_lazy"`) plus optional `offset_x/y/z` (default 1.2 m ahead, slightly below eye level) parents the window to `/user/head` in one CDP call and returns the verified `sParentDevice` and `xfTransform`. |
| `move_floating_window` | Move an already-floating Gamescope window via dashboard CDP (`position`, explicit `x,y,z`, or delta `dx,dy,dz`). `follow="hmd"` parents to `/user/head`; `follow="world"` clears `sParentDevice` and sets/preserves a world-space `xfTransform` (always with `scale`). Returns the before/after transform. Refuses if the window is frozen. If the window is still docked (`floating component not found`), float it first with `dock_window(..., location="world")`. |
| `dock_window` | Dock or undock an already-open Gamescope window via `vrcmd --dock-overlay`. Resolve by `overlay_key` or `window_id`. `location` is `world` (float/undock; aliases `undock`/`float`), `lefthand`, `righthand`, or `dashboard` (re-dock; alias `dock`). Optional `status` piggybacks a cursor thought bubble (`"Floating window"` / `"Docking window"` by default; `status=""` or `auto_bubble=off` suppresses). |
| `toggle_curvature` | Toggle SteamVR window curvature via the native three-dot-menu `ToggleCurvature` action on both docked dashboard tabs and floating windows. Resolve by `overlay_key` or `window_id`. `curved=None` toggles; `True` forces curved; `False` forces flat (idempotent). `reset=True` calls `ClearCurveOverride` to restore the dock-location default. Optional `status` piggybacks a cursor thought bubble (`"Toggling curvature"` / `"Setting curvature"` by default; `status=""` or `auto_bubble=off` suppresses). |
| `control_dashboard` | Open, close, toggle, or recenter the SteamVR dashboard dock (Steam/guide button equivalent) via `vrwebhelper` CDP. `action="open"` with `recenter=true` (default) brings the dock in front of the wearer even if it is already open behind them. `action="status"` is a read-only visibility check. |
| `close_window` | Close a tracked window by `pid` or X11 `window_id` via `WM_DELETE_WINDOW` / `SIGTERM`. |

3D placement talks to SteamVR's loopback-only `vrwebhelper` CEF DevTools (`127.0.0.1:8089`, override with `STEAM_FRAME_VRWEBHELPER_PORT` or `VRWebHelper.DebuggerPort`). Enable `VRWebHelper.DebuggerEnabled` in `~/.config/openvr/config/steamvr.vrsettings`. If port 8089 is closed, launch still succeeds and returns `placement_warning`.

### Audio Output & Microphone
| Tool | Description |
| --- | --- |
| `audio_output_volume` | Read or set the default speaker sink via OEM `wpctl` (`@DEFAULT_AUDIO_SINK@`). Omit volume/delta/mute for a read-only get (`volume_percent`, `volume`, `muted`). `volume_percent` sets absolute 0–100 (clamped; converted to `0.00..1.00` with `wpctl set-volume -l 1.0`). `delta_percent` adjusts relative to the current level. `mute` is `true` / `false` / `"toggle"`. Do not pass both `volume_percent` and `delta_percent`. Mutations return before/after levels and piggyback a cursor thought bubble (`status`). |
| `mic_input_volume` | Same contract as `audio_output_volume`, independently targeting the default microphone source (`@DEFAULT_AUDIO_SOURCE@`). When that source is a PipeWire ALSA loopback (`alsa.loopback` / `alsa_loopback_device.`), reads come from the physical ALSA capture node (`node.driver-id`) and writes apply to both that node and the loopback wrapper. |

### Vision, FOV & Depth
| Tool | Description |
| --- | --- |
| `capture_fov` | Capture mixed-reality FOV (`IVRScreenshots` primary, `HeadsetView` / V4L2 fallback) with optional 85° laser annotation (`annotate_laser`), reticle crop (`include_crop`), and stereo-disparity metric depth (`measure_depth`). Shows a toast by default (`toast=true`). |
| `record_clip` | Record an MP4 clip of the SteamVR headset mirror (`/dev/video99`) via on-headset `ffmpeg`/`libx264`. Defaults to 10s / 30 fps / max width 1280, no audio. Reading the V4L2 device briefly shows `system.HeadsetView` (auto-hides ~2s after close). Shows a toast by default (`toast=true`). |
| `capture_spatial_snapshot` | Freeze a mixed-reality still plus shutter-time HMD pose, stereo depth, and 85° intrinsics under `snapshot_id`. Samples pose before/after capture and warns if the head moved. Persists until `delete_spatial_snapshot`. Shows a toast by default (`toast=true`). |
| `list_spatial_snapshots` | List frozen spatial snapshots still stored (session memory + runtime-dir files). |
| `delete_spatial_snapshot` | Delete one snapshot by id, or pass `snapshot_id="all"` to clear them. Does not remove 3D models already placed from a snapshot. |
| `project_snapshot_points` | Unproject one or more 2D `(u, v)` coordinates from a frozen snapshot into Standing world `(x, y, z)` using cached stereo depth. Independent of live HMD pose. Optional `fallback_distance_m` when disparity is invalid or the snapshot is mono. |
| `project_snapshot_region` | Sample a 2D box `[x_min, y_min, x_max, y_max]` or polygon, fit a RANSAC 3D plane, and return world center, normal, axes, physical width/height, inlier ratio, and 3D corners. |
| `capture_screen` | Capture the Gamescope display via `gamescopectl screenshot` (fallback: `xwd`). Shows a toast by default (`toast=true`). |
| `set_capture_preferences` | Persist capture `shutter_sound`, `shutter_haptic`, `auto_cursor`, and `auto_bubble` preferences (all default on). Capture toasts always default on; the legacy `toast` preference is ignored. |
| `get_capture_preferences` | Return the persisted capture and spatial UX preferences. |

### Input & 3D Cursor Avatar
| Tool | Description |
| --- | --- |
| `input_action` | Send one on-demand `libei` action (`move`, `click`, `scroll`, `key`, `text`) and disconnect immediately. |
| `show_toast` | Show a brief SteamVR `IVRNotifications` overlay toast. Reserve for system-style alerts, not live agent status. |
| `trigger_haptic` | Trigger a controller haptic pulse via `IVRSystem::TriggerHapticPulse` (`hand`, `duration_us`). |
| `cursor_glide` | Glide the free-floating 3D AI cursor overlay to `(x, y, z)` or an auto-staged nearby point. Optional `thought` / `thought_ttl_s` posts a thought bubble in the same call. Always drawn on top of other MCP overlays; trigger-laser grab on the orb, label, or bubble parks it at the new pose (thumbstick Y changes depth while held). |
| `cursor_hide` | Hide the 3D AI cursor overlay and clear any active cursor bubbles. |
| `cursor_bubble` | Show a messenger-style `reply`, `thought`, or `typing` bubble beside the cursor (`clear=true` removes all). |

### 3D Models, Callouts & Physics
| Tool | Description |
| --- | --- |
| `spawn_3d_model` | Spawn a native SceneGraph mesh (stock rendermodel, `.obj`, or `.glb`/`.gltf`/`.stl`) with optional `tint`/`color`, `physics`, automatic `.obj` AABB bounds, `surface_id` (`"nearest"` or explicit id) placement, and `anchor` (`world` / `hmd` / `hmd_lazy` / `left_controller` / `right_controller`). Anchored poses are offsets in device space; grabbing detaches to world. Optional `status` shows a cursor thought bubble. |
| `update_3d_model` | Update an existing spawned 3D model's pose, scale, color, or properties in place (no despawn/respawn). |
| `remove_3d_model` | Remove a spawned native 3D model by `model_id`. |
| `apply_impulse` | Apply a world-space linear impulse `[ix, iy, iz]` to a physics-enabled model. |
| `set_object_physics` | Enable or update rigid-body physics (`mass`, `restitution`, `friction`, `velocity`) on a spawned model. |
| `draw_callout` | Create a 3D floating callout card (cursor glides to the staging point first by default). Tall cards auto-size up to a readable max and grow a scroll pill when the body still overflows. |
| `scroll_callout` | Set or nudge the scroll offset of an overflowing callout card (`scroll_offset` or `delta`). Hovering a controller laser and using the thumbstick Y-axis also scrolls live. |
| `draw_3d_object` | Create a lightweight 3D overlay primitive (`cube`, `sphere`, `pyramid`, `ring`). |
| `clear_drawings` | Clear one drawing by `drawing_id`, or all MCP drawings and native 3D models. |

### Freeze / Unfreeze
| Tool | Description |
| --- | --- |
| `freeze` | Lock a floating window, 3D model, callout/marker, or spatial snapshot at its current world pose. `id` may be an overlay key, window id, model id, drawing id, snapshot id, or `"all"`; optional `kind` disambiguates. Windows parented to a tracked device (`sParentDevice` such as `/user/head`) snapshot `T_world = T_parent * T_local` into standing-space `xfTransform` before clearing the parent, so the window stays where it was floating. Already-world windows (`sParentDevice == ""`) keep their current `xfTransform`. Frozen windows ignore later follow/move. Models zero velocity and pause physics/drag. Callouts lock pose against auto-layout. |
| `unfreeze` | Clear a freeze lock so the target can move, follow, or simulate again. Same `id` / `kind` as `freeze`. |
| `list_frozen` | List currently frozen windows, models, callouts, and snapshots (`frozen: true` is also on `list_windows`, `get_spatial_state`, and `list_spatial_snapshots`). |

### Tabletop Surfaces
| Tool | Description |
| --- | --- |
| `mark_surface` | Register a persisted horizontal tabletop surface at the pointing controller (optional outline + draggable corner handles). Newest wins: nearby surfaces within ~15 cm of its footprint at a similar height are replaced and listed in `replaced_ids`. |
| `show_surface_outline` | Show or hide the outline for a registered surface: a faint Steam-blue fill (grab to move and rotate), tucked-in 4×4 cm corner squares (grab to resize), and straight mid-span grab bars (grab to move). Works with the SteamVR dashboard open or closed. Auto-fades after `fade_after_s` (default 30 s, timer resets on hover/grab); only `set_surface_color` stays visible indefinitely. |
| `set_surface_color` | Opt-in persistent hex fill color (and optional `opacity`) for a surface so it stays visible across outline fades and restarts (pass `color=null` to clear). View-only when the outline is not showing. |
| `toggle_surfaces_hidden` | Hide or unhide all surface outlines and persistent colors (`hidden=null` toggles). While hidden, handles are inert and no auto-show pops up; unhiding restores persistent colors. |
| `list_surfaces` | List all active (persisted and session-only) tabletop surfaces. |
| `remove_surface` | Remove a registered surface by `surface_id`. |

---

## Instructions

Clone the repository on your Steam Frame and run the user-level installer:

```sh
git clone https://github.com/purnell-dev/steam-frame-mcp.git
cd steam-frame-mcp
./scripts/install-on-frame.sh
```

`install-on-frame.sh` automatically:
1. Builds `frame-vr-daemon` and `frame-ei-input` in Release mode against `/opt/steamvr/bin/linuxarm64/libopenvr_api.so` (or mock OpenVR on dev machines without SteamVR).
2. Installs both binaries into `~/.local/bin/`.
3. Creates a Python virtualenv at `~/.local/share/steam-frame-mcp/venv` with editable package install.
4. Installs and starts the user systemd services:
   - `systemd/frame-vr-daemon.service`
   - `systemd/steam-frame-mcp.service` (Streamable HTTP on `http://127.0.0.1:8770/mcp`)

### Uninstall

```sh
./scripts/uninstall.sh --dry-run   # show what would be removed, change nothing
./scripts/uninstall.sh             # stop/disable services; remove units, enable symlinks,
                                   # installed binaries, installed venv
                                   # (~/.local/share/steam-frame-mcp/venv), runtime socket/temp files
./scripts/uninstall.sh --purge     # also remove user config (~/.config/steam-frame-mcp:
                                   # surfaces.json, settings.json), model cache, user data beside
                                   # the venv (~/.local/share/steam-frame-mcp/models), and the
                                   # kde_monitors Desktop Mode override
```

The default uninstall removes only the installed `venv` under `~/.local/share/steam-frame-mcp` and keeps any user data beside it (such as `models/`), plus user config, cache, and the git checkout (including `.venv` and `daemon/build`). It is idempotent and never touches SteamOS system files, SteamVR, or other user services.

### Manual Run

```sh
# Terminal 1: spatial daemon
frame-vr-daemon

# Terminal 2: MCP server (streamable-http or stdio)
steam-frame-mcp --transport streamable-http --host 127.0.0.1 --port 8770
# or for stdio MCP clients:
steam-frame-mcp --transport stdio
```

### On-Device Verification Checklist

1. `systemctl --user status frame-vr-daemon steam-frame-mcp` — both `active (running)`.
2. Call `health_check` — confirm daemon socket, SteamVR, `DISPLAY=:0`, and `gamescope-0-ei`.
3. Call `get_spatial_state` — confirm live HMD pose, controller laser rays, and overlays.
4. Call `capture_fov(annotate_laser=true, measure_depth=true)` — confirm aligned 85° laser ray and stereo-disparity depth reading.
5. Call `capture_spatial_snapshot` then `project_snapshot_points` / `project_snapshot_region` after looking away — confirm world `(x, y, z)` still matches the frozen shutter pose.
6. Call `spawn_3d_model(source="unit_cube", scale=0.1, physics=true, surface_id="nearest")` — confirm flush placement, bounce, and grip/trigger grab-and-throw.

---

## Development & Testing

Everything builds and tests cleanly on any Linux x86_64 or ARM64 host without SteamVR installed (using the built-in mock OpenVR backend; the real OpenVR translation unit is also compile-checked against vendored headers):

```sh
./scripts/verify.sh
```

Or run each check individually:

```sh
# C++ mock build + native & JSON-RPC smoke tests
cmake -S daemon -B daemon/build -DSF_MOCK_OPENVR=ON -DSF_BUILD_TESTS=ON
cmake --build daemon/build -j
ctest --test-dir daemon/build --output-on-failure

# Python lint, unit tests, and PII/secret scan
.venv/bin/ruff check src tests scripts
.venv/bin/pytest -q
python3 scripts/scan_pii.py
```

---

## Repository Layout

```
daemon/
  include/            C++ headers (math, JSON, physics/.obj AABB, surfaces, scene, PNG, VR)
  src/                frame-vr-daemon, IVRMailbox_002 SceneGraph, mock & OpenVR backends
  tests/              Native C++ unit tests (sf_native_tests) & Unix RPC smoke test
  third_party/openvr/ Vendored OpenVR headers (Valve BSD license)
ei/                   frame-ei-input on-demand libei helper
src/steam_frame_mcp/  FastMCP server, daemon client, FOV projection, stereo depth, mesh converter
systemd/              User systemd unit files
scripts/              install-on-frame.sh, uninstall.sh, verify.sh, scan_pii.py
tests/                Python pytest suite & mock daemon
```

---

## License

MIT — see [LICENSE](LICENSE). Vendored OpenVR headers under `daemon/third_party/openvr/` remain under Valve's BSD-3-Clause license.

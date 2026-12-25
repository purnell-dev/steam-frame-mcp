# steam-frame-mcp

[![Version](https://img.shields.io/badge/version-0.2.0-blue)](https://github.com/purnell-dev/steam-frame-mcp)
[![License: MIT](https://img.shields.io/badge/license-MIT-green)](LICENSE)

A lean, host-native [Model Context Protocol (MCP)](https://modelcontextprotocol.io/) server and C++ OpenVR spatial daemon for stock **Valve Steam Frame** (SteamOS ARM64, SteamVR, Gamescope `PerAppId`).

**Design philosophy:** Zero containers, zero Flatpak/Distrobox/Docker, zero root required, and zero game-engine bloat. `steam-frame-mcp` talks directly to SteamVR's own OpenVR runtime, `IVRMailbox_002` SceneGraph compositor, Gamescope Wayland/X11 overlays, and `libei` input socket so any MCP-capable agent can see your mixed-reality FOV, measure real metric depth, launch floating windows, and place interactive, grab-and-throwable 3D objects directly in your room.

---

## Architecture

```
  MCP Client (stdio  or  streamable-http on 127.0.0.1:8770)
         |
         v
  steam-frame-mcp (Python FastMCP, 24 tools)
    |-- Windows / Screen / Launch : xprop, gamescopectl, xwd, vrcmd, vrwebhelper CDP, ffmpeg
    |-- Input (on-demand)         : frame-ei-input  -->  gamescope-0-ei (libei)
    |-- Depth & FOV Projection    : 85° pinhole projection + stereo-disparity depth
    |-- Mesh Conversion           : .glb / .gltf / .stl --> .obj + .mtl + .png
    |
    |  Unix JSON-RPC 2.0 ($XDG_RUNTIME_DIR/steam-frame-mcp.sock)
    v
  frame-vr-daemon (C++17, ARM64 OpenVR + IVRMailbox_002 SceneGraph)
    |-- HMD & controller poses, tip-pose laser rays, overlay ray-hits, Chaperone
    |-- IVRScreenshots mixed-reality capture (with optional stereo pair retention)
    |-- Native SceneGraph rendermodels, tint, .obj AABB bounds, pivot-aware physics
    |-- 30–60 Hz rigid-body simulation, grip/trigger grab-and-throw + haptics
    |-- Tabletop surface registry (persisted manual + silent session-only passive)
    |-- Free-floating 3D AI cursor avatar, messenger-style bubbles, and 2D/3D overlay callouts
```

---

## Key Capabilities

- **Floating Wayland/X11 Windows:** Launch any GUI binary on `DISPLAY=:0` and automatically float its `gamescope.gamescope-0.window.<id>` overlay into world space (`dock_location="world"`, or `"dashboard"` to leave docked), inspect `GAMESCOPE_FOCUSABLE_WINDOWS`, capture the Gamescope screen, and close windows cleanly. Optional standing-space placement (`position="right"|"left"|"above"|"below"` or explicit `x,y,z`) uses SteamVR's loopback `vrwebhelper` DevTools (`127.0.0.1:8089`) to set the dashboard React `xfTransform` and restore the previously docked desktop so it is not left hidden.
- **Mixed-Reality FOV, Aligned 85° Laser Ray & Metric Depth (`capture_fov`):**
  - Primary capture uses SteamVR's `IVRScreenshots` (~220 ms), falling back to a visible `system.HeadsetView` or V4L2 (`/dev/video99`).
  - Projects the controller's live `/user/hand/{left,right}/pose/tip` pointer ray into the screenshot using SteamVR's symmetric **85° screenshot FOV** so the annotated ray aligns with the OEM pointer. Raw frames remain completely unannotated when `annotate_laser=false`.
  - Pure-Python **stereo-disparity depth** (`measure_depth=true`) computes real metric depth at the laser reticle directly from `TakeStereoScreenshot`'s side-by-side stereo PNG (`960×1080` per eye, calibrated IPD baseline) with zero extra camera contention.
- **Native 3D Models with Automatic `.obj` AABB & Pivot-Aware Placement:**
  - Spawns stock SteamVR rendermodels, custom `.obj` meshes, or auto-converted `.glb`/`.gltf`/`.stl` files natively into SteamVR's `IVRMailbox_002` SceneGraph with general `tint` support.
  - Scans `.obj` vertex bounds once on spawn to compute exact scaled `half_extents` and `bottom_offset_y` (falling back cleanly to `scale * 0.5` if unreadable). Both center-pivoted meshes (origin at center) and bottom-pivoted meshes (origin at base) rest flush on desks and floors regardless of `scale`.
  - Pass `surface_id="nearest"` (or an explicit surface ID) on `spawn_3d_model` to place any model directly on top of a registered surface without manual height math.
- **30–60 Hz Rigid-Body Physics & Grab-and-Throw:**
  - Cached Chaperone bounds, delta-only SceneGraph publishing, and stationary-controller sleep preservation eliminate idle compositor spam.
  - Squeeze **grip** or **trigger** near any physics-enabled model to grab it, carry it smoothly with the controller pose, and release to throw it with smoothed controller velocity and haptic feedback on grab/release.
- **Tabletop Surfaces (Manual + Passive Resting Detection):**
  - Explicit `mark_surface` registers a persisted horizontal tabletop surface with optional wireframe outline and 4 draggable corner handles.
  - Passive resting-controller detection silently registers temporary, session-only surfaces (never written to disk, capped automatically) with no unrequested visual clutter.
- **Messenger-Style Cursor Bubbles:**
  - `cursor_bubble` shows up to 3 reply / thought / typing pills on a single companion overlay tethered beside the cursor, with distance-aware width, HMD billboarding, and TTL fade-out (no per-frame texture uploads).
  - `cursor_glide(thought=...)` can narrate a thought bubble in the same round-trip as a glide.
- **On-Demand `libei` Input & Shutter Cues:**
  - `frame-ei-input` connects to `gamescope-0-ei` for a single pointer/click/scroll/key/text action and disconnects immediately so no lingering virtual input devices remain.
  - Configurable capture shutter sound and controller haptic feedback via `set_capture_preferences`.

---

## Tool Reference (24 MCP Tools)

### Spatial State & Health
| Tool | Description |
| --- | --- |
| `health_check` | Check daemon Unix socket, SteamVR, Gamescope `PerAppId`, `gamescope-0-ei`, and `DISPLAY=:0`. |
| `get_spatial_state` | Return HMD pose, left/right controller laser rays & overlay hits, Chaperone bounds, overlays, surfaces, and Gamescope windows. |

### Windows & Floating Apps
| Tool | Description |
| --- | --- |
| `list_windows` | List `GAMESCOPE_FOCUSABLE_WINDOWS` matched to Gamescope SteamVR overlay keys. |
| `launch_floating_app` | Launch a GUI command on `DISPLAY=:0` and float its overlay into `world` (default) or `dashboard`. Optional `position` / `x,y,z` / `gap_m` / `relative_to` place the new window; `restore_previous_window` (default true) restores the previously visible docked desktop. |
| `move_floating_window` | Move an already-floating Gamescope window via vrwebhelper CDP (`position` relative to another overlay, explicit `x,y,z`, or delta `dx,dy,dz`). |
| `close_window` | Close a tracked window by `pid` or X11 `window_id` via `WM_DELETE_WINDOW` / `SIGTERM`. |

### Vision, FOV & Depth
| Tool | Description |
| --- | --- |
| `capture_fov` | Capture mixed-reality FOV (`IVRScreenshots` primary, `HeadsetView` / V4L2 fallback) with optional 85° laser annotation (`annotate_laser`), reticle crop (`include_crop`), and stereo-disparity metric depth (`measure_depth`). |
| `capture_screen` | Capture the Gamescope display via `gamescopectl screenshot` (fallback: `xwd`). |
| `set_capture_preferences` | Persist capture `shutter_sound` and `shutter_haptic` preferences. |

### Input & 3D Cursor Avatar
| Tool | Description |
| --- | --- |
| `input_action` | Send one on-demand `libei` action (`move`, `click`, `scroll`, `key`, `text`) and disconnect immediately. |
| `cursor_glide` | Glide the free-floating 3D AI cursor overlay to `(x, y, z)` or an auto-staged nearby point. Optional `thought` / `thought_ttl_s` posts a thought bubble in the same call. |
| `cursor_hide` | Hide the 3D AI cursor overlay and clear any active cursor bubbles. |
| `cursor_bubble` | Show a messenger-style `reply`, `thought`, or `typing` bubble beside the cursor (`clear=true` removes all). |

### 3D Models, Callouts & Physics
| Tool | Description |
| --- | --- |
| `spawn_3d_model` | Spawn a native SceneGraph mesh (stock rendermodel, `.obj`, or `.glb`/`.gltf`/`.stl`) with optional `tint`/`color`, `physics`, automatic `.obj` AABB bounds, and `surface_id` (`"nearest"` or explicit id) placement. |
| `remove_3d_model` | Remove a spawned native 3D model by `model_id`. |
| `apply_impulse` | Apply a world-space linear impulse `[ix, iy, iz]` to a physics-enabled model. |
| `set_object_physics` | Enable or update rigid-body physics (`mass`, `restitution`, `friction`, `velocity`) on a spawned model. |
| `draw_callout` | Create a 3D floating callout card (cursor glides to the staging point first by default). |
| `draw_3d_object` | Create a lightweight 3D overlay primitive (`cube`, `sphere`, `pyramid`, `ring`). |
| `clear_drawings` | Clear one drawing by `drawing_id`, or all MCP drawings and native 3D models. |

### Tabletop Surfaces
| Tool | Description |
| --- | --- |
| `mark_surface` | Register a persisted horizontal tabletop surface at the pointing controller (optional wireframe outline + draggable corner handles). |
| `show_surface_outline` | Show or hide the wireframe outline and draggable corner handles for a registered surface. |
| `list_surfaces` | List all active (persisted and session-only) tabletop surfaces. |
| `remove_surface` | Remove a registered surface by `surface_id`. |

---

## Quickstart (On Steam Frame, No Root)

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
5. Call `spawn_3d_model(source="unit_cube", scale=0.1, physics=true, surface_id="nearest")` — confirm flush placement, bounce, and grip/trigger grab-and-throw.
6. Optional 3D window placement: set `VRWebHelper.DebuggerEnabled` in `steamvr.vrsettings` (loopback `127.0.0.1:8089`), then `launch_floating_app(command=["konsole"], position="right")`.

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
scripts/              install-on-frame.sh, verify.sh, scan_pii.py
tests/                Python pytest suite & mock daemon
```

---

## License

MIT — see [LICENSE](LICENSE). Vendored OpenVR headers under `daemon/third_party/openvr/` remain under Valve's BSD-3-Clause license.

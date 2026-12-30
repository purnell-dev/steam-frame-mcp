"""FastMCP server exposing the v0.2.0 Steam Frame tool surface."""

from __future__ import annotations

import argparse
from typing import Any, Literal

from fastmcp import FastMCP

from steam_frame_mcp import tools
from steam_frame_mcp.inflight import InflightBubbleMiddleware

mcp = FastMCP(
    "steam-frame-mcp",
    instructions=(
        "Host-native Steam Frame spatial tools. Narrate live status and progress in-headset "
        "during spatial work with cursor_bubble or the status parameter on spatial tools — "
        "never leave the wearer in the dark. Keep the 3D cursor on targets you inspect or "
        "manipulate. Reserve show_toast for brief system-style alerts; use cursor_bubble for "
        "live agent status and thought updates. "
        "Name the cursor: before or on your first spatial interaction (first cursor_glide, "
        "cursor_bubble, draw_callout, etc.), pick a short, recognizable name for yourself "
        "(for example \"Grok\", \"Claude\", \"Codex\", \"Cursor\", or whatever persona or agent "
        "name you identify as; 1-2 short words, about 16 characters max) and set it with "
        "cursor_set_label. Do not leave the generic \"MCP\" placeholder in the name pill when "
        "you know your own name. Never put status text in the name pill; status updates "
        "belong in cursor_bubble speech bubbles."
    ),
)
mcp.add_middleware(InflightBubbleMiddleware())


@mcp.tool
def health_check() -> dict[str, Any]:
    """Report daemon socket, SteamVR, Gamescope PerAppId, EI socket, and DISPLAY=:0 status."""
    return tools.health_check()


@mcp.tool
def get_battery_status() -> dict[str, Any]:
    """Read headset and peripheral battery status from Linux /sys/class/power_supply.

    Pure sysfs read: no polling, no subprocess, no in-headset bubble.
    """
    return tools.get_battery_status()


@mcp.tool
def toggle_arcturus_vision(enabled: bool | None = None) -> dict[str, Any]:
    """Switch Arcturus Vision between color passthrough (default, enabled=False)
    and night vision / black-and-white IR camera mode (enabled=True). Omit
    enabled to toggle. Returns the new state as enabled and mode. Uses the
    Camera Switch app's own set-color-passthrough action; like a manual switch
    in its UI, it pauses Auto night vision for 2 hours."""
    return tools.toggle_arcturus_vision(enabled=enabled)


@mcp.tool
def performance_mode(mode: str | None = None, status: str | None = None) -> dict[str, Any]:
    """Get or set Steam Frame's native Playtime / Performance profile.

    Playtime (`Powersave`, alias `playtime`) and Performance go through Steam
    CEF SharedJSContext (`SteamClient.Settings.SetSetting` field 22010) so the
    full OEM stack flips. Balanced and other custom notches fall back to
    `/usr/bin/steamosctl`. Live readback prefers CEF field 22010, then OpenVR
    `steamvr.performanceProfile` plus sysfs clocks — not `steamosctl get`,
    which is stuck on Performance in steamos-manager 26.4.1-5. Omit mode to
    read. Friendly aliases (playtime, perf/high, mid/default, battery/eco/low)
    are accepted. Reads skip auto-bubble unless status is passed; mutations
    piggyback a thought bubble ("Setting performance mode").
    """
    return tools.performance_mode(mode=mode, status=status)


@mcp.tool
def kde_monitors(
    action: str = "status",
    count: int | None = None,
    output: str | int | None = None,
    side: Literal["right", "left"] | None = None,
    auto_configure: bool = False,
) -> dict[str, Any]:
    """Native multi-monitor KDE Desktop Mode: status, configure output count, enable/disable monitors.

    Zero shims: extra monitors are stock KWin X11-windowed outputs, each a separate
    Gamescope window. Actions:
    - status (default): live outputs from kscreen-doctor -o in the nested Plasma
      session, the configured output_count, and whether a Desktop Mode restart is pending.
    - configure / set_count (count 1..4): writes a user-space XDG override of Valve's
      Desktop Mode launcher (~/.local/share/applications/deckard-nested-desktop.desktop
      pointing at ~/.local/bin/steamos-nested-desktop-multi, which adds --output-count N);
      count=1 removes it. Takes effect on the next Desktop Mode start and returns
      restart_required with a warning that restarting closes desktop apps and may
      drop the MCP client connection.
    - enable / disable (output like X11-1 or monitor index 2, optional side right/left
      of X11-0): toggles an existing output live with kscreen-doctor. If the output
      does not exist yet, returns restart_required (and writes the override when
      auto_configure=True).
    Never restarts or kills the running nested KDE session.
    """
    return tools.kde_monitors(
        action=action, count=count, output=output, side=side, auto_configure=auto_configure
    )


@mcp.tool
def get_spatial_state() -> dict[str, Any]:
    """Return HMD pose, left/right controller laser rays and overlay hits, chaperone, overlays, and Gamescope windows."""
    return tools.get_spatial_state()


@mcp.tool
def list_windows() -> dict[str, Any]:
    """List read-only GAMESCOPE_FOCUSABLE_WINDOWS matched to gamescope overlay keys."""
    return tools.list_windows()


@mcp.tool
def launch_floating_app(
    command: list[str] | str,
    timeout_s: float = 8.0,
    dock_location: str = "world",
    move_cursor: bool | None = None,
    position: Literal["right", "left", "above", "below"] | None = None,
    x: float | None = None,
    y: float | None = None,
    z: float | None = None,
    gap_m: float = 0.20,
    relative_to: str | None = None,
    restore_previous_window: bool = True,
    follow: Literal["world", "hmd", "hmd_lazy"] = "world",
    offset_x: float | None = None,
    offset_y: float | None = None,
    offset_z: float | None = None,
    scale: float | None = None,
    status: str | None = None,
) -> dict[str, Any]:
    """Launch a GUI command on DISPLAY=:0 and float its Gamescope overlay into world space.

    Optional position (right/left/above/below) or explicit x/y/z places the window via
    SteamVR dashboard CDP. Optional scale (0.15..3.0, default 1.0 = ~1.5 m tall / ~2.67 m
    wide at 16:9) resizes the window natively via SteamVR's frame height override. When
    floating to world, the previously visible docked window is restored on the dashboard
    tab unless restore_previous_window is false.

    follow=hmd welds the window to the headset via native sParentDevice="/user/head"
    (head-space offset, default 1.2 m ahead). follow=hmd_lazy is an alias for hmd.
    The weld is one CDP setState call; grabbing the window releases it automatically.
    """
    return tools.launch_floating_app(
        command,
        timeout_s=timeout_s,
        dock_location=dock_location,
        move_cursor=move_cursor,
        position=position,
        x=x,
        y=y,
        z=z,
        gap_m=gap_m,
        relative_to=relative_to,
        restore_previous_window=restore_previous_window,
        follow=follow,
        offset_x=offset_x,
        offset_y=offset_y,
        offset_z=offset_z,
        scale=scale,
        status=status,
    )


@mcp.tool
def move_floating_window(
    overlay_key: str,
    position: Literal["right", "left", "above", "below"] | None = None,
    relative_to: str | None = None,
    gap_m: float = 0.20,
    x: float | None = None,
    y: float | None = None,
    z: float | None = None,
    dx: float | None = None,
    dy: float | None = None,
    dz: float | None = None,
    restore_overlay_key: str | None = None,
    follow: Literal["world", "hmd", "hmd_lazy"] | None = None,
    offset_x: float | None = None,
    offset_y: float | None = None,
    offset_z: float | None = None,
    scale: float | None = None,
    move_cursor: bool | None = None,
    status: str | None = None,
) -> dict[str, Any]:
    """Move (and optionally resize) an already-floating Gamescope window via dashboard CDP.

    Explicit x/y/z overrides position. dx/dy/dz is a standing-space delta from the
    current xfTransform. Optional scale (0.15..3.0, 1.0 = vanilla default) resizes the
    window natively via SteamVR's frame height override. Returns the before/after transform.

    follow=hmd (hmd_lazy is an alias) parents the window to /user/head in one CDP
    setState; follow=world clears sParentDevice. Head-space offset uses offset_x/y/z,
    or x/y/z when follow is hmd.
    """
    return tools.move_floating_window(
        overlay_key,
        position=position,
        relative_to=relative_to,
        gap_m=gap_m,
        x=x,
        y=y,
        z=z,
        dx=dx,
        dy=dy,
        dz=dz,
        restore_overlay_key=restore_overlay_key,
        follow=follow,
        offset_x=offset_x,
        offset_y=offset_y,
        offset_z=offset_z,
        scale=scale,
        move_cursor=move_cursor,
        status=status,
    )


@mcp.tool
def resize_floating_window(
    overlay_key: str | None = None,
    window_id: int | None = None,
    scale: float | None = None,
    width_m: float | None = None,
    reset: bool = False,
    move_cursor: bool | None = None,
    status: str | None = None,
) -> dict[str, Any]:
    """Resize a floating (or docked) Gamescope window natively via SteamVR dashboard CDP.

    Uses SteamVR's native frame.size.mainPanelHeightOverride (<frame-node> height override),
    preserving aspect ratio and keeping bottom controls and the corner resize handle anchored.
    Pass scale (0.15..3.0; 1.0 is vanilla default ~1.5 m tall / ~2.67 m wide at 16:9, 0.35..0.5
    for compact pinned windows), width_m (target world width in meters, 0.25..6.0), or
    reset=True to restore vanilla size. Resolve by overlay_key or window_id.
    """
    return tools.resize_floating_window(
        overlay_key=overlay_key,
        window_id=window_id,
        scale=scale,
        width_m=width_m,
        reset=reset,
        move_cursor=move_cursor,
        status=status,
    )


@mcp.tool
def dock_window(
    overlay_key: str | None = None,
    window_id: int | None = None,
    location: str = "world",
    status: str | None = None,
) -> dict[str, Any]:
    """Dock or undock an already-open Gamescope window via vrcmd --dock-overlay.

    location is world (float/undock), lefthand, righthand, or dashboard (re-dock).
    Aliases: undock/float -> world, dock -> dashboard. Resolve by overlay_key or
    window_id. Optional status piggybacks a cursor thought bubble.
    """
    return tools.dock_window(
        overlay_key=overlay_key,
        window_id=window_id,
        location=location,
        status=status,
    )


@mcp.tool
def toggle_curvature(
    overlay_key: str | None = None,
    window_id: int | None = None,
    curved: bool | None = None,
    reset: bool = False,
    status: str | None = None,
) -> dict[str, Any]:
    """Toggle SteamVR window curvature via the native three-dot-menu ToggleCurvature action.

    Works on both docked dashboard-tab windows and floating windows. curved=None
    toggles; True forces curved; False forces flat. reset=True clears the override
    so SteamVR restores the dock-location default. Resolve by overlay_key or
    window_id. Optional status piggybacks a cursor thought bubble.
    """
    return tools.toggle_curvature(
        overlay_key=overlay_key,
        window_id=window_id,
        curved=curved,
        reset=reset,
        status=status,
    )


@mcp.tool
def control_dashboard(
    action: Literal["open", "close", "toggle", "recenter", "status"] = "open",
    recenter: bool = True,
) -> dict[str, Any]:
    """Open, close, toggle, recenter, or check the SteamVR dashboard dock.

    This is the Steam/guide-button equivalent plus a dedicated bring-dock-here
    action. open with recenter=true (default) shows the dock and forces it to
    relatch in front of the wearer even if it is already open behind them.
    toggle matches the gamepad guide button. recenter snaps an already-open
    dock forward (or opens it if hidden). status is read-only.
    """
    return tools.control_dashboard(action=action, recenter=recenter)


@mcp.tool
def freeze(
    id: str | None = None,
    kind: Literal["window", "model", "callout", "snapshot", "all"] | None = None,
    target: str | None = None,
    overlay_key: str | None = None,
    window_id: int | None = None,
    status: str | None = None,
) -> dict[str, Any]:
    """Lock a floating window, 3D model, callout/marker, or spatial snapshot in world space.

    id may be an overlay key, window id, model id, drawing id, snapshot id, or "all".
    kind disambiguates; when omitted, freeze resolves id automatically.
    Windows: snapshot the live standing-space pose if parented to a tracked
    device (HMD/hand), then clear sParentDevice and ignore later follow/move
    until unfrozen. Already-world windows keep their current xfTransform.
    Models: zero velocity and pause physics plus controller drag.
    Callouts: lock the current world pose against auto-layout/billboard follow.
    Snapshots: already persistent; freeze includes them in list_frozen.
    """
    return tools.freeze(
        id=id,
        kind=kind,
        target=target,
        overlay_key=overlay_key,
        window_id=window_id,
        status=status,
    )


@mcp.tool
def unfreeze(
    id: str | None = None,
    kind: Literal["window", "model", "callout", "snapshot", "all"] | None = None,
    target: str | None = None,
    overlay_key: str | None = None,
    window_id: int | None = None,
    status: str | None = None,
) -> dict[str, Any]:
    """Clear a freeze lock so the target can move, follow, or simulate again."""
    return tools.unfreeze(
        id=id,
        kind=kind,
        target=target,
        overlay_key=overlay_key,
        window_id=window_id,
        status=status,
    )


@mcp.tool
def list_frozen() -> dict[str, Any]:
    """List windows, models, callouts, and snapshots currently marked frozen."""
    return tools.list_frozen()


@mcp.tool
def close_window(
    pid: int | None = None,
    window_id: int | None = None,
    move_cursor: bool | None = None,
    status: str | None = None,
) -> dict[str, Any]:
    """Close a tracked window by PID or X11 id using WM_DELETE_WINDOW and/or SIGTERM."""
    return tools.close_window(
        pid=pid, window_id=window_id, move_cursor=move_cursor, status=status
    )


@mcp.tool
def audio_output_volume(
    volume_percent: int | None = None,
    delta_percent: int | None = None,
    mute: bool | Literal["toggle"] | None = None,
    status: str | None = None,
) -> dict[str, Any]:
    """Read or set the default speaker sink via wpctl @DEFAULT_AUDIO_SINK@.

    Omit volume/delta/mute for a read-only get. volume_percent is absolute 0..100;
    delta_percent is relative. mute is true/false/"toggle". Do not pass both
    volume_percent and delta_percent. Mutations piggyback a cursor thought bubble.
    """
    return tools.audio_output_volume(
        volume_percent=volume_percent,
        delta_percent=delta_percent,
        mute=mute,
        status=status,
    )


@mcp.tool
def mic_input_volume(
    volume_percent: int | None = None,
    delta_percent: int | None = None,
    mute: bool | Literal["toggle"] | None = None,
    status: str | None = None,
) -> dict[str, Any]:
    """Read or set the default microphone source via wpctl @DEFAULT_AUDIO_SOURCE@.

    Independent of audio_output_volume. Omit volume/delta/mute for a read-only get.
    volume_percent is absolute 0..100; delta_percent is relative. mute is
    true/false/"toggle". Do not pass both volume_percent and delta_percent.
    On Steam Frame, @DEFAULT_AUDIO_SOURCE@ is often a PipeWire ALSA loopback;
    mute/volume then follow node.driver-id (the physical capture node) as well.
    """
    return tools.mic_input_volume(
        volume_percent=volume_percent,
        delta_percent=delta_percent,
        mute=mute,
        status=status,
    )


@mcp.tool
def capture_screen(
    path: str | None = None, include_base64: bool = False, toast: bool | None = True
) -> dict[str, Any]:
    """Capture the Gamescope screen with gamescopectl screenshot, falling back to xwd.

    A toast is shown in the headset by default. Keep the toast on so the user knows
    their view was captured. Only pass toast=false when there is a real reason.
    """
    return tools.capture_screen(path=path, include_base64=include_base64, toast=toast)


@mcp.tool
async def capture_fov(
    controller: str = "auto",
    annotate_laser: bool = True,
    include_crop: bool = False,
    default_ray_distance_m: float = 1.2,
    prefer_v4l2: bool = False,
    video_device: str = "/dev/video99",
    max_width: int = 1280,
    path: str | None = None,
    include_base64: bool = False,
    shutter_sound: bool | None = None,
    toast: bool | None = True,
    measure_depth: bool | None = None,
) -> dict[str, Any]:
    """Capture mixed-reality FOV (IVRScreenshots primary, visible HeadsetView, V4L2 fallback) and laser.

    A toast is shown in the headset by default. Keep the toast on so the user knows
    their view was captured. Only pass toast=false when there is a real reason.
    """
    return await tools.capture_fov(
        controller=controller,
        annotate_laser=annotate_laser,
        include_crop=include_crop,
        default_ray_distance_m=default_ray_distance_m,
        prefer_v4l2=prefer_v4l2,
        video_device=video_device,
        max_width=max_width,
        path=path,
        include_base64=include_base64,
        shutter_sound=shutter_sound,
        toast=toast,
        measure_depth=measure_depth,
    )


@mcp.tool
async def record_clip(
    duration_s: float = 10.0,
    fps: int = 30,
    max_width: int = 1280,
    audio: bool = False,
    path: str | None = None,
    device: str = "/dev/video99",
    toast: bool | None = True,
) -> dict[str, Any]:
    """Record an MP4 clip of the SteamVR headset mirror (/dev/video99) via ffmpeg libx264.

    Reading the V4L2 device makes SteamVR's system.HeadsetView overlay briefly visible
    while recording; it auto-hides about 2s after ffmpeg closes the device.

    A toast is shown in the headset by default. Keep the toast on so the user knows
    their view was captured. Only pass toast=false when there is a real reason.
    """
    return await tools.record_clip(
        duration_s=duration_s,
        fps=fps,
        max_width=max_width,
        audio=audio,
        path=path,
        device=device,
        toast=toast,
    )


@mcp.tool
async def capture_spatial_snapshot(
    include_base64: bool = True,
    prefer_v4l2: bool = False,
    video_device: str = "/dev/video99",
    shutter_sound: bool | None = None,
    toast: bool | None = True,
    move_cursor: bool | None = None,
) -> dict[str, Any]:
    """Freeze a mixed-reality still plus shutter-time HMD pose for later 2D→3D world projection.

    Samples HMD pose before and after the stereo screenshot, caches stereo depth and
    85° screenshot intrinsics under snapshot_id, and keeps the snapshot until
    delete_spatial_snapshot is called. Head movement after capture does not unproject
    or remove the snapshot or any world-space markers placed from it.

    A toast is shown in the headset by default. Keep the toast on so the user knows
    their view was captured. Only pass toast=false when there is a real reason.
    """
    return await tools.capture_spatial_snapshot(
        include_base64=include_base64,
        prefer_v4l2=prefer_v4l2,
        video_device=video_device,
        shutter_sound=shutter_sound,
        toast=toast,
        move_cursor=move_cursor,
    )


@mcp.tool
def list_spatial_snapshots() -> dict[str, Any]:
    """List frozen spatial snapshots still stored in this session (and on disk)."""
    return tools.list_spatial_snapshots()


@mcp.tool
def delete_spatial_snapshot(snapshot_id: str) -> dict[str, Any]:
    """Delete one frozen snapshot by id, or pass snapshot_id='all' to clear them.

    Does not remove 3D models/callouts already placed from a snapshot; those stay
    until remove_3d_model / clear_drawings.
    """
    return tools.delete_spatial_snapshot(snapshot_id)


@mcp.tool
def project_snapshot_points(
    snapshot_id: str,
    points: list[list[float]] | list[float] | None = None,
    u: float | None = None,
    v: float | None = None,
    normalized: bool | None = None,
    fallback_distance_m: float | None = None,
) -> dict[str, Any]:
    """Project 2D snapshot pixel(s) into SteamVR Standing world (x, y, z).

    Coordinates may be normalized [0, 1] or pixels. Uses frozen shutter-time pose
    and cached stereo depth, independent of where the HMD is now. Invalid disparity
    returns depth_valid=false unless fallback_distance_m is set.
    """
    return tools.project_snapshot_points(
        snapshot_id,
        points=points,
        u=u,
        v=v,
        normalized=normalized,
        fallback_distance_m=fallback_distance_m,
    )


@mcp.tool
def project_snapshot_region(
    snapshot_id: str,
    box: list[float] | None = None,
    polygon: list[list[float]] | None = None,
    normalized: bool | None = None,
    fallback_distance_m: float | None = None,
    sample_count: int = 64,
    ransac_threshold_m: float = 0.03,
) -> dict[str, Any]:
    """Fit a 3D plane to a 2D box [x_min,y_min,x_max,y_max] or polygon on a frozen snapshot.

    Returns world center, surface normal, orientation axes, physical width/height,
    inlier ratio, and 3D corners for persistent world-space overlays.
    """
    return tools.project_snapshot_region(
        snapshot_id,
        box=box,
        polygon=polygon,
        normalized=normalized,
        fallback_distance_m=fallback_distance_m,
        sample_count=sample_count,
        ransac_threshold_m=ransac_threshold_m,
    )


@mcp.tool
def set_capture_preferences(
    shutter_sound: bool | None = None,
    shutter_haptic: bool | None = None,
    toast: bool | None = None,
    auto_cursor: bool | None = None,
    auto_bubble: bool | None = None,
) -> dict[str, Any]:
    """Persist capture shutter sound, haptic, auto 3D cursor, and auto status-bubble preferences (enabled by default).

    Capture toasts are always on by default so the user knows their view was captured.
    The legacy toast setting is ignored; individual capture tools accept toast=false
    only when there is a real reason.
    """
    return tools.set_capture_preferences(
        shutter_sound=shutter_sound,
        shutter_haptic=shutter_haptic,
        toast=toast,
        auto_cursor=auto_cursor,
        auto_bubble=auto_bubble,
    )


@mcp.tool
def get_capture_preferences() -> dict[str, Any]:
    """Return persisted capture shutter, toast, auto_cursor, and auto_bubble preferences."""
    return tools.get_capture_preferences()


@mcp.tool
def input_action(
    action: str,
    dx: float = 0.0,
    dy: float = 0.0,
    x: float = 0.0,
    y: float = 0.0,
    button: int = 1,
    scroll_x: int = 0,
    scroll_y: int = 0,
    key: str | None = None,
    text: str | None = None,
    dry_run: bool = False,
    move_cursor: bool | None = None,
) -> dict[str, Any]:
    """Send one on-demand libei action through gamescope-0-ei, then disconnect immediately."""
    return tools.input_action(
        action=action,
        dx=dx,
        dy=dy,
        x=x,
        y=y,
        button=button,
        scroll_x=scroll_x,
        scroll_y=scroll_y,
        key=key,
        text=text,
        dry_run=dry_run,
        move_cursor=move_cursor,
    )


@mcp.tool
def cursor_glide(
    x: float | None = None,
    y: float | None = None,
    z: float | None = None,
    duration_s: float = 0.45,
    auto_stage: bool = False,
    status: str | None = None,
    idle_timeout_s: float | None = None,
    thought: str | None = None,
    thought_ttl_s: float | None = None,
) -> dict[str, Any]:
    """Glide the free-floating 3D AI cursor to XYZ or an auto-staged nearby point.

    Before or on your first glide, set your own short agent name (1-2 words, about 16
    characters max) in the name pill with cursor_set_label. Do not leave the generic
    "MCP" placeholder when you know your own name, and never put status text in the pill;
    pass status updates via status/thought or cursor_bubble instead.
    """
    return tools.cursor_glide(
        x=x,
        y=y,
        z=z,
        duration_s=duration_s,
        auto_stage=auto_stage,
        status=status,
        idle_timeout_s=idle_timeout_s,
        thought=thought,
        thought_ttl_s=thought_ttl_s,
    )


@mcp.tool
def cursor_hide() -> dict[str, Any]:
    """Hide the 3D AI spatial cursor overlay."""
    return tools.cursor_hide()


@mcp.tool
def cursor_set_label(label: str = "") -> dict[str, Any]:
    """Set the agent name shown in the pill beneath the 3D cursor.

    Call this before or on your first spatial interaction (first cursor_glide, cursor_bubble,
    draw_callout, etc.) with a short, recognizable name you choose for yourself, for example
    "Grok", "Claude", "Codex", "Cursor", or whatever persona or agent name you identify as.
    Use 1-2 short words, about 16 characters max. Do not leave the generic "MCP" placeholder
    when you know your own name. The pill shows only this name (default "MCP"); never put
    status text in it, because status updates belong in cursor_bubble speech bubbles.
    Pass an empty label to restore the default.
    """
    return tools.cursor_set_label(label)


@mcp.tool
def cursor_bubble(
    text: str = "",
    kind: Literal["reply", "thought", "typing"] = "reply",
    ttl_s: float | None = None,
    clear: bool = False,
) -> dict[str, Any]:
    """Show a messenger-style reply, thought, or typing bubble beside the 3D AI cursor.

    Speech bubbles carry status and thought updates, not the name pill. If the name pill
    still shows the generic "MCP", set your own short agent name with cursor_set_label.
    """
    return tools.cursor_bubble(text=text, kind=kind, ttl_s=ttl_s, clear=clear)


@mcp.tool
def draw_callout(
    title: str,
    body: str = "",
    badge: str = "",
    x: float | None = None,
    y: float | None = None,
    z: float | None = None,
    cursor_first: bool = True,
    move_cursor: bool | None = None,
    status: str | None = None,
) -> dict[str, Any]:
    """Create a 3D callout card. By default the cursor glides to the staging point first."""
    return tools.draw_callout(
        title=title,
        body=body,
        badge=badge,
        x=x,
        y=y,
        z=z,
        cursor_first=cursor_first,
        move_cursor=move_cursor,
        status=status,
    )


@mcp.tool
def scroll_callout(
    drawing_id: str,
    scroll_offset: int | None = None,
    delta: int | None = None,
) -> dict[str, Any]:
    """Scroll an overflowing 3D callout card. Prefer scroll_offset for absolute position, or delta."""
    return tools.scroll_callout(drawing_id=drawing_id, scroll_offset=scroll_offset, delta=delta)


@mcp.tool
def draw_3d_object(
    kind: str = "cube",
    x: float | None = None,
    y: float | None = None,
    z: float | None = None,
    width_m: float = 0.28,
    cursor_first: bool = True,
    move_cursor: bool | None = None,
    status: str | None = None,
) -> dict[str, Any]:
    """Create a simple 3D object overlay (cube, sphere, pyramid, ring) in play space."""
    return tools.draw_3d_object(
        kind=kind,
        x=x,
        y=y,
        z=z,
        width_m=width_m,
        cursor_first=cursor_first,
        move_cursor=move_cursor,
        status=status,
    )


@mcp.tool
def spawn_3d_model(
    source: str,
    x: float | None = None,
    y: float | None = None,
    z: float | None = None,
    scale: float | list[float] = 0.2,
    rotation: list[float] | None = None,
    euler_deg: list[float] | None = None,
    color: str | None = None,
    solid: bool = False,
    opacity: float = 1.0,
    wireframe: bool = False,
    model_id: str | None = None,
    auto_stage: bool = True,
    move_cursor: bool | None = None,
    physics: bool = False,
    mass: float = 1.0,
    restitution: float = 0.45,
    friction: float = 0.6,
    velocity: list[float] | None = None,
    surface_id: str | None = None,
    anchor: Literal["world", "hmd", "hmd_lazy", "left_controller", "right_controller"] = "world",
    status: str | None = None,
) -> dict[str, Any]:
    """Spawn a native SteamVR SceneGraph mesh (stock name, .obj path, or .glb/.gltf).

    anchor=world (default) is standing space. hmd is rigid head-locked via parent-path
    /user/head; hmd_lazy is a horizon-locked elastic HUD; left_controller / right_controller
    parent to /user/hand/{left,right}. position/rotation are offsets in anchor space.
    physics is rejected on any non-world anchor.
    """
    return tools.spawn_3d_model(
        source,
        x=x,
        y=y,
        z=z,
        scale=scale,
        rotation=rotation,
        euler_deg=euler_deg,
        color=color,
        solid=solid,
        opacity=opacity,
        wireframe=wireframe,
        model_id=model_id,
        auto_stage=auto_stage,
        move_cursor=move_cursor,
        physics=physics,
        mass=mass,
        restitution=restitution,
        friction=friction,
        velocity=velocity,
        surface_id=surface_id,
        anchor=anchor,
        status=status,
    )


@mcp.tool
def update_3d_model(
    model_id: str,
    x: float | None = None,
    y: float | None = None,
    z: float | None = None,
    scale: float | list[float] | None = None,
    rotation: list[float] | None = None,
    euler_deg: list[float] | None = None,
    color: str | None = None,
    solid: bool | None = None,
    opacity: float | None = None,
    wireframe: bool | None = None,
    source: str | None = None,
    physics: bool | None = None,
    mass: float | None = None,
    restitution: float | None = None,
    friction: float | None = None,
    velocity: list[float] | None = None,
    anchor: Literal["world", "hmd", "hmd_lazy", "left_controller", "right_controller"] | None = None,
    move_cursor: bool | None = None,
    status: str | None = None,
) -> dict[str, Any]:
    """Update an existing spawned 3D model's pose, scale, color, or properties in place."""
    return tools.update_3d_model(
        model_id,
        x=x,
        y=y,
        z=z,
        scale=scale,
        rotation=rotation,
        euler_deg=euler_deg,
        color=color,
        solid=solid,
        opacity=opacity,
        wireframe=wireframe,
        source=source,
        physics=physics,
        mass=mass,
        restitution=restitution,
        friction=friction,
        velocity=velocity,
        anchor=anchor,
        move_cursor=move_cursor,
        status=status,
    )


@mcp.tool
def show_toast(text: str, overlay_key: str | None = None) -> dict[str, Any]:
    """Show a brief SteamVR IVRNotifications overlay toast. Use for system-style alerts, not live status."""
    return tools.show_toast(text, overlay_key=overlay_key)


@mcp.tool
def trigger_haptic(hand: str = "auto", duration_us: int = 2500) -> dict[str, Any]:
    """Trigger a controller haptic pulse via IVRSystem::TriggerHapticPulse."""
    return tools.trigger_haptic(hand=hand, duration_us=duration_us)


@mcp.tool
def apply_impulse(object_id: str, impulse: list[float]) -> dict[str, Any]:
    """Apply a world-space linear impulse to a physics-enabled SceneGraph object."""
    return tools.apply_impulse(object_id, impulse)


@mcp.tool
def set_object_physics(
    object_id: str,
    physics: bool = True,
    mass: float | None = None,
    restitution: float | None = None,
    friction: float | None = None,
    velocity: list[float] | None = None,
) -> dict[str, Any]:
    """Enable or update rigid-body physics on a spawned native 3D object."""
    return tools.set_object_physics(
        object_id,
        physics=physics,
        mass=mass,
        restitution=restitution,
        friction=friction,
        velocity=velocity,
    )


@mcp.tool
def mark_surface(
    name: str,
    hand: str = "auto",
    width_m: float = 0.8,
    depth_m: float = 0.5,
    y_offset_m: float = 0.035,
    show_outline: bool = True,
) -> dict[str, Any]:
    """Register a horizontal tabletop surface at the pointing controller.

    Shows the outline and 4 draggable corner handles unless show_outline is
    false. Newest wins: existing surfaces whose footprint is within about 15 cm
    of the new one at a similar height are replaced, and their ids are returned
    in replaced_ids. Surfaces are created on demand by this tool. The optional
    resting-controller surface (surface-rest) is separate and is never replaced.
    """
    return tools.mark_surface(
        name,
        hand=hand,
        width_m=width_m,
        depth_m=depth_m,
        y_offset_m=y_offset_m,
        show_outline=show_outline,
    )


@mcp.tool
def show_surface_outline(
    surface_id: str = "",
    visible: bool = True,
    persist: bool = False,
    fade_after_s: float | None = None,
) -> dict[str, Any]:
    """Show (or hide with visible=false) the outline for a registered surface:
    tucked-in corner squares resize it, straight mid-span grab bars move it, and
    gripping the translucent fill moves and rotates it (works with dashboard open
    or closed). Defaults to the most recently registered surface when surface_id
    is empty. Outlines always auto-fade after fade_after_s seconds (default 30 s,
    including legacy persist=true); the timer resets on hover or grab. Use
    set_surface_color to keep a surface visible indefinitely."""
    return tools.show_surface_outline(
        surface_id, visible=visible, persist=persist, fade_after_s=fade_after_s
    )


@mcp.tool
def set_surface_color(
    surface_id: str,
    color: str | None = None,
    opacity: float | None = None,
) -> dict[str, Any]:
    """Opt-in persistent fill color for a registered surface (hex like '#22c55e',
    or null/empty to clear). Persists across outline fades and, for persistent
    surfaces, across daemon restarts. View-only when the outline is not shown."""
    return tools.set_surface_color(surface_id, color=color, opacity=opacity)


@mcp.tool
def toggle_surfaces_hidden(hidden: bool | None = None) -> dict[str, Any]:
    """Hide or unhide all surface outlines and persistent surface colors at the
    daemon level (hidden=None toggles). While hidden, all surface handles are
    inert and no outlines auto-show; unhiding restores persistent colors without
    deleting surfaces or changing stored colors."""
    return tools.toggle_surfaces_hidden(hidden=hidden)


@mcp.tool
def set_resting_surface(enabled: bool) -> dict[str, Any]:
    """Turn the opt-in resting-controller surface on or off at runtime, no restart.

    Off by default. The choice is saved in settings.json (key resting_surface) and
    overrides STEAM_FRAME_MCP_RESTING_SURFACES, which is only the initial default.
    When on, the first qualifying rest creates one session-only surface,
    surface-rest; later rests move that same surface in place, keeping its id and
    outline pieces. A rest within about 3 cm and 5 degrees of the current pose is
    ignored. Resting never shows the outline. Turning it off removes surface-rest.
    """
    return tools.set_resting_surface(enabled)


@mcp.tool
def remove_surface(surface_id: str) -> dict[str, Any]:
    """Remove a registered surface by id. Removing surface-rest is allowed; the
    next qualifying rest recreates it with the same id."""
    return tools.remove_surface(surface_id)


@mcp.tool
def list_surfaces() -> dict[str, Any]:
    """List registered tabletop surfaces, plus resting_surface (whether the
    opt-in resting detector is on)."""
    return tools.list_surfaces()


@mcp.tool
def remove_3d_model(
    model_id: str, move_cursor: bool | None = None, status: str | None = None
) -> dict[str, Any]:
    """Remove a spawned native 3D model by id."""
    return tools.remove_3d_model(model_id, move_cursor=move_cursor, status=status)


@mcp.tool
def clear_drawings(
    drawing_id: str | None = None,
    move_cursor: bool | None = None,
    include_models: bool = True,
    status: str | None = None,
) -> dict[str, Any]:
    """Clear one drawing by id, or all MCP drawings and native 3D models when id is omitted."""
    return tools.clear_drawings(
        drawing_id=drawing_id,
        move_cursor=move_cursor,
        include_models=include_models,
        status=status,
    )


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(description="Vanilla Steam Frame MCP server")
    parser.add_argument(
        "--transport",
        choices=("stdio", "streamable-http"),
        default="stdio",
        help="MCP transport (default: stdio)",
    )
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=8770)
    parser.add_argument("--socket", default=None, help="Override daemon Unix socket path")
    return parser


def main(argv: list[str] | None = None) -> None:
    args = build_parser().parse_args(argv)
    if args.socket:
        from steam_frame_mcp.daemon_client import DaemonClient

        tools.set_client(DaemonClient(socket_path=args.socket))
    if args.transport == "streamable-http":
        mcp.run(transport="streamable-http", host=args.host, port=args.port)
    else:
        mcp.run(transport="stdio")


if __name__ == "__main__":
    main()

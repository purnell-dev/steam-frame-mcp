"""FastMCP server exposing the v0.2.0 Steam Frame tool surface."""

from __future__ import annotations

import argparse
from typing import Any, Literal

from fastmcp import FastMCP

from steam_frame_mcp import tools

mcp = FastMCP(
    "steam-frame-mcp",
    instructions=(
        "Host-native Steam Frame spatial tools. Reads SteamVR poses, controller lasers, "
        "and overlays; captures mixed-reality FOV via IVRScreenshots (capture_fov); launches floating "
        "X11 apps on DISPLAY=:0; drives on-demand Gamescope input; and spawns native 3D meshes via "
        "IVRMailbox_002 SceneGraph. The Grok cursor is the agent avatar on mutating actions."
    ),
)


@mcp.tool
def health_check() -> dict[str, Any]:
    """Report daemon socket, SteamVR, Gamescope PerAppId, EI socket, and DISPLAY=:0 status."""
    return tools.health_check()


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
    move_cursor: bool = True,
    position: Literal["right", "left", "above", "below"] | None = None,
    x: float | None = None,
    y: float | None = None,
    z: float | None = None,
    gap_m: float = 0.20,
    relative_to: str | None = None,
    restore_previous_window: bool = True,
) -> dict[str, Any]:
    """Launch a GUI command on DISPLAY=:0 and float the new Gamescope overlay into world space.

    Optional standing-space placement: explicit x/y/z, or position right/left/above/below
    a reference overlay (defaults to the currently visible docked Gamescope window).
    When docking to world, restores that previous desktop on the dashboard tab.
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
    )


@mcp.tool
def close_window(
    pid: int | None = None, window_id: int | None = None, move_cursor: bool = True
) -> dict[str, Any]:
    """Close a tracked window by PID or X11 id using WM_DELETE_WINDOW and/or SIGTERM."""
    return tools.close_window(pid=pid, window_id=window_id, move_cursor=move_cursor)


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
) -> dict[str, Any]:
    """Move an already-floating Gamescope window in standing space via vrwebhelper CDP."""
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
    )


@mcp.tool
def capture_screen(path: str | None = None, include_base64: bool = False) -> dict[str, Any]:
    """Capture the Gamescope screen with gamescopectl screenshot, falling back to xwd."""
    return tools.capture_screen(path=path, include_base64=include_base64)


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
    measure_depth: bool | None = None,
) -> dict[str, Any]:
    """Capture mixed-reality FOV (IVRScreenshots primary, visible HeadsetView, V4L2 fallback) and laser."""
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
        measure_depth=measure_depth,
    )


@mcp.tool
def set_capture_preferences(
    shutter_sound: bool | None = None,
    shutter_haptic: bool | None = None,
) -> dict[str, Any]:
    """Persist capture shutter sound and haptic preferences (enabled by default)."""
    return tools.set_capture_preferences(shutter_sound=shutter_sound, shutter_haptic=shutter_haptic)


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
    move_cursor: bool = True,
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
    """Glide the free-floating 3D AI cursor to XYZ or an auto-staged nearby point."""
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
def cursor_bubble(
    text: str = "",
    kind: Literal["reply", "thought", "typing"] = "reply",
    ttl_s: float | None = None,
    clear: bool = False,
) -> dict[str, Any]:
    """Show a messenger-style reply, thought, or typing bubble beside the 3D AI cursor."""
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
    move_cursor: bool = True,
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
    )


@mcp.tool
def draw_3d_object(
    kind: str = "cube",
    x: float | None = None,
    y: float | None = None,
    z: float | None = None,
    width_m: float = 0.28,
    cursor_first: bool = True,
    move_cursor: bool = True,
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
    move_cursor: bool = True,
    physics: bool = False,
    mass: float = 1.0,
    restitution: float = 0.45,
    friction: float = 0.6,
    velocity: list[float] | None = None,
    surface_id: str | None = None,
) -> dict[str, Any]:
    """Spawn a native SteamVR SceneGraph mesh (stock name, .obj path, or .glb/.gltf)."""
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
    )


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

    Shows the wireframe outline and 4 draggable corner handles unless
    show_outline is false. Surfaces found by passive resting-controller
    detection are registered silently without any outline.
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
def show_surface_outline(surface_id: str = "", visible: bool = True) -> dict[str, Any]:
    """Show (or hide with visible=false) the wireframe outline and 4 draggable corner
    handles for a registered surface, e.g. one found silently by resting detection.
    Defaults to the most recently registered surface when surface_id is empty."""
    return tools.show_surface_outline(surface_id, visible=visible)


@mcp.tool
def remove_surface(surface_id: str) -> dict[str, Any]:
    """Remove a registered surface by id."""
    return tools.remove_surface(surface_id)


@mcp.tool
def list_surfaces() -> dict[str, Any]:
    """List registered tabletop surfaces."""
    return tools.list_surfaces()


@mcp.tool
def remove_3d_model(model_id: str, move_cursor: bool = True) -> dict[str, Any]:
    """Remove a spawned native 3D model by id."""
    return tools.remove_3d_model(model_id, move_cursor=move_cursor)


@mcp.tool
def clear_drawings(
    drawing_id: str | None = None,
    move_cursor: bool = True,
    include_models: bool = True,
) -> dict[str, Any]:
    """Clear one drawing by id, or all MCP drawings and native 3D models when id is omitted."""
    return tools.clear_drawings(
        drawing_id=drawing_id, move_cursor=move_cursor, include_models=include_models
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

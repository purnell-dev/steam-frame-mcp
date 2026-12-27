import ctypes
from types import SimpleNamespace

from steam_frame_mcp import windows
from steam_frame_mcp.parsers import OverlayInfo
from steam_frame_mcp.windows import (
    _new_window_overlay_keys,
    dock_overlay,
    launch_floating_app,
    list_windows,
    normalize_dock_location,
    parse_flatpak_apps,
    resolve_flatpak_app_id,
    resolve_launch_command,
)
from steam_frame_mcp.x11util import configure_x11, send_wm_delete

FLATPAK_LIST = """Name\tApplication ID\tVersion\tBranch\tInstallation
Firefox\torg.mozilla.firefox\t1.0\tstable\tsystem
Konsole\torg.kde.konsole\t24.0\tstable\tuser
"""


def test_parse_and_resolve_flatpak_apps() -> None:
    apps = parse_flatpak_apps(FLATPAK_LIST)
    ids = [app_id for app_id, _name in apps]
    assert "org.mozilla.firefox" in ids
    assert resolve_flatpak_app_id("firefox", FLATPAK_LIST) == "org.mozilla.firefox"
    assert resolve_flatpak_app_id("org.mozilla.firefox", FLATPAK_LIST) == "org.mozilla.firefox"
    assert resolve_flatpak_app_id("konsole", FLATPAK_LIST) == "org.kde.konsole"


def test_resolve_launch_command_passthrough_and_new_window(monkeypatch) -> None:
    monkeypatch.setattr("steam_frame_mcp.windows.which", lambda name: None)
    resolved = resolve_launch_command(["firefox", "--new-window"], listing=FLATPAK_LIST)
    assert resolved == ["flatpak", "run", "org.mozilla.firefox", "--new-window"]
    already = resolve_launch_command(
        ["flatpak", "run", "org.mozilla.firefox"], listing=FLATPAK_LIST
    )
    assert already[:3] == ["flatpak", "run", "org.mozilla.firefox"]


def test_resolve_launch_command_keeps_path_binary(monkeypatch) -> None:
    monkeypatch.setattr(
        "steam_frame_mcp.windows.which", lambda name: "/usr/bin/konsole" if name == "konsole" else None
    )
    assert resolve_launch_command(["konsole"], listing=FLATPAK_LIST) == ["konsole"]


def test_new_overlay_keys_ignore_existing_desktop() -> None:
    kde = "gamescope.gamescope-0.window.2"
    cursor = "gamescope.gamescope-0.cursor.2"
    spawned = "gamescope.gamescope-0.window.4242"
    before = {kde, cursor}
    found = _new_window_overlay_keys([kde, cursor, spawned, "valve.steam.gamepadui.main"], before)
    assert found == [spawned]


def test_dock_overlay_world(monkeypatch) -> None:
    seen: list[list[str]] = []

    def fake_run(args, timeout_s=5.0, env=None, input_bytes=None):
        seen.append(list(args))
        return SimpleNamespace(returncode=0, stdout="", stderr="")

    monkeypatch.setattr(windows, "vrcmd_path", lambda: "/opt/steamvr/bin/linuxarm64/vrcmd")
    monkeypatch.setattr(windows, "run_cmd", fake_run)
    result = dock_overlay("gamescope.gamescope-0.window.4242", "world")
    assert result["ok"] is True
    assert result["docked"] is True
    assert seen[0][-3:] == ["--dock-overlay", "world", "gamescope.gamescope-0.window.4242"]


def test_dock_overlay_dashboard_is_noop() -> None:
    result = dock_overlay("gamescope.gamescope-0.window.4242", "dashboard")
    assert result["ok"] is True
    assert result["docked"] is False
    assert result.get("skipped") is True


def test_dock_overlay_dashboard_allow_invokes_vrcmd(monkeypatch) -> None:
    seen: list[list[str]] = []

    def fake_run(args, timeout_s=5.0, env=None, input_bytes=None):
        seen.append(list(args))
        return SimpleNamespace(returncode=0, stdout="", stderr="")

    monkeypatch.setattr(windows, "vrcmd_path", lambda: "/opt/steamvr/bin/linuxarm64/vrcmd")
    monkeypatch.setattr(windows, "run_cmd", fake_run)
    result = dock_overlay(
        "gamescope.gamescope-0.window.4242", "dashboard", allow_dashboard=True
    )
    assert result["ok"] is True
    assert result["docked"] is False
    assert "skipped" not in result
    assert seen[0][-3:] == ["--dock-overlay", "dashboard", "gamescope.gamescope-0.window.4242"]


def test_normalize_dock_location_aliases() -> None:
    assert normalize_dock_location("undock") == "world"
    assert normalize_dock_location("float") == "world"
    assert normalize_dock_location("dock") == "dashboard"
    assert normalize_dock_location("lefthand") == "lefthand"
    try:
        normalize_dock_location("pocket")
    except ValueError as exc:
        assert "world" in str(exc)
        assert "dashboard" in str(exc)
    else:
        raise AssertionError("expected ValueError")


def test_launch_docks_only_new_window_overlay(monkeypatch) -> None:
    kde = "gamescope.gamescope-0.window.2"
    spawned = "gamescope.gamescope-0.window.4242"
    listed = [{"window_id": 2, "pid": 1, "overlay_key": kde}]
    keys = [kde, "valve.steam.gamepadui.main"]
    docked: list[tuple[str, str]] = []

    class FakeProc:
        pid = 5555

    def fake_popen(*_args, **_kwargs):
        listed.append({"window_id": 4242, "pid": 5555, "overlay_key": spawned})
        keys.append(spawned)
        return FakeProc()

    monkeypatch.setattr(windows, "list_windows", lambda *_a, **_k: list(listed))
    monkeypatch.setattr(windows, "live_overlays", lambda *_a, **_k: [OverlayInfo(key=key) for key in keys])
    monkeypatch.setattr(windows.subprocess, "Popen", fake_popen)
    monkeypatch.setattr(
        windows,
        "dock_overlay",
        lambda key, location="world": docked.append((key, location))
        or {"ok": True, "docked": True, "dock_location": location},
    )
    monkeypatch.setattr(windows, "resolve_launch_command", lambda command, listing=None: list(command))

    result = launch_floating_app(["konsole"], timeout_s=1.0, poll_interval_s=0.01)
    assert result.overlay_key == spawned
    assert result.window_id == 4242
    assert result.docked is True
    assert docked == [(spawned, "world")]


def test_launch_dashboard_location_skips_dock(monkeypatch) -> None:
    spawned = "gamescope.gamescope-0.window.7"
    listed: list[dict] = []
    keys: list[str] = []

    class FakeProc:
        pid = 9

    def fake_popen(*_args, **_kwargs):
        listed.append({"window_id": 7, "pid": 9, "overlay_key": spawned})
        keys.append(spawned)
        return FakeProc()

    monkeypatch.setattr(windows, "list_windows", lambda *_a, **_k: list(listed))
    monkeypatch.setattr(windows, "live_overlays", lambda *_a, **_k: [OverlayInfo(key=key) for key in keys])
    monkeypatch.setattr(windows.subprocess, "Popen", fake_popen)
    monkeypatch.setattr(
        windows,
        "dock_overlay",
        lambda *_args, **_kwargs: (_ for _ in ()).throw(AssertionError("should not dock")),
    )
    monkeypatch.setattr(windows, "resolve_launch_command", lambda command, listing=None: list(command))
    result = launch_floating_app(
        ["konsole"], timeout_s=1.0, poll_interval_s=0.01, dock_location="dashboard"
    )
    assert result.overlay_key == spawned
    assert result.docked is False
    assert "left in dashboard" in result.notes


def test_configure_x11_uses_pointer_width_display() -> None:
    class Fn:
        restype = None
        argtypes = None

    x11 = SimpleNamespace(
        XOpenDisplay=Fn(),
        XCloseDisplay=Fn(),
        XFlush=Fn(),
        XSync=Fn(),
        XInternAtom=Fn(),
        XSendEvent=Fn(),
        XSetErrorHandler=Fn(),
    )
    configure_x11(x11)
    assert x11.XFlush.argtypes == [ctypes.c_void_p]
    assert x11.XCloseDisplay.argtypes == [ctypes.c_void_p]
    assert x11.XOpenDisplay.restype == ctypes.c_void_p
    assert x11.XSendEvent.argtypes[0] == ctypes.c_void_p


def test_send_wm_delete_returns_false_without_libx11(monkeypatch) -> None:
    monkeypatch.setattr("ctypes.util.find_library", lambda _name: None)
    monkeypatch.setattr("steam_frame_mcp.x11util._X11", None)
    assert send_wm_delete(1234) is False


def test_list_windows_matches_live_connector_overlays(monkeypatch) -> None:
    monkeypatch.setattr(
        "steam_frame_mcp.windows.xprop_root",
        lambda *atoms: {
            "GAMESCOPE_FOCUSABLE_WINDOWS": [67108864, 0, 4242],
            "GAMESCOPE_FOCUSED_WINDOW": 67108864,
        },
    )
    monkeypatch.setattr(
        "steam_frame_mcp.windows.xprop_window",
        lambda window_id: {
            "_NET_WM_NAME": "Example App",
            "WM_CLASS": "example",
            "_NET_WM_PID": 4242,
            "_NET_WM_WINDOW_TYPE": "_NET_WM_WINDOW_TYPE_NORMAL",
        },
    )
    monkeypatch.setattr(
        "steam_frame_mcp.windows.live_overlays",
        lambda *_a, **_k: [
            OverlayInfo(key="gamescope.gamescope-0.window.52", name="Example App"),
            OverlayInfo(key="valve.steam.gamepadui.main", name="Steam"),
        ],
    )
    found = list_windows()
    assert len(found) == 1
    assert found[0]["window_id"] == 67108864
    assert found[0]["overlay_key"] == "gamescope.gamescope-0.window.52"
    assert found[0]["overlay_key"] != "gamescope.gamescope-0.window.67108864"


def test_list_windows_sets_overlay_key_none_without_match(monkeypatch) -> None:
    monkeypatch.setattr(
        "steam_frame_mcp.windows.xprop_root",
        lambda *atoms: {
            "GAMESCOPE_FOCUSABLE_WINDOWS": [67108864, 0, 4242, 67108865, 0, 4343],
            "GAMESCOPE_FOCUSED_WINDOW": 67108864,
        },
    )
    monkeypatch.setattr(
        "steam_frame_mcp.windows.xprop_window",
        lambda window_id: {"_NET_WM_NAME": f"Window {window_id}"},
    )
    monkeypatch.setattr("steam_frame_mcp.windows.live_overlays", lambda *_a, **_k: [])
    found = list_windows()
    assert [item["overlay_key"] for item in found] == [None, None]

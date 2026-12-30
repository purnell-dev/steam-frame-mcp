from __future__ import annotations

import math
from pathlib import Path

from steam_frame_mcp import tools
from steam_frame_mcp.daemon_client import DaemonClient
from tests.mock_daemon import MockDaemon


def _rotate_yaw(x: float, z: float, yaw: float) -> tuple[float, float]:
    c = math.cos(yaw)
    s = math.sin(yaw)
    return x * c - z * s, x * s + z * c


def surface_corners(cx: float, cy: float, cz: float, width: float, depth: float, yaw: float):
    hx, hz = width / 2.0, depth / 2.0
    local = ((hx, hz), (hx, -hz), (-hx, -hz), (-hx, hz))
    out = []
    for lx, lz in local:
        wx, wz = _rotate_yaw(lx, lz, yaw)
        out.append((cx + wx, cy, cz + wz))
    return out


def resize_surface_corner(cx, cy, cz, width, depth, yaw, corner, px, pz):
    corners = surface_corners(cx, cy, cz, width, depth, yaw)
    fixed = corners[(corner + 2) % 4]
    ncx = (fixed[0] + px) / 2.0
    ncz = (fixed[2] + pz) / 2.0
    lx, lz = _rotate_yaw(px - ncx, pz - ncz, -yaw)
    return ncx, cy, ncz, max(0.08, abs(lx) * 2.0), max(0.08, abs(lz) * 2.0)


def test_corner_handle_drag_resize_math() -> None:
    ncx, ncy, ncz, width, depth = resize_surface_corner(
        0.0, 0.8, 0.0, 0.8, 0.5, 0.0, 0, 0.6, 0.4
    )
    assert ncy == 0.8
    assert abs(ncx - 0.1) < 1e-9
    assert abs(ncz - 0.075) < 1e-9
    assert abs(width - 1.0) < 1e-9
    assert abs(depth - 0.65) < 1e-9
    corners = surface_corners(0.0, 0.8, 0.0, 0.8, 0.5, 0.0)
    assert abs(corners[0][0] - 0.4) < 1e-9
    assert abs(corners[2][0] + 0.4) < 1e-9


def test_mark_list_remove_surfaces(tmp_path: Path) -> None:
    sock = str(tmp_path / "surfaces.sock")
    daemon = MockDaemon(sock)
    daemon.start()
    tools.set_client(DaemonClient(socket_path=sock))
    try:
        marked = tools.mark_surface("desk", hand="right", width_m=0.8, depth_m=0.5)
        assert marked["ok"] is True
        assert marked["surface"]["name"] == "desk"
        listed = tools.list_surfaces()
        assert listed["ok"] is True
        assert len(listed["surfaces"]) == 1
        state = tools.get_spatial_state()
        assert len(state["surfaces"]) == 1
        removed = tools.remove_surface(marked["id"])
        assert removed["ok"] is True
        assert tools.list_surfaces()["surfaces"] == []
        assert tools.get_spatial_state()["surfaces"] == []
    finally:
        tools.set_client(None)
        daemon.stop()


def test_mark_surface_outline_default_and_opt_out(tmp_path: Path) -> None:
    sock = str(tmp_path / "outline.sock")
    daemon = MockDaemon(sock)
    daemon.start()
    tools.set_client(DaemonClient(socket_path=sock))
    try:
        marked = tools.mark_surface("desk", hand="right")
        assert marked["ok"] is True
        assert marked["outline_visible"] is True
        assert tools.list_surfaces()["outline_surface_id"] == marked["id"]

        quiet = tools.mark_surface("quiet", hand="right", show_outline=False)
        assert quiet["ok"] is True
        assert quiet["outline_visible"] is False

        shown = tools.show_surface_outline(quiet["id"])
        assert shown["ok"] is True
        assert shown["outline_visible"] is True
        hidden = tools.show_surface_outline(quiet["id"], visible=False)
        assert hidden["ok"] is True
        assert hidden["outline_visible"] is False
        assert tools.show_surface_outline("missing")["ok"] is False
    finally:
        tools.set_client(None)
        daemon.stop()


def test_native_resting_detection_off_by_default(tmp_path: Path) -> None:
    import os
    import subprocess
    import time

    daemon_bin = Path(__file__).resolve().parents[1] / "daemon" / "build" / "frame-vr-daemon"
    if not daemon_bin.exists():
        import pytest

        pytest.skip("native daemon not built")
    sock = str(tmp_path / "resting-off.sock")
    env = dict(os.environ)
    env["SF_MOCK_RESTING_RIGHT"] = "1"
    env.pop("STEAM_FRAME_MCP_RESTING_SURFACES", None)
    env["STEAM_FRAME_MCP_CONFIG_DIR"] = str(tmp_path / "cfg")
    proc = subprocess.Popen(
        [str(daemon_bin), "--mock", "--socket", sock],
        env=env,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )
    client = DaemonClient(socket_path=sock, timeout_s=2.0)
    try:
        deadline = time.time() + 3.0
        while True:
            try:
                client.ping()
                break
            except Exception:
                if time.time() > deadline:
                    raise
                time.sleep(0.05)
        time.sleep(2.5)  # longer than the resting dwell
        assert client.call("list_surfaces")["surfaces"] == []
        marked = client.call("mark_surface", {"name": "desk", "x": 0.0, "y": 0.8, "z": -0.6})
        assert marked["ok"] is True
        assert len(client.call("list_surfaces")["surfaces"]) == 1
    finally:
        proc.terminate()
        proc.wait(timeout=5)


def test_native_passive_detection_opt_in_is_silent(tmp_path: Path) -> None:
    import os
    import subprocess
    import time

    daemon_bin = Path(__file__).resolve().parents[1] / "daemon" / "build" / "frame-vr-daemon"
    if not daemon_bin.exists():
        import pytest

        pytest.skip("native daemon not built")
    sock = str(tmp_path / "resting.sock")
    env = dict(os.environ)
    env["SF_MOCK_RESTING_RIGHT"] = "1"
    env["STEAM_FRAME_MCP_RESTING_SURFACES"] = "1"  # detector is opt-in
    env["STEAM_FRAME_MCP_CONFIG_DIR"] = str(tmp_path / "cfg")
    proc = subprocess.Popen(
        [str(daemon_bin), "--mock", "--socket", sock],
        env=env,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )
    client = DaemonClient(socket_path=sock, timeout_s=2.0)
    try:
        deadline = time.time() + 3.0
        while True:
            try:
                client.ping()
                break
            except Exception:
                if time.time() > deadline:
                    raise
                time.sleep(0.05)
        listed: dict = {}
        deadline = time.time() + 6.0
        while time.time() < deadline:
            listed = client.call("list_surfaces")
            if listed.get("surfaces"):
                break
            time.sleep(0.1)
        assert len(listed["surfaces"]) == 1
        assert listed["surfaces"][0]["source"] == "resting"
        assert listed["outline_visible"] is False
        state = client.call("get_spatial_state")
        assert state["surface_outline_visible"] is False

        shown = client.call(
            "show_surface_outline", {"surface_id": listed["surfaces"][0]["id"]}
        )
        assert shown["ok"] is True
        assert shown["outline_visible"] is True
        assert client.call("get_spatial_state")["surface_outline_visible"] is True
    finally:
        proc.terminate()
        proc.wait(timeout=5)


def test_mark_surface_newest_wins_nearby(tmp_path: Path) -> None:
    sock = str(tmp_path / "override.sock")
    daemon = MockDaemon(sock)
    daemon.start()
    client = DaemonClient(socket_path=sock)
    tools.set_client(client)
    try:
        first = client.call("mark_surface", {"name": "desk", "x": 0.5, "z": -0.6})
        assert first["replaced_ids"] == []
        second = client.call("mark_surface", {"name": "desk", "x": 0.55, "z": -0.6})
        assert second["replaced_ids"] == [first["id"]]
        listed = tools.list_surfaces()
        assert [s["id"] for s in listed["surfaces"]] == [second["id"]]
    finally:
        tools.set_client(None)
        daemon.stop()


def test_show_surface_outline_fade_after_s(tmp_path: Path) -> None:
    sock = str(tmp_path / "fade.sock")
    daemon = MockDaemon(sock)
    daemon.start()
    tools.set_client(DaemonClient(socket_path=sock))
    try:
        marked = tools.mark_surface("desk", hand="right")
        shown = tools.show_surface_outline(marked["id"], persist=True)
        assert shown["ok"] is True
        assert shown["outline_visible"] is True
        assert shown["fade_after_s"] == 30.0
        custom = tools.show_surface_outline(marked["id"], fade_after_s=12.5)
        assert custom["ok"] is True
        assert custom["fade_after_s"] == 12.5
        assert tools.list_surfaces()["outline_fade_after_s"] == 12.5
        hidden = tools.show_surface_outline(marked["id"], visible=False)
        assert hidden["outline_visible"] is False
    finally:
        tools.set_client(None)
        daemon.stop()


def test_set_surface_color_and_toggle_hidden(tmp_path: Path) -> None:
    sock = str(tmp_path / "color.sock")
    daemon = MockDaemon(sock)
    daemon.start()
    tools.set_client(DaemonClient(socket_path=sock))
    try:
        marked = tools.mark_surface("desk", hand="right")
        sid = marked["id"]
        colored = tools.set_surface_color(sid, color="#22C55E", opacity=0.4)
        assert colored["ok"] is True
        assert colored["color"] == "#22c55e"
        assert colored["color_opacity"] == 0.4
        assert colored["rendered"] is True

        # Toggle hide-all ON (None toggles).
        t1 = tools.toggle_surfaces_hidden()
        assert t1["ok"] is True
        assert t1["surfaces_hidden"] is True
        assert tools.list_surfaces()["surfaces_hidden"] is True
        assert tools.show_surface_outline(sid)["outline_visible"] is False

        # Toggle hide-all OFF: surface & color preserved.
        t2 = tools.toggle_surfaces_hidden()
        assert t2["ok"] is True
        assert t2["surfaces_hidden"] is False
        listed = tools.list_surfaces()
        assert listed["surfaces_hidden"] is False
        assert listed["surfaces"][0]["color"] == "#22c55e"

        # Clear persistent color.
        cleared = tools.set_surface_color(sid, color=None)
        assert cleared["ok"] is True
        assert cleared["color"] is None
        assert cleared["rendered"] is False
    finally:
        tools.set_client(None)
        daemon.stop()


def test_set_resting_surface_tool_reports_state(tmp_path: Path) -> None:
    sock = str(tmp_path / "resting-toggle.sock")
    daemon = MockDaemon(sock)
    daemon.start()
    tools.set_client(DaemonClient(socket_path=sock, timeout_s=2.0))
    try:
        assert tools.list_surfaces()["resting_surface"] is False
        on = tools.set_resting_surface(True)
        assert on["ok"] is True and on["resting_surface"] is True
        assert tools.list_surfaces()["resting_surface"] is True
        off = tools.set_resting_surface(False)
        assert off["ok"] is True and off["resting_surface"] is False
    finally:
        tools.set_client(None)
        daemon.stop()


def _start_native(tmp_path: Path, name: str, extra_env: dict[str, str]):
    import os
    import subprocess
    import time

    import pytest

    daemon_bin = Path(__file__).resolve().parents[1] / "daemon" / "build" / "frame-vr-daemon"
    if not daemon_bin.exists():
        pytest.skip("native daemon not built")
    sock = str(tmp_path / name)
    env = dict(os.environ)
    env["SF_MOCK_RESTING_RIGHT"] = "1"
    env["STEAM_FRAME_MCP_CONFIG_DIR"] = str(tmp_path / "cfg")
    env.pop("STEAM_FRAME_MCP_RESTING_SURFACES", None)
    env.update(extra_env)
    proc = subprocess.Popen(
        [str(daemon_bin), "--mock", "--socket", sock],
        env=env,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )
    client = DaemonClient(socket_path=sock, timeout_s=2.0)
    deadline = time.time() + 3.0
    while True:
        try:
            client.ping()
            break
        except Exception:
            if time.time() > deadline:
                proc.terminate()
                proc.wait(timeout=5)
                raise
            time.sleep(0.05)
    return proc, client


def test_native_resting_toggle_persists_and_keeps_one_id(tmp_path: Path) -> None:
    import json
    import time

    proc, client = _start_native(tmp_path, "resting-toggle.sock", {})
    try:
        time.sleep(2.0)
        listed = client.call("list_surfaces")
        assert listed["resting_surface"] is False
        assert listed["surfaces"] == []

        on = client.call("set_resting_surface", {"enabled": True})
        assert on["ok"] is True and on["resting_surface"] is True
        deadline = time.time() + 6.0
        while time.time() < deadline and not client.call("list_surfaces")["surfaces"]:
            time.sleep(0.1)
        listed = client.call("list_surfaces")
        assert [s["id"] for s in listed["surfaces"]] == ["surface-rest"]
        assert listed["outline_visible"] is False
        time.sleep(3.0)  # stationary controller stays latched: still one surface
        listed = client.call("list_surfaces")
        assert [s["id"] for s in listed["surfaces"]] == ["surface-rest"]
        assert listed["outline_visible"] is False

        removed = client.call("remove_surface", {"surface_id": "surface-rest"})
        assert removed["removed"] is True
        deadline = time.time() + 6.0
        while time.time() < deadline and not client.call("list_surfaces")["surfaces"]:
            time.sleep(0.1)
        assert [s["id"] for s in client.call("list_surfaces")["surfaces"]] == ["surface-rest"]

        saved = json.loads((tmp_path / "cfg" / "settings.json").read_text())
        assert saved["resting_surface"] is True
    finally:
        proc.terminate()
        proc.wait(timeout=5)

    # Restart with the env var unset: the saved setting keeps the detector on.
    proc, client = _start_native(tmp_path, "resting-toggle2.sock", {})
    try:
        assert client.call("list_surfaces")["resting_surface"] is True
        off = client.call("set_resting_surface", {"enabled": False})
        assert off["ok"] is True and off["resting_surface"] is False
        assert client.call("list_surfaces")["surfaces"] == []
    finally:
        proc.terminate()
        proc.wait(timeout=5)

    # Saved off wins over the env default.
    proc, client = _start_native(
        tmp_path, "resting-toggle3.sock", {"STEAM_FRAME_MCP_RESTING_SURFACES": "1"}
    )
    try:
        time.sleep(2.5)
        listed = client.call("list_surfaces")
        assert listed["resting_surface"] is False
        assert listed["surfaces"] == []
    finally:
        proc.terminate()
        proc.wait(timeout=5)

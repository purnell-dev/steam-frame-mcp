"""Unit tests for kde_monitors (native multi-monitor KDE Desktop Mode)."""

from __future__ import annotations

import os
import stat
import subprocess
from pathlib import Path

import pytest

from steam_frame_mcp import kde_monitors as km
from steam_frame_mcp import tools

STOCK_LAUNCHER = """#!/bin/sh

set -eu

unset LD_PRELOAD
unset XDG_DESKTOP_PORTAL_DIR

function cleanup()
{
    umount --recursive $NEW_XDG_RUNTIME_DIR  || true
    rm -Rf $NEW_XDG_RUNTIME_DIR
}

NEW_XDG_RUNTIME_DIR=$XDG_RUNTIME_DIR/nested_plasma
trap cleanup EXIT

cleanup
mkdir $NEW_XDG_RUNTIME_DIR --mode 0700

mkdir $NEW_XDG_RUNTIME_DIR/bin
cat <<EOF > $NEW_XDG_RUNTIME_DIR/bin/kwin_wayland_wrapper
#!/bin/sh
/usr/bin/kwin_wayland_wrapper --width 1280 --height 800 --no-lockscreen \\$@
EOF
chmod a+x $NEW_XDG_RUNTIME_DIR/bin/kwin_wayland_wrapper
export PATH=$NEW_XDG_RUNTIME_DIR/bin:$PATH

export XDG_RUNTIME_DIR=$NEW_XDG_RUNTIME_DIR

dbus-run-session startplasma-wayland
"""

STOCK_DESKTOP = """[Desktop Entry]
Type=Application
Name=Desktop
Name[de]=Desktop
Exec=steamos-nested-desktop
Categories=Utility;

# Regular icon/logo. Any size, 1:1.
Icon=desktop

X-Steam-Library-Capsule=/usr/share/applications/steam/steamos-nested-desktop/capsule.png
X-Steam-Library-Hero=/usr/share/applications/steam/steamos-nested-desktop/hero.png
X-Steam-Controller-Template=Desktop
X-Steam-Special=Desktop
"""

ONE_OUTPUT = """Output: 1 X11-0 7dc654a4-1725-4b30-95c3-e17340bd0b2e
\tenabled
\tconnected
\tpriority 1
\tUnknown
\treplication source:0
\tModes:  1:1920x1080@60.00*!
\tGeometry: 0,0 1920x1080
\tScale: 1
"""

TWO_OUTPUTS = (
    ONE_OUTPUT
    + """Output: 2 X11-1 11111111-2222-3333-4444-555555555555
\tdisabled
\tconnected
\tpriority 2
\tModes:  1:1920x1080@60.00*!
\tGeometry: 1920,0 1920x1080
\tScale: 1
"""
)

ANSI_OUTPUT = "\x1b[01;32mOutput: \x1b[0;0m1 X11-0 uuid\n\x1b[01;32m\tenabled\x1b[0;0m\n\tconnected\n\tGeometry: 0,0 1280x800\n"


class FakeKscreen:
    def __init__(self, listing: str, fail_list: bool = False) -> None:
        self.listing = listing
        self.fail_list = fail_list
        self.calls: list[tuple[list[str], dict[str, str] | None]] = []

    def __call__(self, args, timeout_s=5.0, env=None, input_bytes=None):
        args = list(args)
        self.calls.append((args, dict(env) if env else None))
        if args[1:] == ["-o"]:
            if self.fail_list:
                return subprocess.CompletedProcess(args, 1, "", "could not connect to wayland")
            return subprocess.CompletedProcess(args, 0, self.listing, "")
        return subprocess.CompletedProcess(args, 0, "", "")

    @property
    def mutations(self) -> list[list[str]]:
        return [a[1:] for a, _ in self.calls if a[1:] != ["-o"]]


@pytest.fixture(autouse=True)
def fake_home(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> Path:
    home = tmp_path / "home"
    home.mkdir()
    monkeypatch.setenv("HOME", str(home))
    monkeypatch.delenv("XDG_DATA_HOME", raising=False)
    stock_launcher = tmp_path / "stock" / "steamos-nested-desktop"
    stock_desktop = tmp_path / "stock" / "deckard-nested-desktop.desktop"
    stock_launcher.parent.mkdir()
    stock_launcher.write_text(STOCK_LAUNCHER)
    stock_desktop.write_text(STOCK_DESKTOP)
    monkeypatch.setattr(km, "STOCK_LAUNCHER", stock_launcher)
    monkeypatch.setattr(km, "STOCK_DESKTOP", stock_desktop)
    monkeypatch.setattr(km.shutil, "which", lambda name: "/usr/bin/kscreen-doctor")
    return home


def use_kscreen(
    monkeypatch: pytest.MonkeyPatch, listing: str, fail_list: bool = False
) -> FakeKscreen:
    fake = FakeKscreen(listing, fail_list)
    monkeypatch.setattr(km, "run_cmd", fake)
    return fake


# ---------------------------------------------------------------- parsing


def test_parse_single_output() -> None:
    outs = km.parse_kscreen(ONE_OUTPUT)
    assert len(outs) == 1
    assert outs[0]["name"] == "X11-0"
    assert outs[0]["id"] == 1
    assert outs[0]["enabled"] is True
    assert outs[0]["connected"] is True
    assert outs[0]["priority"] == 1
    assert (outs[0]["x"], outs[0]["y"], outs[0]["width"], outs[0]["height"]) == (0, 0, 1920, 1080)


def test_parse_disabled_second_output_and_ansi() -> None:
    outs = km.parse_kscreen(TWO_OUTPUTS)
    assert [o["name"] for o in outs] == ["X11-0", "X11-1"]
    assert outs[1]["enabled"] is False
    assert outs[1]["x"] == 1920
    ansi = km.parse_kscreen(ANSI_OUTPUT)
    assert ansi[0]["enabled"] is True and ansi[0]["width"] == 1280


def test_nested_env_targets_nested_plasma() -> None:
    env = km.nested_env()
    assert env["XDG_RUNTIME_DIR"].endswith("/nested_plasma")
    assert env["WAYLAND_DISPLAY"] == "wayland-0"


# ---------------------------------------------------------------- status


def test_status_default_stock(monkeypatch: pytest.MonkeyPatch) -> None:
    fake = use_kscreen(monkeypatch, ONE_OUTPUT)
    res = tools.kde_monitors()
    assert res["ok"] is True
    assert res["live_output_count"] == 1
    assert res["configured_output_count"] == 1
    assert res["restart_required"] is False
    assert res["override_present"] is False
    assert fake.calls[0][1]["WAYLAND_DISPLAY"] == "wayland-0"
    assert fake.mutations == []


def test_status_reports_kscreen_failure(monkeypatch: pytest.MonkeyPatch) -> None:
    use_kscreen(monkeypatch, "", fail_list=True)
    res = km.kde_monitors("status")
    assert res["ok"] is False
    assert "kscreen-doctor" in res["error"]


# ---------------------------------------------------------------- configure


def test_configure_two_writes_override_and_warns(
    fake_home: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    fake = use_kscreen(monkeypatch, ONE_OUTPUT)
    res = km.kde_monitors("configure", count=2)
    assert res["ok"] is True
    assert res["restart_required"] is True
    assert res["configured_output_count"] == 2
    msg = res["message"]
    assert msg.startswith("Output count is now configured to 2.")
    assert "one-time restart of Desktop Mode is required" in msg
    assert "closes desktop apps" in msg
    assert "break the connection to whatever client is driving this MCP" in msg
    assert "toggle monitors on and off live with zero restarts" in msg

    wrapper = fake_home / ".local" / "bin" / "steamos-nested-desktop-multi"
    desktop = fake_home / ".local" / "share" / "applications" / "deckard-nested-desktop.desktop"
    assert wrapper.is_file() and desktop.is_file()
    assert wrapper.stat().st_mode & stat.S_IXUSR
    wtext = wrapper.read_text()
    assert "--no-lockscreen --output-count 2 \\$@" in wtext
    assert "dbus-run-session startplasma-wayland" in wtext
    assert km.MARKER in wtext
    dtext = desktop.read_text()
    assert f"Exec={wrapper}" in dtext
    assert "Exec=steamos-nested-desktop\n" not in dtext
    for field in (
        "Name=Desktop",
        "Name[de]=Desktop",
        "Icon=desktop",
        "X-Steam-Library-Capsule=",
        "X-Steam-Library-Hero=",
        "X-Steam-Controller-Template=Desktop",
        "X-Steam-Special=Desktop",
    ):
        assert field in dtext
    assert fake.mutations == []  # never touches the live session

    status = km.kde_monitors("status")
    assert status["configured_output_count"] == 2
    assert status["restart_required"] is True
    assert "configured to 2" in status["message"]


def test_set_count_alias_and_clamp(monkeypatch: pytest.MonkeyPatch) -> None:
    use_kscreen(monkeypatch, ONE_OUTPUT)
    res = km.kde_monitors("set_count", count=9)
    assert res["configured_output_count"] == 4
    assert "--output-count 4" in km.wrapper_path().read_text()
    res = km.kde_monitors("configure", count=0)
    assert res["configured_output_count"] == 1


def test_configure_requires_count(monkeypatch: pytest.MonkeyPatch) -> None:
    use_kscreen(monkeypatch, ONE_OUTPUT)
    assert km.kde_monitors("configure")["ok"] is False
    assert km.kde_monitors("configure", count="abc")["ok"] is False


def test_configure_one_removes_override(fake_home: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    use_kscreen(monkeypatch, ONE_OUTPUT)
    km.kde_monitors("configure", count=3)
    assert km.wrapper_path().is_file()
    res = km.kde_monitors("configure", count=1)
    assert res["ok"] is True
    assert not km.wrapper_path().exists()
    assert not km.desktop_override_path().exists()
    assert len(res["removed"]) == 2
    assert res["restart_required"] is False
    assert km.configured_count() == 1


def test_configure_one_while_two_live_needs_restart(monkeypatch: pytest.MonkeyPatch) -> None:
    use_kscreen(monkeypatch, TWO_OUTPUTS)
    km.kde_monitors("configure", count=2)
    res = km.kde_monitors("configure", count=1)
    assert res["restart_required"] is True
    assert "configured to 1" in res["message"]
    assert "driving this MCP" in res["message"]


def test_configure_matching_live_count_no_restart(monkeypatch: pytest.MonkeyPatch) -> None:
    use_kscreen(monkeypatch, TWO_OUTPUTS)
    res = km.kde_monitors("configure", count=2)
    assert res["restart_required"] is False


def test_configure_leaves_foreign_override_alone(monkeypatch: pytest.MonkeyPatch) -> None:
    use_kscreen(monkeypatch, ONE_OUTPUT)
    desktop = km.desktop_override_path()
    desktop.parent.mkdir(parents=True)
    desktop.write_text("[Desktop Entry]\nExec=something-else\n")
    res = km.kde_monitors("configure", count=2)
    assert res["ok"] is False
    assert desktop.read_text() == "[Desktop Entry]\nExec=something-else\n"
    res = km.kde_monitors("configure", count=1)
    assert res["ok"] is False
    assert desktop.exists()


def test_generated_wrapper_is_valid_shell(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    use_kscreen(monkeypatch, ONE_OUTPUT)
    km.kde_monitors("configure", count=2)
    proc = subprocess.run(["bash", "-n", str(km.wrapper_path())], capture_output=True, text=True)
    assert proc.returncode == 0, proc.stderr


# ---------------------------------------------------------------- enable / disable


def test_enable_existing_output_right(monkeypatch: pytest.MonkeyPatch) -> None:
    fake = use_kscreen(monkeypatch, TWO_OUTPUTS)
    res = km.kde_monitors("enable", output="X11-1")
    assert res["ok"] is True
    assert res["restart_required"] is False
    assert fake.mutations == [["output.X11-1.enable", "output.X11-1.position.1920,0"]]
    assert res["side"] == "right"


def test_enable_by_index_left(monkeypatch: pytest.MonkeyPatch) -> None:
    fake = use_kscreen(monkeypatch, TWO_OUTPUTS)
    res = km.kde_monitors("enable", output=2, side="left")
    assert res["output"] == "X11-1"
    assert fake.mutations == [["output.X11-1.enable", "output.X11-1.position.-1920,0"]]


def test_disable_existing_output(monkeypatch: pytest.MonkeyPatch) -> None:
    fake = use_kscreen(monkeypatch, TWO_OUTPUTS)
    res = km.kde_monitors("disable", output="X11-1")
    assert res["ok"] is True
    assert fake.mutations == [["output.X11-1.disable"]]


def test_disable_primary_refused(monkeypatch: pytest.MonkeyPatch) -> None:
    fake = use_kscreen(monkeypatch, TWO_OUTPUTS)
    res = km.kde_monitors("disable", output="X11-0")
    assert res["ok"] is False
    assert fake.mutations == []


def test_enable_missing_output_requires_restart(monkeypatch: pytest.MonkeyPatch) -> None:
    fake = use_kscreen(monkeypatch, ONE_OUTPUT)
    res = km.kde_monitors("enable", output=2)
    assert res["ok"] is False
    assert res["restart_required"] is True
    assert "configured to 2" in res["message"]
    assert "driving this MCP" in res["message"]
    assert not km.desktop_override_path().exists()
    assert fake.mutations == []


def test_enable_missing_output_auto_configure(monkeypatch: pytest.MonkeyPatch) -> None:
    use_kscreen(monkeypatch, ONE_OUTPUT)
    res = km.kde_monitors("enable", output="X11-2", auto_configure=True)
    assert res["restart_required"] is True
    assert res["configured_output_count"] == 3
    assert "configured to 3" in res["message"]
    assert "--output-count 3" in km.wrapper_path().read_text()
    assert km.desktop_override_path().is_file()


def test_disable_missing_output(monkeypatch: pytest.MonkeyPatch) -> None:
    use_kscreen(monkeypatch, ONE_OUTPUT)
    res = km.kde_monitors("disable", output="X11-1")
    assert res["ok"] is False
    assert res["restart_required"] is False


def test_bad_inputs(monkeypatch: pytest.MonkeyPatch) -> None:
    use_kscreen(monkeypatch, TWO_OUTPUTS)
    assert km.kde_monitors("bogus")["ok"] is False
    assert km.kde_monitors("enable")["ok"] is False
    assert km.kde_monitors("enable", output="X11-1", side="above")["ok"] is False


def test_xdg_data_home_respected(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.setenv("XDG_DATA_HOME", str(tmp_path / "data"))
    assert (
        km.desktop_override_path()
        == tmp_path / "data" / "applications" / "deckard-nested-desktop.desktop"
    )
    assert os.path.isabs(km.desktop_override_path())

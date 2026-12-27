"""Unit tests for performance_mode (Steam CEF Playtime + steamosctl fallback)."""

from __future__ import annotations

import json
import subprocess
from pathlib import Path
from typing import Any

import pytest

from steam_frame_mcp import power, steam_cef, tools
from steam_frame_mcp.daemon_client import DaemonClient
from steam_frame_mcp.settings_proto import (
    PERFORMANCE_B64,
    POWERSAVE_B64,
    PROFILE_FIELD,
    decode_profile_field,
    decode_profile_setting_b64,
    decode_varint,
    encode_profile_setting,
    encode_profile_setting_b64,
    extract_profile_from_settings,
)
from tests.mock_daemon import MockDaemon
from tests.test_dashboard_cdp import MockCDPServer

FIXTURES = Path(__file__).resolve().parent / "fixtures"

GET_PROFILE = "get-performance-profile"
GET_AVAILABLE = "get-available-performance-profiles"
SET_PROFILE = "set-performance-profile"

AVAILABLE_STDOUT = """Profiles:

- Balanced
- Performance
- Powersave
"""

CURRENT_STDOUT = {
    "Performance": "Performance Profile: Performance\n",
    "Balanced": "Performance Profile: Balanced\n",
    "Powersave": "Performance Profile: Powersave\n",
}


def _completed(args: list[str], stdout: str = "", returncode: int = 0) -> subprocess.CompletedProcess[str]:
    return subprocess.CompletedProcess(args, returncode, stdout, "")


@pytest.fixture(autouse=True)
def isolate_host_clocks(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    """Do not read this machine's cpufreq / vrsettings / vrcmd during unit tests."""
    monkeypatch.setattr(power, "CPUFREQ_ROOT", tmp_path / "cpufreq")
    monkeypatch.setattr(power, "GPU_MAX_FREQ", tmp_path / "gpu" / "max_freq")
    monkeypatch.setattr(power, "DEVICE_TOML", tmp_path / "missing-steam-frame.toml")
    monkeypatch.setenv("XDG_CONFIG_HOME", str(tmp_path / "xdg"))
    monkeypatch.delenv(steam_cef.ENV_PORT, raising=False)
    # Never reach the live Steam CEF on 127.0.0.1:8080; mock_steam_cef sets ENV_PORT.
    monkeypatch.setattr(steam_cef, "DEFAULT_PORT", 9)
    monkeypatch.setattr(power, "vrcmd_path", lambda: None)


@pytest.fixture
def steamosctl_bin(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> str:
    path = tmp_path / "steamosctl"
    path.write_text("#!/bin/sh\n")
    path.chmod(0o755)
    monkeypatch.setattr(power, "STEAMOSCTL", str(path))
    return str(path)


class FakeSteamOSCtl:
    def __init__(self, current: str = "Performance") -> None:
        self.current = current
        self.calls: list[list[str]] = []
        self.envs: list[dict[str, str] | None] = []
        self.timeouts: list[float | None] = []
        self.fail_action: str | None = None
        self.raise_timeout = False
        self.raise_missing = False
        self.extra_profiles: list[str] = []

    def __call__(
        self,
        args: list[str],
        check: bool = False,
        capture_output: bool = True,
        text: bool = True,
        timeout: float | None = None,
        env: dict[str, str] | None = None,
        **_kwargs: Any,
    ) -> subprocess.CompletedProcess[str]:
        argv = list(args)
        self.calls.append(argv)
        self.envs.append(env)
        self.timeouts.append(timeout)
        if self.raise_missing:
            raise FileNotFoundError(argv[0])
        if self.raise_timeout:
            raise subprocess.TimeoutExpired(cmd=argv, timeout=timeout or power.TIMEOUT_S)
        action = argv[1] if len(argv) > 1 else ""
        if self.fail_action == action:
            return _completed(argv, stdout="denied", returncode=1)
        if action == GET_PROFILE:
            stdout = CURRENT_STDOUT.get(
                self.current, f"Performance Profile: {self.current}\n"
            )
            return _completed(argv, stdout)
        if action == GET_AVAILABLE:
            names = ["Balanced", "Performance", "Powersave", *self.extra_profiles]
            body = "Profiles:\n\n" + "".join(f"- {name}\n" for name in names)
            return _completed(argv, body)
        if action == SET_PROFILE:
            self.current = argv[2]
            return _completed(argv, "")
        return _completed(argv, "", returncode=1)


@pytest.fixture
def fake_ctl(monkeypatch: pytest.MonkeyPatch, steamosctl_bin: str) -> FakeSteamOSCtl:
    fake = FakeSteamOSCtl()
    monkeypatch.setattr(power.subprocess, "run", fake)
    return fake


def test_parse_current_and_available_profiles() -> None:
    assert power.parse_current_profile("Performance Profile: Performance") == "Performance"
    assert power.parse_current_profile("  performance profile:  Balanced  ") == "Balanced"
    assert power.parse_current_profile("no colon here") is None
    assert power.parse_available_profiles(AVAILABLE_STDOUT) == [
        "Balanced",
        "Performance",
        "Powersave",
    ]
    assert power.parse_available_profiles("- Turbo\n- turbo\n") == ["Turbo"]


@pytest.mark.parametrize(
    ("raw", "canonical"),
    [
        ("performance", "Performance"),
        ("PERF", "Performance"),
        ("high", "Performance"),
        ("balanced", "Balanced"),
        ("balance", "Balanced"),
        ("mid", "Balanced"),
        ("medium", "Balanced"),
        ("default", "Balanced"),
        ("powersave", "Powersave"),
        ("power_save", "Powersave"),
        ("power-save", "Powersave"),
        ("power saving", "Powersave"),
        ("power_saving", "Powersave"),
        ("battery", "Powersave"),
        ("eco", "Powersave"),
        ("low", "Powersave"),
        ("playtime", "Powersave"),
        ("PLAYTIME", "Powersave"),
        ("play_time", "Powersave"),
        ("play-time", "Powersave"),
        ("  Power   Saving  ", "Powersave"),
    ],
)
def test_normalize_mode_aliases(raw: str, canonical: str) -> None:
    assert power.normalize_mode(raw) == canonical


def test_read_only_get(fake_ctl: FakeSteamOSCtl) -> None:
    result = power.performance_mode()
    assert result["ok"] is True
    assert result["profile"] == "Performance"
    assert result["playtime_active"] is False
    assert result["method"] == power.METHOD_STEAMOSCTL
    assert result["available_profiles"] == ["Balanced", "Performance", "Powersave"]
    assert "always reports Performance" in result["note"]
    actions = [call[1] for call in fake_ctl.calls]
    assert GET_PROFILE in actions
    assert GET_AVAILABLE in actions
    assert SET_PROFILE not in actions
    assert all(timeout == 3.0 for timeout in fake_ctl.timeouts)


@pytest.mark.parametrize(
    ("mode", "target"),
    [
        ("Performance", "Performance"),
        ("Balanced", "Balanced"),
        ("Powersave", "Powersave"),
        ("perf", "Performance"),
        ("mid", "Balanced"),
        ("battery", "Powersave"),
        ("ECO", "Powersave"),
        ("HIGH", "Performance"),
        ("default", "Balanced"),
        ("power-save", "Powersave"),
        ("power saving", "Powersave"),
        ("playtime", "Powersave"),
    ],
)
def test_set_canonical_and_aliases(fake_ctl: FakeSteamOSCtl, mode: str, target: str) -> None:
    fake_ctl.current = "Performance" if target != "Performance" else "Balanced"
    result = power.performance_mode(mode)
    assert result["ok"] is True
    assert result["profile"] == target
    assert result["playtime_active"] is (target == "Powersave")
    assert result["method"] == power.METHOD_STEAMOSCTL
    assert result["profile_before"] == ("Balanced" if target == "Performance" else "Performance")
    assert result["changed"] is True
    assert result["available_profiles"] == ["Balanced", "Performance", "Powersave"]
    assert "only hardware clock caps" in result["note"]
    set_calls = [call for call in fake_ctl.calls if len(call) > 1 and call[1] == SET_PROFILE]
    assert set_calls[-1][2] == target


def test_set_same_profile_reports_unchanged(fake_ctl: FakeSteamOSCtl) -> None:
    fake_ctl.current = "Balanced"
    result = power.performance_mode("balanced")
    assert result["ok"] is True
    assert result["profile_before"] == "Balanced"
    assert result["profile"] == "Balanced"
    assert result["changed"] is False
    assert any(call[1] == SET_PROFILE for call in fake_ctl.calls)


def test_unknown_profile_rejected(fake_ctl: FakeSteamOSCtl) -> None:
    result = power.performance_mode("turbo")
    assert result["ok"] is False
    assert "unknown" in result["error"]
    assert "turbo" in result["error"]
    assert result["available_profiles"] == ["Balanced", "Performance", "Powersave"]
    assert not any(call[1] == SET_PROFILE for call in fake_ctl.calls)


def test_extra_device_profile_matched_case_insensitively(fake_ctl: FakeSteamOSCtl) -> None:
    fake_ctl.extra_profiles = ["Turbo"]
    result = power.performance_mode("turbo")
    assert result["ok"] is True
    assert result["profile"] == "Turbo"
    set_calls = [call for call in fake_ctl.calls if call[1] == SET_PROFILE]
    assert set_calls[-1][2] == "Turbo"


def test_blank_mode_rejected(fake_ctl: FakeSteamOSCtl) -> None:
    result = power.performance_mode("   ")
    assert result["ok"] is False
    assert "invalid" in result["error"]
    assert not any(call[1] == SET_PROFILE for call in fake_ctl.calls)


def test_missing_binary(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    missing = tmp_path / "no-such-steamosctl"
    monkeypatch.setattr(power, "STEAMOSCTL", str(missing))
    called = []

    def boom(*_args: Any, **_kwargs: Any) -> None:
        called.append(True)
        raise AssertionError("subprocess.run should not run when binary is missing")

    monkeypatch.setattr(power.subprocess, "run", boom)
    result = power.performance_mode()
    assert result["ok"] is False
    assert result["error"] == "steamosctl not found"
    assert called == []


def test_file_not_found_from_subprocess(fake_ctl: FakeSteamOSCtl) -> None:
    fake_ctl.raise_missing = True
    result = power.performance_mode()
    assert result["ok"] is False
    assert result["error"] == "steamosctl not found"


def test_timeout(fake_ctl: FakeSteamOSCtl) -> None:
    fake_ctl.raise_timeout = True
    result = power.performance_mode("performance")
    assert result["ok"] is False
    assert result["error"] == "steamosctl timed out"


def test_nonzero_exit(fake_ctl: FakeSteamOSCtl) -> None:
    fake_ctl.fail_action = GET_PROFILE
    result = power.performance_mode()
    assert result["ok"] is False
    assert result["error"] == f"steamosctl {GET_PROFILE} failed"


def test_set_nonzero_exit(fake_ctl: FakeSteamOSCtl) -> None:
    fake_ctl.fail_action = SET_PROFILE
    result = power.performance_mode("powersave")
    assert result["ok"] is False
    assert result["error"] == f"steamosctl {SET_PROFILE} Powersave failed"


def test_session_env_defaults_when_unset(monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.setattr(power.os, "getuid", lambda: 1000)
    env = power.session_env(environ={})
    assert env["XDG_RUNTIME_DIR"] == "/run/user/1000"
    assert env["DBUS_SESSION_BUS_ADDRESS"] == "unix:path=/run/user/1000/bus"


def test_session_env_preserves_existing() -> None:
    env = power.session_env(
        environ={
            "XDG_RUNTIME_DIR": "/run/user/42",
            "DBUS_SESSION_BUS_ADDRESS": "unix:path=/run/user/42/bus",
            "PATH": "/usr/bin",
        },
        uid=1000,
    )
    assert env["XDG_RUNTIME_DIR"] == "/run/user/42"
    assert env["DBUS_SESSION_BUS_ADDRESS"] == "unix:path=/run/user/42/bus"
    assert env["PATH"] == "/usr/bin"


def test_subprocess_receives_session_env(
    fake_ctl: FakeSteamOSCtl, monkeypatch: pytest.MonkeyPatch
) -> None:
    monkeypatch.setattr(power.os, "getuid", lambda: 1000)
    monkeypatch.delenv("XDG_RUNTIME_DIR", raising=False)
    monkeypatch.delenv("DBUS_SESSION_BUS_ADDRESS", raising=False)
    power.performance_mode()
    assert fake_ctl.envs
    passed = fake_ctl.envs[0] or {}
    assert passed["XDG_RUNTIME_DIR"] == "/run/user/1000"
    assert passed["DBUS_SESSION_BUS_ADDRESS"] == "unix:path=/run/user/1000/bus"
    assert all(timeout == 3.0 for timeout in fake_ctl.timeouts)


def test_tools_read_skips_auto_bubble(
    fake_ctl: FakeSteamOSCtl, tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    monkeypatch.setenv("STEAM_FRAME_MCP_CONFIG_DIR", str(tmp_path))
    monkeypatch.delenv("STEAM_FRAME_MCP_AUTO_BUBBLE", raising=False)
    sock = str(tmp_path / "perf-read.sock")
    daemon = MockDaemon(sock)
    daemon.start()
    tools.set_client(DaemonClient(socket_path=sock))
    try:
        result = tools.performance_mode()
        assert result["ok"] is True
        assert result["profile"] == "Performance"
        assert "status" not in result
        assert result.get("bubbles") is None
        assert daemon.bubbles == []
    finally:
        tools.set_client(None)
        daemon.stop()


def test_tools_read_explicit_status_bubbles(
    fake_ctl: FakeSteamOSCtl, tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    monkeypatch.setenv("STEAM_FRAME_MCP_CONFIG_DIR", str(tmp_path))
    monkeypatch.delenv("STEAM_FRAME_MCP_AUTO_BUBBLE", raising=False)
    sock = str(tmp_path / "perf-read-status.sock")
    daemon = MockDaemon(sock)
    daemon.start()
    tools.set_client(DaemonClient(socket_path=sock))
    try:
        result = tools.performance_mode(status="Checking performance")
        assert result["ok"] is True
        assert result["status"] == "Checking performance"
        assert any(item["text"] == "Checking performance" for item in daemon.bubbles)
    finally:
        tools.set_client(None)
        daemon.stop()


def test_tools_mutation_auto_bubble(
    fake_ctl: FakeSteamOSCtl, tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    monkeypatch.setenv("STEAM_FRAME_MCP_CONFIG_DIR", str(tmp_path))
    monkeypatch.delenv("STEAM_FRAME_MCP_AUTO_BUBBLE", raising=False)
    sock = str(tmp_path / "perf-set.sock")
    daemon = MockDaemon(sock)
    daemon.start()
    tools.set_client(DaemonClient(socket_path=sock))
    try:
        result = tools.performance_mode("powersave")
        assert result["ok"] is True
        assert result["profile"] == "Powersave"
        assert result["status"] == "Setting performance mode"
        assert any(item["text"] == "Setting performance mode" for item in daemon.bubbles)

        custom = tools.performance_mode("balanced", status="Saving battery")
        assert custom["status"] == "Saving battery"
        assert any(item["text"] == "Saving battery" for item in daemon.bubbles)

        tools.set_capture_preferences(auto_bubble=False)
        quiet = tools.performance_mode("performance")
        assert "status" not in quiet
        assert quiet.get("bubbles") is None

        forced = tools.performance_mode("balanced", status="On balanced")
        assert forced["status"] == "On balanced"
        assert any(item["text"] == "On balanced" for item in daemon.bubbles)

        silenced = tools.performance_mode("powersave", status="")
        assert "status" not in silenced
        assert silenced.get("bubbles") is None
    finally:
        tools.set_client(None)
        daemon.stop()


def test_protobuf_field_22010_matches_oem_base64() -> None:
    assert encode_profile_setting_b64("Powersave") == POWERSAVE_B64
    assert encode_profile_setting_b64("Performance") == PERFORMANCE_B64
    powersave = encode_profile_setting("Powersave")
    performance = encode_profile_setting("Performance")
    assert decode_profile_field(powersave) == "Powersave"
    assert decode_profile_field(performance) == "Performance"
    assert decode_profile_setting_b64(POWERSAVE_B64) == "Powersave"
    assert decode_profile_setting_b64(PERFORMANCE_B64) == "Performance"
    tag, offset = decode_varint(powersave, 0)
    assert tag == (PROFILE_FIELD << 3) | 2
    length, payload_at = decode_varint(powersave, offset)
    assert powersave[payload_at : payload_at + length] == b"Powersave"


def test_protobuf_roundtrip_balanced_and_custom() -> None:
    for name in ("Balanced", "CustomProfile"):
        encoded = encode_profile_setting_b64(name)
        assert decode_profile_setting_b64(encoded) == name


def test_extract_profile_from_settings_array() -> None:
    assert extract_profile_from_settings([POWERSAVE_B64]) == "Powersave"
    assert extract_profile_from_settings({"settings": [PERFORMANCE_B64]}) == "Performance"
    assert extract_profile_from_settings({"ok": True, "settings": [POWERSAVE_B64]}) == "Powersave"
    assert extract_profile_from_settings({"22010": "Powersave"}) == "Powersave"
    assert extract_profile_from_settings(["playtime"]) == "playtime"
    assert extract_profile_from_settings({"ok": True, "error": "missing"}) is None


def _write_clocks(
    tmp_path: Path,
    cpu: dict[int, int],
    gpu: int | None,
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    root = tmp_path / "cpufreq"
    for policy, value in cpu.items():
        policy_dir = root / f"policy{policy}"
        policy_dir.mkdir(parents=True, exist_ok=True)
        (policy_dir / "scaling_max_freq").write_text(f"{value}\n", encoding="utf-8")
    monkeypatch.setattr(power, "CPUFREQ_ROOT", root)
    gpu_path = tmp_path / "gpu" / "max_freq"
    if gpu is not None:
        gpu_path.parent.mkdir(parents=True, exist_ok=True)
        gpu_path.write_text(f"{gpu}\n", encoding="utf-8")
    monkeypatch.setattr(power, "GPU_MAX_FREQ", gpu_path)


def test_infer_hardware_profile_from_sysfs(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    table = power.load_clock_table(FIXTURES / "steam-frame.toml")
    assert table["Powersave"]["cpu"][0] == 2_035_200
    assert table["Powersave"]["gpu"] == 629_000_000
    assert table["Balanced"]["cpu"][2] == 2_515_200
    assert table["Balanced"]["cpu"][7] == 2_553_600
    assert table["Performance"]["cpu"][2] == 3_148_800

    _write_clocks(
        tmp_path,
        {0: 2_035_200, 2: 2_035_200, 5: 2_035_200, 7: 2_035_200},
        629_000_000,
        monkeypatch,
    )
    clocks = power.read_hardware_clocks(table=table)
    assert power.infer_hardware_profile(clocks, table) == "Powersave"

    _write_clocks(
        tmp_path,
        {0: 2_265_600, 2: 2_515_200, 5: 2_515_200, 7: 2_553_600},
        903_000_000,
        monkeypatch,
    )
    clocks = power.read_hardware_clocks(table=table)
    assert power.infer_hardware_profile(clocks, table) == "Balanced"

    _write_clocks(
        tmp_path,
        {0: 2_265_600, 2: 3_148_800, 5: 2_956_800, 7: 3_052_800},
        903_000_000,
        monkeypatch,
    )
    clocks = power.read_hardware_clocks(table=table)
    assert power.infer_hardware_profile(clocks, table) == "Performance"


def test_read_prefers_vrsettings_and_clocks_over_steamosctl(
    fake_ctl: FakeSteamOSCtl, tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    fake_ctl.current = "Performance"
    settings = tmp_path / "xdg" / "openvr" / "config" / "steamvr.vrsettings"
    settings.parent.mkdir(parents=True)
    settings.write_text(
        json.dumps({"steamvr": {"performanceProfile": "Powersave"}}),
        encoding="utf-8",
    )
    _write_clocks(
        tmp_path,
        {0: 2_035_200, 2: 2_035_200, 5: 2_035_200, 7: 2_035_200},
        629_000_000,
        monkeypatch,
    )
    monkeypatch.setattr(power, "DEVICE_TOML", FIXTURES / "steam-frame.toml")
    result = power.performance_mode()
    assert result["ok"] is True
    assert result["profile"] == "Powersave"
    assert result["playtime_active"] is True
    assert result["method"] == power.METHOD_VRSETTINGS
    assert result["hardware_profile"] == "Powersave"
    assert result["vrsettings_profile"] == "Powersave"
    assert result["clocks"]["gpu"] == 629_000_000
    assert GET_PROFILE not in [call[1] for call in fake_ctl.calls]


def test_read_hardware_clocks_when_vrsettings_missing(
    fake_ctl: FakeSteamOSCtl, tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    fake_ctl.current = "Performance"
    _write_clocks(
        tmp_path,
        {0: 2_265_600, 2: 2_515_200, 5: 2_515_200, 7: 2_553_600},
        903_000_000,
        monkeypatch,
    )
    monkeypatch.setattr(power, "DEVICE_TOML", FIXTURES / "steam-frame.toml")
    result = power.performance_mode()
    assert result["ok"] is True
    assert result["profile"] == "Balanced"
    assert result["method"] == power.METHOD_HARDWARE
    assert result["hardware_profile"] == "Balanced"
    assert GET_PROFILE not in [call[1] for call in fake_ctl.calls]


def test_vrsettings_playtime_alias(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    settings = tmp_path / "xdg" / "openvr" / "config" / "steamvr.vrsettings"
    settings.parent.mkdir(parents=True)
    settings.write_text(
        json.dumps({"steamvr": {"performanceProfile": "playtime"}}),
        encoding="utf-8",
    )
    assert power.read_vrsettings_profile() == "Powersave"


class MockSteamCef(MockCDPServer):
    """Loopback Steam CEF /json SharedJSContext + SetSetting / settings callback."""

    def __init__(self) -> None:
        super().__init__()
        self.profile = "Performance"

    def _json_pages(self) -> list[dict[str, Any]]:
        return [
            {
                "title": "SharedJSContext",
                "url": "https://steamloopback.host/library",
                "webSocketDebuggerUrl": f"ws://127.0.0.1:{self.port}/devtools/page/shared",
            }
        ]

    def _eval(self, expression: str) -> dict[str, Any]:
        payload: dict[str, Any] = {}
        last_paren = expression.rfind("(")
        if last_paren >= 0 and expression.endswith(")"):
            try:
                payload = json.loads(expression[last_paren + 1 : -1])
            except json.JSONDecodeError:
                payload = {}
        self.payloads.append(payload)
        if "SetSetting" in expression:
            name = decode_profile_setting_b64(str(payload.get("payload") or ""))
            if not name:
                return {"ok": False, "error": "invalid payload"}
            self.profile = name
            return {"ok": True}
        if "RegisterForSettingsArrayChanges" in expression:
            return {"ok": True, "settings": [encode_profile_setting_b64(self.profile)]}
        return {"ok": False, "error": "unexpected expression"}


@pytest.fixture
def mock_steam_cef(monkeypatch: pytest.MonkeyPatch):
    server = MockSteamCef()
    server.start()
    monkeypatch.setenv(steam_cef.ENV_PORT, str(server.port))
    try:
        yield server
    finally:
        server.stop()


def test_steam_cef_shared_js_context_set_and_get(
    mock_steam_cef: MockSteamCef, fake_ctl: FakeSteamOSCtl
) -> None:
    mock_steam_cef.profile = "Performance"
    result = power.performance_mode("playtime")
    assert result["ok"] is True
    assert result["profile"] == "Powersave"
    assert result["playtime_active"] is True
    assert result["method"] == power.METHOD_STEAM_CEF
    assert result["profile_before"] == "Performance"
    assert result["changed"] is True
    assert "note" not in result
    assert not any(call[1] == SET_PROFILE for call in fake_ctl.calls)
    set_evals = [expr for expr in mock_steam_cef.evaluated if "SetSetting" in expr]
    assert set_evals
    assert POWERSAVE_B64 in set_evals[-1]
    assert mock_steam_cef.profile == "Powersave"

    read = power.performance_mode()
    assert read["ok"] is True
    assert read["profile"] == "Powersave"
    assert read["method"] == power.METHOD_STEAM_CEF
    assert GET_PROFILE not in [call[1] for call in fake_ctl.calls]


def test_steam_cef_performance_payload(
    mock_steam_cef: MockSteamCef, fake_ctl: FakeSteamOSCtl
) -> None:
    mock_steam_cef.profile = "Powersave"
    result = power.performance_mode("Performance")
    assert result["ok"] is True
    assert result["profile"] == "Performance"
    assert result["playtime_active"] is False
    assert result["method"] == power.METHOD_STEAM_CEF
    set_evals = [expr for expr in mock_steam_cef.evaluated if "SetSetting" in expr]
    assert PERFORMANCE_B64 in set_evals[-1]
    assert not any(call[1] == SET_PROFILE for call in fake_ctl.calls)


def test_balanced_skips_cef_and_uses_steamosctl(
    mock_steam_cef: MockSteamCef, fake_ctl: FakeSteamOSCtl
) -> None:
    fake_ctl.current = "Performance"
    result = power.performance_mode("balanced")
    assert result["ok"] is True
    assert result["profile"] == "Balanced"
    assert result["method"] == power.METHOD_STEAMOSCTL
    assert "only hardware clock caps" in result["note"]
    assert any(call[1] == SET_PROFILE and call[2] == "Balanced" for call in fake_ctl.calls)
    assert not any("SetSetting" in expr for expr in mock_steam_cef.evaluated)


def test_cef_unreachable_falls_back_to_steamosctl(fake_ctl: FakeSteamOSCtl) -> None:
    fake_ctl.current = "Performance"
    result = power.performance_mode("powersave")
    assert result["ok"] is True
    assert result["profile"] == "Powersave"
    assert result["method"] == power.METHOD_STEAMOSCTL
    assert "only hardware clock caps" in result["note"]
    assert any(call[1] == SET_PROFILE and call[2] == "Powersave" for call in fake_ctl.calls)


def test_steam_cef_get_js_binds_method_and_returns_base64() -> None:
    js = steam_cef._GET_JS
    assert "SteamClient.Settings.RegisterForSettingsArrayChanges(function" in js
    assert "var register" not in js
    assert "btoa(" in js


def test_steam_cef_get_decodes_base64_settings(monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.setattr(
        steam_cef, "_eval", lambda *_a, **_k: {"ok": True, "settings": POWERSAVE_B64}
    )
    result = steam_cef.get_performance_profile()
    assert result["ok"] is True
    assert result["profile"] == "Powersave"


def test_get_shared_js_context_ws_url(mock_steam_cef: MockSteamCef) -> None:
    ws = steam_cef.get_shared_js_context_ws_url()
    assert ws is not None
    assert "shared" in ws
    assert steam_cef.is_reachable() is True


def test_hardcoded_clocks_match_fixture_toml() -> None:
    table = power.load_clock_table(FIXTURES / "steam-frame.toml")
    for name in ("Powersave", "Balanced", "Performance"):
        assert table[name]["cpu"] == power.STEAM_FRAME_CLOCKS[name]["cpu"]
    assert table["Powersave"]["gpu"] == power.STEAM_FRAME_CLOCKS["Powersave"]["gpu"]

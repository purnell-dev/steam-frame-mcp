"""Steam Frame OEM Playtime / Performance profiles.

`steamosctl get-performance-profile` is broken in SteamOS steamos-manager
26.4.1-5 (always returns Performance). Native Quick Access Playtime writes
Steam client setting field 22010 via CEF SharedJSContext; that path flips the
full Valve stack. steamosctl set-performance-profile remains a fallback that
only applies hardware CPU/GPU clock caps.
"""

from __future__ import annotations

import json
import os
import subprocess
import tomllib
from collections.abc import Mapping, Sequence
from pathlib import Path
from typing import Any

from steam_frame_mcp.dashboard_cdp import steamvr_vrsettings_path
from steam_frame_mcp.runtime import run_cmd, vrcmd_lib_env, vrcmd_path
from steam_frame_mcp.steam_cef import get_performance_profile as cef_get_profile
from steam_frame_mcp.steam_cef import set_performance_profile as cef_set_profile

STEAMOSCTL = "/usr/bin/steamosctl"
TIMEOUT_S = 3.0
DEVICE_TOML = Path("/usr/share/steamos-manager/devices/steam-frame.toml")
CPUFREQ_ROOT = Path("/sys/devices/system/cpu/cpufreq")
GPU_MAX_FREQ = Path(
    "/sys/devices/platform/soc@0/3d00000.gpu/devfreq/3d00000.gpu/max_freq"
)
CPU_POLICIES = (0, 2, 5, 7)

METHOD_STEAM_CEF = "steam_cef"
METHOD_VRSETTINGS = "vrsettings"
METHOD_HARDWARE = "hardware_clocks"
METHOD_STEAMOSCTL = "steamosctl_fallback"

CEF_PROFILES = frozenset({"Powersave", "Performance"})
DEFAULT_PROFILES = ["Balanced", "Performance", "Powersave"]

STEAMOSCTL_SET_NOTE = (
    "steamosctl set only hardware clock caps, not full Steam VR playtime mode "
    "(Gamescope resolution/framerate, Wi-Fi power management, Quick Access UI)"
)
STEAMOSCTL_GET_NOTE = (
    "steamosctl get-performance-profile is untrusted on SteamOS 26.4.1-5 "
    "(always reports Performance); live state is from hardware clock caps"
)

# Verified Steam Frame clocks from steam-frame.toml + device sysfs.
# CPU scaling_max_freq is kHz; GPU max_freq is Hz.
STEAM_FRAME_CLOCKS: dict[str, dict[str, Any]] = {
    "Powersave": {
        "cpu": {0: 2_035_200, 2: 2_035_200, 5: 2_035_200, 7: 2_035_200},
        "gpu": 629_000_000,
    },
    "Balanced": {
        "cpu": {0: 2_265_600, 2: 2_515_200, 5: 2_515_200, 7: 2_553_600},
        "gpu": 903_000_000,
    },
    "Performance": {
        "cpu": {0: 2_265_600, 2: 3_148_800, 5: 2_956_800, 7: 3_052_800},
        "gpu": 903_000_000,
    },
}

PROFILE_ALIASES: dict[str, str] = {
    "performance": "Performance",
    "perf": "Performance",
    "high": "Performance",
    "balanced": "Balanced",
    "balance": "Balanced",
    "mid": "Balanced",
    "medium": "Balanced",
    "default": "Balanced",
    "powersave": "Powersave",
    "power_save": "Powersave",
    "power-save": "Powersave",
    "power saving": "Powersave",
    "power_saving": "Powersave",
    "battery": "Powersave",
    "eco": "Powersave",
    "low": "Powersave",
    "playtime": "Powersave",
    "play_time": "Powersave",
    "play-time": "Powersave",
}


def session_env(
    environ: Mapping[str, str] | None = None,
    uid: int | None = None,
) -> dict[str, str]:
    """Copy env and fill user-session D-Bus vars so steamosctl needs no sudo."""
    env = dict(os.environ if environ is None else environ)
    user_id = os.getuid() if uid is None else uid
    runtime = env.get("XDG_RUNTIME_DIR") or f"/run/user/{user_id}"
    env["XDG_RUNTIME_DIR"] = runtime
    if not env.get("DBUS_SESSION_BUS_ADDRESS"):
        env["DBUS_SESSION_BUS_ADDRESS"] = f"unix:path=/run/user/{user_id}/bus"
    return env


def parse_current_profile(stdout: str) -> str | None:
    """Parse `steamosctl get-performance-profile` (`Performance Profile: Performance`)."""
    for line in (stdout or "").splitlines():
        stripped = line.strip()
        if not stripped or ":" not in stripped:
            continue
        label, _, value = stripped.partition(":")
        if "profile" not in label.lower():
            continue
        profile = value.strip()
        if profile:
            return profile
    return None


def parse_available_profiles(stdout: str) -> list[str]:
    """Parse `steamosctl get-available-performance-profiles` dash list."""
    profiles: list[str] = []
    seen: set[str] = set()
    for line in (stdout or "").splitlines():
        stripped = line.strip()
        if not stripped.startswith("-"):
            continue
        name = stripped.lstrip("-").strip()
        if not name:
            continue
        key = name.lower()
        if key in seen:
            continue
        seen.add(key)
        profiles.append(name)
    return profiles


def normalize_mode(mode: str) -> str:
    """Collapse whitespace and map friendly aliases to OEM profile names."""
    collapsed = " ".join(str(mode).strip().split())
    if not collapsed:
        return ""
    return PROFILE_ALIASES.get(collapsed.lower(), collapsed)


def resolve_profile(mode: str, available: Sequence[str]) -> str | None:
    """Match a requested mode against available profiles, case-insensitively."""
    candidate = normalize_mode(mode)
    if not candidate:
        return None
    wanted = candidate.lower()
    for profile in available:
        if profile.lower() == wanted:
            return profile
    return None


def playtime_active(profile: str | None) -> bool:
    return normalize_mode(profile or "") == "Powersave"


def _fail(error: str, **extra: Any) -> dict[str, Any]:
    payload: dict[str, Any] = {"ok": False, "error": error}
    payload.update(extra)
    return payload


def _read_int(path: Path) -> int | None:
    try:
        raw = path.read_text(encoding="utf-8").strip()
    except OSError:
        return None
    try:
        return int(raw)
    except ValueError:
        return None


def _mhz_to_hz(value: int) -> int:
    return value * 1_000_000 if 0 < value < 10_000 else value


def parse_device_clock_table(raw: Mapping[str, Any]) -> dict[str, dict[str, Any]]:
    """Extract per-profile CPU kHz + GPU Hz from steam-frame.toml."""
    table: dict[str, dict[str, Any]] = {
        name: {"cpu": dict(spec["cpu"]), "gpu": spec.get("gpu")}
        for name, spec in STEAM_FRAME_CLOCKS.items()
    }
    gpu_block = raw.get("gpu_performance")
    gpu_hz: dict[str, int] = {}
    gpu_path: Path | None = None
    if isinstance(gpu_block, Mapping):
        limits = gpu_block.get("limits")
        if isinstance(limits, Mapping):
            powersave = limits.get("powersave")
            if isinstance(powersave, Mapping) and powersave.get("max") is not None:
                try:
                    gpu_hz["Powersave"] = _mhz_to_hz(int(powersave["max"]))
                except (TypeError, ValueError):
                    pass
        driver = gpu_block.get("driver")
        if isinstance(driver, Mapping):
            devfreq = driver.get("devfreq")
            if isinstance(devfreq, Mapping) and devfreq.get("sysfs_path"):
                gpu_path = Path(str(devfreq["sysfs_path"])) / "max_freq"

    profiles = (
        ((raw.get("performance_profile") or {}) if isinstance(raw.get("performance_profile"), Mapping) else {})
        .get("driver", {})
    )
    custom = profiles.get("custom") if isinstance(profiles, Mapping) else None
    named = custom.get("profiles") if isinstance(custom, Mapping) else None
    if isinstance(named, Mapping):
        for name, spec in named.items():
            if not isinstance(spec, Mapping):
                continue
            cpu: dict[int, int] = {}
            for entry in spec.get("cpufreq") or []:
                if not isinstance(entry, Mapping):
                    continue
                try:
                    policy = int(entry["policy"])
                    maximum = int(entry["max"])
                except (KeyError, TypeError, ValueError):
                    continue
                cpu[policy] = maximum
            if cpu:
                table[str(name)] = {"cpu": cpu, "gpu": table.get(str(name), {}).get("gpu")}
            level = str(spec.get("gpu_performance_level") or "").lower()
            if level == "powersave" and "Powersave" in gpu_hz:
                table.setdefault(str(name), {"cpu": cpu, "gpu": None})
                table[str(name)]["gpu"] = gpu_hz["Powersave"]

    for name, hz in gpu_hz.items():
        table.setdefault(name, {"cpu": dict(STEAM_FRAME_CLOCKS.get(name, {}).get("cpu", {})), "gpu": hz})
        table[name]["gpu"] = hz
    if gpu_path is not None:
        table["_gpu_path"] = {"cpu": {}, "gpu": None, "path": gpu_path}
    return table


def load_clock_table(path: Path | None = None) -> dict[str, dict[str, Any]]:
    target = path if path is not None else DEVICE_TOML
    table = {
        name: {"cpu": dict(spec["cpu"]), "gpu": spec.get("gpu")}
        for name, spec in STEAM_FRAME_CLOCKS.items()
    }
    try:
        raw = tomllib.loads(target.read_text(encoding="utf-8"))
    except (OSError, tomllib.TOMLDecodeError, UnicodeDecodeError):
        return table
    if not isinstance(raw, dict):
        return table
    parsed = parse_device_clock_table(raw)
    for name, spec in parsed.items():
        if name.startswith("_"):
            continue
        table[name] = spec
    gpu_meta = parsed.get("_gpu_path")
    if isinstance(gpu_meta, dict) and gpu_meta.get("path"):
        table["_gpu_path"] = gpu_meta
    return table


def read_hardware_clocks(
    *,
    cpufreq_root: Path | None = None,
    gpu_path: Path | None = None,
    table: Mapping[str, Mapping[str, Any]] | None = None,
) -> dict[str, Any]:
    """Read sysfs CPU policy max kHz and GPU max Hz."""
    root = cpufreq_root if cpufreq_root is not None else CPUFREQ_ROOT
    gpu = gpu_path if gpu_path is not None else GPU_MAX_FREQ
    clocks_table = table if table is not None else STEAM_FRAME_CLOCKS
    meta = clocks_table.get("_gpu_path") if isinstance(clocks_table, Mapping) else None
    if gpu_path is None and isinstance(meta, Mapping) and meta.get("path"):
        candidate = Path(str(meta["path"]))
        if candidate.is_file():
            gpu = candidate

    cpu: dict[int, int] = {}
    policies = list(CPU_POLICIES)
    for spec in clocks_table.values():
        if not isinstance(spec, Mapping):
            continue
        cpu_spec = spec.get("cpu")
        if isinstance(cpu_spec, Mapping):
            for policy in cpu_spec:
                try:
                    policies.append(int(policy))
                except (TypeError, ValueError):
                    continue
    for policy in sorted(set(policies)):
        value = _read_int(root / f"policy{policy}" / "scaling_max_freq")
        if value is not None:
            cpu[policy] = value
    gpu_hz = _read_int(gpu)
    out: dict[str, Any] = {"cpu": cpu}
    if gpu_hz is not None:
        out["gpu"] = gpu_hz
    return out


def infer_hardware_profile(
    clocks: Mapping[str, Any] | None,
    table: Mapping[str, Mapping[str, Any]] | None = None,
) -> str | None:
    """Match sysfs clocks against steam-frame.toml / verified Steam Frame caps."""
    if not clocks:
        return None
    cpu = clocks.get("cpu") if isinstance(clocks.get("cpu"), Mapping) else {}
    gpu = clocks.get("gpu")
    expected = table if table is not None else STEAM_FRAME_CLOCKS
    best: str | None = None
    best_score = 0
    for name, spec in expected.items():
        if str(name).startswith("_") or not isinstance(spec, Mapping):
            continue
        cpu_spec = spec.get("cpu")
        if not isinstance(cpu_spec, Mapping) or not cpu_spec:
            continue
        score = 0
        mismatch = False
        for policy, exp in cpu_spec.items():
            try:
                key = int(policy)
                want = int(exp)
            except (TypeError, ValueError):
                continue
            actual = cpu.get(key)
            if actual is None:
                continue
            if int(actual) != want:
                mismatch = True
                break
            score += 2 if key in {2, 7} else 1
        if mismatch:
            continue
        gpu_exp = spec.get("gpu")
        if gpu_exp is not None and gpu is not None:
            try:
                if int(gpu) == int(gpu_exp):
                    score += 1
                elif name == "Powersave":
                    mismatch = True
            except (TypeError, ValueError):
                pass
        if mismatch or score == 0:
            continue
        if score > best_score:
            best = str(name)
            best_score = score
    return best


def read_vrsettings_profile(path: Path | None = None) -> str | None:
    """Read steamvr.performanceProfile from OpenVR vrsettings JSON."""
    settings_path = path if path is not None else steamvr_vrsettings_path()
    try:
        raw = json.loads(settings_path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError, UnicodeDecodeError):
        return None
    if not isinstance(raw, dict):
        return None
    block = raw.get("steamvr")
    if not isinstance(block, dict):
        return None
    value = block.get("performanceProfile")
    if value is None:
        return None
    text = str(value).strip()
    return normalize_mode(text) if text else None


def read_vrcmd_profile() -> str | None:
    vrcmd = vrcmd_path()
    if not vrcmd:
        return None
    try:
        proc = run_cmd(
            [vrcmd, "--settings-string", "steamvr.performanceProfile"],
            timeout_s=TIMEOUT_S,
            env=vrcmd_lib_env(),
        )
    except (OSError, subprocess.TimeoutExpired):
        return None
    if proc.returncode != 0:
        return None
    stdout = (proc.stdout or "").strip()
    if not stdout:
        return None
    _, _, tail = stdout.partition("=")
    text = (tail or stdout).strip().strip("\"'")
    return normalize_mode(text) if text else None


def _run_steamosctl(args: Sequence[str], timeout_s: float = TIMEOUT_S) -> dict[str, Any]:
    binary = STEAMOSCTL
    if not Path(binary).is_file():
        return _fail("steamosctl not found")
    argv = [binary, *args]
    try:
        proc = subprocess.run(
            argv,
            check=False,
            capture_output=True,
            text=True,
            timeout=timeout_s,
            env=session_env(),
        )
    except FileNotFoundError:
        return _fail("steamosctl not found")
    except subprocess.TimeoutExpired:
        return _fail("steamosctl timed out")
    if proc.returncode != 0:
        action = " ".join(args) or "steamosctl"
        return _fail(f"steamosctl {action} failed")
    return {"ok": True, "stdout": proc.stdout or ""}


def _steamosctl_current() -> dict[str, Any]:
    result = _run_steamosctl(["get-performance-profile"])
    if not result.get("ok"):
        return result
    profile = parse_current_profile(str(result.get("stdout") or ""))
    if not profile:
        return _fail("could not parse performance profile")
    return {"ok": True, "profile": profile}


def _available_profiles() -> dict[str, Any]:
    result = _run_steamosctl(["get-available-performance-profiles"])
    if not result.get("ok"):
        return result
    profiles = parse_available_profiles(str(result.get("stdout") or ""))
    if not profiles:
        return _fail("could not parse available performance profiles")
    return {"ok": True, "available_profiles": profiles}


def _cross_check() -> tuple[dict[str, Any], str | None, str | None]:
    table = load_clock_table()
    clocks = read_hardware_clocks(table=table)
    hardware = infer_hardware_profile(clocks, table)
    vr_profile = read_vrsettings_profile() or read_vrcmd_profile()
    return clocks, hardware, vr_profile


def _success(
    *,
    profile: str,
    method: str,
    clocks: Mapping[str, Any] | None = None,
    hardware_profile: str | None = None,
    vrsettings_profile: str | None = None,
    available_profiles: Sequence[str] | None = None,
    profile_before: str | None = None,
    changed: bool | None = None,
    note: str | None = None,
) -> dict[str, Any]:
    payload: dict[str, Any] = {
        "ok": True,
        "profile": profile,
        "playtime_active": playtime_active(profile),
        "method": method,
        "available_profiles": list(available_profiles or DEFAULT_PROFILES),
    }
    if hardware_profile is not None:
        payload["hardware_profile"] = hardware_profile
    if clocks:
        payload["clocks"] = {
            "cpu": {str(k): v for k, v in dict(clocks.get("cpu") or {}).items()},
            **({"gpu": clocks["gpu"]} if clocks.get("gpu") is not None else {}),
        }
    if vrsettings_profile is not None:
        payload["vrsettings_profile"] = vrsettings_profile
    if profile_before is not None:
        payload["profile_before"] = profile_before
    if changed is not None:
        payload["changed"] = changed
    if note:
        payload["note"] = note
    return payload


def _live_state() -> dict[str, Any]:
    """Read live profile without trusting steamosctl get-performance-profile."""
    clocks, hardware, vr_profile = _cross_check()
    cef = cef_get_profile()
    if cef.get("ok") and cef.get("profile"):
        return _success(
            profile=normalize_mode(str(cef["profile"])),
            method=METHOD_STEAM_CEF,
            clocks=clocks,
            hardware_profile=hardware,
            vrsettings_profile=vr_profile,
        )
    if vr_profile:
        return _success(
            profile=vr_profile,
            method=METHOD_VRSETTINGS,
            clocks=clocks,
            hardware_profile=hardware,
            vrsettings_profile=vr_profile,
        )
    if hardware:
        return _success(
            profile=hardware,
            method=METHOD_HARDWARE,
            clocks=clocks,
            hardware_profile=hardware,
            vrsettings_profile=vr_profile,
        )
    ctl = _steamosctl_current()
    if ctl.get("ok") and ctl.get("profile"):
        return _success(
            profile=str(ctl["profile"]),
            method=METHOD_STEAMOSCTL,
            clocks=clocks,
            hardware_profile=hardware,
            vrsettings_profile=vr_profile,
            note=STEAMOSCTL_GET_NOTE,
        )
    error = str(ctl.get("error") or cef.get("error") or "could not read performance profile")
    extra: dict[str, Any] = {}
    if clocks:
        extra["clocks"] = {
            "cpu": {str(k): v for k, v in dict(clocks.get("cpu") or {}).items()},
            **({"gpu": clocks["gpu"]} if clocks.get("gpu") is not None else {}),
        }
    if hardware:
        extra["hardware_profile"] = hardware
    return _fail(error, **extra)


def _with_available(result: dict[str, Any]) -> dict[str, Any]:
    if not result.get("ok"):
        return result
    available = _available_profiles()
    if available.get("ok"):
        result["available_profiles"] = list(available["available_profiles"])
    elif "available_profiles" not in result:
        result["available_profiles"] = list(DEFAULT_PROFILES)
    return result


def performance_mode(mode: str | None = None) -> dict[str, Any]:
    """Get the active OEM performance profile, or set it when mode is given."""
    if mode is None:
        return _with_available(_live_state())

    requested = str(mode).strip()
    if not requested:
        available = _available_profiles()
        profiles = list(available.get("available_profiles") or DEFAULT_PROFILES)
        return _fail("invalid performance mode", available_profiles=profiles)

    canonical = normalize_mode(requested)
    available = _available_profiles()
    profiles: list[str] = (
        list(available["available_profiles"]) if available.get("ok") else list(DEFAULT_PROFILES)
    )
    matched = resolve_profile(canonical, profiles)
    if matched is None and canonical not in CEF_PROFILES:
        if available.get("ok"):
            names = ", ".join(profiles)
            return _fail(
                f"unknown performance profile: {requested} (available: {names})",
                available_profiles=profiles,
            )
        return _fail(
            f"unknown performance profile: {requested}",
            available_profiles=profiles,
        )
    target = matched or canonical

    before = _live_state()
    profile_before = str(before["profile"]) if before.get("ok") else None

    method = METHOD_STEAMOSCTL
    note: str | None = None
    if target in CEF_PROFILES:
        set_result = cef_set_profile(target)
        if set_result.get("ok"):
            method = METHOD_STEAM_CEF

    if method != METHOD_STEAM_CEF:
        updated = _run_steamosctl(["set-performance-profile", target])
        if not updated.get("ok"):
            return updated
        note = STEAMOSCTL_SET_NOTE

    after = _live_state()
    if method == METHOD_STEAM_CEF and after.get("ok"):
        new_profile = str(after["profile"])
    elif method == METHOD_STEAMOSCTL:
        # Clock-cap fallback does not update Steam VR playtime; report the
        # requested notch (or matching sysfs clocks) and say so in `note`.
        new_profile = str(after.get("hardware_profile") or target)
    elif after.get("ok"):
        new_profile = str(after["profile"])
    else:
        new_profile = target
    return _success(
        profile=new_profile,
        method=method,
        clocks=after.get("clocks") if after.get("ok") else None,
        hardware_profile=after.get("hardware_profile") if after.get("ok") else None,
        vrsettings_profile=after.get("vrsettings_profile") if after.get("ok") else None,
        available_profiles=profiles,
        profile_before=profile_before,
        changed=new_profile != profile_before,
        note=note or (None if after.get("ok") else str(after.get("error") or "")),
    )

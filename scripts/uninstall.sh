#!/usr/bin/env bash
# Uninstall steam-frame-mcp user services, binaries, and runtime files. No sudo.
# Default: stop/disable services, remove units, wants symlinks, installed
# binaries, the installed venv, and runtime sockets/temp dirs. User config,
# cache, and the git checkout are preserved unless --purge is passed.
set -euo pipefail

DRY_RUN=0
PURGE=0

usage() {
  cat <<'USAGE'
Usage: scripts/uninstall.sh [--dry-run|-n] [--purge] [--help|-h]

  (no flags)   Stop and disable steam-frame-mcp.service and
               frame-vr-daemon.service; remove their unit files, enable
               symlinks, installed binaries, installed venv, and runtime
               socket/temp files. Keeps user config, cache, user data
               beside the venv (e.g. models/), and this checkout.
  -n, --dry-run  Print every action without changing anything.
  --purge      Also remove user config (surfaces.json, settings.json),
               model cache, user data beside the installed venv (e.g.
               ~/.local/share/steam-frame-mcp/models), and the
               kde_monitors Desktop Mode override.
  -h, --help   Show this help.

Never touches the git checkout, SteamOS system files, SteamVR, or other services.
USAGE
}

for arg in "$@"; do
  case "$arg" in
    -n|--dry-run) DRY_RUN=1 ;;
    --purge) PURGE=1 ;;
    -h|--help) usage; exit 0 ;;
    *) echo "uninstall.sh: unknown option: $arg" >&2; usage >&2; exit 2 ;;
  esac
done

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
UID_NUM="$(id -u)"
RUNTIME_DIR="${XDG_RUNTIME_DIR:-/run/user/${UID_NUM}}"
CONFIG_HOME="${XDG_CONFIG_HOME:-${HOME}/.config}"
CACHE_HOME="${XDG_CACHE_HOME:-${HOME}/.cache}"
DATA_HOME="${XDG_DATA_HOME:-${HOME}/.local/share}"
SYSTEMD_USER="${CONFIG_HOME}/systemd/user"

export XDG_RUNTIME_DIR="${RUNTIME_DIR}"
export DBUS_SESSION_BUS_ADDRESS="${DBUS_SESSION_BUS_ADDRESS:-unix:path=${RUNTIME_DIR}/bus}"
unset LD_LIBRARY_PATH || true

UNITS=(steam-frame-mcp.service frame-vr-daemon.service)
REMOVED=()
PRESERVED=()

say() { printf '%s\n' "$*"; }

run() {
  # run <description> <cmd...>: execute, or print when dry-running.
  local desc="$1"; shift
  if [[ "${DRY_RUN}" -eq 1 ]]; then
    say "[dry-run] ${desc}"
  else
    say "${desc}"
    "$@" >/dev/null 2>&1 || true
  fi
}

have_systemctl() { command -v systemctl >/dev/null 2>&1; }

# --- services ---------------------------------------------------------------
if have_systemctl; then
  for unit in "${UNITS[@]}"; do
    run "stop ${unit}" systemctl --user stop "${unit}"
    run "disable ${unit}" systemctl --user disable "${unit}"
  done
else
  say "systemctl not found; skipping service stop/disable"
fi

remove_path() {
  # remove_path <path>: remove a file, symlink, socket, or directory if present.
  local path="$1"
  if [[ -e "${path}" || -L "${path}" ]]; then
    if [[ "${DRY_RUN}" -eq 1 ]]; then
      say "[dry-run] remove ${path}"
    else
      rm -rf -- "${path}"
      say "removed ${path}"
    fi
    REMOVED+=("${path}")
  fi
}

for unit in "${UNITS[@]}"; do
  remove_path "${SYSTEMD_USER}/${unit}"
done

# Enable symlinks (WantedBy=steamvr.service; also clean any legacy target dirs).
if [[ -d "${SYSTEMD_USER}" ]]; then
  while IFS= read -r -d '' link; do
    remove_path "${link}"
  done < <(find "${SYSTEMD_USER}" -mindepth 2 -maxdepth 2 -type l \
      \( -name 'steam-frame-mcp.service' -o -name 'frame-vr-daemon.service' \) \
      \( -path '*.wants/*' -o -path '*.requires/*' \) -print0 2>/dev/null)
fi

if have_systemctl; then
  run "systemctl --user daemon-reload" systemctl --user daemon-reload
  run "systemctl --user reset-failed" systemctl --user reset-failed "${UNITS[@]}"
fi

# --- installed binaries and venv -------------------------------------------
remove_path "${HOME}/.local/bin/frame-vr-daemon"
remove_path "${HOME}/.local/bin/frame-ei-input"
remove_path "${HOME}/.local/bin/steam-frame-mcp"
DATA_DIR="${HOME}/.local/share/steam-frame-mcp"
if [[ "${PURGE}" -eq 1 ]]; then
  # Purge removes the installed venv plus any user data kept beside it (e.g. models/).
  remove_path "${DATA_DIR}"
else
  # Default removes only the installed venv; other contents (e.g. models/) are user data.
  remove_path "${DATA_DIR}/venv"
  if [[ -d "${DATA_DIR}" && ! -L "${DATA_DIR}" ]]; then
    remaining="$(find "${DATA_DIR}" -mindepth 1 -maxdepth 1 ! -name venv -print -quit 2>/dev/null)"
    if [[ "${DRY_RUN}" -eq 1 ]]; then
      if [[ -z "${remaining}" ]]; then
        say "[dry-run] remove ${DATA_DIR} (empty after removing venv)"
        REMOVED+=("${DATA_DIR}")
      fi
    elif rmdir -- "${DATA_DIR}" 2>/dev/null; then
      say "removed ${DATA_DIR}"
      REMOVED+=("${DATA_DIR}")
    fi
  fi
fi

# --- runtime sockets and temp files ----------------------------------------
RUNTIME_DIRS=("${RUNTIME_DIR}" "/run/user/${UID_NUM}" "/tmp")
declare -A SEEN=()
for dir in "${RUNTIME_DIRS[@]}"; do
  [[ -n "${SEEN[${dir}]:-}" ]] && continue
  SEEN[${dir}]=1
  remove_path "${dir}/steam-frame-mcp-vr.sock"
  remove_path "${dir}/steam-frame-mcp"
  if [[ -d "${dir}" ]]; then
    while IFS= read -r -d '' tmp; do
      remove_path "${tmp}"
    done < <(find "${dir}" -mindepth 1 -maxdepth 1 -type d -name 'steam-frame-mcp-ss-*' -print0 2>/dev/null)
  fi
done
if [[ -n "${STEAM_FRAME_MCP_VR_SOCK:-}" && "$(basename "${STEAM_FRAME_MCP_VR_SOCK}")" == "steam-frame-mcp-vr.sock" ]]; then
  remove_path "${STEAM_FRAME_MCP_VR_SOCK}"
fi

# --- user config / cache / desktop override --------------------------------
CONFIG_DIRS=("${CONFIG_HOME}/steam-frame-mcp")
if [[ -n "${STEAM_FRAME_MCP_CONFIG_DIR:-}" ]]; then
  CONFIG_DIRS+=("${STEAM_FRAME_MCP_CONFIG_DIR}")
fi
CONFIG_DIRS+=("/tmp/steam-frame-mcp")
CACHE_DIR="${CACHE_HOME}/steam-frame-mcp"
OVERRIDE_MARKER="Generated by steam-frame-mcp kde_monitors"
OVERRIDES=("${DATA_HOME}/applications/deckard-nested-desktop.desktop" "${HOME}/.local/bin/steamos-nested-desktop-multi")

if [[ "${PURGE}" -eq 1 ]]; then
  for dir in "${CONFIG_DIRS[@]}"; do
    # Only purge a custom config dir that is clearly ours.
    if [[ "${dir}" == "${CONFIG_HOME}/steam-frame-mcp" || "${dir}" == "/tmp/steam-frame-mcp" \
        || "$(basename "${dir}")" == "steam-frame-mcp" ]]; then
      remove_path "${dir}"
    else
      say "skipping custom config dir not named steam-frame-mcp: ${dir}"
      PRESERVED+=("${dir}")
    fi
  done
  remove_path "${CACHE_DIR}"
  for path in "${OVERRIDES[@]}"; do
    if [[ -f "${path}" ]] && grep -qF "${OVERRIDE_MARKER}" "${path}" 2>/dev/null; then
      remove_path "${path}"
    elif [[ -e "${path}" ]]; then
      say "keeping ${path} (not created by steam-frame-mcp)"
      PRESERVED+=("${path}")
    fi
  done
else
  if [[ -d "${DATA_DIR}" ]] && [[ -n "$(find "${DATA_DIR}" -mindepth 1 -maxdepth 1 ! -name venv -print -quit 2>/dev/null)" ]]; then
    PRESERVED+=("${DATA_DIR} (user data beside the installed venv, e.g. models/)")
  fi
  for dir in "${CONFIG_DIRS[@]}" "${CACHE_DIR}"; do
    if [[ -e "${dir}" ]]; then
      PRESERVED+=("${dir}")
    fi
  done
  for path in "${OVERRIDES[@]}"; do
    if [[ -f "${path}" ]] && grep -qF "${OVERRIDE_MARKER}" "${path}" 2>/dev/null; then
      PRESERVED+=("${path} (kde_monitors Desktop Mode override)")
    fi
  done
fi

# --- summary ----------------------------------------------------------------
say ""
if [[ "${DRY_RUN}" -eq 1 ]]; then
  say "Dry run: nothing was changed. ${#REMOVED[@]} path(s) would be removed."
else
  say "Uninstall complete: ${#REMOVED[@]} path(s) removed."
fi
if [[ "${#PRESERVED[@]}" -gt 0 ]]; then
  say "Preserved (use --purge to remove):"
  for path in "${PRESERVED[@]}"; do say "  ${path}"; done
elif [[ "${PURGE}" -eq 0 ]]; then
  say "No user config or cache found."
fi
say "Left in place: git checkout ${ROOT} (including .venv and daemon/build if present)."

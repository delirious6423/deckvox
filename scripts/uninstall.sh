#!/usr/bin/env bash
set -euo pipefail

# Remove Deckvox user services and desktop launcher.
# Download model weights, config, and voice profile are kept unless purge flags are passed.
PURGE_MODELS=0
PURGE_CONFIG=0
PURGE_BINARIES=0
for arg in "$@"; do
  case "${arg}" in
    --purge-models) PURGE_MODELS=1 ;;
    --purge-config) PURGE_CONFIG=1 ;;
    --purge-binaries) PURGE_BINARIES=1 ;;
    -h|--help)
      echo "Usage: $0 [--purge-models] [--purge-config] [--purge-binaries]"
      echo "Removes Deckvox systemd user units and the toggle .desktop launcher."
      echo "  --purge-models    also delete ./models (downloaded ASR/VAD/speaker weights)"
      echo "  --purge-config    also delete ~/.config/deckvox/config.toml and voice_profile.json"
      echo "  --purge-binaries  also delete bin/ and lib/ for a release install (never a source checkout)"
      exit 0
      ;;
    *)
      echo "ERROR: unknown option: ${arg}" >&2
      exit 1
      ;;
  esac
done

if [[ -z "${HOME:-}" ]]; then
  echo "ERROR: HOME is not set; cannot locate ~/.config/systemd/user." >&2
  echo "Run this from a normal login shell, or set HOME to your home directory." >&2
  exit 1
fi

PROJECT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
if [[ -z "${PROJECT_DIR}" || "${PROJECT_DIR}" == "/" ]]; then
  echo "ERROR: refusing to operate on invalid PROJECT_DIR: ${PROJECT_DIR@Q}" >&2
  exit 1
fi
SERVICE_DIR="${XDG_CONFIG_HOME:-${HOME}/.config}/systemd/user"
APP_DIR="${XDG_DATA_HOME:-${HOME}/.local/share}/applications"
CONFIG_DIR="${XDG_CONFIG_HOME:-${HOME}/.config}/deckvox"

if command -v systemctl >/dev/null 2>&1; then
  systemctl --user disable --now deckvox-daemon.service deckvox-server.service >/dev/null 2>&1 || true
fi

removed=0
for path in \
  "${SERVICE_DIR}/deckvox-daemon.service" \
  "${SERVICE_DIR}/deckvox-server.service" \
  "${APP_DIR}/deckvox-toggle.desktop"; do
  if [[ -e "${path}" || -L "${path}" ]]; then
    if [[ -d "${path}" && ! -L "${path}" ]]; then
      echo "WARNING: skipping unexpected directory: ${path}" >&2
      continue
    fi
    rm -f "${path}"
    echo "Removed ${path}"
    removed=$((removed + 1))
  fi
done
for stale in \
  "${SERVICE_DIR}/default.target.wants/deckvox-daemon.service" \
  "${SERVICE_DIR}/default.target.wants/deckvox-server.service" \
  "${SERVICE_DIR}/plasma-workspace.target.wants/deckvox-daemon.service" \
  "${SERVICE_DIR}/plasma-workspace.target.wants/deckvox-server.service"; do
  if [[ -L "${stale}" ]]; then
    rm -f "${stale}"
  fi
done

if command -v systemctl >/dev/null 2>&1; then
  systemctl --user daemon-reload >/dev/null 2>&1 || true
fi

if [[ "${PURGE_MODELS}" == "1" && -d "${PROJECT_DIR}/models" ]]; then
  rm -rf "${PROJECT_DIR}/models"
  echo "Removed ${PROJECT_DIR}/models"
  removed=$((removed + 1))
fi
if [[ "${PURGE_CONFIG}" == "1" ]]; then
  for cfg_path in "${CONFIG_DIR}/config.toml" "${CONFIG_DIR}/voice_profile.json"; do
    if [[ -f "${cfg_path}" ]]; then
      rm -f "${cfg_path}"
      echo "Removed ${cfg_path}"
      removed=$((removed + 1))
    fi
  done
  if [[ -d "${CONFIG_DIR}" ]]; then
    rmdir "${CONFIG_DIR}" 2>/dev/null || true
  fi
fi
if [[ "${PURGE_BINARIES}" == "1" ]]; then
  if [[ -f "${PROJECT_DIR}/CMakeLists.txt" || -d "${PROJECT_DIR}/src" || -d "${PROJECT_DIR}/.git" ]]; then
    echo "Keeping ${PROJECT_DIR}/bin and ${PROJECT_DIR}/lib (source checkout detected)."
  else
    for dir in "${PROJECT_DIR}/bin" "${PROJECT_DIR}/lib"; do
      if [[ -e "${dir}" || -L "${dir}" ]]; then
        rm -rf "${dir}"
        echo "Removed ${dir}"
        removed=$((removed + 1))
      fi
    done
  fi
fi

if [[ "${removed}" == "0" ]]; then
  echo "Nothing to remove (Deckvox user services are not installed)."
else
  echo "Deckvox uninstalled."
fi

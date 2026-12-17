#!/usr/bin/env bash
set -euo pipefail

# Remove Deckvox user services and desktop launcher.
# Models (~955 MB) and config are kept unless --purge-models / --purge-config are passed.
PURGE_MODELS=0
PURGE_CONFIG=0
for arg in "$@"; do
  case "${arg}" in
    --purge-models) PURGE_MODELS=1 ;;
    --purge-config) PURGE_CONFIG=1 ;;
    -h|--help)
      echo "Usage: $0 [--purge-models] [--purge-config]"
      echo "Removes Deckvox systemd user units and the toggle .desktop launcher."
      echo "  --purge-models  also delete ./models (downloaded ASR/VAD weights)"
      echo "  --purge-config  also delete ~/.config/deckvox/config.toml"
      exit 0
      ;;
    *)
      echo "ERROR: unknown option: ${arg}" >&2
      exit 1
      ;;
  esac
done

PROJECT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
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
if [[ "${PURGE_CONFIG}" == "1" && -f "${CONFIG_DIR}/config.toml" ]]; then
  rm -f "${CONFIG_DIR}/config.toml"
  echo "Removed ${CONFIG_DIR}/config.toml"
  removed=$((removed + 1))
fi

if [[ "${removed}" == "0" ]]; then
  echo "Nothing to remove (Deckvox user services are not installed)."
else
  echo "Deckvox uninstalled. The repository venv (.venv) was left in place."
fi

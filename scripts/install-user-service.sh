#!/usr/bin/env bash
set -euo pipefail

if [[ -z "${HOME:-}" ]]; then
  echo "ERROR: HOME is not set; cannot locate ~/.config/systemd/user." >&2
  echo "Run this from a normal login shell, or set HOME to your home directory." >&2
  exit 1
fi

PROJECT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
SERVICE_DIR="${XDG_CONFIG_HOME:-${HOME}/.config}/systemd/user"
APP_DIR="${XDG_DATA_HOME:-${HOME}/.local/share}/applications"

VOICE_HOST="${VOICE_HOST:-127.0.0.1}"
VOICE_PORT="${VOICE_PORT:-8765}"

if [[ "${#VOICE_PORT}" -gt 5 ]] || [[ ! "${VOICE_PORT}" =~ ^[1-9][0-9]*$ ]] || (( 10#${VOICE_PORT} > 65535 )); then
  echo "ERROR: invalid VOICE_PORT: ${VOICE_PORT} (expected a decimal port 1-65535, no leading zeros)" >&2
  exit 1
fi

# --- Shell-only host validators ---------------------------------------------------
is_ipv4() {
  local s="$1"
  [[ "${s}" =~ ^[0-9]+\.[0-9]+\.[0-9]+\.[0-9]+$ ]] || return 1
  local IFS=.
  local -a octets
  read -ra octets <<< "${s}"
  [[ "${#octets[@]}" -eq 4 ]] || return 1
  local o
  for o in "${octets[@]}"; do
    [[ "${o}" =~ ^(0|[1-9][0-9]{0,2})$ ]] || return 1
    (( 10#${o} <= 255 )) || return 1
  done
}

ipv6_group_count() {
  local part="$1"
  GROUPS_COUNT=0
  if [[ -z "${part}" ]]; then
    return 0
  fi
  local IFS=:
  local -a groups
  read -ra groups <<< "${part}"
  local i g
  for (( i = 0; i < ${#groups[@]}; i++ )); do
    g="${groups[$i]}"
    [[ -n "${g}" ]] || return 1
    if [[ "${g}" == *.* ]]; then
      (( i == ${#groups[@]} - 1 )) || return 1
      is_ipv4 "${g}" || return 1
      GROUPS_COUNT=$(( GROUPS_COUNT + 2 ))
    else
      [[ "${g}" =~ ^[0-9A-Fa-f]{1,4}$ ]] || return 1
      GROUPS_COUNT=$(( GROUPS_COUNT + 1 ))
    fi
  done
}

is_ipv6() {
  local s="$1"
  [[ -n "${s}" ]] || return 1
  [[ "${s}" != *%* ]] || return 1
  [[ "${s}" =~ ^[0-9A-Fa-f:.]+$ ]] || return 1
  [[ "${s}" == *:* ]] || return 1
  [[ "${s}" != *:::* ]] || return 1

  if [[ "${s}" == *::* ]]; then
    local left="${s%%::*}"
    local right="${s#*::}"
    [[ "${right}" != *::* ]] || return 1
    if [[ -n "${left}" && ( "${left}" == :* || "${left}" == *: ) ]]; then
      return 1
    fi
    if [[ -n "${right}" && ( "${right}" == :* || "${right}" == *: ) ]]; then
      return 1
    fi
    ipv6_group_count "${left}" || return 1
    local c1="${GROUPS_COUNT}"
    ipv6_group_count "${right}" || return 1
    local c2="${GROUPS_COUNT}"
    (( c1 + c2 <= 7 ))
  else
    [[ "${s}" == :* || "${s}" == *: ]] && return 1
    ipv6_group_count "${s}" || return 1
    (( GROUPS_COUNT == 8 ))
  fi
}

if [[ -z "${VOICE_HOST}" || "${VOICE_HOST}" =~ [[:cntrl:]] || "${VOICE_HOST}" == *%* ]]; then
  echo "ERROR: invalid VOICE_HOST: ${VOICE_HOST@Q}" >&2
  exit 1
fi

# Bracketed IPv6 literal, unbracketed IPv6 literal, or hostname/IPv4.
if [[ "${VOICE_HOST}" == \[*\] ]]; then
  inner_host="${VOICE_HOST:1:${#VOICE_HOST}-2}"
  if ! is_ipv6 "${inner_host}"; then
    echo "ERROR: invalid VOICE_HOST (not a valid IPv6 literal, or scoped/zoned form): ${VOICE_HOST}" >&2
    exit 1
  fi
  BIND_HOST="${inner_host}"
elif [[ "${VOICE_HOST}" == *:* ]]; then
  if ! is_ipv6 "${VOICE_HOST}"; then
    echo "ERROR: invalid VOICE_HOST (colon hosts must be valid IPv6 literals): ${VOICE_HOST}" >&2
    exit 1
  fi
  BIND_HOST="${VOICE_HOST}"
else
  if [[ ! "${VOICE_HOST}" =~ ^[A-Za-z0-9._-]+$ ]]; then
    echo "ERROR: invalid VOICE_HOST: ${VOICE_HOST}" >&2
    exit 1
  fi
  BIND_HOST="${VOICE_HOST}"
fi

_host_is_loopback=0
_check_host="${BIND_HOST}"
if [[ "${_check_host,,}" == "localhost" ]]; then
  _host_is_loopback=1
elif is_ipv4 "${_check_host}"; then
  first_octet="${_check_host%%.*}"
  if (( 10#${first_octet} == 127 )); then
    _host_is_loopback=1
  fi
elif is_ipv6 "${_check_host}" && [[ "${_check_host}" == "::1" ]]; then
  _host_is_loopback=1
fi

if [[ "${_host_is_loopback}" == "0" ]]; then
  if [[ -z "${VOICE_API_TOKEN:-}" ]]; then
    echo "WARNING: VOICE_HOST=${VOICE_HOST} binds beyond loopback and VOICE_API_TOKEN is not set;" >&2
    echo "         the server refuses to start on a non-loopback bind without an API token." >&2
  else
    echo "WARNING: VOICE_HOST=${VOICE_HOST} binds beyond loopback; ensure the API token is" >&2
    echo "         configured ([server] api_token) and the network is trusted." >&2
  fi
fi

# Normalize the bind host once for systemd Environment/URL construction.
if [[ "${BIND_HOST}" == *:* ]]; then
  URL_HOST="[${BIND_HOST}]"
else
  URL_HOST="${BIND_HOST}"
fi
VOICE_SERVER_URL="${VOICE_SERVER_URL:-http://${URL_HOST}:${VOICE_PORT}}"

escape_env_value() {
  local value="$1"
  if [[ "${value}" == *$'\n'* || "${value}" == *$'\r'* ]]; then
    echo "ERROR: environment value contains CR/LF and cannot be written to a unit file: ${value@Q}" >&2
    exit 1
  fi
  value="${value//\\/\\\\}"
  value="${value//\"/\\\"}"
  value="${value//%/%%}"
  printf '"%s"' "${value}"
}

# Quote a filesystem path for a systemd directive (WorkingDirectory=, ExecStart=).
systemd_quote() {
  local value="$1"
  if [[ "${value}" == *$'\n'* || "${value}" == *$'\r'* ]]; then
    echo "ERROR: path contains CR/LF: ${value@Q}" >&2
    exit 1
  fi
  value="${value//\\/\\\\}"
  value="${value//\"/\\\"}"
  value="${value//%/%%}"
  value="${value//\$/\$\$}"
  printf '"%s"' "${value}"
}

# Quote a command path for a .desktop Exec= line.
desktop_quote() {
  local value="$1"
  if [[ "${value}" == *$'\n'* || "${value}" == *$'\r'* ]]; then
    echo "ERROR: path contains CR/LF: ${value@Q}" >&2
    exit 1
  fi
  case "${value}" in
    *'$'*|*'`'*)
      echo "ERROR: path contains '\$' or '\`', which is forbidden in .desktop Exec= lines: ${value@Q}" >&2
      exit 1
      ;;
  esac
  value="${value//\\/\\\\}"
  value="${value//\"/\\\"}"
  value="${value//%/%%}"
  printf '"%s"' "${value}"
}

# --- Compute every escaped value BEFORE writing anything -----------------------------
# A rejection here (e.g. CR/LF in a daemon env var) must not leave a fresh server unit
# beside a stale/absent daemon unit.
case "${PROJECT_DIR}" in
  *'"'*|*"'"*|*\\*|*'$'*|*'`'*)
    echo "ERROR: project path contains a quote, backslash, '\$', or '\`', which systemd/.desktop forbid in executable paths:" >&2
    echo "  ${PROJECT_DIR}" >&2
    echo "Move the checkout/installation to a path without those characters, then rerun." >&2
    exit 1
    ;;
esac
if [[ "${PROJECT_DIR}" == *$'\n'* || "${PROJECT_DIR}" == *$'\r'* ]]; then
  echo "ERROR: project path contains CR/LF: ${PROJECT_DIR@Q}" >&2
  exit 1
fi

SERVER_URL_ENV="$(escape_env_value "${VOICE_SERVER_URL}")"
# WorkingDirectory= takes an unquoted path in systemd; only specifier escaping applies.
PROJECT_DIR_UNQUOTED="${PROJECT_DIR//%/%%}"
SERVER_BIN_QUOTED="$(systemd_quote "${PROJECT_DIR}/bin/deckvox-server")"
DAEMON_BIN_QUOTED="$(systemd_quote "${PROJECT_DIR}/bin/deckvox-daemon")"
TOGGLE_SCRIPT_QUOTED="$(desktop_quote "${PROJECT_DIR}/scripts/dictate-toggle.sh")"

if [[ ! -x "${PROJECT_DIR}/bin/deckvox-server" || ! -x "${PROJECT_DIR}/bin/deckvox-daemon" ]]; then
  echo "WARNING: native binaries not found at ${PROJECT_DIR}/bin/deckvox-*;" >&2
  echo "         build/install the binaries or unpack a release archive before starting services." >&2
fi

mkdir -p "${SERVICE_DIR}" "${APP_DIR}"

# Optional server overrides (unset by default so ~/.config/deckvox/config.toml [server] works directly).
# Forwarded when SET (even empty, so "" can override a TOML value back to off/default).
OPTIONAL_SERVER_ENV=""
for var in VOICE_LOG_LEVEL VOICE_NUM_THREADS VOICE_LAZY_LOAD VOICE_IDLE_UNLOAD_SECONDS VOICE_GAME_AUTO_UNLOAD VOICE_GAME_UNLOAD_GRACE_SECONDS VOICE_ASR_MODEL VOICE_MODELS_DIR TRANSCRIBE_LIB VOICE_ENABLE_ASR VOICE_MAX_UPLOAD_MB VOICE_FFMPEG_TIMEOUT VOICE_MAX_AUDIO_SECONDS VOICE_API_TOKEN VOICE_HOTWORDS VOICE_LANGUAGE DECKVOX_CONFIG; do
  if [[ -n "${!var+x}" ]]; then
    OPTIONAL_SERVER_ENV+="Environment=${var}=$(escape_env_value "${!var}")"$'\n'
  fi
done

# Dictation settings load from ~/.config/deckvox/config.toml unless explicitly exported
# when running this installer, so user TOML settings are never shadowed.
OPTIONAL_ENV=""
for var in DICTATION_LOG_LEVEL DECKVOX_CONFIG VOICE_API_TOKEN VOICE_MODELS_DIR TRANSCRIBE_LIB SPEAKER_LIB DICTATION_BUTTON DICTATION_CANCEL_BUTTON DICTATION_PRELOAD_BUTTON DICTATION_MODE DICTATION_HYBRID_HOLD_SEC DICTATION_WARM_MIC DICTATION_IDLE_MIC_CLOSE DICTATION_AUTO_STOP_SILENCE DICTATION_DEAD_MIC_WARN_SEC DICTATION_HUD DICTATION_HUD_POSITION DICTATION_HUD_IDLE_CLOSE DICTATION_HUD_COMMIT_HOLD DICTATION_LIVE_PREVIEW DICTATION_VOICE_COMMANDS DICTATION_CHINESE_VARIANT DICTATION_HAPTICS DICTATION_HISTORY_SIZE DICTATION_MIN_SILENCE DICTATION_MIN_SPEECH DICTATION_VAD_THRESHOLD DICTATION_MIN_SEGMENT_SEC DICTATION_PREROLL_FRAMES DICTATION_SEGMENT_PAD_MS DICTATION_LANGUAGE DICTATION_STITCH_SEGMENTS DICTATION_STITCH_MERGE_WAIT DICTATION_STITCH_SHORT_MAX_SEC DICTATION_STITCH_SHORT_WAIT DICTATION_STITCH_MAX_GAP DICTATION_STITCH_MAX_DURATION DICTATION_STITCH_PUNCTUATION DICTATION_STITCH_SENTENCE_PAUSE DICTATION_STITCH_LOWERCASE DICTATION_DEBUG_DUMP_DIR DICTATION_PASTE_SHORTCUT DICTATION_PASTE_SHIFT DICTATION_VAD_MODEL DICTATION_SPEAKER_MODEL DICTATION_VOICE_PROFILE DICTATION_VOICE_PROFILE_THRESHOLD DICTATION_PREVIEW_MODEL DICTATION_PREVIEW_THREADS DICTATION_RESTORE_CLIPBOARD DICTATION_CHIMES DICTATION_NOTIFY DICTATION_LOG_TRANSCRIPTS; do
  if [[ -n "${!var+x}" ]]; then
    OPTIONAL_ENV+="Environment=${var}=$(escape_env_value "${!var}")"$'\n'
  fi
done

# --- Generate to temp files, then move into place only on full success ---------------
SERVER_TMP="${SERVICE_DIR}/.deckvox-server.service.tmp"
DAEMON_TMP="${SERVICE_DIR}/.deckvox-daemon.service.tmp"
DESKTOP_TMP="${APP_DIR}/.deckvox-toggle.desktop.tmp"
trap 'rm -f "${SERVER_TMP}" "${DAEMON_TMP}" "${DESKTOP_TMP}"' EXIT

cat > "${SERVER_TMP}" <<EOF
[Unit]
Description=Deckvox Local Native ASR Server (Cohere Transcribe 2.0 Nano, CPU)
After=network.target pipewire.service plasma-workspace.target
BindsTo=plasma-workspace.target

[Service]
Type=simple
WorkingDirectory=${PROJECT_DIR_UNQUOTED}
Environment="VOICE_HOST=${BIND_HOST}"
Environment="VOICE_PORT=${VOICE_PORT}"
Environment=MALLOC_ARENA_MAX=2
${OPTIONAL_SERVER_ENV}ExecStart=${SERVER_BIN_QUOTED}
Restart=on-failure
RestartSec=3

[Install]
WantedBy=plasma-workspace.target
EOF

cat > "${DAEMON_TMP}" <<EOF
[Unit]
Description=Deckvox Continuous Voice Dictation & Commands (Hardware Trigger + Silero VAD)
After=deckvox-server.service graphical-session.target pipewire.service plasma-workspace.target
BindsTo=plasma-workspace.target
Wants=deckvox-server.service

[Service]
Type=simple
WorkingDirectory=${PROJECT_DIR_UNQUOTED}
Environment=VOICE_SERVER_URL=${SERVER_URL_ENV}
Environment=MALLOC_ARENA_MAX=2
${OPTIONAL_ENV}ExecStart=${DAEMON_BIN_QUOTED}
Restart=on-failure
RestartSec=3

[Install]
WantedBy=plasma-workspace.target
EOF

cat > "${DESKTOP_TMP}" <<EOF
[Desktop Entry]
Name=Toggle Deckvox
GenericName=Voice Dictation & Commands Trigger
Comment=Toggle Deckvox continuous dictation ON/OFF
Exec=${TOGGLE_SCRIPT_QUOTED}
Icon=audio-input-microphone
Terminal=false
Type=Application
Categories=Utility;Audio;
Keywords=dictation;voice;mic;asr;speech;command;deckvox;
EOF

for dest in "${SERVICE_DIR}/deckvox-server.service" "${SERVICE_DIR}/deckvox-daemon.service" "${APP_DIR}/deckvox-toggle.desktop"; do
  if [[ -d "${dest}" ]]; then
    echo "ERROR: destination exists as a directory, refusing to install over it: ${dest}" >&2
    exit 1
  fi
done

if [[ -n "${VOICE_API_TOKEN:-}" ]]; then
  chmod 600 "${SERVER_TMP}" "${DAEMON_TMP}"
  echo "NOTE: VOICE_API_TOKEN is embedded in the generated unit files (mode 0600)." >&2
  echo "      Keeping api_token in ~/.config/deckvox/config.toml (mode 0600) is preferred." >&2
fi

mv -f "${SERVER_TMP}" "${SERVICE_DIR}/deckvox-server.service"
mv -f "${DAEMON_TMP}" "${SERVICE_DIR}/deckvox-daemon.service"
mv -f "${DESKTOP_TMP}" "${APP_DIR}/deckvox-toggle.desktop"
trap - EXIT

# Clean up pre-Game-Mode default.target.wants symlinks (units are bound to plasma-workspace.target).
removed_stale=0
for stale in \
  "${SERVICE_DIR}/default.target.wants/deckvox-server.service" \
  "${SERVICE_DIR}/default.target.wants/deckvox-daemon.service"; do
  if [[ -L "${stale}" ]]; then
    rm -f "${stale}"
    echo "Removed stale symlink: ${stale}"
    removed_stale=1
  fi
done
if [[ "${removed_stale}" == "1" ]]; then
  echo "NOTE: Stale default.target.wants symlink(s) were removed. Run:"
  echo "  systemctl --user daemon-reload"
  echo "  systemctl --user enable --now deckvox-server.service deckvox-daemon.service"
  echo "to enable the units under plasma-workspace.target."
fi

echo "Installed user systemd units and desktop toggle launcher:"
echo "  ${SERVICE_DIR}/deckvox-server.service"
echo "  ${SERVICE_DIR}/deckvox-daemon.service"
echo "  ${APP_DIR}/deckvox-toggle.desktop"

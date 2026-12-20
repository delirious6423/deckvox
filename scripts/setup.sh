#!/usr/bin/env bash
set -euo pipefail

# Deckvox native C++ setup: fetch the pinned transcribe.cpp CPU runtime,
# GGUF model assets, and optional sherpa-onnx/CAM++ speaker-verification
# assets, verify every download against pinned SHA-256 + byte size, and
# install them in the native layout:
#   <root>/bin/deckvox*
#   <root>/lib/libtranscribe.so
#   <root>/lib/libsherpa-onnx-c-api.so + libonnxruntime.so (speaker verification)
#   <root>/models/cohere-transcribe-2.0-nano-Q6_K.gguf
#   <root>/models/silero-vad-v6.2-F32.gguf
#   <root>/models/3dspeaker_speech_campplus_sv_zh_en_16k-common_advanced.onnx
#
# Set VOICE_ASR_MODEL to Q6_K (default), Q8_0, or Q4_K_M to choose the ASR
# quantization. VOICE_MODELS_DIR overrides the models directory. Set
# SETUP_SPEAKER=0 to skip the optional personalized-voice-profile assets.

PROJECT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BIN_DIR="${PROJECT_DIR}/bin"
LIB_DIR="${PROJECT_DIR}/lib"
MODELS_DIR="${VOICE_MODELS_DIR:-${PROJECT_DIR}/models}"

RUNTIME_ASSET="transcribe-native-0.6.0-linux-x86_64-cpu-vulkan.tar.gz"
RUNTIME_URL="https://github.com/handy-computer/transcribe.cpp/releases/download/v0.6.0/${RUNTIME_ASSET}"
RUNTIME_SHA256="6c5825c73f98f7413c66450fabb31e9c3213434f9491356aa78e09ea8964da6d"
RUNTIME_SIZE="22614272"

VAD_NAME="silero-vad-v6.2-F32.gguf"
VAD_URL="https://huggingface.co/handy-computer/silero-vad-v6.2-gguf/resolve/main/${VAD_NAME}"
VAD_SHA256="0d871a800c420fdd5d1b17a3aea4296d1c39608f0ff4a9295eb76457eb1c88e6"
VAD_SIZE="1241056"

SPEAKER_MODEL_NAME="3dspeaker_speech_campplus_sv_zh_en_16k-common_advanced.onnx"
SPEAKER_MODEL_URL="https://github.com/k2-fsa/sherpa-onnx/releases/download/speaker-recongition-models/${SPEAKER_MODEL_NAME}"
SPEAKER_MODEL_SHA256="53cab20ba8f2eb2f6e2d89ecc18e88ef3222169b61b4419cbc13666744a4574b"
SPEAKER_MODEL_SIZE="28281165"
SHERPA_ASSET="sherpa-onnx-v2.0.4-linux-x64-shared-lib.tar.bz2"
SHERPA_URL="https://github.com/k2-fsa/sherpa-onnx/releases/download/v2.0.4/${SHERPA_ASSET}"
SHERPA_SHA256="aa6c181dc00285bb56ad0c9d7dcce77e536d44e265f96cb87da29cc8761ab242"
SHERPA_SIZE="10803890"
WITH_SPEAKER="${SETUP_SPEAKER:-1}"

case "$(printf '%s' "${VOICE_ASR_MODEL:-Q6_K}" | tr '[:upper:]' '[:lower:]')" in
  q6_k|q6|default|cohere-transcribe-2.0-nano-q6_k.gguf)
    ASR_NAME="cohere-transcribe-2.0-nano-Q6_K.gguf"
    ASR_URL="https://huggingface.co/handy-computer/cohere-transcribe-2.0-nano-gguf/resolve/main/${ASR_NAME}"
    ASR_SHA256="367ab6e7dabc0e9c439281fa65565fc47a81080bb8c7cbaafd754d6e8fd2ffaf"
    ASR_SIZE="420820000"
    ;;
  q8_0|q8|cohere-transcribe-2.0-nano-q8_0.gguf)
    ASR_NAME="cohere-transcribe-2.0-nano-Q8_0.gguf"
    ASR_URL="https://huggingface.co/handy-computer/cohere-transcribe-2.0-nano-gguf/resolve/main/${ASR_NAME}"
    ASR_SHA256="2afb16bce03e75f2c25aefc3dbc0eaba8734a98a6ddb3bba50147d6b6fcbcd89"
    ASR_SIZE="527797280"
    ;;
  q4_k_m|q4|cohere-transcribe-2.0-nano-q4_k_m.gguf)
    ASR_NAME="cohere-transcribe-2.0-nano-Q4_K_M.gguf"
    ASR_URL="https://huggingface.co/handy-computer/cohere-transcribe-2.0-nano-gguf/resolve/main/${ASR_NAME}"
    ASR_SHA256="96685bb54510d43e6cd7c729d02931a232466721cc4de3cec5d5d4f3438bcf81"
    ASR_SIZE="334728224"
    ;;
  *)
    echo "ERROR: unsupported VOICE_ASR_MODEL='${VOICE_ASR_MODEL:-}'; choose Q6_K (default), Q8_0, or Q4_K_M" >&2
    exit 1
    ;;
esac

STAGING_DIR=""
TEMP_FILES=()
cleanup() {
  local f
  for f in "${TEMP_FILES[@]+"${TEMP_FILES[@]}"}"; do
    rm -f "${f}"
  done
  if [[ -n "${STAGING_DIR}" && -d "${STAGING_DIR}" ]]; then
    rm -rf "${STAGING_DIR}"
  fi
}
trap cleanup EXIT

verify_asset() {
  local label="$1"
  local file="$2"
  local expected_sha="$3"
  local expected_size="${4:-}"
  if [[ ! -f "${file}" ]]; then
    echo "ERROR: missing ${label}: ${file}" >&2
    return 1
  fi
  if [[ -n "${expected_size}" ]]; then
    local actual_size
    actual_size="$(stat -c %s "${file}")"
    if [[ "${actual_size}" != "${expected_size}" ]]; then
      echo "ERROR: size mismatch for ${label}" >&2
      echo "  expected: ${expected_size}" >&2
      echo "  actual  : ${actual_size}" >&2
      return 1
    fi
  fi
  local actual_sha
  actual_sha="$(sha256sum "${file}" | awk '{print $1}')"
  if [[ "${actual_sha}" != "${expected_sha}" ]]; then
    echo "ERROR: SHA-256 mismatch for ${label}" >&2
    echo "  expected: ${expected_sha}" >&2
    echo "  actual  : ${actual_sha}" >&2
    return 1
  fi
  echo "==> SHA-256 verified: ${label}"
  return 0
}

download_pinned() {
  local label="$1"
  local url="$2"
  local sha="$3"
  local size="$4"
  local dest="$5"
  local part="${dest}.part"

  mkdir -p "$(dirname "${dest}")"

  if [[ -f "${dest}" ]] && verify_asset "${label}" "${dest}" "${sha}" "${size}" >/dev/null 2>&1; then
    echo "==> Already present and verified: ${dest}"
    return 0
  fi
  if [[ -f "${dest}" ]]; then
    echo "==> Existing ${dest} failed verification; fetching a fresh verified copy"
  fi

  if [[ -f "${part}" ]]; then
    local part_size
    part_size="$(stat -c %s "${part}")"
    if [[ "${part_size}" == "${size}" ]]; then
      if verify_asset "${label}" "${part}" "${sha}" "${size}"; then
        mv -f "${part}" "${dest}"
        echo "==> Installed ${label} -> ${dest}"
        return 0
      fi
      rm -f "${part}"
      echo "ERROR: removed corrupt partial download for ${label}; rerun setup" >&2
      return 1
    elif (( part_size > size )); then
      rm -f "${part}"
    fi
  fi

  echo "==> Downloading ${label}..."
  local -a base_curl_args=(-fSL --retry 3 --retry-delay 2 -o "${part}" "${url}")
  if [[ -s "${part}" ]]; then
    if ! curl -C - "${base_curl_args[@]}"; then
      echo "==> Resumed download failed for ${label}; retrying cleanly from scratch..."
      rm -f "${part}"
      if ! curl "${base_curl_args[@]}"; then
        echo "ERROR: failed to download ${label}: ${url}" >&2
        return 1
      fi
    fi
  else
    if ! curl "${base_curl_args[@]}"; then
      echo "ERROR: failed to download ${label}: ${url}" >&2
      return 1
    fi
  fi

  if ! verify_asset "${label}" "${part}" "${sha}" "${size}"; then
    rm -f "${part}"
    echo "  Removed corrupt download; rerun setup.sh to fetch a fresh copy." >&2
    return 1
  fi
  mv -f "${part}" "${dest}"
  echo "==> Installed ${label} -> ${dest}"
}

install_runtime() {
  if [[ -d "${LIB_DIR}/libtranscribe.so" ]]; then
    echo "ERROR: ${LIB_DIR}/libtranscribe.so is a directory; refusing to overwrite it" >&2
    return 1
  fi
  local stamp="${LIB_DIR}/.transcribe-runtime.sha256"
  local expected_stamp="${RUNTIME_SHA256}  ${RUNTIME_ASSET}"
  if [[ -s "${LIB_DIR}/libtranscribe.so" && -f "${stamp}" ]] && [[ "$(cat "${stamp}")" == "${expected_stamp}" ]]; then
    echo "==> Runtime already present and verified: ${LIB_DIR}/libtranscribe.so"
    return 0
  fi

  STAGING_DIR="$(mktemp -d "${PROJECT_DIR}/.setup-runtime-XXXXXX")"
  local archive="${STAGING_DIR}/${RUNTIME_ASSET}"
  download_pinned "transcribe.cpp runtime ${RUNTIME_ASSET}" "${RUNTIME_URL}" \
    "${RUNTIME_SHA256}" "${RUNTIME_SIZE}" "${archive}"

  mkdir -p "${STAGING_DIR}/extract"
  if ! tar -xzf "${archive}" -C "${STAGING_DIR}/extract"; then
    echo "ERROR: failed to extract ${RUNTIME_ASSET}" >&2
    return 1
  fi

  local src=""
  src="$(find "${STAGING_DIR}/extract" -type f -name 'libtranscribe.so' -print -quit 2>/dev/null || true)"
  if [[ -z "${src}" ]]; then
    src="$(find "${STAGING_DIR}/extract" -type f -name 'libtranscribe.so.*' -print -quit 2>/dev/null || true)"
  fi
  if [[ -z "${src}" ]]; then
    echo "ERROR: ${RUNTIME_ASSET} did not contain libtranscribe.so" >&2
    return 1
  fi

  local src_dir
  src_dir="$(dirname "${src}")"
  mkdir -p "${LIB_DIR}"
  local entry base tmp
  while IFS= read -r -d '' entry; do
    base="$(basename "${entry}")"
    if [[ ! "${base}" =~ \.so(\.[0-9]+)*$ ]]; then
      continue
    fi
    if [[ -d "${LIB_DIR}/${base}" ]]; then
      echo "ERROR: ${LIB_DIR}/${base} is a directory; refusing to overwrite it" >&2
      return 1
    fi
    tmp="${LIB_DIR}/.${base}.part.$$"
    TEMP_FILES+=("${tmp}")
    rm -f "${tmp}"
    cp -a "${entry}" "${tmp}"
    mv -f "${tmp}" "${LIB_DIR}/${base}"
  done < <(find "${src_dir}" -mindepth 1 -maxdepth 1 \( -type f -o -type l \) -print0)

  if [[ ! -e "${LIB_DIR}/libtranscribe.so" ]]; then
    local versioned
    versioned="$(find "${LIB_DIR}" -maxdepth 1 -type f -name 'libtranscribe.so.*' -printf '%f\n' | sort -V | tail -n 1)"
    if [[ -n "${versioned}" ]]; then
      ln -sfn "${versioned}" "${LIB_DIR}/libtranscribe.so"
    fi
  fi
  if [[ ! -s "${LIB_DIR}/libtranscribe.so" ]]; then
    echo "ERROR: failed to install libtranscribe.so into ${LIB_DIR}" >&2
    return 1
  fi
  local stamp_tmp="${stamp}.part.$$"
  TEMP_FILES+=("${stamp_tmp}")
  rm -f "${stamp_tmp}"
  printf '%s\n' "${expected_stamp}" > "${stamp_tmp}"
  mv -f "${stamp_tmp}" "${stamp}"
  echo "==> Installed transcribe.cpp runtime: ${LIB_DIR}/libtranscribe.so"

  rm -rf "${STAGING_DIR}"
  STAGING_DIR=""
}

install_speaker_runtime() {
  local name
  for name in libsherpa-onnx-c-api.so libonnxruntime.so; do
    if [[ -d "${LIB_DIR}/${name}" ]]; then
      echo "ERROR: ${LIB_DIR}/${name} is a directory; refusing to overwrite it" >&2
      return 1
    fi
  done
  local stamp="${LIB_DIR}/.sherpa-onnx-runtime.sha256"
  local expected_stamp="${SHERPA_SHA256}  ${SHERPA_ASSET}"
  if [[ -s "${LIB_DIR}/libsherpa-onnx-c-api.so" && -s "${LIB_DIR}/libonnxruntime.so" && -f "${stamp}" ]] \
     && [[ "$(cat "${stamp}")" == "${expected_stamp}" ]]; then
    echo "==> Speaker verification runtime already present and verified: ${LIB_DIR}/libsherpa-onnx-c-api.so"
    return 0
  fi

  STAGING_DIR="$(mktemp -d "${PROJECT_DIR}/.setup-speaker-XXXXXX")"
  local archive="${STAGING_DIR}/${SHERPA_ASSET}"
  download_pinned "sherpa-onnx speaker runtime ${SHERPA_ASSET}" "${SHERPA_URL}" \
    "${SHERPA_SHA256}" "${SHERPA_SIZE}" "${archive}"

  mkdir -p "${STAGING_DIR}/extract"
  if ! tar -xjf "${archive}" -C "${STAGING_DIR}/extract"; then
    echo "ERROR: failed to extract ${SHERPA_ASSET}" >&2
    return 1
  fi

  local src src_dir entry base tmp
  for name in libsherpa-onnx-c-api.so libonnxruntime.so; do
    src="$(find "${STAGING_DIR}/extract" \( -type f -o -type l \) -name "${name}" -print -quit 2>/dev/null || true)"
    if [[ -z "${src}" ]]; then
      echo "ERROR: ${SHERPA_ASSET} did not contain ${name}" >&2
      return 1
    fi
    src_dir="$(dirname "${src}")"
    mkdir -p "${LIB_DIR}"
    while IFS= read -r -d '' entry; do
      base="$(basename "${entry}")"
      if [[ -d "${LIB_DIR}/${base}" ]]; then
        echo "ERROR: ${LIB_DIR}/${base} is a directory; refusing to overwrite it" >&2
        return 1
      fi
      tmp="${LIB_DIR}/.${base}.part.$$"
      TEMP_FILES+=("${tmp}")
      rm -f "${tmp}"
      cp -a "${entry}" "${tmp}"
      mv -f "${tmp}" "${LIB_DIR}/${base}"
    done < <(find "${src_dir}" -mindepth 1 -maxdepth 1 \( -type f -o -type l \) \( -name "${name}" -o -name "${name}.*" \) -print0)
  done
  local stamp_tmp="${stamp}.part.$$"
  TEMP_FILES+=("${stamp_tmp}")
  rm -f "${stamp_tmp}"
  printf '%s\n' "${expected_stamp}" > "${stamp_tmp}"
  mv -f "${stamp_tmp}" "${stamp}"
  echo "==> Installed speaker verification runtime: ${LIB_DIR}/libsherpa-onnx-c-api.so"

  rm -rf "${STAGING_DIR}"
  STAGING_DIR=""
}

install_built_binaries() {
  local found=0
  local bin
  for bin in deckvox deckvox-server deckvox-daemon deckvox-hud; do
    local src="${PROJECT_DIR}/build/${bin}"
    local dest="${BIN_DIR}/${bin}"
    if [[ -f "${src}" && -x "${src}" ]]; then
      found=1
      if [[ ! -x "${dest}" || "${src}" -nt "${dest}" ]]; then
        mkdir -p "${BIN_DIR}"
        local tmp="${BIN_DIR}/.${bin}.part.$$"
        TEMP_FILES+=("${tmp}")
        rm -f "${tmp}"
        cp -p "${src}" "${tmp}"
        chmod 755 "${tmp}"
        mv -f "${tmp}" "${dest}"
        echo "==> Installed binary: ${dest}"
      fi
    fi
  done
  if [[ -f "${BIN_DIR}/deckvox-server" && -x "${BIN_DIR}/deckvox-server" \
     && -f "${BIN_DIR}/deckvox-daemon" && -x "${BIN_DIR}/deckvox-daemon" ]]; then
    if [[ "${found}" == "0" ]]; then
      echo "==> Using existing native binaries in ${BIN_DIR}"
    fi
  else
    echo "NOTE: No complete native binary set found in ${PROJECT_DIR}/build or ${BIN_DIR}."
    echo "      Build with CMake (cmake -S . -B build && cmake --build build) and"
    echo "      run 'cmake --install build --prefix \"${PROJECT_DIR}\"', or download a"
    echo "      prebuilt Linux x86_64 release archive."
  fi
}

echo "==> Setting up Deckvox in ${PROJECT_DIR}"
echo "==> ASR model: ${ASR_NAME}"
mkdir -p "${MODELS_DIR}"

if [[ -d "${MODELS_DIR}/${VAD_NAME}" ]]; then
  echo "ERROR: ${MODELS_DIR}/${VAD_NAME} is a directory; refusing to overwrite it" >&2
  exit 1
fi
if [[ -d "${MODELS_DIR}/${ASR_NAME}" ]]; then
  echo "ERROR: ${MODELS_DIR}/${ASR_NAME} is a directory; refusing to overwrite it" >&2
  exit 1
fi
if [[ "${WITH_SPEAKER}" == "1" && -d "${MODELS_DIR}/${SPEAKER_MODEL_NAME}" ]]; then
  echo "ERROR: ${MODELS_DIR}/${SPEAKER_MODEL_NAME} is a directory; refusing to overwrite it" >&2
  exit 1
fi

install_runtime
download_pinned "Silero VAD ${VAD_NAME}" "${VAD_URL}" "${VAD_SHA256}" "${VAD_SIZE}" \
  "${MODELS_DIR}/${VAD_NAME}"
download_pinned "ASR model ${ASR_NAME}" "${ASR_URL}" "${ASR_SHA256}" "${ASR_SIZE}" \
  "${MODELS_DIR}/${ASR_NAME}"
if [[ "${WITH_SPEAKER}" == "1" ]]; then
  install_speaker_runtime
  download_pinned "Speaker embedding model ${SPEAKER_MODEL_NAME}" "${SPEAKER_MODEL_URL}" \
    "${SPEAKER_MODEL_SHA256}" "${SPEAKER_MODEL_SIZE}" "${MODELS_DIR}/${SPEAKER_MODEL_NAME}"
else
  echo "==> Skipping speaker verification assets (SETUP_SPEAKER=${WITH_SPEAKER})"
fi
install_built_binaries

echo ""
echo "Setup complete."
echo "  Runtime : ${LIB_DIR}/libtranscribe.so"
echo "  Models  : ${MODELS_DIR}/${ASR_NAME}"
echo "            ${MODELS_DIR}/${VAD_NAME}"
if [[ "${WITH_SPEAKER}" == "1" ]]; then
  echo "            ${MODELS_DIR}/${SPEAKER_MODEL_NAME}"
  echo "  Speaker : ${LIB_DIR}/libsherpa-onnx-c-api.so"
fi
echo ""
echo "Next steps:"
echo "  bash \"${PROJECT_DIR}/scripts/install-user-service.sh\""
echo "  systemctl --user daemon-reload"
echo "  systemctl --user enable --now deckvox-server.service deckvox-daemon.service"
if [[ "${WITH_SPEAKER}" == "1" ]]; then
  echo ""
  echo "Optional personalized voice profile (after services are running):"
  echo "  \"${BIN_DIR}/deckvox\" voice enroll --record 10"
  echo "  systemctl --user restart deckvox-daemon.service"
fi

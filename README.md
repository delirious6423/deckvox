# Deckvox — Native Offline Voice Dictation & Commands for Steam Deck & Linux Wayland

**Deckvox** (`v0.4.0`) is a fully offline, local-first **OpenAI-compatible ASR server** and **hardware-triggered continuous voice dictation & command daemon**, written in native **C++17**. It has no Python, virtualenv, QML, or `/usr` sniffing requirements.

The ASR and VAD engines use **[transcribe.cpp](https://github.com/handy-computer/transcribe.cpp)** + **ggml** through a dynamically loaded `libtranscribe.so`, with **Cohere Transcribe 2.0 Nano GGUF Q6_K** as the default speech model and **Silero VAD v6.2 F32 GGUF** for voice activity detection. Optional personalized speaker verification uses a lazily loaded **CAM++ speaker embedding** model via **sherpa-onnx** + ONNX Runtime. Audio capture/decoding uses PipeWire (`pw-record`) and `ffmpeg`; the HUD uses native Wayland LayerShell with dynamically loaded Cairo/Pango; Chinese script conversion uses bundled OpenCC dictionaries.

## Highlights
- **Native C++ runtime (`v0.4.0`):** `deckvox` CLI, `deckvox-server` HTTP server, `deckvox-daemon` dictation daemon, and `deckvox-hud` native Wayland overlay. No Python/QML runtime or virtualenv.
- **Low-RAM native footprint:** lazy ASR loading + idle auto-unload, idle mic close, and idle HUD close. Target active RAM is **~500–700 MB** (Q6_K weights are ~400–420 MB, memory-mapped), idle RAM **~20–40 MB**.
- **Pinned, verified downloads:** `scripts/setup.sh` fetches the pinned `transcribe.cpp` v0.6.0 runtime, Cohere Transcribe 2.0 Nano GGUF, Silero VAD GGUF, and optional sherpa-onnx/CAM++ speaker-verification assets with pinned byte sizes and SHA-256 checks, staged downloads, and atomic installs. Partial/corrupt downloads never replace good files.
- **Default model Cohere Transcribe 2.0 Nano Q6_K:** select `Q8_0` or `Q4_K_M` with `VOICE_ASR_MODEL` during setup and `[server] asr_model` / `VOICE_ASR_MODEL` at runtime.
- **Native Wayland HUD only:** fixed `960×224` ARGB LayerShell overlay with Cairo/Pango text, live 4-bar RMS meter, muted-mic warning, and thumb-friendly `↻ Paste` / `✕ Clear` pills. If Wayland is unavailable it logs a warning and uses desktop notifications instead; there is no QML fallback.
- **Personalized voice profile (optional speaker gate):** enroll your voice once (from microphone or WAV) and the daemon compares each speech segment's CAM++ speaker embedding against your profile before ASR, dropping background voices/noise that don't match. The speaker model/runtime is lazily loaded only when a profile exists.
- **Native Chinese conversion (Taiwan Traditional):** bundled OpenCC dictionaries convert ASR output from Simplified to Traditional Chinese with Taiwan phrases (e.g. `chinese_variant = "s2twp"`; default `"none"`), plus `s2t`, `s2tw`, `s2hk`, and `t2s`, with no Python/OpenCC runtime.
- **Steam Deck hardware controls:** `L4` default trigger (`hybrid` tap-to-latch / hold-to-talk modes), `R4` context-sensitive cancel/clear, optional preload button, HID trackpad haptics (`0x8F`), and hardware button diagnostics.
- **Dictation features:** Silero VAD segmentation, adaptive segment coalescing/stitching, window-aware terminal paste (`Ctrl+Shift+V` in terminals vs `Ctrl+V` elsewhere via `kdotool`/KDE D-Bus/X11 `libX11`), binary-safe clipboard snapshot/restore (`image/png` etc. up to 8 MB), 10-item runtime history, bilingual English/Chinese voice commands and spoken punctuation, and deterministic `[vocabulary]` aliases.
- **Hardened local server:** OpenAI-compatible API, OpenAI error envelope, Host/Origin guards, optional Bearer token (`VOICE_API_TOKEN`, required for non-loopback binds), compressed-upload and decoded-duration caps, `ffmpeg` timeout, and serialized `transcribe.cpp` inference.
- **Native single-instance daemon IPC:** runtime files under `$XDG_RUNTIME_DIR/deckvox` with `SIGUSR1` toggle, `SIGUSR2` stop, `SIGURG` CLI actions, and per-invocation atomic `cli_command.*` files.

## Binaries & Layout

Release archives and a source install use this layout:

```text
<root>/
  bin/deckvox
  bin/deckvox-server
  bin/deckvox-daemon
  bin/deckvox-hud
  lib/libtranscribe.so          # transcribe.cpp + ggml runtime
  lib/libsherpa-onnx-c-api.so   # optional speaker-verification runtime
  lib/libonnxruntime.so         # ONNX Runtime backend for sherpa-onnx
  models/cohere-transcribe-2.0-nano-Q6_K.gguf
  models/silero-vad-v6.2-F32.gguf
  models/3dspeaker_speech_campplus_sv_zh_en_16k-common_advanced.onnx
  scripts/setup.sh
  scripts/install-user-service.sh
  scripts/dictate-toggle.sh
  scripts/uninstall.sh
```

`deckvox-server`/`deckvox-daemon`/`deckvox` look for `libtranscribe.so` in sibling `lib/`, their own directory, vendor paths, and `TRANSCRIBE_LIB`; models resolve from sibling `models/` or `VOICE_MODELS_DIR`. Speaker verification uses `libsherpa-onnx-c-api.so` from sibling `lib/`/vendor paths or `SPEAKER_LIB`, and `speaker_model` under the resolved models directory (override with `DICTATION_SPEAKER_MODEL`).

## Measured / Target Footprint
| Mode | ASR Server RAM | Daemon + VAD RAM | HUD Overlay | Mic (`pw-record`) | GPU Usage |
| :--- | ---: | ---: | ---: | ---: | ---: |
| **Idle (default)** | ~15–30 MB (model unloaded) | ~20–40 MB | 0 MB (auto-closed) | 0 MB (auto-closed) | **0%** |
| **Active dictation** | ~500–700 MB total (Q6_K ~400–420 MB weights) | ~20–60 MB | ~20–40 MB when visible | ~9 MB | **0%** |

An enrolled voice profile adds the lazily loaded CAM++ model and ONNX Runtime only when the daemon first evaluates a speech segment; without a profile, no speaker runtime or model is loaded.

## Requirements
- Linux x86_64 (Steam Deck Desktop Mode / SteamOS) with Wayland for the HUD.
- Runtime tools already present on SteamOS Desktop Mode: PipeWire (`pw-record`, `pw-play`), `ffmpeg`, a clipboard helper (`wl-copy`/`wl-paste`, KDE `dbus-send`/`qdbus`/`qdbus6`, or `xclip`/`xsel`), and optionally `kdotool`/`qdbus6`/`journalctl` for terminal-focused paste detection.
- Access to `/dev/uinput` for auto-paste and `/dev/hidraw*` for Steam Deck hardware buttons/haptics (already granted to `deck` on SteamOS).
- To build from source: a C++17 compiler (GCC or Clang), CMake ≥ 3.16, and `pthread`/`dl`. System Wayland/Cairo/Pango headers are **not** required to build; the HUD loads them dynamically at runtime.
- Downloaded at setup time (not installed system-wide): transcribe.cpp runtime (~22 MB archive), Q6_K ASR model (~421 MB), Silero VAD (~1.2 MB), speaker-verification runtime (~10 MB archive), and CAM++ speaker embedding model (~28 MB). Use `SETUP_SPEAKER=0 bash scripts/setup.sh` to skip the optional speaker-verification assets.

## Quick Start

### From a prebuilt release archive
```bash
tar -xzf deckvox-v0.4.0-linux-x86_64-cpu.tar.gz
cd deckvox-v0.4.0-linux-x86_64-cpu

# 1. Fetch/verify the GGUF models and speaker assets (runtime libs may already be included)
bash scripts/setup.sh

# 2. Install Desktop Mode user services
bash scripts/install-user-service.sh
systemctl --user daemon-reload
systemctl --user enable --now deckvox-server.service deckvox-daemon.service

# 3. Verify health / configuration
./bin/deckvox health
```

### Build from source
```bash
git clone https://github.com/delirious6423/deckvox.git
cd deckvox

cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DDECKVOX_BUILD_TESTS=ON
cmake --build build --parallel
ctest --test-dir build --output-on-failure

# Install native binaries into ./bin
cmake --install build --prefix "$PWD"

# Download pinned runtime + GGUF models + speaker profile assets into ./lib and ./models
bash scripts/setup.sh   # SETUP_SPEAKER=0 skips optional speaker assets

# Install and start user services
bash scripts/install-user-service.sh
systemctl --user daemon-reload
systemctl --user enable --now deckvox-server.service deckvox-daemon.service
```

A lightweight `Makefile` is also provided for local toolchains (for example `make CXX="/path/to/zig c++ -target x86_64-linux-gnu"`). CI uses CMake with GCC/Clang plus an ASan+UBSan job (`-DDECKVOX_SANITIZE=ON`).

> **ASR model choice:** `Q6_K` is the default. To download/use another quantization:
> ```bash
> VOICE_ASR_MODEL=Q8_0 bash scripts/setup.sh      # or Q4_K_M
> ```
> Then set `asr_model = "cohere-transcribe-2.0-nano-Q8_0.gguf"` in `~/.config/deckvox/config.toml` (or export `VOICE_ASR_MODEL=Q8_0` for the server). Sizes/SHA-256 are pinned in `scripts/setup.sh` and `src/engine.cpp`.

> **Note on Steam Deck Desktop Layout:** `L4` is chosen as the default trigger because Valve's stock Desktop Layout maps `L4` to `Left Shift` (single taps have no desktop side effects). `R4` (`cancel_button`) is only intercepted while Deckvox is actively recording or showing its 4-second post-paste toast, preserving stock `R4` (`Page Up`) scrolling when idle.

> **Desktop Mode only:** Deckvox runs only in Desktop Mode; the generated user units are bound to `plasma-workspace.target`, so they stop in Game Mode and restart in Desktop Mode. Existing users upgrading must re-run `scripts/install-user-service.sh` so stale `default.target.wants` symlinks are removed.

## Configuration

Configure via **`~/.config/deckvox/config.toml`** (override path with `DECKVOX_CONFIG`) or environment variables. Precedence is: non-empty environment variable > present-but-empty environment variable (resets that key to its built-in default, ignoring TOML) > non-empty TOML value > default. Empty TOML placeholders fall back to defaults. Numeric parsers reject booleans and non-finite values.

> **Installer-time keys:** under generated systemd units, `host`/`port` (server) and `server_url` (daemon) are baked into the unit from `VOICE_HOST`/`VOICE_PORT`/`VOICE_SERVER_URL` at install time. To change them, re-export the env vars and re-run the installer (then `daemon-reload` + restart), or edit the generated unit.

```toml
[server]
host = "127.0.0.1"            # bind address (non-loopback requires api_token)
port = 8765                   # server port (systemd: installer-time)
api_token = ""                # optional shared Bearer token; REQUIRED when host is non-loopback
models_dir = ""               # models root ("" = <root>/models)
asr_model = "cohere-transcribe-2.0-nano-Q6_K.gguf" # Q6_K default; Q8_0 / Q4_K_M also supported
enable_asr = true             # false = serve /health only (503 on transcription)
max_upload_mb = 25            # compressed upload cap (MB)
max_audio_seconds = 1800      # decoded-audio duration cap (seconds)
ffmpeg_timeout = 30           # ffmpeg decode timeout (seconds)
lazy_load = true              # true = defer ASR model load until first trigger
idle_unload_seconds = 90      # auto-unload ASR after N idle seconds (0 = keep resident)
game_auto_unload = true       # auto-unload ASR after a Steam/Proton/Wine game launches
game_unload_grace_seconds = 5 # idle grace seconds before game auto-unload triggers
num_threads = 4               # CPU threads for transcribe.cpp (4 is a good Steam Deck default)
hotwords = ""                 # optional comma-separated biasing words
language = ""                 # optional default language hint ("" = auto)

[dictation]
button = "L4"                 # L4, L5, R4, R5, L1, R1, DPAD_UP/DOWN/LEFT/RIGHT, or "NONE"
cancel_button = "R4"          # context-sensitive pre-paste abort & post-paste Clear button ("NONE" disables)
preload_button = "NONE"       # optional dedicated button to hot-load ASR without starting mic
mode = "hybrid"               # "hybrid" (<250ms tap latches, >=250ms hold PTT), "toggle", or "hold"
hybrid_hold_seconds = 0.25    # hold threshold promoting hybrid press to push-to-talk
haptics = true                # tactile Steam Deck trackpad feedback via HID 0x8F
live_preview = false          # reserved; native build currently uses final ASR segments only
hud = true                    # native Wayland LayerShell HUD (falls back to notifications if unavailable)
hud_position = "top"          # "top" (32px, clear of KDE panel & Steam OSK) or "bottom" (56px)
hud_idle_close_seconds = 60   # close HUD overlay after N idle seconds (0 = keep resident)
hud_commit_hold_seconds = 4.0 # seconds to keep the HUD + Paste/Clear pills visible after stopping
warm_mic = true               # keep PipeWire mic warm between back-to-back phrases
idle_mic_close_seconds = 45   # close idle PipeWire mic after N seconds (45s restores BT A2DP)
auto_stop_silence_seconds = 60 # auto-pause latched/toggle mode after N seconds of silence
dead_mic_warn_seconds = 2.0   # warn on HUD if mic delivers exact 0 dB digital silence for N seconds
min_silence = 0.70            # pause duration (seconds) before VAD cuts a speech segment
min_speech = 0.15             # minimum speech duration (seconds) to trigger VAD
vad_threshold = 0.45          # Silero VAD sensitivity (0.0 - 1.0)
min_segment_sec = 0.10        # discard VAD segments shorter than N seconds
preroll_frames = 15           # warm mic pre-roll frames (15 * 32 ms = 480 ms)
segment_pad_ms = 160          # leading & trailing silence padding (ms) added before ASR
language = ""                 # optional per-request language hint ("" = auto)
stitch_segments = true        # merge consecutive short-gap audio segments before ASR
stitch_merge_wait_seconds = 0.35 # wait after prose VAD cut to coalesce quick continuations
stitch_short_command_max_seconds = 1.40 # fast-path clips shorter than N seconds (snappy commands)
stitch_short_merge_wait_seconds = 0.10  # reduced coalesce wait (seconds) for short command clips
stitch_max_gap_seconds = 1.20 # max audio gap (seconds) eligible for segment merging
stitch_max_duration_seconds = 12.0 # max merged audio length (seconds)
stitch_punctuation = true     # pause-based mid-sentence period stitching
stitch_sentence_pause_seconds = 1.50 # pause threshold separating sentences
stitch_lowercase_continuation = true # lowercase Latin continuation after stripped mid-sentence period
history_size = 10             # runtime ring buffer size for `deckvox paste-last` / `history`
restore_clipboard = true      # restore prior text/binary clipboard after pasting
paste_shortcut = "auto"       # "auto" (Ctrl+Shift+V in terminals, Ctrl+V elsewhere), "ctrl_v", or "ctrl_shift_v"
chinese_variant = "none"      # default "none"; recommended Taiwan profile: "s2twp" (also "s2t", "s2tw", "s2hk", "t2s")
speaker_model = "3dspeaker_speech_campplus_sv_zh_en_16k-common_advanced.onnx" # CAM++ speaker embedding model (under models_dir)
voice_profile = ""            # "" = auto ~/.config/deckvox/voice_profile.json if present; "none" disables; or explicit path
voice_profile_threshold = 0.35 # cosine similarity threshold for the voice-profile gate (0.0-1.0; omit for profile default)
debug_dump_dir = ""           # opt-in directory for VAD debug WAVs/segments ("" = off)
server_url = "http://127.0.0.1:8765" # server base URL (VOICE_SERVER_URL env overrides)
vad_model = "silero-vad-v6.2-F32.gguf" # Silero VAD GGUF path/name under models_dir
preview_model = ""            # reserved for future streaming preview support
preview_threads = 2           # reserved for future streaming preview support
paste_with_shift = false      # force Ctrl+Shift+V paste everywhere
chimes = true                 # play start/stop chimes via pw-play (false = silent)
notify = true                 # desktop notifications when HUD is disabled
voice_commands = true         # parse spoken commands ("backspace", "paste last", ...) instead of dictating them
log_transcripts = false       # false = log only character counts; true = allow transcript text in debug logs

[vocabulary]
# Optional deterministic post-ASR replacements (case-insensitive whole-word for ASCII, exact for CJK)
# "deck vox" = "Deckvox"
# "cube control" = "kubectl"
```

## Bilingual Voice Commands & Spoken Punctuation (English + Simplified/Traditional Chinese)
- **Composable command chains (all-or-nothing safe):** chain up to 8 actions in one breath using connectors (`、` / `然后`/`然後` / `再` / `并`/`並` / `and` / `then`), e.g. `全選、複製、再貼上` or `select all, copy, then paste and press enter`. If any clause is prose, zero actions fire and the text is pasted literally.
- **Editing, recovery & abort:** `backspace` / `backspace N` / `退格兩次` / `刪掉三個字`, `delete word` / `delete 3 words` / `刪詞`, `delete that` / `scratch that` / `剛才講錯了` / `重講`, `paste last` / `re-paste` / `重貼上一句` / `貼上剛才那句`, `delete line` / `整行刪掉`, `undo` / `undo N` / `撤銷兩次`, `redo` / `重做`, `select all` / `全選`, `clear all` / `清空`, `cancel dictation` / `取消聽寫`.
- **Clipboard, navigation & control:** `copy` / `複製`, `copy all` / `全部複製`, `cut` / `剪下`, `paste` / `貼上`, `save file` / `存檔`, `press enter` / `回車`/`送出`, `space` / `空白鍵`, `tab`, `escape`, `跳到開頭` / `跳到結尾`, `拉到最上面` / `拉到最下面`, `往上滑兩次` / `往下滑兩次`, `往左移三個字` / `往上移兩行`, `stop dictation` / `停止聽寫`.
- **Spoken punctuation:** `new line` / `換行`, `new paragraph` / `新段落`, `comma` / `逗號`, `period` / `句號`, `question mark` / `問號`, `exclamation mark` / `驚嘆號`, `colon` / `冒號`, `semicolon` / `分號`, `ellipsis` / `省略號`, `open/close quote` / `左/右引號`, `open/close parenthesis` / `左/右括號`, `左/右書名號`.

## Chinese Script Conversion (Simplified → Taiwan Traditional)
Set `[dictation] chinese_variant` (or `DICTATION_CHINESE_VARIANT`) to convert ASR output natively using bundled OpenCC dictionaries:

- `s2twp` — Simplified → Traditional Chinese with Taiwan standard phrases (recommended for Taiwan, e.g. `软件和内存测试。` → `軟體和記憶體測試。`)
- `s2tw` — Traditional with Taiwan character variants
- `s2t` — generic Traditional
- `s2hk` — Hong Kong variants
- `t2s` — Traditional → Simplified
- `none` — no conversion

Conversion applies to final transcripts and is also used when matching spoken Chinese voice commands. No Python or external OpenCC package is required.

## Personalized Voice Profile (Speaker Gate)
To reduce background voices/noise in loud rooms, enroll your own voice once:

```bash
# Record 10 seconds from the default PipeWire microphone (speak naturally)
./bin/deckvox voice enroll --record 10

# Or enroll from existing 16 kHz WAV recording(s)
./bin/deckvox voice enroll my_voice_1.wav my_voice_2.wav --name me

# Check the profile and test a sample (exit 0 = match, 1 = no match)
./bin/deckvox voice test --record 5
./bin/deckvox voice test someone_else.wav
./bin/deckvox voice status

systemctl --user restart deckvox-daemon.service
```

The profile is saved to `~/.config/deckvox/voice_profile.json` and auto-loaded by the daemon if present (override with `[dictation] voice_profile` / `DICTATION_VOICE_PROFILE`; set `"none"` to disable). Each captured speech segment is scored with the bundled CAM++ speaker embedding model against your profile; below-threshold segments (background speech, TV/music/noise) are skipped before ASR and logged as ignored. If the speaker model/library is missing or a clip is too short to evaluate, the gate fails open so normal dictation keeps working. Tune with `--threshold` on enrollment or `voice_profile_threshold` / `DICTATION_VOICE_PROFILE_THRESHOLD` in config: default `0.35`; lower (e.g. `0.25`) accepts more variations, higher (e.g. `0.45`) is stricter.

Profile enrollment/test commands load the speaker runtime library and model from sibling `lib/`/models paths; override library discovery with `SPEAKER_LIB` or model path with `DICTATION_SPEAKER_MODEL` if you store them elsewhere. Restart `deckvox-daemon.service` after enrolling a new profile.

> Note: this is speaker verification gating, not speech enhancement. In very loud environments, clear close-talk microphone placement/headset still improves ASR accuracy; the profile mainly prevents other voices and background speech from being transcribed or executing commands.

## ASR Server API

`deckvox-server` listens on `http://127.0.0.1:8765` by default and is OpenAI-compatible:

- `GET /health` — status, model state, RSS
- `GET /v1/models` — model list
- `POST /v1/models/load` / `POST /v1/models/unload` — hot-load / unload the ASR model (RAM)
- `POST /v1/audio/transcriptions` — multipart audio upload (`file`, `response_format=json|text|verbose_json`, `language`)
- `POST /v1/audio/transcriptions/pcm16` — raw 16 kHz mono s16le PCM (`?language=&response_format=`)

Errors use the OpenAI envelope (`{"error": {"message", "type", "code"}}`). Requests are guarded by Host/Origin checks, a compressed body cap (`max_upload_mb`, default 25 MB), decoded duration cap (`max_audio_seconds`, default 1800 s), a bounded response cap, and `ffmpeg` timeout. If `api_token` / `VOICE_API_TOKEN` is set, **all** endpoints (including `/health`) require `Authorization: Bearer <token>`; the CLI (reading `VOICE_API_TOKEN` or `[server].api_token` from `config.toml`) and daemon send it automatically. Binding a non-loopback `host` without a token is refused at startup. `transcribe.cpp` compute is serialized.

## CLI & Diagnostics
Use `./bin/deckvox` (or `bin/deckvox` inside an unpacked release):

```bash
# Check server status & RAM usage
./bin/deckvox health

# Manually hot-load, unload, toggle, cancel, or re-paste last transcript
./bin/deckvox load
./bin/deckvox unload
./bin/deckvox toggle
./bin/deckvox cancel
./bin/deckvox paste-last
./bin/deckvox history            # add --json for raw JSON

# Transcribe a file through the HTTP server
./bin/deckvox transcribe clip.wav

# Run live hot-load -> transcribe -> unload smoke test
./bin/deckvox selftest

# Validate config.toml (catches typos in keys and invalid values)
./bin/deckvox config check

# Diagnose models, runtime library, tools, devices, permissions, services, and config
./bin/deckvox doctor

# Personalized voice profile (enroll / test / status)
./bin/deckvox voice enroll --record 10
./bin/deckvox voice test clip.wav
./bin/deckvox voice status

# Monitor live Steam Deck buttons for 10 seconds
./bin/deckvox-daemon --test-buttons 10

# Test Silero VAD + ASR + pause-based stitching on a 16 kHz WAV clip
./bin/deckvox-daemon --test-vad clip.wav

# Run native unit tests (from a source build)
./build/deckvox_tests
# or: ctest --test-dir build --output-on-failure
```

## HUD Behavior
`deckvox-hud` is a native Wayland client using `zwlr_layer_shell_v1`, shared-memory ARGB buffers, and dynamically loaded Cairo/Pango. The daemon starts it lazily on first visible state and closes it after `hud_idle_close_seconds` (default 60s) to reclaim RAM; the HUD also shows a 4-bar RMS meter, muted-mic warning, and `↻ Paste` / `✕ Clear` action pills. Actions are sent back over the HUD bridge as `clear_last` or `paste_last` only (other actions are rejected). If Wayland is unavailable or the HUD exits unexpectedly, the daemon logs a warning, disables the HUD, and uses desktop notifications when `notify = true`.

## Upgrading
```bash
git pull --ff-only

# Rebuild/reinstall native binaries if building from source
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
ctest --test-dir build --output-on-failure
cmake --install build --prefix "$PWD"

# Refresh pinned runtime/models (idempotent; verifies existing files; includes speaker assets)
bash scripts/setup.sh

# Regenerate systemd units for bin/deckvox-server and bin/deckvox-daemon
bash scripts/install-user-service.sh
systemctl --user daemon-reload
systemctl --user enable --now deckvox-server.service deckvox-daemon.service
systemctl --user restart deckvox-server.service deckvox-daemon.service
```

Legacy Python files are removed by the repository update; an old untracked `.venv/` directory can be deleted manually if it still exists (`rm -rf .venv`).

To remove Deckvox, run `bash scripts/uninstall.sh` (add `--purge-models` to delete downloaded ASR/VAD/speaker model weights, `--purge-config` to delete `config.toml` and `voice_profile.json`, and `--purge-binaries` to remove `bin/` and `lib/` for non-source release installs).

> **Migration (Game Mode change):** `install-user-service.sh` removes stale `default.target.wants` symlinks automatically. Existing users must rerun `bash scripts/install-user-service.sh`, then `systemctl --user daemon-reload`, `systemctl --user enable --now deckvox-server.service deckvox-daemon.service`, and `systemctl --user restart deckvox-server.service deckvox-daemon.service`. Verify symlinks exist under `~/.config/systemd/user/plasma-workspace.target.wants/` and none under `~/.config/systemd/user/default.target.wants/`.

See [CHANGELOG.md](CHANGELOG.md) for release notes.

## License
Code is licensed under the [Apache License 2.0](LICENSE). Vendored libraries, downloaded runtimes, and open-weight models remain under their upstream licenses; see [THIRD_PARTY_LICENSES.md](THIRD_PARTY_LICENSES.md) and `third_party/licenses/`.

# Changelog

All notable changes to **Deckvox** are documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/), and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [Unreleased]

_No unreleased changes yet._

## [0.4.0] - 2026-12-20

### Changed
- **Complete native C++17 rewrite:** the HTTP ASR server, dictation daemon, Wayland HUD, CLI, config validation/doctor, logging/runtime helpers, and native test suite are now compiled C++ binaries (`deckvox`, `deckvox-server`, `deckvox-daemon`, `deckvox-hud`). The Python runtime/tooling (`pyproject.toml`, `uv.lock`, `.venv`, `voice_server.py`, `dictation_daemon.py`, `voice_commands.py`, `voice_cli.py`, `wayland_hud.py`, `deckvox_config.py`, `deckvox_version.py`, Python tests/caches) and the QML HUD fallback (`hud_overlay.qml`) have been removed. No Python or virtualenv is required.
- **ASR/VAD runtime switched to transcribe.cpp + ggml:** dynamically loads `libtranscribe.so` from the pinned transcribe.cpp v0.6.0 Linux x86_64 CPU/Vulkan asset. ASR defaults to **Cohere Transcribe 2.0 Nano GGUF Q6_K** (`cohere-transcribe-2.0-nano-Q6_K.gguf`), with Q8_0 and Q4_K_M selectable via config/env. VAD uses transcribe.cpp's Silero VAD C API with `silero-vad-v6.2-F32.gguf`.
- **Native Wayland HUD only:** the C++ HUD speaks the Wayland wire protocol directly and dynamically loads Cairo/Pango, with no QML/fallback overlay. If Wayland is unavailable it logs a warning, disables the HUD, and uses desktop notifications. Idle HUD auto-close and signal-respawn handling are preserved, with respawns now reaped safely by the HUD bridge timer thread.
- **Pinned downloads and native layout:** `scripts/setup.sh` downloads the transcribe.cpp runtime, Silero VAD GGUF, and chosen ASR GGUF into `<root>/lib` and `<root>/models` using staged downloads, byte-size checks, and SHA-256 verification (fail-closed, atomic rename). `scripts/install-user-service.sh` generates units for `<root>/bin/deckvox-server` and `<root>/bin/deckvox-daemon` using shell-only host/port validation (IPv6 normalization, CR/LF rejection, systemd `%` escaping, non-loopback API-token warning). `scripts/dictate-toggle.sh` structurally matches the native `deckvox-daemon`. `scripts/uninstall.sh` retains model/config purge options and adds optional release-only `--purge-binaries`.
- **Build and CI:** CMake is the primary build (optional lightweight `Makefile`), with native tests and `DECKVOX_SANITIZE` for ASan/UBSan. CI builds/tests with GCC and Clang plus a sanitizer job. Release workflow builds Linux x86_64 CPU archives with `bin/`, `lib/`, empty `models/`, scripts, licenses, and `SHA256SUMS` attached to GitHub Releases.
- **Footprint:** lazy model load/unload and idle HUD/mic close remain, with active RAM target ~500–700 MB (Q6_K weights ~400–420 MB) and idle RAM ~20–40 MB.

### Added
- Native OpenCC-compatible Chinese script conversion (`s2twp`, `s2tw`, `s2t`, `s2hk`, `t2s`) bundled as dictionary tables in `src/chinese_tables.inc` backed by `src/chinese.cpp`; Taiwan Traditional phrase conversion now works without Python/OpenCC runtime.
- Optional personalized voice profile / speaker gate: `deckvox voice enroll|test|status`, CAM++ speaker embedding via pinned sherpa-onnx runtime/model, profile stored at `~/.config/deckvox/voice_profile.json`, and daemon-side background-speaker filtering before ASR.
- `scripts/setup.sh` downloads pinned speaker runtime + speaker embedding model (`SETUP_SPEAKER=0` skips); config/env keys `speaker_model`, `voice_profile`, `voice_profile_threshold`; installer forwards matching `DICTATION_*` env vars.
- Third-party attributions/license texts for OpenCC dictionaries, sherpa-onnx, ONNX Runtime, and 3D-Speaker CAM++.
- Documentation refresh across README, CHANGELOG, THIRD_PARTY_LICENSES, setup/uninstall/installer script comments, and source/header docs for the native runtime, Chinese conversion, speaker-profile workflow, and release layout.
- Native config validation and diagnostics retained: `deckvox config check` reports invalid values and unknown/misspelled keys; `deckvox doctor` checks models, tools, devices, permissions, services, server health/auth, and stale unit symlinks.
- Native voice command/punctuation tables retained as C++ (`src/commands_tables.inc`) with `commands_test`-equivalent coverage in `tests/deckvox_tests.cpp` (313+ checks).
- Native CLI commands: `health`, `load`, `unload`, `toggle`, `cancel`, `paste-last`, `history [--json]`, `transcribe`, `ptt`, `selftest`, `config check`, `doctor`; daemon diagnostics `--test-buttons` and `--test-vad`.
- Server API preserved: `/health`, `/v1/models`, `/v1/models/load`, `/v1/models/unload`, `/v1/audio/transcriptions`, `/v1/audio/transcriptions/pcm16`, OpenAI error envelope, Host/Origin guards, optional bearer auth, body/duration caps, ffmpeg timeout, and serialized transcribe.cpp compute.
- Daemon IPC preserved: `dictation.pid`, `daemon.lock`, unique `cli_command.*` files, `SIGUSR1` toggle, `SIGUSR2` stop, `SIGURG` CLI action, runtime `history.json`, `last_transcript.txt`, `hud_state.json`, chimes, HID buttons/haptics, clipboard snapshot/restore, and Wayland HUD bridge.

### Fixed
- A second daemon instance that fails the single-instance lock no longer deletes the live instance's PID file, CLI command files, HUD state, or runtime directory (ownership is tracked only after `flock` succeeds).
- Daemon signal handlers are installed and unblocked before publishing `dictation.pid`, closing a startup race where an immediate CLI action could be lost.
- HUD bridge no longer detaches old reader threads on respawn; the timer thread reaps exited readers before spawning a replacement, preventing use-after-free during shutdown.
- Startup now loads seeded runtime `history.json`, and `paste-last` uses it (falling back to `last_transcript.txt`) before pasting.
- Preserved prior hardening: single-instance guard, clipboard restore lifecycle, fail-closed stitch/backspace behavior, ffmpeg stdin-pipe decoding with local-file recursion blocked, HUD status/RMS rendering, systemd unit escaping/injection safety, setup rerun recovery, and present-but-empty env override semantics.

### Upgrade note
- This release removes the Python virtualenv and QML overlay. After pulling, rebuild/reinstall the native binaries (`cmake -S . -B build && cmake --build build && cmake --install build --prefix "$PWD"`), re-run `bash scripts/setup.sh` to download the GGUF models/runtime, and re-run `bash scripts/install-user-service.sh` to regenerate units for `bin/deckvox-server` and `bin/deckvox-daemon`. The old `.venv` and `~/.config/deckvox/config.toml` are not deleted automatically; update `asr_model`/`vad_model` if you had customized the old ONNX paths.

## [0.3.0] - 2026-12-08

### Added
- **Window-Aware Terminal Auto-Paste (`paste_shortcut = "auto"`)** ([#1](https://github.com/delirious6423/deckvox/pull/1)):
  - Automatically detects focused terminal emulators (`konsole`, `yakuake`, `kitty`, `alacritty`, `ghostty`, `wezterm`, `foot`, `xterm`, `gnome-terminal`, `warp`, `tabby`, etc.) across KDE Wayland (`kdotool`, KDE Plasma 5/6 KWin Scripting D-Bus via `qdbus6` + `journalctl`) and X11/XWayland (zero-fork `ctypes` `libX11` `_NET_ACTIVE_WINDOW` `WM_CLASS`) to send `Ctrl+Shift+V` in terminals and `Ctrl+V` elsewhere.
- **Screenshot-Safe Multi-MIME Clipboard Preservation (`ClipboardSnapshot`)** ([#1](https://github.com/delirious6423/deckvox/pull/1)):
  - Snapshots and restores binary clipboard payloads (`image/png`, `image/jpeg`, `image/webp`, `image/bmp`, `text/uri-list`, up to `8 MB`) in addition to plain text so Spectacle screenshots are no longer clobbered by dictation pastes.
- **Fixed-Canvas Wayland HUD, Top/OSK-Safe Anchor & Live 4-Bar RMS Meter** ([#5](https://github.com/delirious6423/deckvox/pull/5)):
  - Rebuilt `wayland_hud.py` around a single fixed transparent `960×224` ARGB32 surface painted centered with Cairo, eliminating per-character synchronous resize roundtrips, `memfd` reallocations, and horizontal edge jitter across 1-to-4-line wraps.
  - Added `hud_position = "top"` (default, `32 px` from top edge, clear of KDE's `44 px` bottom panel, chat inputs, and the Steam On-Screen Keyboard) and `"bottom"` (`56 px`).
  - Scaled `↻ Paste` and `✕ Clear` pills to thumb-friendly `38 px` height with `46 px` padded `wl_region` hitboxes (matching pointer/touch hit-testing).
  - Added real-time 4-bar audio RMS level meter (`0..8` at `≤ 12.5 Hz`) and `2.0 s` muted-mic (`0 dB` digital silence) HUD warning (`dead_mic_warn_seconds`).
- **10-Item RAM-Backed Transcript Ring Buffer (`paste-last` / `history`)** ([#5](https://github.com/delirious6423/deckvox/pull/5)):
  - Retains the last 10 transcripts in `$XDG_RUNTIME_DIR/deckvox/history.json` (`0600`, zero SSD writes), accessible via the HUD `↻ Paste` pill, bilingual `"paste last"` / `"重貼上一句"` voice commands, or `deckvox paste-last` and `deckvox history`.
- **Single-Button `hybrid` Trigger & Context-Sensitive `R4` Escape** ([#3](https://github.com/delirious6423/deckvox/pull/3)):
  - Added `mode = "hybrid"` (default) where quick taps (`< 250 ms`) latch hands-free continuous dictation and holds (`≥ 250 ms`, configurable via `hybrid_hold_seconds`) promote to push-to-talk and flush immediately on release.
  - Added `cancel_button = "R4"` (default): aborts VAD and discards in-flight ASR before pasting while speaking/transcribing, or triggers `clear_last_segment()` during the `4.0 s` post-paste toast (idle presses pass through untouched so stock `R4` = `Page Up` works normally).
  - Added `deckvox cancel` CLI subcommand and bilingual `"cancel dictation"` / `"取消聽寫"` voice commands.
- **Native Steam Deck Trackpad Haptics (`0x8F`)** ([#3](https://github.com/delirious6423/deckvox/pull/3)):
  - Emits tactile `HIDIOCSFEATURE` pulses on Valve HID `28DE:1205` (`O_RDWR` with automatic `O_RDONLY` fallback) for dictation start, voice commands, and cancel/clear (`haptics = true`).
- **Adaptive Short-Command Coalescing, Live Period Stitching & `[vocabulary]` Aliases** ([#4](https://github.com/delirious6423/deckvox/pull/4)):
  - Fast-paths short (`≤ 1.40 s`) clips with a `0.10 s` coalesce wait (vs. `0.35 s` for prose) so standalone voice commands fire `250 ms` faster.
  - Wired `stitch_transcript_pair()` into the live transcription worker to strip spurious trailing periods across mid-sentence pauses (`gap < 1.50 s`) and lowercase Latin continuations.
  - Added deterministic `[vocabulary]` alias replacements in `~/.config/deckvox/config.toml` (case-insensitive whole-word for ASCII, exact for CJK).
- **Pre-0.3.0 Enhancements Merged Ahead of Stack**:
  - Bilingual `space` / `空白鍵` voice command and uinput `KEY_SPACE` mapping (`0d0872e`).
  - D-pad hardware triggers (`DPAD_UP/DOWN/LEFT/RIGHT`), zero-polling native Wayland `LayerShell` HUD, and game-aware ASR auto-unload (`c4e403f`).
  - Improved Silero VAD onset accuracy (480 ms pre-roll, 160 ms padding), pre-ASR segment coalescing, `--test-vad` diagnostics, and interactive HUD `✕ Clear` pill (`5d3ded0`).

### Fixed
- **Prevented `SIGTSTP` (`Ctrl+Z`) Terminal Suspend on `✕ Clear`** ([#1](https://github.com/delirious6423/deckvox/pull/1)): Terminal pastes now record `_last_pasted_in_terminal` and always clear via `Backspace × N` instead of falling back to `Ctrl+Z` above 120 characters, avoiding accidental suspension of foreground CLI jobs (`vim`, `ssh`, coding agents).
- **Interruptible Cold-Mic Wake** ([#3](https://github.com/delirious6423/deckvox/pull/3)): Polls `_mic_ready_event` in `40 ms` slices so queued stop/cancel commands interrupt Bluetooth HFP mic wake immediately without stalling or playing a late `"ON"` chime.
- **Early-Boot HUD Display Discovery** (`909a9d6`): Dynamically discovers active `WAYLAND_DISPLAY` / `DISPLAY` sockets when started before Plasma exports session environment variables.

## [0.2.0] - 2026-12-06

### Added
- Initial public release of Deckvox:
  - Offline OpenAI-compatible FastAPI ASR server (`voice_server.py`) powered by `Qwen3-ASR-0.6B` INT8 (`sherpa-onnx`) with lazy loading, idle auto-unload, and `malloc_trim(0)`.
  - Steam Deck raw HID hardware trigger daemon (`dictation_daemon.py`) with Silero VAD, warm PipeWire mic auto-close, `/dev/uinput` auto-paste, and QML6 floating HUD.
  - Composable bilingual (English + Simplified/Traditional Chinese) voice command and spoken punctuation engine (`voice_commands.py`) with optional OpenCC script conversion.
  - CLI (`voice_cli.py`), systemd user service installer (`scripts/install-user-service.sh`), and unit test suite (`tests/test_voice_stack.py`).

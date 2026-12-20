# Deckvox — Third-Party Components & Licenses

Deckvox is licensed under the [Apache License 2.0](LICENSE). It vendors small
header-only libraries and downloads third-party runtime/model assets. Model
weights are **not** bundled in this repository or release archives and remain
subject to their upstream licenses.

| Component | Version / Pin | Upstream | License | Bundled in |
| :--- | :--- | :--- | :--- | :--- |
| **transcribe.cpp** | v0.6.0 (`transcribe-native-0.6.0-linux-x86_64-cpu-vulkan.tar.gz`) | [handy-computer/transcribe.cpp](https://github.com/handy-computer/transcribe.cpp) | MIT (Copyright © 2026 The transcribe.cpp authors) | Public C API headers (`include/transcribe.h`, `include/transcribe/vad.h`); prebuilt `libtranscribe.so` fetched by `scripts/setup.sh` or included in release archives |
| **ggml** | Vendored by transcribe.cpp v0.6.0 | [ggml-org/ggml](https://github.com/ggml-org/ggml) | MIT (Copyright © 2023-2026 The ggml authors) | Inside `libtranscribe.so` and transcribe.cpp source |
| **miniz** | Vendored by transcribe.cpp v0.6.0 | [richgel999/miniz](https://github.com/richgel999/miniz) | MIT (Copyright © 2013-2014 RAD Game Tools and Valve Software; © 2010-2014 Rich Geldreich and Tenacious Software LLC) | Inside `libtranscribe.so` and transcribe.cpp source |
| **Silero VAD** | v6.2 / `silero-vad-v6.2-F32.gguf` | [snakers4/silero-vad](https://github.com/snakers4/silero-vad) | MIT (Copyright © 2020-present Silero Team) | VAD model weights fetched by `scripts/setup.sh` (GGUF conversion by [handy-computer](https://huggingface.co/handy-computer/silero-vad-v6.2-gguf)) |
| **Cohere Transcribe 2.0 Nano GGUF** | `cohere-transcribe-2.0-nano-Q6_K.gguf` (also Q8_0 / Q4_K_M) | [CohereLabs/cohere-transcribe-2.0-nano](https://huggingface.co/CohereLabs/cohere-transcribe-2.0-nano) / [handy-computer GGUF](https://huggingface.co/handy-computer/cohere-transcribe-2.0-nano-gguf) | Apache-2.0 | ASR model weights fetched by `scripts/setup.sh`, not bundled |
| **sherpa-onnx** | v2.0.4 (`sherpa-onnx-v2.0.4-linux-x64-shared-lib.tar.bz2`) | [k2-fsa/sherpa-onnx](https://github.com/k2-fsa/sherpa-onnx) | Apache-2.0 | Optional speaker-verification runtime (`libsherpa-onnx-c-api.so`) fetched by `scripts/setup.sh` or included in release archives, not committed |
| **ONNX Runtime** | Bundled in the sherpa-onnx v2.0.4 shared-lib archive | [microsoft/onnxruntime](https://github.com/microsoft/onnxruntime) | MIT (Copyright © Microsoft Corporation) | `libonnxruntime.so` used by sherpa-onnx for speaker embeddings; fetched by `scripts/setup.sh` or included in release archives |
| **3D-Speaker CAM++ speaker embedding** | `3dspeaker_speech_campplus_sv_zh_en_16k-common_advanced.onnx` | [modelscope/3D-Speaker](https://github.com/modelscope/3D-Speaker) / [sherpa-onnx release](https://github.com/k2-fsa/sherpa-onnx/releases/tag/speaker-recongition-models) | Apache-2.0 | Personalized voice-profile model fetched by `scripts/setup.sh`, not bundled |
| **OpenCC dictionary data** | Simplified/Traditional/Taiwan/HK/TS dictionaries (from OpenCC via opencc-python-reimplemented 0.1.7) | [BYVoid/OpenCC](https://github.com/BYVoid/OpenCC) / [yichen0831/opencc-python](https://github.com/yichen0831/opencc-python) | Apache-2.0 | Compiled into `src/chinese_tables.inc` |
| **nlohmann/json** | 3.11.3 | [nlohmann/json](https://github.com/nlohmann/json) | MIT (Copyright © 2013-2023 Niels Lohmann) | `third_party/json.hpp` |
| **cpp-httplib** | 0.18.3 | [yhirose/cpp-httplib](https://github.com/yhirose/cpp-httplib) | MIT (Copyright © 2024 Yuji Hirose) | `third_party/httplib.h` |
| **toml++** | 3.4.0 | [marzer/tomlplusplus](https://github.com/marzer/tomlplusplus) | MIT (Copyright © Mark Gillard) | `third_party/toml.hpp` |

## License texts

Authoritative texts for the vendored libraries are included under
[`third_party/licenses/`](third_party/licenses/):

- `nlohmann-json-MIT.txt`
- `cpp-httplib-MIT.txt`
- `tomlplusplus-MIT.txt`
- `transcribe.cpp-MIT.txt`
- `ggml-MIT.txt`
- `miniz-MIT.txt`
- `silero-vad-MIT.txt`
- `sherpa-onnx-APACHE-2.0.txt`
- `onnxruntime-MIT.txt`
- `3d-speaker-APACHE-2.0.txt`
- `opencc-APACHE-2.0.txt` and `opencc-NOTICE.txt`

The transcribe.cpp runtime archive distributed through GitHub Releases may also
contain its own `LICENSE`/`NOTICE` files; keep those alongside any redistributed
runtime library. The Cohere and speaker-embedding model weights carry their
upstream licenses/model-card terms (Cohere Transcribe 2.0 Nano and 3D-Speaker
CAM++ are Apache-2.0; Silero VAD is MIT); see the upstream links above before
redistributing weights.

## System tools (not bundled)

Deckvox invokes system-provided tools when present rather than linking or
redistributing them: PipeWire (`pw-record`, `pw-play`), `ffmpeg`, clipboard
helpers (`wl-copy`/`wl-paste`, `dbus-send`, `qdbus`/`qdbus6`, `xclip`, `xsel`),
Wayland/Cairo/Pango system libraries (loaded dynamically by the HUD), and
desktop/notification helpers (`notify-send`). Each remains under its own license.

# Building

From nothing, on any Windows PC with an NVIDIA GPU: double-click `setup.cmd`. It offers to install the build
tools it misses (winget), downloads the dependencies and models to `%USERPROFILE%\tools` (or
`%LIVE_CAPTIONS_TOOLS%`), builds everything and leaves a ready folder in `dist\live-captions`. After that,
to rebuild only the program:

```powershell
.\build.cmd
```

Produces `bin\live-captions.exe` (MSVC 2022 + CMake + Ninja, C++20). It links against SDKs in
`%USERPROFILE%\tools\sdk` and delay-loads the heavy DLLs from where they already live:

| Dependency | Location | How |
|---|---|---|
| whisper.cpp 1.9.6 (CUDA) | DLLs in `%USERPROFILE%\tools\whisper\bin`, headers + import libs in `tools\sdk\whisper.cpp-1.9.6` | Import libs generated from the prebuilt DLLs with `dumpbin`/`lib` |
| CTranslate2 4.9.1 | `tools\sdk\ctranslate2-4.9.1` | Built from source: oneDNN GEMM, MSVC OpenMP, CPU dispatch |
| oneDNN 3.1.1 | linked statically into `ctranslate2.dll` | Built from source, inference-only (same options as CTranslate2's wheels); install deleted after the build, `build-deps.cmd onednn` recreates it |
| sentencepiece 0.2.3 | `tools\sdk\sentencepiece-0.2.3` | Built from source, static (with protobuf-lite + abseil) |

To rebuild the SDKs from scratch run `scripts\build-deps.cmd` (it clones the pinned tags into
`tools\sdk\src`; delete that folder afterwards, it is ~1.5 GB). `build-deps.cmd onednn` or
`build-deps.cmd ct2` resumes from that step.

Models: Whisper large-v3-turbo in `tools\whisper\models`, Silero VAD v6.2.0 (ggml) in
`tools\vad`, M2M100-418M CTranslate2 int8 in `tools\translate\m2m100-418m-ct2-int8`. Sources:

- <https://huggingface.co/ggerganov/whisper.cpp/resolve/main/ggml-large-v3-turbo.bin>
- <https://huggingface.co/ggml-org/whisper-vad/resolve/main/ggml-silero-v6.2.0.bin>
- <https://huggingface.co/facebook/m2m100_418M>, converted with CTranslate2's Python package:
  `ct2-transformers-converter --model facebook/m2m100_418M --quantization int8 --copy_files sentencepiece.bpe.model --output_dir m2m100-418m-ct2-int8`

## Packaging

```powershell
.\scripts\package.ps1
```

Builds, then writes `dist\live-captions\` and two zips of it: `live-captions-win64.zip` (complete) and
`live-captions-win64-release.zip` (without the Whisper model, which `start.ps1` downloads on the first
start, to fit GitHub's 2 GB release limit). It is a self-contained folder
(exe, MSVC runtime, whisper.cpp + CUDA DLLs, models) that runs from any path. Its config, README,
launcher and third-party licenses come from `package\`; `start.ps1` and `overlay.html` are shared.
`package\config.json` is set up for its first user, ShaoranVT: change `asr.prompt`, `asr.vocabulary` and
`speaker_note` for anyone else. It uses relative paths, the default microphone, no
CPU affinity and a longer Ollama timeout (5 s) for a slower CPU. `install-ollama.cmd` installs the translator.

## Layout

| Path | What |
|---|---|
| `src/main.cpp` | CLI, config, VAD segmenter state machine, ASR/MT worker lanes |
| `src/audio.cpp` | miniaudio WASAPI capture (16 kHz mono) and ffmpeg file source |
| `src/asr.cpp` | whisper.cpp ASR + streaming Silero VAD (`whisper_vad_detect_speech_no_reset`) |
| `src/mt.cpp` | M2M100 via CTranslate2 + sentencepiece, Ollama chat client |
| `src/net.cpp` | Raw Winsock: overlay HTTP/SSE server, HTTP client |
| `src/text.cpp` | UTF-8 helpers, hallucination filter, sentence split |
| `src/app.h` | Shared declarations and the `Lane<Job>` worker (FIFO finals, newest-only partials) |
| `tools/frame-probe.cpp` | Test tool: a GPU-bound D3D11 "game" that measures frame times (stutter checks) |
| `overlay.html` | The OBS page |
| `third_party/` | `miniaudio.h` 0.11.26, `json.hpp` (nlohmann) 3.12.0 |

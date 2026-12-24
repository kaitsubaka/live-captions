<div align="center">

# live-captions

**Live captions and translation for OBS, running entirely on your PC.**

[![release](https://img.shields.io/badge/release-v0.1.0--beta.2-a800fd.svg)](https://github.com/kaitsubaka/live-captions/releases/tag/v0.1.0-beta.2)
[![license](https://img.shields.io/badge/license-MIT-a800fd.svg)](LICENSE)
[![language](https://img.shields.io/badge/C%2B%2B-20-a800fd.svg)](CMakeLists.txt)
[![platform](https://img.shields.io/badge/platform-Windows%20x64-a800fd.svg)](#requirements)

[Download](#download) · [Quick start](#quick-start) · [How it works](#how-it-works) · [Building](#building) · [Documentation](#documentation) · [Guía en español](package/GUIA.html)

</div>

live-captions listens to your microphone, writes what you say while you talk, translates it, and shows
both lines in OBS as a browser source. It is written in C++20, needs no account and sends no audio or
text to a server.

It is an **experiment**: a beta built for one streaming PC, shared as is, without support or stability
promises.

## Features

- **Readable pacing.** Spanish and English stay synced on the same sentence and each translation stays on
  screen long enough to read even if you keep talking (catching up automatically during rapid speech). Set
  `overlay.sync_lines` to `false` if you prefer live Spanish text while you talk.
- **Natural translation.** A local LLM handles slang and mixed-in English. If it fails or is slow, a
  built-in translator takes over and the captions keep going.
- **Made to run next to a game.** The GPU is used only while you talk, and live text slows down by itself
  when the game needs the GPU.
- **Your words.** Add the names it should spell right and a glossary for your slang.
- **Your style.** Fonts, sizes, colors and position come from one config file.
- **Keeps running.** It reopens the microphone if it drops and restarts itself after a crash.

## Requirements

- 64-bit Windows 10 (1903 or newer) or 11.
- An NVIDIA GPU with a recent driver and about 2 GB of free VRAM. Without one, each sentence takes several
  seconds on the CPU.
- About 10 GB of disk space.

## Download

Get `live-captions-win64.zip` from
[v0.1.0-beta.2](https://github.com/kaitsubaka/live-captions/releases/tag/v0.1.0-beta.2). It is already
compiled. The program is not signed, so Windows SmartScreen may warn: choose **More info**, then
**Run anyway**.

## Quick start

1. **Extract the zip** to a folder you can write to, not `Program Files`.
2. **Run `install-ollama.cmd`** once. It installs Ollama and the translation model (about 2.5 GB). Ollama
   may open its own window: close it and wait for `Done` in the console.
3. **Run `start.cmd`** with your games closed. The first start downloads the speech model (1.6 GB) and can
   take several more minutes. Keep the window open.
4. **Add it to OBS:** a **Browser** source with URL `http://127.0.0.1:47900/`, the size of your canvas and
   an empty **Custom CSS**.
5. **Talk.** Press Ctrl+C in the window to stop.

The settings in the zip are for a Spanish-speaking streamer. For anyone else, change `asr.language`,
`asr.prompt`, `asr.vocabulary`, `translation.targets` and `speaker_note` in `config.json`; see
[Configuration](docs/configuration.md).

## How it works

```
microphone -> Silero VAD -> Whisper large-v3-turbo -> qwen3 4B (Ollama) -> overlay page -> OBS
               (CPU)         (whisper.cpp, GPU)        (CPU)
                                                       M2M100 (CTranslate2, CPU) as standby
```

While you talk, the growing sentence is transcribed again about once a second. When you pause for 450 ms it
is transcribed once more, translated and locked in. On an RTX 5060 with a game open but idle, the
translation appeared about a second after the end of each sentence.

With a game that keeps the GPU at 100%, captions arrive later and the game can stutter while you talk. An
FPS cap helps; the measurements are in [Performance](docs/performance.md).

## Building

You do not need this to use it. On a Windows PC, clone the repository and run:

```powershell
.\setup.cmd
```

It offers to install the missing build tools, downloads the dependencies and models, compiles everything and
leaves a ready folder in `dist\live-captions`. Details are in [Building](docs/building.md).

## Documentation

| Document | What is in it |
| --- | --- |
| [Guía en español](package/GUIA.html) | Step-by-step user guide, also inside the zip |
| [Configuration](docs/configuration.md) | Every setting in `config.json` |
| [Usage](docs/usage.md) | Command-line options, logs, restarts and translation fallback |
| [Performance](docs/performance.md) | GPU and CPU cost, game stutter tests and known limits |
| [Building](docs/building.md) | Dependencies, packaging and source layout |

## License

[MIT](LICENSE). Third-party components keep their own licenses, listed in
[package/licenses](package/licenses/README.md).

# live-captions

Captions your voice live, translates it and shows both in OBS. Everything runs on your PC.

Guía en español: abre `GUIA.html`.

## Requirements

- Windows 10 (1903 or newer) or 11, 64-bit.
- An NVIDIA GPU with a recent driver and about 2 GB of free VRAM. Without one it falls back to the
  CPU, which takes several seconds per sentence.
- About 10 GB of disk space for the zip, the folder and Ollama.

## Start

1. Extract the whole zip to a folder you can write to (not `Program Files`).
2. Double-click `install-ollama.cmd` (once; about 2.5 GB). If Ollama opens its own window, close it and wait for
   `Done`. Then double-click `start.cmd`. If Windows SmartScreen appears: "More info", then "Run anyway" (the
   program is not signed).
   The GitHub download fetches the speech model (1.6 GB) on the first start; start again to resume.
3. Wait for `ready, start talking`. Keep the window open (minimized is fine); Ctrl+C stops it.
   **The first run can take several minutes** on some GPUs (CUDA compiles the model's code once): part
   of it before `ready`, and sometimes part on your first sentence, which looks frozen. Close your games, say something and wait for it
   to appear. It can happen again after an NVIDIA driver update.
4. In OBS add a **Browser** source with URL `http://127.0.0.1:47900/`, width and height equal to your
   canvas (e.g. 1920x1080), and leave **Custom CSS** empty.

## Settings

Edit `config.json` with Notepad and start again.

| Key | What it does |
|---|---|
| `audio.device` | Part of the microphone name; empty = Windows default. `start.cmd --list-devices` lists them |
| `asr.language` | Language you speak (`es`, `en`, ...) |
| `asr.prompt` | A short sentence in that language, in your tone. Change it if you change the language |
| `asr.vocabulary` | Names it should spell right, e.g. `["MyNickname", "Elden Ring"]` |
| `asr.model` | Whisper model file |
| `translation.targets` | Languages to translate to, e.g. `["en"]` or `["en", "ja"]` |
| `translation.glossary` | Slang -> plain words or English, for the translator only. Made for Mexican Spanish |
| `overlay` | Position, fonts, sizes and colors |
| `transcript.enabled` | `true` saves every caption to `transcripts\` |

## Translation

It uses a local LLM through Ollama, on the CPU. If Ollama is missing or fails, the included translator, which
is more literal, takes over. To use only that one, set `translation.engine` to `"m2m100"`.
`translation.ollama.speaker_note` tells the LLM who is speaking.

## Problems

- **No captions while you talk:** run `start.cmd --debug-audio`. `-180 dBFS` means the microphone is
  silent: set `audio.device` or check Windows' microphone privacy settings.
- **Very slow captions:** the GPU is not being used. Update the NVIDIA driver.
- **Game stutters while you talk:** cap the FPS so the GPU has some headroom.
- **It closes by itself:** the reason is in the last lines of the newest file in `logs\`.

Third-party licenses are in `licenses\`.

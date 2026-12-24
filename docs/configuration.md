# Configuration

Everything lives in `config.json`. It is not in git; start from
[package/config.json](../package/config.json) and point its paths at your DLLs and models. Relative paths are relative to that file.

| Key | What it does |
|---|---|
| `cpu_affinity` | Hex CPU mask for live-captions and Ollama (`0xFFFF0000` = CPUs 16-31); empty to disable |
| `audio.device` | Substring of the WASAPI microphone name (`NVIDIA Broadcast` here); empty = the Windows default microphone |
| `vad.hangover_ms` | Pause length that ends a sentence (lower = snappier, more cuts) |
| `vad.max_utterance_ms` | Force a cut in long monologues, at the quietest point of the last 3 s |
| `asr.language` | Spoken language (`es`) |
| `asr.prompt` | A line of "previous speech" that sets the tone (keep it short and natural: long word lists make Whisper force those words into unclear audio) |
| `asr.vocabulary` | Names Whisper cannot guess (nicknames, channel names, game titles); appended to the prompt |
| `asr.context_chars` | How much of what you just said is fed back to Whisper (default 200); short fragments like a lone name are recognized far better with it. Reset after 30 s of silence |
| `translation.glossary` | Slang -> plain words or English, applied to the translator input only (the caption keeps what you said). English passes through M2M100 untouched, so `"no manches": "no way"` works; an utterance that is only a glossary phrase ("¡Órale!") skips the translator. Matching is whole-phrase, case-insensitive, longest first |
| `asr.temperature_inc` | Whisper re-decodes at a higher temperature when its output loops (`0` turns that off: saves ~0.5 s on those rare lines but lets "¿Qué? ¿Qué? ¿Qué?..." through on game audio). Runs of 1-8 words repeated 3+ times are also collapsed, and output length is capped by the audio length |
| `asr.partial_interval_ms` | How often the live (partial) caption is refreshed |
| `translation.targets` | One or more target languages, e.g. `["en", "ja"]` |
| `translation.engine` | `ollama` (default: natural, understands slang and English mixed in) or `m2m100` (CPU, literal, no VRAM) |
| `translation.ollama` | `model`; `speaker_note` (who is talking: dialect and slang, added to the LLM's instructions); `keep_alive` (`-1`: loaded until exit); `timeout_ms`; `unload_on_exit`; `options` passed straight to Ollama (`num_ctx`, `temperature`, `num_gpu`, ...) |
| `translation.fallback` | Keep M2M100 loaded as a standby for when Ollama fails (default `true`) |
| `translation.translate_partials` | Translate while you are still talking |
| `overlay.source` / `overlay.target` | Per line: `font_family` (CSS font stack), `font_size_px`, `font_weight`, `letter_spacing_px`, `color`, `stroke_px` + `stroke_color` (outline drawn behind the fill), `shadow` (any CSS `text-shadow`, layers allowed) |
| `overlay.font_import_url` | Optional web font stylesheet (Google Fonts URL); empty to stay offline |
| `overlay.*` | Position (`anchor`: `top` or `bottom`, `offset_percent` from that edge, `max_width_percent`), `max_lines`, `line_gap_px`, `clear_after_ms` |
| `overlay.sync_lines` | Keep `source` and `target` synced on the same finished sentence (default `true`; also skips unused live ASR partials when `translate_partials` is `false`). Set to `false` to show live source speech on top while translations advance independently below |
| `overlay.min_hold_ms` / `max_hold_ms` / `ms_per_char` | Minimum reading time a finished translation stays on screen before the next queued one replaces it (`clamp(chars * ms_per_char, min_hold_ms, max_hold_ms)`, defaults `1800` / `4500` / `55`; speeds up automatically if several sentences queue up). Set `min_hold_ms` to `0` to swap immediately |
| `transcript.enabled` | Save a `.txt` log of every caption to `transcripts/` |

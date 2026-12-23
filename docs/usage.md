# Usage

## Command line

```
live-captions [options]
  --config PATH      config file (default: config.json next to bin\)
  --list-devices     list WASAPI microphones and exit
  --file PATH        caption an audio/video file instead of the mic (needs ffmpeg)
  --fast             with --file: do not wait in real time
  --engine NAME      translation engine override: m2m100 | ollama
  --lang CODE        spoken language override (e.g. es)
  --to CODES         target languages override, comma separated (e.g. en,ja)
  --bench-mt TEXT    time the translator on TEXT and exit
  --debug-audio      log input level and VAD speech probability every second
  --save-utterances DIR  write every finished utterance as a WAV (+ index.tsv) to DIR
```

`--save-utterances` is for tuning: replay a clip with
`whisper-cli.exe -m <model> -l es -nt --prompt "..." -f DIR\00012.wav` to try prompts. `--bench-mt`
applies the glossary, so it also tests glossary entries.

If nothing shows up, run with `--debug-audio`: `-180 dBFS` all the time while you talk means
the mic sends silence (wrong device, or NVIDIA Broadcast not running). If the WASAPI stream
dies (e.g. NVIDIA Broadcast restarts), the mic is reopened automatically after 2 s.

## Logs, restarts and fallback

Every run writes everything it prints to `logs\<start time>.log` (newest 30 kept), plus why it
stopped: `stop requested: Ctrl+C` / `console window closed`, `error: ...`, or for hard crashes
`CRASH: ...` with the faulting module, a ggml/CUDA `ggml fatal:` message, and a minidump
`logs\<time>_crash.dmp` (newest 5 kept). Check the last lines there when captions close by themselves.

If live-captions stops on an error or crashes, `start.ps1` restarts it after 3 s (about 5 s until
captions are back; the overlay in OBS reconnects by itself) and notes it in `logs\restarts.log`.
Ctrl+C stops it for good. After 5 failures in a row within a minute of starting it gives up, since
that is a setup problem (wrong mic name, missing model) rather than a hiccup. Closing the window
ends everything, including the restart loop. `--crash-test av|abort|throw` crashes on purpose 5 s
after start, to check the logs and the restart.

`start.ps1` starts Ollama first if it is not running. Translation never blocks captions:

- an Ollama call that fails or takes longer than `timeout_ms` (3 s) is translated by M2M100
  instead, which stays loaded as a standby;
- Ollama is then skipped for 15 s and retried, and `translation: ollama is back` is logged when it
  recovers;
- the model stays loaded for the whole stream (`keep_alive: -1`, so no reload stall after a
  long silence) and is unloaded when live-captions exits.

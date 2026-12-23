# Performance

Measured on a Ryzen 9 9950X3D and an 8 GB RTX 5060.

## Gaming budget

Built to stream any game, from League to GPU-bound AAA titles, on an 8 GB RTX 5060:

- **GPU, only while you talk** (silence costs nothing), ~230 ms per sentence. Partial updates
  are spaced so captions use at most `asr.partial_max_gpu_share` (25%) of GPU time: when a game
  saturates the GPU, transcriptions get slower and live text refreshes less often by itself
  (logged as `asr: GPU busy`); finished sentences are never delayed by it.
- **VRAM: ~2.0 GB** for captions; nothing else of ours uses the GPU. For a game that needs every
  MB, set `asr.model` to `ggml-large-v3-turbo-q8_0.bin` (made locally with `whisper-quantize`,
  in the same folder): ~1.3 GB and half the GPU time, but in tests it lost very short words
  ("Perfecto.", "No." -> "¿Qué?") that f16 got right.
- **CPU:** everything runs on CPUs 16-31 (`cpu_affinity`), the chiplet without 3D V-Cache;
  games are scheduled on CPUs 0-15. Ollama's processes are pinned too, again after a restart.
- Rejected after testing: Whisper on the CPU (3.2-5.3 s per sentence; q5_0 loops), shrinking
  `audio_ctx` (duplicated and dropped lines), translating partial captions (4x the LLM work),
  re-decoding low-confidence lines (invented gibberish on noise; only loops are re-decoded now).

Partial-update cost measured with f16 turbo (GPU-seconds for 16 s of speech): every 600 ms 6.7 s,
every 1000 ms 3.6 s, off 1.6 s.

## Game stutter

`bin\frame-probe.exe` stands in for a game: a flip-model swapchain at 2560x1440 with a heavy
pixel shader, one frame queued, every frame time recorded (`--iters` sets the GPU cost, `--fps-cap`
works like an in-game limiter). Each run: 75 s while live-captions captions a clip with 67 s of
speech in 90 s (nonstop talking, the worst case) with the default config. "Hitches" are frames
over twice the median.

| Game load | Alone | With captions |
|---|---|---|
| League-like: light, capped 144 fps | 144 fps, p99 7.3 ms, 0 hitches | 144 fps, p99 7.3 ms, 0 hitches (3 runs; one had a single 1-2.7 s freeze that did not come back in the other two) |
| AAA-like, uncapped, GPU at 100% | 125 fps, p99 9.3 ms, 3 hitches | 100 fps, p99 28 ms, 505 hitches |
| same, capped 100 fps | 100 fps, p99 11.4 ms | 90 fps, p99 27 ms, 355 hitches |
| same, capped 80 fps | | 76 fps, p99 20.8 ms, 4 hitches |

So with a game that keeps the GPU at 100%, Whisper and the game take turns on the GPU while you
talk, and frames come late (micro-stutter). Any GPU Whisper does this, OMNI included. What helps
is leaving the GPU headroom: an FPS cap ~35% under what the game reaches uncapped, or lower
settings / DLSS. Light games such as League are not affected.

Tried and rejected (same uncapped AAA load): Windows GPU scheduling priority
(`D3DKMTSetProcessSchedulingPriorityClass`) below normal changed nothing; idle fixed the game
(117 fps, 2 hitches) but captions arrived 14 s late. No partial captions: 112 fps, 413 hitches.
q8_0 model: 110 fps, 186 hitches, but captions 3.4 s late (p50). q8_0 without partials: 118 fps,
145 hitches, captions up to 7 s late.

## Known limits

- On GPUs other than RTX 30/40 (the CUDA DLL has no precompiled code for them) the first run compiles
  CUDA kernels; the driver caches them. With an empty cache that took about 25 s before `ready` on an RTX 5060
  while a game sat idle, and several minutes while the game was being played.
- With Deadlock open on the 8 GB RTX 5060 (98% GPU use, 5.9 GB of VRAM taken), one run with a warm cache
  took over 2 minutes per sentence and another 1-5 s. The cause is not confirmed. With the same game
  open but idle (7 GB of VRAM taken) sentences took 0.25 s.
- M2M100 translates literally and misses slang ("no manches" -> "not toys", "qué oso" -> "what
  a bear"), lone interjections ("Ajá" -> "by") and English said mid-stream ("Hello." -> "Hello
  is."). That is why the default engine is Ollama with `qwen3:4b-instruct-2507-q4_K_M` (the
  instruct build: plain `qwen3:4b` is now the thinking-only release and ignores `think: false`).
  It runs on the CPU (`"num_gpu": 0`, 6 threads): 200-450 ms per line, no VRAM. On the GPU it
  is faster when idle (30-150 ms, ~2.7 GB VRAM), but measured with the GPU saturated (a CUDA
  load plus an NVENC 1440p60 encode, standing in for game + OBS), captions arrived 1.0-3.2 s
  after speech with the LLM on the GPU and 0.4-1.3 s with it on the CPU, and peak VRAM dropped
  from 7.7 to 6.3 GB. Remove `num_gpu` to put it back on the GPU when not gaming. If Ollama is
  not running at start, live-captions uses M2M100 until Ollama answers.
- Whisper stays on the GPU: under the same load ASR went from ~0.25 s to 0.5-2.8 s per line.
  Capping the game's FPS leaves it headroom.
- The glossary still helps the LLM; Whisper's own spelling is steered by `asr.vocabulary`.
- CTranslate2 uses oneDNN for GEMM, which matches the Intel MKL build in the PyPI wheel
  (~240 ms on two sentences; a Ruy build was ~370 ms). More than 4 threads does not help.
- A final translation can wait behind a partial one that is already running, which adds up
  to ~0.3 s on long utterances.
- Whisper can invent lines like "Gracias por ver" on noise; common ones are filtered in
  `hallucination_re()` in `src/text.cpp`.

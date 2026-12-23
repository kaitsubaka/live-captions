// Speech recognition and voice activity detection, both through whisper.cpp.
#include <stdexcept>

#include "app.h"
#include "ggml-backend.h"
#include "whisper.h"

namespace {
// Errors only, through log_line so they also reach the log file (CUDA failures show up here).
void quiet_log(enum ggml_log_level level, const char* text, void*) {
    if (level != GGML_LOG_LEVEL_ERROR) return;
    std::string t = trim(text);
    if (!t.empty()) log_line("ggml: %s", t.c_str());
}
}  // namespace

void init_ggml_backends(const std::string& whisper_bin) {
    whisper_log_set(quiet_log, nullptr);
    ggml_log_set(quiet_log, nullptr);
    // ggml aborts the process on fatal errors (e.g. a CUDA error mid-stream); keep the reason.
    ggml_set_abort_callback([](const char* msg) { log_line("ggml fatal: %s", msg); });
    ggml_backend_load_all_from_path(whisper_bin.c_str());  // CUDA + best CPU variant DLLs
}

// ---------------------------------------------------------------- VAD

Vad::Vad(const std::string& model_path) {
    whisper_vad_context_params p = whisper_vad_default_context_params();
    p.n_threads = 1;
    p.use_gpu = false;  // a 32 ms LSTM step is faster on the CPU than a GPU round trip
    ctx_ = whisper_vad_init_from_file_with_params(model_path.c_str(), p);
    if (!ctx_) throw std::runtime_error("cannot load VAD model " + model_path);
    // The streaming (no_reset) API keeps the LSTM state between calls and init does not clear it:
    // without this, some runs started with garbage state and the speech probability never rose
    // above ~0.35, so nothing was ever captioned in that session.
    whisper_vad_reset_state(ctx_);
}

Vad::~Vad() { whisper_vad_free(ctx_); }

float Vad::prob(const float* frame) {
    if (!whisper_vad_detect_speech_no_reset(ctx_, frame, kVadFrame) || whisper_vad_n_probs(ctx_) < 1) return 0.0f;
    return whisper_vad_probs(ctx_)[0];
}

void Vad::reset() { whisper_vad_reset_state(ctx_); }

// ---------------------------------------------------------------- ASR

Asr::Asr(const json& cfg)
    : language_(cfg.value("language", "es")), prompt_(cfg.value("prompt", "")), threads_(cfg.value("threads", 4)),
      temperature_inc_(cfg.value("temperature_inc", 0.2f)) {
    // The initial prompt biases Whisper toward these spellings (names, slang, game titles).
    auto vocab = cfg.value("vocabulary", std::vector<std::string>{});
    if (!vocab.empty()) {
        std::string list;
        for (auto& w : vocab) list += (list.empty() ? "" : ", ") + w;
        vocab_line_ = list + ".";
        prompt_ = trim(prompt_ + " " + vocab_line_);
    }
    if (!prompt_.empty()) log_line("asr: prompt \"%s\"", prompt_.c_str());
    std::unique_ptr<whisper_context_params, decltype(&whisper_free_context_params)> cp(
        whisper_context_default_params_by_ref(), &whisper_free_context_params);
    cp->use_gpu = cfg.value("use_gpu", true);
    cp->flash_attn = cfg.value("flash_attn", true);
    std::string model = cfg.at("model");
    ctx_ = whisper_init_from_file_with_params(model.c_str(), *cp);
    if (!ctx_) throw std::runtime_error("cannot load whisper model " + model);
}

Asr::~Asr() { whisper_free(ctx_); }

std::string Asr::transcribe(const std::vector<float>& audio, const std::string& context) {
    std::unique_ptr<whisper_full_params, decltype(&whisper_free_params)> p(
        whisper_full_default_params_by_ref(WHISPER_SAMPLING_GREEDY), &whisper_free_params);
    p->n_threads = threads_;
    p->no_context = true;         // each utterance stands alone: no repetition loops
    p->no_timestamps = true;
    p->print_progress = p->print_realtime = p->print_special = p->print_timestamps = false;
    p->language = language_.c_str();
    p->suppress_nst = true;
    p->temperature = 0.0f;
    // Fallback re-decode at a higher temperature when the output is repetitive (entropy below
    // entropy_thold) or unlikely: whisper's guard against "¿Qué? ¿Qué? ¿Qué?..." loops on game
    // audio or music. It costs time only when it triggers.
    p->temperature_inc = temperature_inc_;
    p->entropy_thold = 2.4f;
    // Re-decode only for loops (low entropy), not for low confidence: on short or noisy clips the
    // first greedy pass is usually right ("¿No?"), and the sampled retry invented gibberish.
    p->logprob_thold = -1e9f;
    p->greedy.best_of = 1;
    // Normal speech is under ~6 tokens/s; a loop is not. Bound the output by the audio length.
    p->max_tokens = 16 + static_cast<int>(audio.size() * 8 / kSampleRate);
    // Not shrinking audio_ctx to the clip length: it makes the encoder ~2.5x cheaper, but with
    // large-v3-turbo it duplicated words and dropped short lines ("¿No?") in tests.
    std::string full_prompt = trim(prompt_ + " " + context);
    p->initial_prompt = full_prompt.empty() ? nullptr : full_prompt.c_str();

    // whisper.cpp refuses input shorter than 1 s; pad with silence.
    std::vector<float> padded;
    const std::vector<float>* in = &audio;
    if (audio.size() < kSampleRate * 11 / 10) {
        padded = audio;
        padded.resize(kSampleRate * 11 / 10, 0.0f);
        in = &padded;
    }
    int rc = whisper_full(ctx_, *p, in->data(), static_cast<int>(in->size()));
    p.reset();
    if (rc != 0) throw std::runtime_error("whisper_full failed");

    std::string text;
    for (int i = 0, n = whisper_full_n_segments(ctx_); i < n; ++i)
        if (const char* seg = whisper_full_get_segment_text(ctx_, i)) text += seg;
    // On near-silence Whisper sometimes just repeats the prompt back; that is not speech.
    std::string t = trim(text);
    // On very short or silent clips Whisper echoes its prompt, whole or just the vocabulary line
    // (e.g. "Elden Ring, Minecraft."), or the recent context.
    if (!t.empty() && (t == prompt_ || t == vocab_line_ || t == full_prompt || (!context.empty() && t == trim(context)))) return {};
    // Speech in a Latin-script language never produces Cyrillic or CJK; noise and game audio do.
    static const std::string latin = " es en fr de it pt ca nl ";
    if (latin.find(" " + language_ + " ") != std::string::npos && has_non_latin_letters(t)) return {};
    return text;
}

// Shared declarations for live-captions.
#pragma once

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <regex>
#include <string>
#include <thread>
#include <vector>

#include "json.hpp"

using json = nlohmann::json;

constexpr int kSampleRate = 16000;
constexpr int kVadFrame = 512;  // Silero window at 16 kHz (32 ms)
constexpr int kVadFrameMs = kVadFrame * 1000 / kSampleRate;

// ---------------------------------------------------------------- util

void log_line(const char* fmt, ...);
double now_s();  // monotonic seconds
std::wstring to_wide(const std::string& utf8);
std::string to_utf8(const std::wstring& wide);

// ---------------------------------------------------------------- text.cpp

std::string clean_transcript(const std::string& text);               // drops tags and known hallucinations
std::vector<std::string> split_sentences(const std::string& text);   // after . ! ? ... followed by space
std::string collapse_punct_runs(const std::string& text);            // "!!!" -> "!", "¡ ¡ ¡" -> "¡"
bool has_word_char(const std::string& text);
bool has_non_latin_letters(const std::string& text);  // Cyrillic, CJK, ... (not punctuation/emoji)
std::string trim(const std::string& s);
std::string utf8_lower(std::string s);

// Live ASR partials are only needed when source text updates ahead of finished translations.
inline bool should_emit_partials(const json& cfg) {
    const json& t = cfg.at("translation");
    if (t.value("translate_partials", true)) return true;
    auto targets = t.value("targets", std::vector<std::string>{"en"});
    if (targets.empty()) return true;
    if (!cfg.contains("overlay") || !cfg["overlay"].is_object()) return true;
    const json& o = cfg["overlay"];
    bool target_visible = o.contains("target") && o["target"].is_object() ? o["target"].value("visible", true) : true;
    if (!target_visible) return true;
    return !o.value("sync_lines", true);
}

// Glossary: whole-phrase, case-insensitive replacements applied to the translator's input only.
struct GlossaryEntry { std::regex re; std::string from_lower, to; };
std::vector<GlossaryEntry> load_glossary(const json& translation);
std::string apply_glossary(const std::vector<GlossaryEntry>& glossary, std::string text);
std::optional<std::string> glossary_whole(const std::vector<GlossaryEntry>& glossary, const std::string& text);

// ---------------------------------------------------------------- VAD segmenter

struct SegmenterConfig {
    float on = 0.5f;
    float off = 0.35f;
    size_t pre_roll_n = 9;
    int min_speech = 6;
    int hangover = 14;
    size_t max_frames = 250;
    size_t min_partial = 15;
};

// Turns streaming kVadFrame audio frames + VAD speech probabilities into partial and final utterances.
class Segmenter {
public:
    using AudioCb = std::function<void(int uid, std::vector<float> audio, double now)>;
    using ResetCb = std::function<void()>;

    explicit Segmenter(SegmenterConfig cfg) : cfg_(cfg) {
        cfg_.pre_roll_n = std::max<size_t>(1, cfg_.pre_roll_n);
        cfg_.min_speech = std::max(1, cfg_.min_speech);
        cfg_.hangover = std::max(1, cfg_.hangover);
        // Must exceed hangover so silence can end an utterance instead of repeatedly hitting max_frames.
        cfg_.max_frames = std::max<size_t>(cfg_.max_frames, static_cast<size_t>(cfg_.hangover) + 1);
    }

    bool speaking() const { return speaking_; }

    void push(std::vector<float> frame, float p, double now, double partial_gap,
              const AudioCb& on_final, const AudioCb& on_partial, const ResetCb& on_reset) {
        if (!speaking_) {
            pre_roll_.push_back(std::move(frame));
            if (pre_roll_.size() > cfg_.pre_roll_n) pre_roll_.pop_front();
            run_ = p >= cfg_.on ? run_ + 1 : 0;
            if (run_ >= cfg_.min_speech) {
                speaking_ = true;
                silence_ = 0;
                ++uid_;
                frames_.assign(std::make_move_iterator(pre_roll_.begin()),
                               std::make_move_iterator(pre_roll_.end()));
                probs_.assign(frames_.size(), 1.0f);
                pre_roll_.clear();
                last_partial_ = now;
            }
            return;
        }
        frames_.push_back(std::move(frame));
        probs_.push_back(p);
        silence_ = p < cfg_.off ? silence_ + 1 : 0;
        if (silence_ >= cfg_.hangover) {
            // Keep ~130 ms of tail after speech; if every held frame since a max-length cut
            // was silence, drop it instead of sending empty audio to ASR.
            size_t sil = std::min<size_t>(silence_, frames_.size());
            size_t speech_n = frames_.size() - sil;
            if (speech_n > 0) finalize(std::min(frames_.size(), speech_n + 4), now, on_final);
            speaking_ = false;
            run_ = 0;
            silence_ = 0;
            frames_.clear();
            probs_.clear();
            if (on_reset) on_reset();
        } else if (frames_.size() >= cfg_.max_frames) {
            // Too long without a pause: cut at the quietest point of the last 3 s.
            constexpr size_t kCutWindow = 3000 / kVadFrameMs;
            size_t lo = std::max(frames_.size() > kCutWindow ? frames_.size() - kCutWindow : 0, frames_.size() / 2);
            size_t cut = lo + static_cast<size_t>(std::min_element(probs_.begin() + lo, probs_.end()) - (probs_.begin() + lo)) + 1;
            finalize(cut, now, on_final);
            // The silent run may have started before the cut; only frames still held count.
            silence_ = std::min(silence_, static_cast<int>(frames_.size()));
            ++uid_;
            last_partial_ = now;
        } else if (frames_.size() >= cfg_.min_partial && frames_.size() > static_cast<size_t>(silence_) &&
                   now - last_partial_ >= partial_gap) {
            last_partial_ = now;
            if (on_partial) on_partial(uid_, concat(frames_.size()), now);
        }
    }

private:
    std::vector<float> concat(size_t n) const {
        std::vector<float> out;
        out.reserve(n * kVadFrame);
        for (size_t i = 0; i < n; ++i) out.insert(out.end(), frames_[i].begin(), frames_[i].end());
        return out;
    }

    void finalize(size_t n, double now, const AudioCb& on_final) {
        if (on_final) on_final(uid_, concat(n), now);
        frames_.erase(frames_.begin(), frames_.begin() + n);
        probs_.erase(probs_.begin(), probs_.begin() + n);
    }

    SegmenterConfig cfg_;
    std::deque<std::vector<float>> pre_roll_;
    std::vector<std::vector<float>> frames_;
    std::vector<float> probs_;
    bool speaking_ = false;
    int run_ = 0, silence_ = 0, uid_ = 0;
    double last_partial_ = 0;
};

// ---------------------------------------------------------------- audio.cpp

// Pull-based audio source producing 16 kHz mono float chunks. read() returns false when finished.
class AudioSource {
public:
    virtual ~AudioSource() = default;
    virtual bool read(std::vector<float>& out) = 0;
};

void list_input_devices();
std::unique_ptr<AudioSource> open_microphone(const std::string& name_substring, const std::atomic<bool>& stop);
std::unique_ptr<AudioSource> open_file(const std::string& path, bool realtime, const std::atomic<bool>& stop);

// ---------------------------------------------------------------- asr.cpp

class Vad {
public:
    explicit Vad(const std::string& model_path);
    ~Vad();
    float prob(const float* frame);  // one kVadFrame window, LSTM state carried over
    void reset();
private:
    struct whisper_vad_context* ctx_ = nullptr;
};

class Asr {
public:
    Asr(const json& cfg);
    ~Asr();
    // context: recent finalized text, appended to the vocabulary prompt so short fragments
    // (a lone name) are decoded with the sentence around them in mind.
    std::string transcribe(const std::vector<float>& audio, const std::string& context = {});
    const std::string& prompt() const { return prompt_; }
private:
    struct whisper_context* ctx_ = nullptr;
    std::string language_, prompt_, vocab_line_;
    int threads_;
    float temperature_inc_;
};

void init_ggml_backends(const std::string& whisper_bin);

// ---------------------------------------------------------------- mt.cpp

class Translator {
public:
    virtual ~Translator() = default;
    virtual std::string translate(const std::string& text, const std::string& src, const std::string& tgt) = 0;
};

std::unique_ptr<Translator> make_translator(const json& tcfg);

// ---------------------------------------------------------------- net.cpp

void net_init();

// Tiny blocking HTTP/1.1 POST to a local server (used for Ollama). Returns the body.
std::string http_post_json(const std::string& url, const std::string& body, int timeout_ms);

// Serves the overlay page and pushes caption events over Server-Sent Events.
class OverlayServer {
public:
    OverlayServer(const std::string& host, int port, std::string html, std::string style_json);
    ~OverlayServer();
    void publish(const json& event);
private:
    void accept_loop();
    void handle(uintptr_t sock);
    void ping_loop();

    uintptr_t listener_;
    std::string html_, style_;
    std::mutex mu_;
    std::condition_variable handlers_cv_;
    int active_handlers_ = 0;
    std::vector<uintptr_t> clients_;
    std::atomic<bool> stop_{false};
    std::thread accept_thread_, ping_thread_;
};

// ---------------------------------------------------------------- work lane

// One worker thread. Finals run in submission order; for partials only the newest one survives.
template <typename Job>
class Lane {
public:
    using Fn = std::function<void(Job&, bool final)>;
    explicit Lane(Fn fn) : fn_(std::move(fn)), thread_([this] { run(); }) {}
    ~Lane() {
        { std::lock_guard lk(mu_); stop_ = true; }
        cv_.notify_all();
        thread_.join();
    }
    void submit(Job job, bool final) {
        {
            std::lock_guard lk(mu_);
            if (final) {
                if (partial_ && partial_->uid == job.uid) partial_.reset();
                finals_.push_back(std::move(job));
            } else {
                partial_ = std::move(job);
            }
        }
        cv_.notify_one();
    }
    // Waits until both queues are empty and the worker is idle.
    void drain() {
        std::unique_lock lk(mu_);
        idle_cv_.wait(lk, [this] { return finals_.empty() && !partial_ && !busy_; });
    }
private:
    void run() {
        for (;;) {
            Job job;
            bool final;
            {
                std::unique_lock lk(mu_);
                cv_.wait(lk, [this] { return stop_ || !finals_.empty() || partial_; });
                if (stop_) return;
                if (!finals_.empty()) { job = std::move(finals_.front()); finals_.pop_front(); final = true; }
                else { job = std::move(*partial_); partial_.reset(); final = false; }
                busy_ = true;
            }
            try { fn_(job, final); }
            catch (const std::exception& e) { log_line("worker error: %s", e.what()); }
            catch (...) { log_line("worker error: unknown exception"); }
            { std::lock_guard lk(mu_); busy_ = false; }
            idle_cv_.notify_all();
        }
    }
    Fn fn_;
    std::mutex mu_;
    std::condition_variable cv_, idle_cv_;
    std::deque<Job> finals_;
    std::optional<Job> partial_;
    bool stop_ = false, busy_ = false;
    std::thread thread_;
};

// Machine translation: M2M100 through CTranslate2 (CPU), or any Ollama chat model.
//
// app.h comes first on purpose: CTranslate2 ships an older nlohmann/json with the same include
// guard. Whichever is included first wins, and it must be ours or `json` gets a different ABI
// namespace in this file than in the rest of the program (unresolved make_translator at link).
#include "app.h"

#include <ctranslate2/translator.h>
#include <sentencepiece_processor.h>

#include <map>
#include <regex>
#include <stdexcept>

namespace {

const std::map<std::string, std::string> kLangNames = {
    {"es", "Spanish"}, {"en", "English"}, {"ja", "Japanese"}, {"ko", "Korean"}, {"zh", "Chinese"},
    {"pt", "Portuguese"}, {"fr", "French"}, {"de", "German"}, {"it", "Italian"}, {"ru", "Russian"},
};

std::string lang_name(const std::string& code) {
    auto it = kLangNames.find(code);
    return it == kLangNames.end() ? code : it->second;
}

class M2M100 final : public Translator {
public:
    explicit M2M100(const json& cfg) : beam_(cfg.value("beam_size", 2)) {
        std::string path = cfg.at("path");
        ctranslate2::models::ModelLoader loader(path);
        loader.device = ctranslate2::Device::CPU;
        loader.compute_type = ctranslate2::ComputeType::INT8;
        ctranslate2::ReplicaPoolConfig pool;
        pool.num_threads_per_replica = cfg.value("threads", 8);
        model_ = std::make_unique<ctranslate2::Translator>(loader, pool);
        auto st = sp_.Load(path + "/sentencepiece.bpe.model");
        if (!st.ok()) throw std::runtime_error("sentencepiece: " + std::string(st.message()));
    }

    std::string translate(const std::string& text, const std::string& src, const std::string& tgt) override {
        // M2M100 tends to drop sentences from multi-sentence input, so translate them as a batch.
        auto sentences = split_sentences(text);
        if (sentences.empty()) return {};
        std::vector<std::vector<std::string>> batch, prefix;
        for (auto& s : sentences) {
            std::vector<std::string> pieces;
            if (!sp_.Encode(s, &pieces).ok()) throw std::runtime_error("sentencepiece encode failed");
            pieces.insert(pieces.begin(), "__" + src + "__");
            pieces.push_back("</s>");
            batch.push_back(std::move(pieces));
            prefix.push_back({"__" + tgt + "__"});
        }
        ctranslate2::TranslationOptions opt;
        opt.beam_size = beam_;
        opt.max_decoding_length = 256;
        opt.repetition_penalty = 1.1f;
        opt.no_repeat_ngram_size = 4;
        auto results = model_->translate_batch(batch, prefix, opt);

        std::string out;
        for (size_t i = 0; i < results.size(); ++i) {
            auto toks = results[i].hypotheses.at(0);
            if (!toks.empty() && toks.front() == "__" + tgt + "__") toks.erase(toks.begin());
            std::string t;
            if (!sp_.Decode(toks, &t).ok()) throw std::runtime_error("sentencepiece decode failed");
            t = collapse_punct_runs(t);
            // Short exclamations sometimes degenerate into punctuation; keep the original then.
            if (!has_word_char(t)) t = sentences[i];
            if (!out.empty()) out += ' ';
            out += t;
        }
        return out;
    }

private:
    size_t beam_;
    std::unique_ptr<ctranslate2::Translator> model_;
    sentencepiece::SentencePieceProcessor sp_;
};

class Ollama final : public Translator {
public:
    explicit Ollama(const json& cfg)
        : url_(cfg.value("url", "http://127.0.0.1:11434")), model_(cfg.value("model", "qwen3:8b")),
          keep_alive_(cfg.value("keep_alive", json(-1))), timeout_ms_(cfg.value("timeout_ms", 3000)),
          unload_on_exit_(cfg.value("unload_on_exit", true)), note_(cfg.value("speaker_note", "")) {
        // Extra Ollama model options from the config win over the defaults, e.g. {"num_gpu": 0}
        // keeps the LLM on the CPU so the GPU stays free for Whisper and the game.
        options_.update(cfg.value("options", json::object()));
    }

    // keep_alive -1 pins the model in VRAM for the whole stream (no reload stall after a long
    // silence); hand the VRAM back when captions stop.
    ~Ollama() override {
        if (!unload_on_exit_ || !used_) return;
        try {
            http_post_json(url_ + "/api/generate", json{{"model", model_}, {"keep_alive", 0}}.dump(), 2000);
        } catch (...) {
        }
    }

    std::string translate(const std::string& text, const std::string& src, const std::string& tgt) override {
        json req = {
            {"model", model_}, {"stream", false}, {"think", false}, {"keep_alive", keep_alive_},
            {"options", options_},
            {"messages", json::array({
                {{"role", "system"},
                 {"content", "You translate a live streamer's speech from " + lang_name(src) + " to " + lang_name(tgt) +
                                 " for on-screen subtitles. Keep the casual tone and slang. Reply with the translation "
                                 "only: no quotes, notes or explanations. If it is already in " + lang_name(tgt) +
                                 ", repeat it unchanged." + (note_.empty() ? "" : " " + note_)}},
                {{"role", "user"}, {"content", "Translate to " + lang_name(tgt) + ":\n" + text}},
            })},
        };
        auto res = json::parse(http_post_json(url_ + "/api/chat", req.dump(), timeout_ms_));
        used_ = true;
        std::string out = res.at("message").at("content");
        static const std::regex think("<think>[\\s\\S]*?</think>");
        out = trim(std::regex_replace(out, think, ""));
        if (out.size() >= 2 && out.front() == '"' && out.back() == '"') out = out.substr(1, out.size() - 2);
        return out;
    }

private:
    std::string url_, model_;
    json keep_alive_;
    int timeout_ms_;
    bool unload_on_exit_, used_ = false;
    std::string note_;  // who is speaking: dialect, slang (from the config)
    json options_ = {{"temperature", 0.2}, {"num_predict", 200}};
};

}  // namespace

std::unique_ptr<Translator> make_translator(const json& tcfg) {
    std::string engine = tcfg.value("engine", "m2m100");
    if (engine == "m2m100") return std::make_unique<M2M100>(tcfg.at("m2m100"));
    if (engine == "ollama") return std::make_unique<Ollama>(tcfg.at("ollama"));
    throw std::runtime_error("unknown translation engine '" + engine + "'");
}

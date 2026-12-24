// live-captions: live speech captions with translation, shown in OBS as a browser source.
//
//   mic (WASAPI) -> Silero VAD -> whisper.cpp (GPU) -> M2M100 / Ollama -> overlay page (SSE)
//
// While you talk the growing utterance is re-transcribed every few hundred ms (partials), so the
// caption appears before you finish. When you pause it is transcribed once more (final) and locked in.
#include <windows.h>
#include <dbghelp.h>
#include <shellapi.h>
#include <tlhelp32.h>

#include <algorithm>
#include <csignal>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <regex>
#include <sstream>

#include "app.h"

namespace fs = std::filesystem;

// ---------------------------------------------------------------- util

double now_s() {
    static LARGE_INTEGER freq = [] { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return f; }();
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return double(t.QuadPart) / double(freq.QuadPart);
}

std::wstring to_wide(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

std::string to_utf8(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

// Copy of everything printed, in logs\<start time>.log: the console window is gone after a crash.
static FILE* g_log = nullptr;
static std::filesystem::path g_log_dir;

void log_line(const char* fmt, ...) {
    static std::mutex mu;
    SYSTEMTIME st;
    GetLocalTime(&st);
    char msg[4096];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    std::lock_guard lk(mu);
    std::printf("%02d:%02d:%02d %s\n", st.wHour, st.wMinute, st.wSecond, msg);
    std::fflush(stdout);
    if (g_log) {
        std::fprintf(g_log, "%02d:%02d:%02d %s\n", st.wHour, st.wMinute, st.wSecond, msg);
        std::fflush(g_log);
    }
}

namespace {

std::atomic<bool> g_stop{false};
std::atomic<bool> g_done{false};  // set once shutdown (drain, Ollama unload) has finished

// ---------------------------------------------------------------- diagnostics

std::string stamp(const char* fmt_date_time) {
    SYSTEMTIME st;
    GetLocalTime(&st);
    char buf[64];
    std::snprintf(buf, sizeof(buf), fmt_date_time, st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    return buf;
}

// Keeps the newest `keep` files with this extension in dir.
void prune(const std::filesystem::path& dir, const std::wstring& ext, size_t keep) {
    std::vector<std::filesystem::path> files;
    std::error_code ec;
    for (auto& e : std::filesystem::directory_iterator(dir, ec)) {
        if (!e.is_regular_file() || e.path().extension() != ext) continue;
        if (e.path().filename() == L"restarts.log") continue;
        files.push_back(e.path());
    }
    if (files.size() <= keep) return;
    std::sort(files.begin(), files.end());  // names start with the date, so this is oldest first
    for (size_t i = 0; i + keep < files.size(); ++i) std::filesystem::remove(files[i], ec);
}

void open_log(const std::filesystem::path& dir) {
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    g_log_dir = dir;
    prune(dir, L".log", 30);
    prune(dir, L".dmp", 5);
    g_log = _wfopen((dir / (stamp("%04d-%02d-%02d_%02d-%02d-%02d") + ".log")).wstring().c_str(), L"w");
}

void write_dump(EXCEPTION_POINTERS* ep) {
    if (g_log_dir.empty()) return;
    std::filesystem::path path = g_log_dir / (stamp("%04d-%02d-%02d_%02d-%02d-%02d") + "_crash.dmp");
    HANDLE f = CreateFileW(path.wstring().c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    MINIDUMP_EXCEPTION_INFORMATION mei{GetCurrentThreadId(), ep, FALSE};
    BOOL ok = MiniDumpWriteDump(GetCurrentProcess(), GetCurrentProcessId(), f,
                                static_cast<MINIDUMP_TYPE>(MiniDumpWithThreadInfo | MiniDumpWithIndirectlyReferencedMemory),
                                ep ? &mei : nullptr, nullptr, nullptr);
    CloseHandle(f);
    log_line(ok ? "crash dump: %s" : "crash dump failed: %s", to_utf8(path.wstring()).c_str());
}

// Hard crashes (access violation, stack overflow in a library, ...): log where, then write a dump.
LONG WINAPI on_crash(EXCEPTION_POINTERS* ep) {
    auto* rec = ep->ExceptionRecord;
    HMODULE mod = nullptr;
    wchar_t name[MAX_PATH] = L"?";
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           static_cast<LPCWSTR>(rec->ExceptionAddress), &mod))
        GetModuleFileNameW(mod, name, MAX_PATH);
    log_line("CRASH: exception 0x%08lX at %p in %s (thread %lu)", rec->ExceptionCode, rec->ExceptionAddress,
             to_utf8(std::filesystem::path(name).filename().wstring()).c_str(), GetCurrentThreadId());
    write_dump(ep);
    // Exit now with the exception code instead of handing over to Windows Error Reporting, which
    // can sit on a dialog and keep start.ps1 from restarting us.
    TerminateProcess(GetCurrentProcess(), rec->ExceptionCode);
    return EXCEPTION_EXECUTE_HANDLER;
}

const char* ctrl_name(DWORD type) {
    switch (type) {
        case CTRL_C_EVENT: return "Ctrl+C";
        case CTRL_BREAK_EVENT: return "Ctrl+Break";
        case CTRL_CLOSE_EVENT: return "console window closed";
        case CTRL_LOGOFF_EVENT: return "user logoff";
        case CTRL_SHUTDOWN_EVENT: return "system shutdown";
        default: return "unknown console event";
    }
}

BOOL WINAPI on_console_event(DWORD type) {
    log_line("stop requested: %s", ctrl_name(type));
    g_stop = true;
    // Windows ends the process as soon as this handler returns for these events: give the normal
    // shutdown (finish the line in flight, unload the Ollama model) a few seconds first.
    if (type == CTRL_CLOSE_EVENT || type == CTRL_LOGOFF_EVENT || type == CTRL_SHUTDOWN_EVENT)
        for (int i = 0; i < 45 && !g_done; ++i) Sleep(100);
    return TRUE;
}

void install_crash_handlers() {
    // No "stopped working" dialogs: a crash must end the process so start.ps1 can restart it.
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);  // abort() exits with code 3
    SetUnhandledExceptionFilter(on_crash);
    std::signal(SIGABRT, [](int) {
        log_line("CRASH: abort() called");
        write_dump(nullptr);
    });
    std::set_terminate([] {
        std::string what = "unknown";
        try {
            if (auto e = std::current_exception()) std::rethrow_exception(e);
        } catch (const std::exception& e) {
            what = e.what();
        } catch (...) {
        }
        log_line("CRASH: std::terminate (uncaught exception: %s)", what.c_str());
        std::abort();
    });
}

// All strings in this program are UTF-8; paths go through UTF-16 so accents survive.
fs::path u8path(const std::string& s) { return fs::path(to_wide(s)); }

std::string read_file(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    if (!f) throw std::runtime_error("cannot read " + p.string());
    std::stringstream ss;
    ss << f.rdbuf();
    std::string s = ss.str();
    if (s.rfind("\xEF\xBB\xBF", 0) == 0) s.erase(0, 3);  // tolerate BOMs from Notepad/PowerShell
    return s;
}

fs::path exe_dir() {
    wchar_t buf[MAX_PATH];
    GetModuleFileNameW(nullptr, buf, MAX_PATH);
    return fs::path(buf).parent_path();
}

// The exe lives in <project>/bin; config.json and overlay.html live in <project>.
fs::path default_config() {
    for (auto p : {exe_dir() / "config.json", exe_dir().parent_path() / "config.json", fs::current_path() / "config.json"})
        if (fs::exists(p)) return p;
    return "config.json";
}

// Relative paths in the config are relative to the config file, so a packaged folder can be moved.
void resolve_paths(json& cfg, const fs::path& base) {
    auto fix = [&](const char* ptr) {
        json::json_pointer p(ptr);
        if (!cfg.contains(p) || !cfg[p].is_string()) return;
        std::string s = cfg[p];
        if (!s.empty() && u8path(s).is_relative()) cfg[p] = to_utf8((base / u8path(s)).lexically_normal().wstring());
    };
    for (const char* ptr : {"/vad/model", "/asr/whisper_bin", "/asr/model", "/translation/ctranslate2_dll",
                            "/translation/m2m100/path"})
        fix(ptr);
}

// The whisper/ggml/CUDA DLLs and ctranslate2.dll live where the config says; all are delay-loaded.
void setup_dll_paths(const json& cfg) {
    std::string whisper_bin = cfg.at("asr").at("whisper_bin");
    SetDllDirectoryW(u8path(whisper_bin).wstring().c_str());
    std::string ct2 = cfg.at("translation").value("ctranslate2_dll", "");
    if (!ct2.empty() && !LoadLibraryW(u8path(ct2).wstring().c_str()))
        throw std::runtime_error("cannot load " + ct2);
}

// 16-bit mono PCM WAV, for replaying utterances through whisper-cli.
void write_wav(const fs::path& path, const std::vector<float>& audio) {
    std::ofstream f(path, std::ios::binary);
    auto u32 = [&](uint32_t v) { f.write(reinterpret_cast<const char*>(&v), 4); };
    auto u16 = [&](uint16_t v) { f.write(reinterpret_cast<const char*>(&v), 2); };
    uint32_t bytes = static_cast<uint32_t>(audio.size() * 2);
    f.write("RIFF", 4); u32(36 + bytes); f.write("WAVEfmt ", 8);
    u32(16); u16(1); u16(1); u32(kSampleRate); u32(kSampleRate * 2); u16(2); u16(16);
    f.write("data", 4); u32(bytes);
    for (float x : audio) u16(static_cast<uint16_t>(static_cast<int16_t>(std::clamp(x, -1.0f, 1.0f) * 32767.0f)));
}

// Keep caption work off the CPUs the game uses. On the 9950X3D, CPUs 0-15 are the 3D V-Cache
// chiplet that games are scheduled on; 16-31 are the other chiplet. Applies to this process and
// to every process with the given exe name (Ollama's server and its model runner).
void pin_processes(const wchar_t* exe, DWORD_PTR mask) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return;
    PROCESSENTRY32W pe{sizeof(pe)};
    for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe)) {
        if (_wcsicmp(pe.szExeFile, exe) != 0) continue;
        if (HANDLE h = OpenProcess(PROCESS_SET_INFORMATION | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pe.th32ProcessID)) {
            SetProcessAffinityMask(h, mask);
            CloseHandle(h);
        }
    }
    CloseHandle(snap);
}

DWORD_PTR parse_mask(const json& cfg) {
    std::string m = cfg.value("cpu_affinity", "");
    return m.empty() ? 0 : static_cast<DWORD_PTR>(std::stoull(m, nullptr, 16));
}

struct AsrJob { int uid = 0; std::vector<float> audio; double t_end = 0; };
struct MtJob { int uid = 0; std::string text; double t_end = 0; };

class Captioner {
public:
    Captioner(const json& cfg, OverlayServer& overlay, fs::path base_dir, fs::path save_dir)
        : cfg_(cfg), overlay_(overlay), cfg_path_dir_(std::move(base_dir)), save_dir_(std::move(save_dir)) {
        const json& t = cfg.at("translation");
        src_ = cfg.at("asr").value("language", "es");
        targets_ = t.value("targets", std::vector<std::string>{"en"});
        translate_partials_ = t.value("translate_partials", true);
        context_chars_ = cfg.at("asr").value("context_chars", 200);
        // Glossary: whole-word, case-insensitive replacements applied to the translator's input only.
        glossary_ = load_glossary(t);
        if (!glossary_.empty()) log_line("translation: %zu glossary terms", glossary_.size());
        if (!save_dir_.empty()) {
            fs::create_directories(save_dir_);
            log_line("saving utterances to %s", to_utf8(fs::absolute(save_dir_).wstring()).c_str());
        }

        double t0 = now_s();
        asr_ = std::make_unique<Asr>(cfg.at("asr"));
        log_line("asr: %s loaded in %.1f s",
                 to_utf8(u8path(cfg["asr"]["model"].get<std::string>()).filename().wstring()).c_str(), now_s() - t0);
        mt_ = make_translator(t);
        log_line("translation: %s %s -> %s", t.value("engine", "m2m100").c_str(), src_.c_str(),
                 json(targets_).dump().c_str());

        // Warm up so the first real caption is not slow.
        asr_->transcribe(std::vector<float>(kSampleRate, 0.0f));
        engine_ = t.value("engine", "m2m100");
        affinity_ = parse_mask(cfg);
        max_gpu_share_ = std::clamp(cfg.at("asr").value("partial_max_gpu_share", 0.25), 0.05, 1.0);
        if (engine_ != "m2m100" && t.value("fallback", true)) {
            // Standby for when Ollama dies, hangs or is not started: CPU only, ~0.1 s per line.
            json fb = t;
            fb["engine"] = "m2m100";
            fallback_ = make_translator(fb);
            for (auto& tg : targets_) fallback_->translate("hola", src_, tg);
            log_line("translation: m2m100 standing by as fallback");
        }
        try {
            double tw = now_s();
            for (auto& tg : targets_) mt_->translate("hola", src_, tg);
            log_line("translation: %s ready in %.1f s", engine_.c_str(), now_s() - tw);
            pin_ollama();  // the runner exists only after the first request
        } catch (const std::exception& e) {
            if (!fallback_) throw;
            primary_failed(e.what());
        }

        if (cfg.at("transcript").value("enabled", false)) {
            fs::path dir = cfg_path_dir_ / cfg["transcript"].value("dir", "transcripts");
            fs::create_directories(dir);
            SYSTEMTIME st;
            GetLocalTime(&st);
            char name[64];
            std::snprintf(name, sizeof(name), "%04d-%02d-%02d_%02d-%02d-%02d.txt", st.wYear, st.wMonth, st.wDay,
                          st.wHour, st.wMinute, st.wSecond);
            transcript_.open(dir / name, std::ios::app | std::ios::binary);
        }
        mt_lane_ = std::make_unique<Lane<MtJob>>([this](MtJob& j, bool f) { mt_job(j, f); });
        asr_lane_ = std::make_unique<Lane<AsrJob>>([this](AsrJob& j, bool f) { asr_job(j, f); });
    }

    void run(AudioSource& source, bool debug_audio) {
        const json& v = cfg_.at("vad");
        const json& a = cfg_.at("asr");
        Vad vad(v.at("model").get<std::string>());
        SegmenterConfig sc;
        sc.on = v.value("threshold", 0.5f);
        sc.off = v.value("release_threshold", 0.35f);
        sc.pre_roll_n = static_cast<size_t>(std::max(1, v.value("pre_roll_ms", 300) / kVadFrameMs));
        sc.min_speech = std::max(1, v.value("min_speech_ms", 200) / kVadFrameMs);
        sc.hangover = std::max(1, v.value("hangover_ms", 450) / kVadFrameMs);
        sc.max_frames = static_cast<size_t>(std::max(1, v.value("max_utterance_ms", 8000) / kVadFrameMs));
        sc.min_partial = static_cast<size_t>(std::max(0, a.value("min_partial_ms", 500) / kVadFrameMs));
        const double partial_every = a.value("partial_interval_ms", 600) / 1000.0;

        Segmenter seg(sc);
        std::vector<float> pending, chunk;
        double dbg_energy = 0;
        float dbg_max_p = 0;
        int dbg_frames = 0;

        auto on_final = [&](int uid, std::vector<float> audio, double now) {
            asr_lane_->submit({uid, std::move(audio), now}, true);
        };
        const bool emit_partials = should_emit_partials(cfg_);
        Segmenter::AudioCb on_partial;
        if (emit_partials) {
            on_partial = [&](int uid, std::vector<float> audio, double now) {
                asr_lane_->submit({uid, std::move(audio), now}, false);
            };
        } else {
            log_line("asr: live partials off (waiting for translation to sync lines)");
        }
        auto on_reset = [&] { vad.reset(); };

        log_line("ready, start talking (Ctrl+C to stop)");
        while (!g_stop && source.read(chunk)) {
            pending.insert(pending.end(), chunk.begin(), chunk.end());
            size_t off_ = 0;
            for (; pending.size() - off_ >= kVadFrame; off_ += kVadFrame) {
                std::vector<float> frame(pending.begin() + off_, pending.begin() + off_ + kVadFrame);
                float p = vad.prob(frame.data());
                if (debug_audio) {  // once per second: input level and best speech probability
                    for (float x : frame) dbg_energy += double(x) * x;
                    dbg_max_p = std::max(dbg_max_p, p);
                    if (++dbg_frames == 1000 / kVadFrameMs) {
                        double rms = std::sqrt(dbg_energy / (dbg_frames * kVadFrame));
                        log_line("audio: level %6.1f dBFS, max speech prob %.2f%s", 20 * std::log10(rms + 1e-9),
                                 dbg_max_p, seg.speaking() ? "  [speaking]" : "");
                        dbg_energy = 0;
                        dbg_max_p = 0;
                        dbg_frames = 0;
                    }
                }
                seg.push(std::move(frame), p, now_s(), partial_gap(partial_every), on_final, on_partial, on_reset);
            }
            pending.erase(pending.begin(), pending.begin() + off_);
        }
    }

    void drain() {
        asr_lane_->drain();
        mt_lane_->drain();
        // What captions cost the machine: ASR runs on the GPU, so asr ms is GPU time taken from
        // the game; per second of speech is the number that matters while streaming.
        double sp = speech_s_ > 0 ? speech_s_ : 1;
        log_line("stats: %.0f s speech | asr %d calls, %.1f s (%.0f ms per s of speech) | mt %d calls, %.1f s (%.0f ms per s)",
                 speech_s_, asr_calls_, asr_ms_ / 1000, asr_ms_ / sp, mt_calls_, mt_ms_ / 1000, mt_ms_ / sp);
    }

private:
    // Live-text refresh interval, stretched when the GPU is contested: a game at 100% GPU makes
    // each transcription slower, and the next partial waits until captions would have used at
    // most partial_max_gpu_share of the time. Finals are never delayed by this.
    double partial_gap(double base) {
        double gap = std::max(base, asr_cost_s_.load() / max_gpu_share_);
        bool busy = gap > base * 1.5;
        if (busy != gpu_busy_logged_) {
            gpu_busy_logged_ = busy;
            if (busy) log_line("asr: GPU busy (%.0f ms per transcription), live text every %.1f s", asr_cost_s_ * 1000, gap);
            else log_line("asr: GPU free again, live text every %.1f s", base);
        }
        return gap;
    }

    void asr_job(AsrJob& j, bool final) {
        if (!final && j.uid <= last_final_uid_) return;
        double t0 = now_s();
        // Recent speech (cleared after a long silence) gives Whisper context for short fragments.
        if (j.t_end - last_final_t_ > 30.0) context_.clear();
        std::string text = clean_transcript(asr_->transcribe(j.audio, context_));
        double asr_ms = (now_s() - t0) * 1000;
        ++asr_calls_;
        asr_ms_ += asr_ms;
        // Smoothed cost per call, normalized to a ~2 s clip so long finals do not look like contention.
        double secs = j.audio.size() / double(kSampleRate);
        double cost = asr_ms / 1000 * std::min(1.0, 2.0 / std::max(secs, 0.5));
        asr_cost_s_ = asr_cost_s_ * 0.6 + cost * 0.4;
        if (final) speech_s_ += j.audio.size() / double(kSampleRate);
        if (final) last_final_uid_ = j.uid;
        else if (j.uid <= last_final_uid_) return;
        if (final && !save_dir_.empty()) {
            char name[32];
            std::snprintf(name, sizeof(name), "%05d.wav", j.uid);
            write_wav(save_dir_ / name, j.audio);
            std::ofstream(save_dir_ / "index.tsv", std::ios::app | std::ios::binary) << name << '\t' << text << '\n';
        }
        if (text.empty()) {
            if (final && last_partial_uid_ == j.uid) overlay_.publish({{"id", j.uid}, {"final", true}, {"clear", true}});
            return;
        }
        if (!final) last_partial_uid_ = j.uid;
        overlay_.publish({{"id", j.uid}, {"final", final}, {"source", text}});
        if (final) {
            log_line("[%4.1fs audio, asr %4.0f ms] %s", j.audio.size() / double(kSampleRate), asr_ms, text.c_str());
            context_ = trim(context_ + " " + text);
            if (context_.size() > context_chars_) {  // keep the tail, cut at a word boundary
                size_t cut = context_.find(' ', context_.size() - context_chars_);
                context_ = cut == std::string::npos ? std::string{} : context_.substr(cut + 1);
            }
            last_final_t_ = j.t_end;
        }
        if (final || translate_partials_) mt_lane_->submit({j.uid, text, j.t_end}, final);
    }

    void mt_job(MtJob& j, bool final) {
        if (!final && j.uid <= last_final_uid_) return;
        double t0 = now_s();
        json target = json::object();
        std::string joined, input = apply_glossary(glossary_, j.text);
        auto whole = glossary_whole(glossary_, j.text);
        for (auto& tg : targets_) {
            std::string out = whole && tg == "en" ? *whole : translate(input, tg);
            target[tg] = out;
            joined += (joined.empty() ? "" : " | ") + out;
        }
        ++mt_calls_;
        mt_ms_ += (now_s() - t0) * 1000;
        if (!final && j.uid <= last_final_uid_) return;
        overlay_.publish({{"id", j.uid}, {"final", final}, {"source", j.text}, {"target", target}});
        if (final) {
            log_line("    -> %s   (mt %.0f ms, %.0f ms after you stopped)", joined.c_str(), (now_s() - t0) * 1000,
                     (now_s() - j.t_end) * 1000);
            if (transcript_) {
                SYSTEMTIME st;
                GetLocalTime(&st);
                char ts[16];
                std::snprintf(ts, sizeof(ts), "%02d:%02d:%02d", st.wHour, st.wMinute, st.wSecond);
                transcript_ << ts << '\t' << j.text << '\t' << joined << '\n';
                transcript_.flush();
            }
        }
    }

    // Primary engine, or the m2m100 standby while the primary is marked down. Runs on the MT lane.
    std::string translate(const std::string& text, const std::string& tgt) {
        if (fallback_ && now_s() < primary_down_until_) return fallback_->translate(text, src_, tgt);
        try {
            std::string out = mt_->translate(text, src_, tgt);
            if (primary_down_until_ > 0) {
                log_line("translation: %s is back", engine_.c_str());
                primary_down_until_ = 0;
                pin_ollama();  // a restarted Ollama (e.g. auto-update) starts unpinned
            }
            return out;
        } catch (const std::exception& e) {
            if (!fallback_) throw;
            primary_failed(e.what());
            return fallback_->translate(text, src_, tgt);
        }
    }

    void pin_ollama() {
        if (engine_ == "ollama" && affinity_) pin_processes(L"ollama.exe", affinity_);
    }

    void primary_failed(const char* why) {
        log_line("translation: %s failed (%s); using m2m100, retrying in 15 s", engine_.c_str(), why);
        primary_down_until_ = now_s() + 15.0;
    }

    const json& cfg_;
    OverlayServer& overlay_;
    fs::path cfg_path_dir_;
    std::string src_;
    std::vector<std::string> targets_;
    bool translate_partials_ = true;
    std::unique_ptr<Asr> asr_;
    std::unique_ptr<Translator> mt_, fallback_;
    std::string engine_;
    double primary_down_until_ = 0;
    DWORD_PTR affinity_ = 0;
    std::atomic<double> asr_cost_s_{0.15};
    double max_gpu_share_ = 0.25;
    bool gpu_busy_logged_ = false;  // audio thread only
    // Cost counters, each touched by one lane thread only; read after drain().
    int asr_calls_ = 0, mt_calls_ = 0;
    double asr_ms_ = 0, mt_ms_ = 0, speech_s_ = 0;
    std::ofstream transcript_;
    fs::path save_dir_;
    std::vector<GlossaryEntry> glossary_;
    std::string context_;  // touched only by the ASR lane's thread
    size_t context_chars_ = 200;
    double last_final_t_ = 0;
    int last_partial_uid_ = 0;  // ASR lane thread only
    std::atomic<int> last_final_uid_{0};
    // Declared last so the workers are joined before anything they use goes away. The ASR lane
    // feeds the MT lane, so it is declared after it and therefore joined first.
    std::unique_ptr<Lane<MtJob>> mt_lane_;
    std::unique_ptr<Lane<AsrJob>> asr_lane_;
};

void usage() {
    std::puts(
        "usage: live-captions [options]\n"
        "  --config PATH      config file (default: config.json next to bin\\)\n"
        "  --list-devices     list WASAPI microphones and exit\n"
        "  --file PATH        caption an audio/video file instead of the mic (needs ffmpeg)\n"
        "  --fast             with --file: do not wait in real time\n"
        "  --engine NAME      translation engine override: m2m100 | ollama\n"
        "  --lang CODE        spoken language override (e.g. es)\n"
        "  --to CODES         target languages override, comma separated (e.g. en,ja)\n"
        "  --bench-mt TEXT    time the translator on TEXT and exit\n"
        "  --debug-audio      log input level and VAD speech probability every second\n"
        "  --save-utterances DIR  write every finished utterance as a WAV (+ index.tsv) to DIR\n"
        "  --crash-test KIND  crash on purpose 5 s after start (av | abort | throw), to test logs and restarts");
}

// Deliberate failures for --crash-test, from a worker thread like a real one would be.
void start_crash_test(const std::string& kind) {
    std::thread([kind] {
        Sleep(5000);
        log_line("crash test: %s", kind.c_str());
        if (kind == "av") *static_cast<volatile int*>(nullptr) = 0;
        else if (kind == "abort") std::abort();
        else throw std::runtime_error("crash test");
    }).detach();
}

}  // namespace

int main() {
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCtrlHandler(on_console_event, TRUE);

    // main()'s argv is in the ANSI code page; take the UTF-16 command line and convert to UTF-8.
    int argc = 0;
    wchar_t** wargv = CommandLineToArgvW(GetCommandLineW(), &argc);
    std::vector<std::string> argv(argc);
    for (int i = 0; i < argc; ++i) argv[i] = to_utf8(wargv[i]);
    LocalFree(wargv);

    fs::path config_path, save_dir;
    std::string file, engine, lang, to, bench, crash_test;
    bool fast = false, debug_audio = false;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto next = [&]() -> std::string {
            if (i + 1 >= argc) { usage(); std::exit(2); }
            return argv[++i];
        };
        if (a == "--config") config_path = u8path(next());
        else if (a == "--list-devices") { list_input_devices(); return 0; }
        else if (a == "--file") file = next();
        else if (a == "--fast") fast = true;
        else if (a == "--engine") engine = next();
        else if (a == "--lang") lang = next();
        else if (a == "--to") to = next();
        else if (a == "--bench-mt") bench = next();
        else if (a == "--debug-audio") debug_audio = true;
        else if (a == "--save-utterances") save_dir = u8path(next());
        else if (a == "--crash-test") crash_test = next();
        else { usage(); return a == "--help" || a == "-h" ? 0 : 2; }
    }

    try {
        if (config_path.empty()) config_path = default_config();
        json cfg = json::parse(read_file(config_path));
        fs::path base = fs::absolute(config_path).parent_path();
        resolve_paths(cfg, base);
        if (!engine.empty()) cfg["translation"]["engine"] = engine;
        if (!lang.empty()) cfg["asr"]["language"] = lang;
        if (!to.empty()) {
            std::vector<std::string> list;
            std::stringstream ss(to);
            for (std::string t; std::getline(ss, t, ',');) if (!t.empty()) list.push_back(t);
            cfg["translation"]["targets"] = list;
        }

        setup_dll_paths(cfg);
        net_init();
        if (DWORD_PTR mask = parse_mask(cfg)) {  // before any worker thread exists
            SetProcessAffinityMask(GetCurrentProcess(), mask);
            log_line("cpu: pinned to affinity mask 0x%llX (game keeps the other CPUs)", static_cast<unsigned long long>(mask));
        }

        if (!bench.empty()) {  // translation latency only, no audio/GPU involved
            auto mt = make_translator(cfg.at("translation"));
            auto glossary = load_glossary(cfg.at("translation"));
            if (auto whole = glossary_whole(glossary, bench)) { log_line("glossary  %s", whole->c_str()); return 0; }
            bench = apply_glossary(glossary, bench);
            std::string src = cfg["asr"].value("language", "es");
            for (auto& tg : cfg["translation"].value("targets", std::vector<std::string>{"en"})) {
                mt->translate("hola", src, tg);
                for (int i = 0; i < 5; ++i) {
                    double t0 = now_s();
                    std::string out = mt->translate(bench, src, tg);
                    log_line("%5.0f ms  %s", (now_s() - t0) * 1000, out.c_str());
                }
            }
            return 0;
        }
        open_log(base / "logs");
        install_crash_handlers();
        log_line("log: %s", to_utf8(fs::absolute(base / "logs").wstring()).c_str());
        init_ggml_backends(cfg["asr"]["whisper_bin"]);

        const json& o = cfg.at("overlay");
        OverlayServer overlay(o.value("host", "127.0.0.1"), o.value("port", 47900), read_file(base / "overlay.html"),
                              o.dump());
        log_line("overlay: http://%s:%d/  (OBS browser source)", o.value("host", "127.0.0.1").c_str(),
                 o.value("port", 47900));

        Captioner cap(cfg, overlay, base, save_dir);
        auto source = file.empty() ? open_microphone(cfg.at("audio").value("device", ""), g_stop)
                                   : open_file(file, !fast, g_stop);
        if (!crash_test.empty()) start_crash_test(crash_test);
        cap.run(*source, debug_audio);
        if (!g_stop) log_line("audio source ended");
        cap.drain();
        log_line("stopped");
    } catch (const std::exception& e) {
        log_line("error: %s", e.what());
        g_done = true;
        return 1;
    } catch (...) {
        log_line("error: unknown exception");
        g_done = true;
        return 1;
    }
    g_done = true;
    return 0;
}

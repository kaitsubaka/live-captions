// Audio sources: WASAPI microphone through miniaudio, or any media file through ffmpeg.
#define MINIAUDIO_IMPLEMENTATION
#define MA_NO_DECODING
#define MA_NO_ENCODING
#define MA_NO_GENERATION
#define MA_NO_RESOURCE_MANAGER
#define MA_NO_NODE_GRAPH
#define MA_NO_ENGINE
#include "miniaudio.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <stdexcept>

#include "app.h"

namespace {

std::string lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

struct WasapiContext {
    ma_context ctx{};
    WasapiContext() {
        ma_backend backends[] = {ma_backend_wasapi};
        if (ma_context_init(backends, 1, nullptr, &ctx) != MA_SUCCESS) throw std::runtime_error("WASAPI init failed");
    }
    ~WasapiContext() { ma_context_uninit(&ctx); }
    std::vector<ma_device_info> captures() {
        ma_device_info* caps = nullptr;
        ma_uint32 n = 0;
        if (ma_context_get_devices(&ctx, nullptr, nullptr, &caps, &n) != MA_SUCCESS) return {};
        return {caps, caps + n};
    }
};

class Microphone final : public AudioSource {
public:
    Microphone(const std::string& name, const std::atomic<bool>& stop) : stop_(stop) {
        name_ = name;
        open();  // the first open must succeed; later reopens just retry
    }
    ~Microphone() override { close(); }

    bool read(std::vector<float>& out) override {
        std::unique_lock lk(mu_);
        while (buf_.empty()) {
            if (stop_) return false;
            cv_.wait_for(lk, std::chrono::milliseconds(200));
            // WASAPI streams die silently when a virtual device (NVIDIA Broadcast) restarts or
            // changes format: callbacks just stop. Even a silent mic delivers zeros every 20 ms.
            if (buf_.empty() && now_s() - last_callback_ > 2.0) {
                lk.unlock();  // the callback takes mu_, and uninit waits for the callback thread
                reopen();
                lk.lock();
            }
        }
        out.clear();
        out.swap(buf_);
        return true;
    }

private:
    void open() {
        auto devices = wasapi_.captures();
        auto it = std::find_if(devices.begin(), devices.end(),
                               [&](const ma_device_info& d) {
                                   if (name_.empty()) return d.isDefault != 0;  // the Windows default microphone
                                   return lower(d.name).find(lower(name_)) != std::string::npos;
                               });
        if (it == devices.end() && name_.empty()) throw std::runtime_error("no default microphone in Windows");
        if (it == devices.end()) throw std::runtime_error("no WASAPI input matching '" + name_ + "' (try --list-devices)");
        device_id_ = it->id;

        // miniaudio does the downmix and the 48k -> 16k resampling (linear + low-pass) for us.
        ma_device_config dc = ma_device_config_init(ma_device_type_capture);
        dc.capture.pDeviceID = &device_id_;
        dc.capture.format = ma_format_f32;
        dc.capture.channels = 1;
        dc.sampleRate = kSampleRate;
        dc.periodSizeInMilliseconds = 20;
        dc.dataCallback = [](ma_device* dev, void*, const void* input, ma_uint32 frames) {
            if (!input || frames == 0) return;
            auto* self = static_cast<Microphone*>(dev->pUserData);
            auto* in = static_cast<const float*>(input);
            self->last_callback_ = now_s();
            {
                std::lock_guard lk(self->mu_);
                if (self->buf_.size() < kSampleRate * 30) self->buf_.insert(self->buf_.end(), in, in + frames);
            }
            self->cv_.notify_one();
        };
        dc.pUserData = this;
        if (ma_device_init(&wasapi_.ctx, &dc, &device_) != MA_SUCCESS) throw std::runtime_error("cannot open " + std::string(it->name));
        open_ = true;
        last_callback_ = now_s();
        if (ma_device_start(&device_) != MA_SUCCESS) {
            close();
            throw std::runtime_error("cannot start " + std::string(it->name));
        }
        log_line("mic: %s (device %u Hz -> %d Hz mono)", it->name, device_.capture.internalSampleRate, kSampleRate);
    }

    void close() {
        if (open_) ma_device_uninit(&device_);
        open_ = false;
    }

    void reopen() {
        log_line("mic: no audio for 2 s, reopening %s", name_.empty() ? "the default microphone" : name_.c_str());
        close();
        try {
            open();
        } catch (const std::exception& e) {
            log_line("mic: %s (retrying)", e.what());
            last_callback_ = now_s();  // retry again in 2 s
        }
    }

    WasapiContext wasapi_;
    std::string name_;
    ma_device_id device_id_{};
    ma_device device_{};
    bool open_ = false;
    std::atomic<double> last_callback_{0};
    const std::atomic<bool>& stop_;
    std::mutex mu_;
    std::condition_variable cv_;
    std::vector<float> buf_;
};

class FileSource final : public AudioSource {
public:
    FileSource(const std::string& path, bool realtime, const std::atomic<bool>& stop) : realtime_(realtime), stop_(stop) {
        std::wstring cmd = L"ffmpeg -hide_banner -loglevel error -i \"" + to_wide(path) + L"\" -f f32le -ac 1 -ar 16000 -";
        FILE* p = _wpopen(cmd.c_str(), L"rb");
        if (!p) throw std::runtime_error("cannot run ffmpeg");
        float tmp[4096];
        size_t n;
        while ((n = fread(tmp, sizeof(float), 4096, p)) > 0) audio_.insert(audio_.end(), tmp, tmp + n);
        if (_pclose(p) != 0 || audio_.empty()) throw std::runtime_error("ffmpeg could not decode " + path);
        log_line("file: %s (%.1f s)", path.c_str(), audio_.size() / double(kSampleRate));
        audio_.insert(audio_.end(), kSampleRate * 2, 0.0f);  // trailing silence closes the last utterance
        t0_ = now_s();
    }
    bool read(std::vector<float>& out) override {
        constexpr size_t step = kSampleRate / 50;  // 20 ms
        if (stop_ || pos_ >= audio_.size()) return false;
        if (realtime_) {
            double due = t0_ + double(pos_) / kSampleRate - now_s();
            if (due > 0) std::this_thread::sleep_for(std::chrono::duration<double>(due));
        }
        size_t n = std::min(step, audio_.size() - pos_);
        out.assign(audio_.begin() + pos_, audio_.begin() + pos_ + n);
        pos_ += n;
        return true;
    }
private:
    std::vector<float> audio_;
    size_t pos_ = 0;
    double t0_ = 0;
    bool realtime_;
    const std::atomic<bool>& stop_;
};

}  // namespace

void list_input_devices() {
    WasapiContext w;
    for (auto& d : w.captures()) std::printf("  %s%s\n", d.name, d.isDefault ? "  (default)" : "");
}

std::unique_ptr<AudioSource> open_microphone(const std::string& name, const std::atomic<bool>& stop) {
    return std::make_unique<Microphone>(name, stop);
}

std::unique_ptr<AudioSource> open_file(const std::string& path, bool realtime, const std::atomic<bool>& stop) {
    return std::make_unique<FileSource>(path, realtime, stop);
}

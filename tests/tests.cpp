// Unit tests for live-captions: VAD segmenter, text/glossary helpers, Lane, and OverlayServer.
#include <winsock2.h>
#include <ws2tcpip.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "app.h"

void log_line(const char*, ...) {}

namespace {

int g_failures = 0;

void check(bool cond, const char* expr, int line) {
    if (!cond) {
        std::fprintf(stderr, "FAIL line %d: %s\n", line, expr);
        ++g_failures;
    }
}

#define CHECK(expr) check((expr), #expr, __LINE__)

std::vector<float> make_frame(float v = 0.1f) { return std::vector<float>(kVadFrame, v); }

void test_segmenter_max_cut_then_immediate_silence() {
    // Exact config.json defaults that triggered "error: vector too long" on Dec 9-10.
    SegmenterConfig sc;
    sc.on = 0.5f;
    sc.off = 0.35f;
    sc.pre_roll_n = 300 / kVadFrameMs;     // 9
    sc.min_speech = 200 / kVadFrameMs;     // 6
    sc.hangover = 450 / kVadFrameMs;       // 14
    sc.max_frames = 8000 / kVadFrameMs;    // 250
    sc.min_partial = 500 / kVadFrameMs;    // 15

    // Test every silent tail length from 0 to hangover-1 right before hitting max_frames.
    for (int pre_sil = 0; pre_sil < sc.hangover; ++pre_sil) {
        Segmenter seg(sc);
        std::vector<std::pair<int, size_t>> finals;
        std::vector<std::pair<int, size_t>> partials;
        int resets = 0;

        auto on_final = [&](int uid, std::vector<float> audio, double) {
            finals.emplace_back(uid, audio.size() / kVadFrame);
        };
        auto on_partial = [&](int uid, std::vector<float> audio, double) {
            partials.emplace_back(uid, audio.size() / kVadFrame);
        };
        auto on_reset = [&] { ++resets; };

        double t = 0.0;
        auto step = [&](float p) {
            seg.push(make_frame(p), p, t, 1.0, on_final, on_partial, on_reset);
            t += kVadFrameMs / 1000.0;
        };

        // Enter speaking state (6 speech frames -> frames_.size() == 6).
        for (int i = 0; i < sc.min_speech; ++i) step(0.9f);
        CHECK(seg.speaking());

        // Fill up to max_frames (250) with speech followed by pre_sil silent frames.
        int remaining = static_cast<int>(sc.max_frames) - sc.min_speech;
        int speech_more = remaining - pre_sil;
        for (int i = 0; i < speech_more; ++i) step(0.9f);
        // Make the last speech frame slightly lower when pre_sil == 0 so cut is at the end.
        for (int i = 0; i < pre_sil; ++i) step(0.05f - 0.001f * i);

        // max_frames cut should have emitted exactly 1 final (uid 1).
        CHECK(finals.size() == 1);
        CHECK(finals[0].first == 1);

        // Now go completely silent past hangover.
        size_t partials_before_sil = partials.size();
        for (int i = 0; i < sc.hangover + 5; ++i) step(0.01f);

        CHECK(!seg.speaking());
        CHECK(resets == 1);
        // Because all frames left after the cut were silent (or empty), no second pure-silence
        // utterance or partial should be emitted for uid 2.
        if (pre_sil > 0) {
            CHECK(finals.size() == 1);
            CHECK(partials.size() == partials_before_sil);
        }
    }
}

void test_segmenter_max_cut_keeps_trailing_speech() {
    SegmenterConfig sc;
    sc.pre_roll_n = 9;
    sc.min_speech = 6;
    sc.hangover = 14;
    sc.max_frames = 250;
    sc.min_partial = 15;

    Segmenter seg(sc);
    std::vector<std::pair<int, size_t>> finals;
    int resets = 0;
    double t = 0.0;
    auto step = [&](float p) {
        seg.push(make_frame(p), p, t, 1.0,
                 [&](int uid, std::vector<float> a, double) { finals.emplace_back(uid, a.size() / kVadFrame); },
                 nullptr, [&] { ++resets; });
        t += kVadFrameMs / 1000.0;
    };

    // Enter speaking (6 frames).
    for (int i = 0; i < 6; ++i) step(0.9f);
    // Speech frames up to 200, dip at frame 200 (index 199), then 50 more speech frames.
    for (int i = 6; i < 199; ++i) step(0.85f);
    step(0.40f);  // quietest point in the last 3 s (>= off so silence stays 0)
    for (int i = 200; i < 250; ++i) step(0.9f);

    CHECK(finals.size() == 1);
    CHECK(finals[0].first == 1);
    CHECK(finals[0].second == 200);

    // 50 speech frames remain for uid 2; now go silent through hangover.
    for (int i = 0; i < 14; ++i) step(0.05f);
    CHECK(!seg.speaking());
    CHECK(resets == 1);
    CHECK(finals.size() == 2);
    CHECK(finals[1].first == 2);
    CHECK(finals[1].second == 50 + 4);  // remaining speech + 4 tail frames
}

void test_segmenter_small_max_frames_no_underflow() {
    for (size_t mf : {size_t{1}, size_t{10}, size_t{50}}) {
        SegmenterConfig sc;
        sc.pre_roll_n = 4;
        sc.min_speech = 2;
        sc.hangover = 4;
        sc.max_frames = mf;
        sc.min_partial = 2;

        Segmenter seg(sc);
        int finals = 0;
        double t = 0.0;
        for (int i = 0; i < 80; ++i) {
            float p = (i < 60) ? 0.9f : 0.05f;
            seg.push(make_frame(p), p, t, 0.2,
                     [&](int, std::vector<float> a, double) {
                         CHECK(!a.empty());
                         CHECK(a.size() % kVadFrame == 0);
                         ++finals;
                     },
                     nullptr, nullptr);
            t += kVadFrameMs / 1000.0;
        }
        CHECK(finals >= 1);
        CHECK(!seg.speaking());
    }
}

void test_glossary_and_text() {
    json tcfg = {
        {"glossary", {
            {"neta", "for real"},
            {"la neta", "honestly"},
            {"ajá", "yeah"},
            {"qué pena", "sorry"},
            {"lana", "$100"},
            {"", "ignored"},
        }},
    };
    auto g = load_glossary(tcfg);

    // UTF-8 boundary regression: 'á' (C3 A1) must NOT act like '¡' (C2 A1) word boundary!
    CHECK(apply_glossary(g, "estáneta") == "estáneta");
    CHECK(apply_glossary(g, "¡Neta!") == "¡for real!");
    CHECK(apply_glossary(g, "La neta sí") == "Honestly sí");
    CHECK(apply_glossary(g, "QUÉ PENA, bro") == "Sorry, bro");
    // Literal '$' in replacement must survive regex_replace intact.
    CHECK(apply_glossary(g, "quiero lana.") == "quiero $100.");

    // Whole-phrase glossary matching with mixed leading ¡¿ / ¿¡.
    auto w1 = glossary_whole(g, "¡¿Ajá?!");
    CHECK(w1.has_value() && *w1 == "Yeah?!");
    auto w2 = glossary_whole(g, "¿¡AJÁ!?");
    CHECK(w2.has_value() && *w2 == "Yeah!?");
    CHECK(!glossary_whole(g, "ajá pero no").has_value());

    // clean_transcript & repeat collapse.
    CHECK(clean_transcript("[Música] Hola (risas) mundo").compare("Hola mundo") == 0);
    CHECK(clean_transcript("Gracias.").empty());
    CHECK(clean_transcript("¿Qué? ¿Qué? ¿Qué? ¿Qué?") == "¿Qué?");
    CHECK(clean_transcript("no, no") == "no, no");

    // Sentence split & punctuation collapse.
    auto sents = split_sentences("Hola! ¿Todo bien? Sí.");
    CHECK(sents.size() == 3);
    CHECK(collapse_punct_runs("¡ ¡ Hola ! ! !") == "¡ Hola !");

    // Non-Latin detection and malformed UTF-8 safety.
    CHECK(!has_non_latin_letters("¡Hola, ñandú! 😀"));
    CHECK(has_non_latin_letters("Hola привет"));
    CHECK(has_non_latin_letters("こんにちは"));
    std::string bad_utf8 = "\xC3""abc";  // truncated 2-byte sequence followed by ASCII
    CHECK(has_word_char(bad_utf8));
    CHECK(!has_non_latin_letters(bad_utf8));
}

void test_lane_ordering() {
    std::vector<std::pair<int, bool>> seen;
    std::mutex mu;
    struct Job { int uid; };
    {
        Lane<Job> lane([&](Job& j, bool final) {
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
            std::lock_guard lk(mu);
            seen.emplace_back(j.uid, final);
        });
        lane.submit({1}, false);
        lane.submit({1}, true);   // supersedes partial 1 if still queued
        lane.submit({2}, true);
        lane.submit({3}, true);
        lane.drain();
    }
    std::vector<int> finals;
    for (auto& [uid, f] : seen)
        if (f) finals.push_back(uid);
    CHECK((finals == std::vector<int>{1, 2, 3}));
}

SOCKET connect_local(int port) {
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<u_short>(port));
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    if (connect(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        closesocket(s);
        return INVALID_SOCKET;
    }
    DWORD tmo = 2000;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tmo), sizeof(tmo));
    return s;
}

void test_overlay_server() {
    net_init();

    // Invalid host must throw instead of silently binding 0.0.0.0.
    bool threw = false;
    try {
        OverlayServer bad("not-an-ip", 47992, "<html/>", "{}");
    } catch (const std::exception&) {
        threw = true;
    }
    CHECK(threw);

    const int port = 47991;
    SOCKET idle = INVALID_SOCKET;
    SOCKET sse = INVALID_SOCKET;
    auto t0 = std::chrono::steady_clock::now();
    {
        OverlayServer srv("127.0.0.1", port, "<h1>ok</h1>", "{\"a\":1}");

        // Normal HTTP GET /style.json
        SOCKET c = connect_local(port);
        CHECK(c != INVALID_SOCKET);
        const char* req = "GET /style.json HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n";
        send(c, req, static_cast<int>(std::strlen(req)), 0);
        char buf[1024];
        std::string resp;
        for (int n; (n = recv(c, buf, sizeof(buf), 0)) > 0;) resp.append(buf, n);
        closesocket(c);
        CHECK(resp.find("200 OK") != std::string::npos);
        CHECK(resp.find("{\"a\":1}") != std::string::npos);

        // SSE client receives published event
        sse = connect_local(port);
        CHECK(sse != INVALID_SOCKET);
        const char* ereq = "GET /events HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n";
        send(sse, ereq, static_cast<int>(std::strlen(ereq)), 0);
        std::string hdr;
        while (hdr.find("\r\n\r\n") == std::string::npos) {
            int n = recv(sse, buf, sizeof(buf), 0);
            if (n <= 0) break;
            hdr.append(buf, n);
        }
        CHECK(hdr.find("text/event-stream") != std::string::npos);
        srv.publish({{"id", 1}, {"final", true}, {"source", "hola"}});
        int n = recv(sse, buf, sizeof(buf), 0);
        std::string ev = n > 0 ? std::string(buf, n) : std::string{};
        CHECK(ev.find("\"source\":\"hola\"") != std::string::npos);

        // Idle client that sends nothing must not block or UAF during ~OverlayServer()
        idle = connect_local(port);
        CHECK(idle != INVALID_SOCKET);
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        t0 = std::chrono::steady_clock::now();
    }
    auto dt_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    CHECK(dt_ms < 1500);
    if (idle != INVALID_SOCKET) closesocket(idle);
    if (sse != INVALID_SOCKET) closesocket(sse);
}

void test_should_emit_partials() {
    // Default synced translation config (translate_partials false, target visible, sync_lines true): no partials.
    json cfg = {
        {"translation", {{"targets", {"en"}}, {"translate_partials", false}}},
        {"overlay", {{"sync_lines", true}, {"target", {{"visible", true}}}}},
    };
    CHECK(!should_emit_partials(cfg));

    // Omitting sync_lines defaults to true.
    json cfg_default = {
        {"translation", {{"targets", {"en"}}, {"translate_partials", false}}},
        {"overlay", {{"target", {{"visible", true}}}}},
    };
    CHECK(!should_emit_partials(cfg_default));

    // Unsynced overlay needs live source partials.
    cfg["overlay"]["sync_lines"] = false;
    CHECK(should_emit_partials(cfg));

    // Source-only overlay (target hidden) needs live source partials even when sync_lines is true.
    cfg["overlay"]["sync_lines"] = true;
    cfg["overlay"]["target"]["visible"] = false;
    CHECK(should_emit_partials(cfg));

    // Explicit translate_partials re-enables partials.
    cfg["overlay"]["target"]["visible"] = true;
    cfg["translation"]["translate_partials"] = true;
    CHECK(should_emit_partials(cfg));

    // No translation targets means source-only partials.
    cfg["translation"]["translate_partials"] = false;
    cfg["translation"]["targets"] = json::array();
    CHECK(should_emit_partials(cfg));
}

}  // namespace

int main() {
    test_segmenter_max_cut_then_immediate_silence();
    test_segmenter_max_cut_keeps_trailing_speech();
    test_segmenter_small_max_frames_no_underflow();
    test_glossary_and_text();
    test_lane_ordering();
    test_overlay_server();
    test_should_emit_partials();
    if (g_failures == 0) {
        std::puts("ALL TESTS PASSED");
        return 0;
    }
    std::fprintf(stderr, "%d test(s) failed\n", g_failures);
    return 1;
}

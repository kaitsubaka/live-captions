// UTF-8 text helpers for transcripts and translations.
#include <algorithm>
#include <cctype>
#include <cstring>
#include <map>
#include <regex>
#include <sstream>

#include "app.h"

namespace {

// Decodes one UTF-8 code point starting at s[i]; advances i. Invalid bytes map to U+FFFD.
uint32_t next_cp(const std::string& s, size_t& i) {
    auto b = static_cast<unsigned char>(s[i]);
    int len = b < 0x80 ? 1 : (b >> 5) == 0x6 ? 2 : (b >> 4) == 0xE ? 3 : (b >> 3) == 0x1E ? 4 : 0;
    if (len == 0 || i + len > s.size()) { ++i; return 0xFFFD; }
    for (int k = 1; k < len; ++k)
        if ((static_cast<unsigned char>(s[i + k]) & 0xC0) != 0x80) { ++i; return 0xFFFD; }
    uint32_t cp = len == 1 ? b : len == 2 ? (b & 0x1F) : len == 3 ? (b & 0x0F) : (b & 0x07);
    for (int k = 1; k < len; ++k) cp = (cp << 6) | (static_cast<unsigned char>(s[i + k]) & 0x3F);
    i += len;
    return cp;
}

bool is_space(uint32_t cp) { return cp == ' ' || cp == '\t' || cp == '\n' || cp == '\r' || cp == 0xA0; }

bool is_punct(uint32_t cp) {
    return cp == '!' || cp == '?' || cp == '.' || cp == ',' || cp == 0xA1 /* ¡ */ || cp == 0xBF /* ¿ */ ||
           cp == 0x2026 /* … */;
}

bool is_word_cp(uint32_t cp) {
    if (cp < 0x80) return std::isalnum(static_cast<int>(cp)) != 0;
    if (cp == 0xD7 || cp == 0xF7 || cp == 0xFFFD) return false;
    if (cp >= 0x2000 && cp <= 0x206F) return false;  // general punctuation block
    if (cp >= 0x3000 && cp <= 0x303F) return false;  // CJK punctuation
    return cp >= 0xC0;
}

// Phrases Whisper tends to invent on silence or noise (mostly learned from subtitled YouTube).
const std::regex& hallucination_re() {
    static const std::regex re(
        "amara\\.org|subt(i|í)tulos? (realizados|por|hechos)|gracias por ver|suscr(i|í)bete|"
        "thanks for watching|^\\W*(gracias|thank you|you|bye)\\W*$|^\\W*(m(u|ú)sica|music)\\W*$|^\\W*(m+-?h?m+|mm+-?hm+)\\W*$",
        std::regex::icase | std::regex::ECMAScript);
    return re;
}

}  // namespace

std::string trim(const std::string& s) {
    size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return {};
    size_t b = s.find_last_not_of(" \t\r\n");
    return s.substr(a, b - a + 1);
}

bool has_non_latin_letters(const std::string& text) {
    for (size_t i = 0; i < text.size();) {
        uint32_t cp = next_cp(text, i);
        // Greek, Cyrillic, Hebrew, Arabic, Indic, CJK, Hangul...; skip punctuation and symbol blocks.
        if (cp >= 0x370 && !(cp >= 0x2000 && cp <= 0x2BFF) && !(cp >= 0x3000 && cp <= 0x303F) &&
            cp != 0xFFFD && !(cp >= 0xFE00 && cp <= 0xFE0F) && !(cp >= 0x1F000 && cp <= 0x1FAFF))
            return true;
    }
    return false;
}

bool has_word_char(const std::string& text) {
    for (size_t i = 0; i < text.size();)
        if (is_word_cp(next_cp(text, i))) return true;
    return false;
}

// "¿Qué? ¿Qué? ¿Qué? ¿Qué?" -> "¿Qué?": any run of 1-8 words repeated 3+ times back to back is
// a decoder loop, not speech ("no, no" and "hola, hola, hola" said on purpose survive as up to two
// copies). Words are compared as written, punctuation included.
std::string collapse_repeats(const std::string& text) {
    std::vector<std::string> w;
    std::istringstream ss(text);
    for (std::string x; ss >> x;) w.push_back(x);
    for (size_t n = 1; n <= 8; ++n) {
        std::vector<std::string> out;
        for (size_t i = 0; i < w.size();) {
            size_t reps = 1;
            while (i + (reps + 1) * n <= w.size() &&
                   std::equal(w.begin() + i, w.begin() + i + n, w.begin() + i + reps * n))
                ++reps;
            if (reps >= 3) {
                out.insert(out.end(), w.begin() + i, w.begin() + i + n);
                i += reps * n;
            } else {
                out.push_back(w[i++]);
            }
        }
        w.swap(out);
    }
    std::string r;
    for (auto& x : w) r += (r.empty() ? "" : " ") + x;
    return r;
}

std::string clean_transcript(const std::string& text) {
    // Drop [Música], (risas), *aplausos* style tags, then squeeze whitespace.
    static const std::regex tags("\\[[^\\]]*\\]|\\([^)]*\\)|\\*[^*]*\\*");
    static const std::regex spaces("\\s+");
    std::string t = std::regex_replace(text, tags, " ");
    t = collapse_repeats(trim(std::regex_replace(t, spaces, " ")));
    if (!has_word_char(t) || std::regex_search(t, hallucination_re())) return {};
    return t;
}

std::vector<std::string> split_sentences(const std::string& text) {
    std::vector<std::string> out;
    std::string cur;
    uint32_t prev = 0;
    for (size_t i = 0; i < text.size();) {
        size_t start = i;
        uint32_t cp = next_cp(text, i);
        if (is_space(cp) && (prev == '.' || prev == '!' || prev == '?' || prev == 0x2026)) {
            if (!trim(cur).empty()) out.push_back(trim(cur));
            cur.clear();
        } else {
            cur.append(text, start, i - start);
        }
        prev = cp;
    }
    if (!trim(cur).empty()) out.push_back(trim(cur));
    return out;
}

std::string collapse_punct_runs(const std::string& text) {
    std::string out;
    uint32_t last_punct = 0;  // last emitted punctuation, kept while only spaces follow it
    std::string pending_space;
    for (size_t i = 0; i < text.size();) {
        size_t start = i;
        uint32_t cp = next_cp(text, i);
        if (is_space(cp)) { pending_space.append(text, start, i - start); continue; }
        if (is_punct(cp) && cp == last_punct) { pending_space.clear(); continue; }
        out += pending_space;
        pending_space.clear();
        out.append(text, start, i - start);
        last_punct = is_punct(cp) ? cp : 0;
    }
    return trim(out);
}

// Lowercase ASCII plus the Latin-1 capitals (Á É Í Ó Ú Ñ ...: UTF-8 C3 80-9E -> C3 A0-BE).
std::string utf8_lower(std::string s) {
    for (size_t i = 0; i < s.size(); ++i) {
        unsigned char c = s[i];
        if (c < 0x80) s[i] = static_cast<char>(std::tolower(c));
        else if (c == 0xC3 && i + 1 < s.size() && (unsigned char)s[i + 1] >= 0x80 && (unsigned char)s[i + 1] <= 0x9E &&
                 (unsigned char)s[i + 1] != 0x97) {
            ++i;
            s[i] = static_cast<char>((unsigned char)s[i] + 0x20);
        }
    }
    return s;
}

std::vector<GlossaryEntry> load_glossary(const json& translation) {
    // Longest phrases first, so "dale like" wins over a shorter key inside it.
    std::vector<std::pair<std::string, std::string>> terms;
    for (auto& [from, to] : translation.value("glossary", json::object()).get<std::map<std::string, std::string>>())
        if (!from.empty()) terms.emplace_back(from, to);
    std::stable_sort(terms.begin(), terms.end(), [](auto& a, auto& b) { return a.first.size() > b.first.size(); });
    std::vector<GlossaryEntry> out;
    for (auto& [from, to] : terms) {
        std::string esc = std::regex_replace(utf8_lower(from), std::regex(R"([.^$|()\[\]{}*+?\\])"), R"(\$&)");
        // icase only folds ASCII: let each accented letter match its capital too.
        for (auto [lo, up] : {std::pair{"á", "Á"}, {"é", "É"}, {"í", "Í"}, {"ó", "Ó"}, {"ú", "Ú"}, {"ñ", "Ñ"}, {"ü", "Ü"}})
            esc = std::regex_replace(esc, std::regex(lo), std::string("(?:") + lo + "|" + up + ")");
        // Word boundaries by hand: \b does not know that UTF-8 accented letters are letters, and
        // multi-byte ¿/¡ must be alternations (not inside [...], where 0xA1 would match the 2nd byte of á).
        out.push_back({std::regex("(^|[\\s.,;:!?\"'()-]|¿|¡)" + esc + "(?=$|[\\s.,;:!?\"'()-])", std::regex::icase),
                       utf8_lower(from), to});
    }
    return out;
}

std::string apply_glossary(const std::vector<GlossaryEntry>& glossary, std::string text) {
    bool cap = !text.empty() && std::isupper(static_cast<unsigned char>(text[0]));
    for (auto& g : glossary) {
        std::string repl = "$1";
        for (char c : g.to) {
            if (c == '$') repl += "$$";
            else repl += c;
        }
        text = std::regex_replace(text, g.re, repl);
    }
    if (cap && std::islower(static_cast<unsigned char>(text[0])))  // "Marica, ..." -> "Bro, ..."
        text[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(text[0])));
    return text;
}

// If the whole utterance is one glossary phrase ("Ajá.", "¡Qué oso!"), M2M100 is not needed and
// tends to mangle a lone English phrase; return the replacement with the original punctuation.
std::optional<std::string> glossary_whole(const std::vector<GlossaryEntry>& glossary, const std::string& text) {
    std::string core = utf8_lower(trim(text));
    // Strip any mix of leading ¿ and ¡ (e.g. "¡¿Ajá?!")
    while (core.rfind("\xC2\xBF", 0) == 0 || core.rfind("\xC2\xA1", 0) == 0) core.erase(0, 2);
    while (!core.empty() && std::strchr(".,;:!? ", core.back())) core.pop_back();
    for (auto& g : glossary) {
        if (core == g.from_lower) {
            std::string out = g.to;
            if (!out.empty()) out[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(out[0])));
            size_t last = text.find_last_not_of(".,;:!? \t\r\n");
            return out + (last == std::string::npos ? std::string{} : text.substr(last + 1));
        }
    }
    return std::nullopt;
}

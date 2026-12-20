#include "deckvox/commands.hpp"

#include "deckvox/common.hpp"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <map>
#include <string>
#include <vector>

namespace deckvox {
namespace {

using VoiceActionMap = std::map<std::string, VoiceAction>;
#include "commands_tables.inc"

// ---- UTF-8 helpers --------------------------------------------------------
bool decode_utf8_at(const std::string& s, size_t pos, char32_t* cp, size_t* len) {
    if (pos >= s.size()) return false;
    unsigned char c = static_cast<unsigned char>(s[pos]);
    if (c < 0x80) { *cp = c; *len = 1; return true; }
    if ((c & 0xE0) == 0xC0) {
        if (pos + 1 < s.size()) {
            unsigned char c1 = static_cast<unsigned char>(s[pos + 1]);
            if ((c1 & 0xC0) == 0x80) {
                char32_t v = ((c & 0x1Fu) << 6) | (c1 & 0x3Fu);
                if (v >= 0x80) { *cp = v; *len = 2; return true; }
            }
        }
        *cp = 0xFFFD;
        *len = 1;
        return false;
    }
    if ((c & 0xF0) == 0xE0) {
        if (pos + 2 < s.size()) {
            unsigned char c1 = static_cast<unsigned char>(s[pos + 1]);
            unsigned char c2 = static_cast<unsigned char>(s[pos + 2]);
            if ((c1 & 0xC0) == 0x80 && (c2 & 0xC0) == 0x80) {
                char32_t v = ((c & 0x0Fu) << 12) | ((c1 & 0x3Fu) << 6) | (c2 & 0x3Fu);
                if (v >= 0x800 && !(v >= 0xD800 && v <= 0xDFFF)) {
                    *cp = v;
                    *len = 3;
                    return true;
                }
            }
        }
        *cp = 0xFFFD;
        *len = 1;
        return false;
    }
    if ((c & 0xF8) == 0xF0) {
        if (pos + 3 < s.size()) {
            unsigned char c1 = static_cast<unsigned char>(s[pos + 1]);
            unsigned char c2 = static_cast<unsigned char>(s[pos + 2]);
            unsigned char c3 = static_cast<unsigned char>(s[pos + 3]);
            if ((c1 & 0xC0) == 0x80 && (c2 & 0xC0) == 0x80 && (c3 & 0xC0) == 0x80) {
                char32_t v = ((c & 0x07u) << 18) | ((c1 & 0x3Fu) << 12) |
                             ((c2 & 0x3Fu) << 6) | (c3 & 0x3Fu);
                if (v >= 0x10000 && v <= 0x10FFFF) {
                    *cp = v;
                    *len = 4;
                    return true;
                }
            }
        }
        *cp = 0xFFFD;
        *len = 1;
        return false;
    }
    *cp = 0xFFFD;
    *len = 1;
    return false;
}

std::string encode_utf8(char32_t cp) {
    if (cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) cp = 0xFFFD;
    std::string out;
    if (cp < 0x80) out.push_back(static_cast<char>(cp));
    else if (cp < 0x800) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
    return out;
}

struct CpSpan {
    char32_t cp = 0;
    size_t start = 0;
    size_t end = 0;
};

std::vector<CpSpan> spans_of(const std::string& s) {
    std::vector<CpSpan> out;
    size_t i = 0;
    while (i < s.size()) {
        char32_t cp = 0;
        size_t n = 1;
        decode_utf8_at(s, i, &cp, &n);
        out.push_back({cp, i, i + n});
        i += n;
    }
    return out;
}

bool prev_cp(const std::string& s, size_t pos, char32_t* cp) {
    if (pos == 0) return false;
    size_t i = pos - 1;
    while (i > 0 && (static_cast<unsigned char>(s[i]) & 0xC0) == 0x80) --i;
    size_t n = 0;
    if (!decode_utf8_at(s, i, cp, &n)) return false;
    return true;
}

bool next_cp(const std::string& s, size_t pos, char32_t* cp) {
    size_t n = 0;
    return decode_utf8_at(s, pos, cp, &n);
}

bool is_space_cp(char32_t c) {
    switch (c) {
        case ' ': case '\t': case '\n': case '\r': case '\f': case '\v':
        case 0x0085: case 0x00A0: case 0x1680: case 0x2028: case 0x2029:
        case 0x202F: case 0x205F: case 0x3000:
            return true;
        default:
            return c >= 0x2000 && c <= 0x200A;
    }
}

bool is_ascii_word_cp(char32_t c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}

bool is_edge_punct(char32_t c) {
    switch (c) {
        case '.': case ',': case '!': case '?': case ';': case ':': case '"': case '\'':
        case 0xFF0C: case 0x3002: case 0xFF01: case 0xFF1F: case 0xFF1B: case 0xFF1A:
        case 0x3001: case 0x201C: case 0x201D: case 0x2018: case 0x2019:
        case 0x300C: case 0x300D: case 0x300E: case 0x300F:
            return true;
        default:
            return false;
    }
}

bool is_cjk_punct(char32_t c) {
    switch (c) {
        case 0x3001: case 0x3002: case 0xFF0C: case 0xFF01: case 0xFF1F:
        case 0xFF1B: case 0xFF1A:
            return true;
        default:
            return false;
    }
}

bool is_en_trail_punct(char32_t c) {
    return c == '.' || c == ',' || c == '!' || c == '?' || c == ';' || c == ':' || is_cjk_punct(c);
}

bool is_cjk_bracket_or_punct(char32_t c) {
    return (c >= 0x3008 && c <= 0x3011) ||  // 〈〉《》「」『』【】
           (c >= 0x3014 && c <= 0x301B) ||  // 〔〕〖〗〘〙〚〛
           (c >= 0x301D && c <= 0x301F) ||  // 〝〞〟
           (c >= 0xFE59 && c <= 0xFE5E) ||  // ﹙﹚﹛﹜﹝﹞
           (c >= 0xFF01 && c <= 0xFF0F) ||  // fullwidth punctuation incl. （）
           (c >= 0xFF1A && c <= 0xFF20) ||  // fullwidth ：；＜＝＞？＠
           (c >= 0xFF3B && c <= 0xFF40) ||  // ［＼］＾＿｀
           (c >= 0xFF5B && c <= 0xFF65);    // ｛｜｝～｟｠｡｢｣､･
}

bool is_word_cp(char32_t c) {
    if (is_ascii_word_cp(c)) return true;
    if (is_space_cp(c) || is_edge_punct(c) || is_cjk_punct(c) || is_cjk_bracket_or_punct(c))
        return false;
    if (c == 0xFFFD || (c >= 0xD800 && c <= 0xDFFF)) return false;
    if (is_cjk_codepoint(c)) return true;
    if (c >= 0x00C0 && c != 0x2014 && c != 0x2026 && c != 0x2013) {
        return true;
    }
    return false;
}

char32_t to_lower_cp(char32_t c) {
    if (c >= 'A' && c <= 'Z') return c - 'A' + 'a';
    if (c >= 0x00C0 && c <= 0x00DE && c != 0x00D7) return c + 0x20;
    if (c >= 0x0391 && c <= 0x03A9 && c != 0x03A2) return c + 0x20;
    if (c >= 0x0410 && c <= 0x042F) return c + 0x20;
    if (c >= 0x0400 && c <= 0x040F) return c + 0x50;
    return c;
}

std::string lower_ascii(std::string_view s) {
    std::string out(s);
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

// Collapse whitespace and lowercase Unicode code points (command normalization).
std::string collapse_ws_lower(std::string_view src) {
    std::string out;
    bool pending_space = false;
    std::string input(src);
    for (const auto& sp : spans_of(input)) {
        if (is_space_cp(sp.cp)) {
            if (!out.empty()) pending_space = true;
            continue;
        }
        if (pending_space) {
            out.push_back(' ');
            pending_space = false;
        }
        out += encode_utf8(to_lower_cp(sp.cp));
    }
    return out;
}

std::string strip_edges(std::string_view text) {
    std::string s = trim(text);
    auto cps = spans_of(s);
    size_t a = 0, b = cps.size();
    while (a < b && (is_space_cp(cps[a].cp) || is_edge_punct(cps[a].cp))) ++a;
    while (b > a && (is_space_cp(cps[b - 1].cp) || is_edge_punct(cps[b - 1].cp))) --b;
    if (a >= b) return "";
    return s.substr(cps[a].start, cps[b - 1].end - cps[a].start);
}

bool starts_with_at(const std::string& s, size_t pos, const std::string& lit) {
    return pos + lit.size() <= s.size() && s.compare(pos, lit.size(), lit) == 0;
}

bool starts_with_ci_at(const std::string& s, size_t pos, const std::string& lit) {
    if (pos + lit.size() > s.size()) return false;
    for (size_t i = 0; i < lit.size(); ++i) {
        unsigned char a = static_cast<unsigned char>(s[pos + i]);
        unsigned char b = static_cast<unsigned char>(lit[i]);
        if (a >= 'A' && a <= 'Z') a = static_cast<unsigned char>(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = static_cast<unsigned char>(b - 'A' + 'a');
        if (a != b) return false;
    }
    return true;
}

bool left_word_boundary(const std::string& s, size_t pos) {
    if (pos == 0) return true;
    char32_t cp = 0;
    if (!prev_cp(s, pos, &cp)) return true;
    return !is_word_cp(cp);
}

bool right_word_boundary(const std::string& s, size_t pos) {
    if (pos >= s.size()) return true;
    char32_t cp = 0;
    if (!next_cp(s, pos, &cp)) return true;
    return !is_word_cp(cp);
}

int digit_value(char32_t cp) {
    struct Range { char32_t lo, hi; };
    static const Range ranges[] = {
        {0x0030, 0x0039}, {0x0660, 0x0669}, {0x06F0, 0x06F9}, {0x07C0, 0x07C9},
        {0x0966, 0x096F}, {0x09E6, 0x09EF}, {0x0A66, 0x0A6F}, {0x0AE6, 0x0AEF},
        {0x0B66, 0x0B6F}, {0x0BE6, 0x0BEF}, {0x0C66, 0x0C6F}, {0x0CE6, 0x0CEF},
        {0x0D66, 0x0D6F}, {0x0DE6, 0x0DEF}, {0x0E50, 0x0E59}, {0x0ED0, 0x0ED9},
        {0x0F20, 0x0F29}, {0x1040, 0x1049}, {0x1090, 0x1099}, {0x17E0, 0x17E9},
        {0x1810, 0x1819}, {0x1946, 0x194F}, {0x19D0, 0x19D9}, {0x1A80, 0x1A89},
        {0x1A90, 0x1A99}, {0x1B50, 0x1B59}, {0x1BB0, 0x1BB9}, {0x1C40, 0x1C49},
        {0x1C50, 0x1C59}, {0xA620, 0xA629}, {0xA8D0, 0xA8D9}, {0xA900, 0xA909},
        {0xA9D0, 0xA9D9}, {0xA9F0, 0xA9F9}, {0xAA50, 0xAA59}, {0xABF0, 0xABF9},
        {0xFF10, 0xFF19},
    };
    for (const auto& r : ranges) {
        if (cp >= r.lo && cp <= r.hi) return static_cast<int>(cp - r.lo);
    }
    return -1;
}

// Parse ASCII/Unicode decimal digits or EN/ZH count words. -1 invalid/zero; cap 20.
int parse_count(const std::string& token) {
    if (token.empty()) return -1;
    auto cps = spans_of(token);
    bool all_digits = true;
    std::string ascii;
    for (const auto& sp : cps) {
        int d = digit_value(sp.cp);
        if (d < 0) { all_digits = false; break; }
        ascii.push_back(static_cast<char>('0' + d));
    }
    if (all_digits) {
        size_t p = ascii.find_first_not_of('0');
        if (p == std::string::npos) return -1;
        std::string sig = ascii.substr(p);
        if (sig.size() > 2) return kMaxRepeat;
        return std::min(std::stoi(sig), kMaxRepeat);
    }
    static const std::map<std::string, int> words = {
        {"one", 1}, {"two", 2}, {"three", 3}, {"four", 4}, {"five", 5},
        {"six", 6}, {"seven", 7}, {"eight", 8}, {"nine", 9}, {"ten", 10},
        {"一", 1}, {"二", 2}, {"两", 2}, {"兩", 2}, {"三", 3}, {"四", 4},
        {"五", 5}, {"六", 6}, {"七", 7}, {"八", 8}, {"九", 9}, {"十", 10},
    };
    auto it = words.find(lower_ascii(token));
    return it == words.end() ? -1 : it->second;
}

// Strip polite leading prefixes up to 3 times (bounded recursion).
std::string strip_polite(const std::string& input) {
    std::string candidate = input;
    for (int iter = 0; iter < 3; ++iter) {
        std::string stripped = candidate;
        bool matched = false;
        for (const char* prefix : {"please", "can you", "could you"}) {
            size_t len = std::strlen(prefix);
            if (starts_with_ci_at(candidate, 0, prefix)) {
                // English prefixes require \s+ immediately after.
                size_t p = len;
                char32_t cp = 0;
                size_t clen = 0;
                if (p < candidate.size() && decode_utf8_at(candidate, p, &cp, &clen) && is_space_cp(cp)) {
                    while (p < candidate.size() &&
                           decode_utf8_at(candidate, p, &cp, &clen) && is_space_cp(cp)) {
                        p += clen;
                    }
                    stripped = candidate.substr(p);
                    matched = true;
                    break;
                }
            }
        }
        if (!matched) {
            for (const char* prefix : {"請幫我", "请帮我", "幫我", "帮我", "請", "请"}) {
                size_t len = std::strlen(prefix);
                if (starts_with_at(candidate, 0, prefix)) {
                    size_t p = len;
                    char32_t cp = 0;
                    size_t clen = 0;
                    while (p < candidate.size() &&
                           decode_utf8_at(candidate, p, &cp, &clen) && is_space_cp(cp)) {
                        p += clen;
                    }
                    stripped = candidate.substr(p);
                    matched = true;
                    break;
                }
            }
        }
        if (!matched) break;
        stripped = trim(stripped);
        if (stripped.empty() || stripped == candidate) break;
        candidate = stripped;
    }
    return candidate;
}

bool starts_with_ci_str(const std::string& s, const std::string& p) {
    return starts_with_ci_at(s, 0, p);
}

// Parse counted command clauses. Returns true and fills action on full match.
bool parse_counted(const std::string& norm, VoiceAction* out) {
    // Match a candidate number token at the start of `rest` followed by an optional
    // suffix from `suffixes`. All patterns are full-string anchored.
    auto match_count_suffix = [&](const std::string& rest, const std::vector<std::string>& suffixes,
                                  bool suffix_required, int* count_out) -> bool {
        std::vector<std::string> candidates;
        for (const char* w : {"three", "seven", "eight", "one", "two", "four", "five",
                              "six", "nine", "ten"}) {
            if (starts_with_ci_str(rest, w)) candidates.push_back(w);
        }
        for (const char* w : {"十", "一", "二", "两", "兩", "三", "四", "五", "六", "七", "八", "九"}) {
            if (starts_with_at(rest, 0, w)) candidates.push_back(w);
        }
        {
            std::string digits;
            size_t pos = 0;
            while (pos < rest.size()) {
                char32_t cp = 0;
                size_t n = 0;
                decode_utf8_at(rest, pos, &cp, &n);
                if (digit_value(cp) < 0) break;
                digits.append(rest, pos, n);
                pos += n;
            }
            if (!digits.empty()) candidates.push_back(digits);
        }
        std::sort(candidates.begin(), candidates.end(),
                  [](const std::string& a, const std::string& b) { return a.size() > b.size(); });
        for (const auto& cand : candidates) {
            std::string tail = trim(rest.substr(cand.size()));
            bool suffix_ok = false;
            if (tail.empty()) {
                suffix_ok = !suffix_required;
            } else {
                for (const auto& suf : suffixes) {
                    if (tail == suf) { suffix_ok = true; break; }
                }
            }
            if (!suffix_ok) continue;
            int c = parse_count(cand);
            if (c < 1) continue;
            *count_out = c;
            return true;
        }
        return false;
    };

    struct Pattern {
        std::vector<std::string> prefixes;
        std::vector<std::string> suffixes;
        bool suffix_required;
        std::string label;
        std::string key;
        bool ctrl;
        bool shift;
    };
    static const std::vector<Pattern> patterns = {
        {{"backspace", "退格", "删掉", "刪掉", "删除", "刪除", "删", "刪"},
         {"times", "chars", "char", "characters", "character", "次", "个字", "個字"}, false,
         "⌫ Backspace", "backspace", false, false},
        {{"delete last ", "delete ", "删掉", "刪掉", "删除", "刪除", "删", "刪"},
         {"words", "word", "个词", "個詞"}, true,
         "⌫ Delete words", "backspace", true, false},
        {{"往左移", "往左", "move left"},
         {"times", "chars", "char", "步", "次", "格", "个字", "個字"}, false,
         "← Left", "left", false, false},
        {{"往右移", "往右", "move right"},
         {"times", "chars", "char", "步", "次", "格", "个字", "個字"}, false,
         "→ Right", "right", false, false},
        {{"往上移", "上移", "move up"}, {"times", "lines", "line", "步", "次", "行"}, false,
         "↑ Up", "up", false, false},
        {{"往下移", "下移", "move down"}, {"times", "lines", "line", "步", "次", "行"}, false,
         "↓ Down", "down", false, false},
        {{"上一页", "上一頁", "往上滑", "往上翻", "往上滚", "往上卷", "往上捲", "page up", "scroll up"},
         {"times", "pages", "page", "次", "页", "頁"}, false,
         "⇞ Page Up", "pageup", false, false},
        {{"下一页", "下一頁", "往下滑", "往下翻", "往下滚", "往下卷", "往下捲", "page down", "scroll down"},
         {"times", "pages", "page", "次", "页", "頁"}, false,
         "⇟ Page Down", "pagedown", false, false},
        {{"undo", "撤销", "撤銷", "复原", "復原", "还原", "還原"},
         {"times", "steps", "step", "次", "步"}, false,
         "↩ Undo", "z", true, false},
        {{"redo", "重做"}, {"times", "steps", "step", "次", "步"}, false,
         "↪ Redo", "z", true, true},
        {{"spacebar", "space bar", "space", "空格", "空白键", "空白鍵"},
         {"times", "次", "格"}, false,
         "␣ Space", "space", false, false},
    };

    for (const auto& pat : patterns) {
        for (const auto& pfx : pat.prefixes) {
            if (!starts_with_ci_at(norm, 0, pfx)) continue;
            // A prefix ending in an ASCII word character must end at a word boundary
            // in the command form (e.g. "spaces" must not match "space").
            if (!pfx.empty() && is_ascii_word_cp(static_cast<unsigned char>(pfx.back()))) {
                if (!right_word_boundary(norm, pfx.size())) continue;
            }
            std::string rest = trim(norm.substr(pfx.size()));
            if (rest.empty()) continue;
            int count = 0;
            if (!match_count_suffix(rest, pat.suffixes, pat.suffix_required, &count)) continue;
            out->kind = "key";
            out->key = pat.key;
            out->ctrl = pat.ctrl;
            out->shift = pat.shift;
            out->repeat = count;
            out->label = pat.label + " ×" + std::to_string(count);
            return true;
        }
    }
    // "up 3 lines" / "down 2 times" require a suffix.
    for (const auto& ex : {std::pair<const char*, const char*>{"up", "↑ Up"},
                           std::pair<const char*, const char*>{"down", "↓ Down"}}) {
        std::string pfx = ex.first;
        if (!starts_with_ci_at(norm, 0, pfx)) continue;
        if (!right_word_boundary(norm, pfx.size())) continue;
        std::string rest = trim(norm.substr(pfx.size()));
        if (rest.empty()) continue;
        int count = 0;
        if (!match_count_suffix(rest, {"times", "lines", "line"}, true, &count)) continue;
        out->kind = "key";
        out->key = pfx;
        out->ctrl = false;
        out->shift = false;
        out->repeat = count;
        out->label = std::string(ex.second) + " ×" + std::to_string(count);
        return true;
    }
    return false;
}

bool parse_single_clause(const std::string& norm, bool allow_chain_only, VoiceAction* out) {
    if (norm.empty()) return false;
    auto it = kStandaloneCommands.find(norm);
    if (it != kStandaloneCommands.end()) { *out = it->second; return true; }
    if (allow_chain_only) {
        auto it2 = kChainOnlyCommands.find(norm);
        if (it2 != kChainOnlyCommands.end()) { *out = it2->second; return true; }
    }
    return parse_counted(norm, out);
}

// Split a candidate on command-chain connectors, mirroring _CHAIN_SPLIT_RE.
std::vector<std::string> split_chain(const std::string& s) {
    static const std::vector<std::string> puncts = {"、", "，", ",", ";", "；"};
    static const std::vector<std::string> zh_connectors = {
        "然後再", "然后再", "接著再", "接着再", "之後再", "之后再",
        "然後", "然后", "接著", "接着", "之後", "之后", "最後", "最后",
        "再", "並", "并",
    };
    std::vector<std::string> out;
    std::string cur;
    size_t i = 0;
    auto flush = [&]() {
        std::string n = normalize_voice_command(cur);
        if (!n.empty()) out.push_back(n);
        cur.clear();
    };
    auto is_punct = [&](size_t pos) {
        for (const auto& p : puncts) {
            if (starts_with_at(s, pos, p)) return p.size();
        }
        return size_t(0);
    };
    while (i < s.size()) {
        // Punctuation delimiter run [、，,;；]+
        size_t plen = is_punct(i);
        if (plen > 0) {
            while (!cur.empty()) {
                char32_t cp = 0;
                size_t n = 0;
                // trim trailing ASCII/Unicode whitespace from cur
                const char* last = cur.data() + cur.size();
                (void)last;
                if (!prev_cp(cur, cur.size(), &cp)) break;
                if (!is_space_cp(cp)) break;
                // find byte length of cp
                size_t start = cur.size() - 1;
                while (start > 0 && (static_cast<unsigned char>(cur[start]) & 0xC0) == 0x80) --start;
                cur.erase(start);
                (void)n;
            }
            flush();
            while (i < s.size()) {
                size_t l = is_punct(i);
                if (l == 0) break;
                i += l;
            }
            while (i < s.size()) {
                char32_t cp = 0;
                size_t n = 0;
                decode_utf8_at(s, i, &cp, &n);
                if (!is_space_cp(cp)) break;
                i += n;
            }
            continue;
        }

        bool matched = false;
        // English connectors: "and then", "then", "and" with \b boundaries.
        if (starts_with_ci_at(s, i, "and") && left_word_boundary(s, i)) {
            size_t after_and = i + 3;
            if (right_word_boundary(s, after_and)) {
                // Try "and\s+then\b"
                size_t j = after_and;
                char32_t cp = 0;
                size_t n = 0;
                bool saw_ws = false;
                while (j < s.size() && decode_utf8_at(s, j, &cp, &n) && is_space_cp(cp)) {
                    saw_ws = true;
                    j += n;
                }
                if (saw_ws && starts_with_ci_at(s, j, "then") && right_word_boundary(s, j + 4)) {
                    while (!cur.empty() && std::isspace(static_cast<unsigned char>(cur.back())))
                        cur.pop_back();
                    flush();
                    i = j + 4;
                    while (i < s.size() && decode_utf8_at(s, i, &cp, &n) && is_space_cp(cp)) i += n;
                    matched = true;
                }
            }
        }
        if (!matched) {
            for (const std::string& w : {std::string("then"), std::string("and")}) {
                if (starts_with_ci_at(s, i, w) && left_word_boundary(s, i) &&
                    right_word_boundary(s, i + w.size())) {
                    while (!cur.empty() && std::isspace(static_cast<unsigned char>(cur.back())))
                        cur.pop_back();
                    flush();
                    i += w.size();
                    char32_t cp = 0;
                    size_t n = 0;
                    while (i < s.size() && decode_utf8_at(s, i, &cp, &n) && is_space_cp(cp)) i += n;
                    matched = true;
                    break;
                }
            }
        }
        if (matched) continue;

        // Chinese connectors, longest-first.
        for (const auto& c : zh_connectors) {
            if (!starts_with_at(s, i, c)) continue;
            if (c == "再") {
                if (starts_with_at(s, i + c.size(), "贴一次") ||
                    starts_with_at(s, i + c.size(), "貼一次")) {
                    continue;
                }
            }
            while (!cur.empty() && std::isspace(static_cast<unsigned char>(cur.back())))
                cur.pop_back();
            flush();
            i += c.size();
            char32_t cp = 0;
            size_t n = 0;
            while (i < s.size() && decode_utf8_at(s, i, &cp, &n) && is_space_cp(cp)) i += n;
            matched = true;
            break;
        }
        if (matched) continue;
        cur.push_back(s[i]);
        ++i;
    }
    while (!cur.empty() && std::isspace(static_cast<unsigned char>(cur.back()))) cur.pop_back();
    flush();
    return out;
}

// ---- inline spoken punctuation -------------------------------------------

void consume_trail(const std::string& text, size_t* end) {
    while (*end < text.size()) {
        char32_t cp = 0;
        size_t n = 0;
        decode_utf8_at(text, *end, &cp, &n);
        if (!is_en_trail_punct(cp)) break;
        *end += n;
    }
}

void consume_ws(const std::string& text, size_t* end) {
    while (*end < text.size()) {
        char32_t cp = 0;
        size_t n = 0;
        decode_utf8_at(text, *end, &cp, &n);
        if (!is_space_cp(cp)) break;
        *end += n;
    }
}

std::string apply_en_rules(std::string text) {
    struct EnRule {
        std::vector<std::string> phrases;
        std::string replacement;
        bool leading_ws;
        bool trail_punct;
        bool trailing_ws;
    };
    static const std::vector<EnRule> rules = {
        {{"new paragraph"}, "\n\n", true, true, true},
        {{"new line", "next line"}, "\n", true, true, true},
        {{"exclamation mark", "exclamation point"}, "!", true, true, false},
        {{"question mark"}, "?", true, true, false},
        {{"full stop"}, ".", true, true, false},
        {{"semicolon"}, ";", true, true, false},
        {{"colon"}, ":", true, true, false},
        {{"comma"}, ",", true, true, false},
        {{"ellipsis", "dot dot dot"}, "...", true, true, false},
        {{"open quote", "begin quote"}, "\"", false, false, true},
        {{"close quote", "end quote"}, "\"", true, false, false},
        {{"open parenthesis", "left paren"}, "(", false, false, true},
        {{"close parenthesis", "right paren"}, ")", true, false, false},
        {{"hashtag", "hash sign"}, " #", true, false, true},
        {{"at sign"}, "@", true, false, true},
    };
    for (const auto& rule : rules) {
        std::vector<std::string> phrases = rule.phrases;
        std::sort(phrases.begin(), phrases.end(),
                  [](const std::string& a, const std::string& b) { return a.size() > b.size(); });
        std::string out;
        size_t i = 0;
        while (i < text.size()) {
            bool did = false;
            for (const auto& phrase : phrases) {
                size_t pstart = i;
                if (rule.leading_ws) {
                    char32_t cp = 0;
                    size_t n = 0;
                    while (pstart < text.size() && decode_utf8_at(text, pstart, &cp, &n) &&
                           is_space_cp(cp)) {
                        pstart += n;
                    }
                    if (pstart == text.size()) break;
                }
                if (!starts_with_ci_at(text, pstart, phrase)) continue;
                if (!left_word_boundary(text, pstart)) continue;
                size_t after = pstart + phrase.size();
                if (!right_word_boundary(text, after)) continue;
                size_t end = after;
                if (rule.trail_punct) consume_trail(text, &end);
                if (rule.trailing_ws) consume_ws(text, &end);
                out += rule.replacement;
                i = end;
                did = true;
                break;
            }
            if (!did) {
                out.push_back(text[i]);
                ++i;
            }
        }
        text.swap(out);
    }
    return text;
}

std::string apply_zh_rules(std::string text) {
    struct ZhRule {
        std::vector<std::string> phrases;
        std::string replacement;
        int trail;
        // trail: 0 = optional single CJK punct
        //        1 = [CJK punct or whitespace]*
        //        2 = whitespace*
    };
    static const std::vector<ZhRule> rules = {
        {{"新段落"}, "\n\n", 1},
        {{"空兩行", "空两行"}, "\n\n", 1},
        {{"換一行", "换一行", "空一行", "換行", "换行"}, "\n", 1},
        {{"驚嘆號", "惊叹号", "感嘆號", "感叹号", "嘆號", "歎號", "叹号"}, "！", 0},
        {{"刪節號", "删节号", "省略號", "省略号"}, "……", 0},
        {{"破折號", "破折号"}, "——", 0},
        {{"左書名號", "左书名号"}, "《", 2},
        {{"右書名號", "右书名号"}, "》", 0},
        {{"左括號", "左括号"}, "（", 2},
        {{"右括號", "右括号"}, "）", 0},
        {{"左引號"}, "「", 2},
        {{"右引號"}, "」", 0},
        {{"左引号"}, "“", 2},
        {{"右引号"}, "”", 0},
        {{"句號", "句号"}, "。", 0},
        {{"逗號", "逗号"}, "，", 0},
        {{"問號", "问号"}, "？", 0},
        {{"頓號", "顿号"}, "、", 0},
        {{"冒號", "冒号"}, "：", 0},
        {{"分號", "分号"}, "；", 0},
    };
    for (const auto& rule : rules) {
        std::vector<std::string> phrases = rule.phrases;
        std::sort(phrases.begin(), phrases.end(),
                  [](const std::string& a, const std::string& b) { return a.size() > b.size(); });
        std::string out;
        size_t i = 0;
        while (i < text.size()) {
            bool did = false;
            for (const auto& phrase : phrases) {
                size_t pstart = i;
                char32_t cp = 0;
                size_t n = 0;
                while (pstart < text.size() && decode_utf8_at(text, pstart, &cp, &n) &&
                       is_space_cp(cp)) {
                    pstart += n;
                }
                if (!starts_with_at(text, pstart, phrase)) continue;
                size_t after = pstart + phrase.size();
                // Suffix guard: (?!键|鍵|符|字符|字元|标题|標題)
                if (after < text.size()) {
                    std::string rest = text.substr(after);
                    if (starts_with(rest, "键") || starts_with(rest, "鍵") ||
                        starts_with(rest, "符") || starts_with(rest, "字符") ||
                        starts_with(rest, "字元") || starts_with(rest, "标题") ||
                        starts_with(rest, "標題")) {
                        continue;
                    }
                }
                size_t end = after;
                if (rule.trail == 0) {
                    if (end < text.size() && decode_utf8_at(text, end, &cp, &n) &&
                        is_cjk_punct(cp)) {
                        end += n;
                    }
                } else if (rule.trail == 1) {
                    while (end < text.size()) {
                        decode_utf8_at(text, end, &cp, &n);
                        if (!(is_cjk_punct(cp) || is_space_cp(cp))) break;
                        end += n;
                    }
                } else {
                    consume_ws(text, &end);
                }
                out += rule.replacement;
                i = end;
                did = true;
                break;
            }
            if (!did) {
                out.push_back(text[i]);
                ++i;
            }
        }
        text.swap(out);
    }
    return text;
}

std::string cleanup_punctuation(std::string s) {
    auto is_ascii_dup = [](char c) {
        return c == ',' || c == '!' || c == '?' || c == ';' || c == ':';
    };
    // Collapse repeated ASCII punctuation in [,!?;:].
    {
        std::string out;
        for (size_t i = 0; i < s.size(); ++i) {
            if (is_ascii_dup(s[i]) && !out.empty() && out.back() == s[i]) continue;
            out.push_back(s[i]);
        }
        s.swap(out);
    }
    // Collapse runs of exactly two dots to one (preserve ellipses of 3+).
    {
        std::string out;
        for (size_t i = 0; i < s.size();) {
            if (s[i] != '.') { out.push_back(s[i++]); continue; }
            size_t j = i;
            while (j < s.size() && s[j] == '.') ++j;
            if (j - i == 2) out += ".";
            else out.append(s, i, j - i);
            i = j;
        }
        s.swap(out);
    }
    // Collapse repeated CJK punctuation.
    {
        auto cps = spans_of(s);
        std::string out;
        char32_t prev = 0;
        bool have_prev = false;
        for (const auto& sp : cps) {
            if (have_prev && is_cjk_punct(sp.cp) && sp.cp == prev) continue;
            out.append(s, sp.start, sp.end - sp.start);
            prev = sp.cp;
            have_prev = true;
        }
        s.swap(out);
    }
    // Remove spaces before ASCII punctuation or '('.
    {
        std::string out;
        for (size_t i = 0; i < s.size(); ++i) {
            if (s[i] == ' ') {
                size_t j = i;
                while (j < s.size() && s[j] == ' ') ++j;
                if (j < s.size() && (s[j] == ',' || s[j] == '.' || s[j] == '!' || s[j] == '?' ||
                                     s[j] == ';' || s[j] == ':' || s[j] == '(')) {
                    i = j - 1;
                    continue;
                }
            }
            out.push_back(s[i]);
        }
        s.swap(out);
    }
    // Remove spaces/tabs after CJK punctuation.
    {
        auto cps = spans_of(s);
        std::string out;
        for (size_t k = 0; k < cps.size(); ++k) {
            const auto& sp = cps[k];
            out.append(s, sp.start, sp.end - sp.start);
            if (is_cjk_punct(sp.cp)) {
                while (k + 1 < cps.size() &&
                       (cps[k + 1].cp == ' ' || cps[k + 1].cp == '\t')) {
                    ++k;
                }
            }
        }
        s.swap(out);
    }
    // Remove spaces/tabs before newline.
    {
        std::string out;
        for (size_t i = 0; i < s.size(); ++i) {
            if (s[i] == ' ' || s[i] == '\t') {
                size_t j = i;
                while (j < s.size() && (s[j] == ' ' || s[j] == '\t')) ++j;
                if (j < s.size() && s[j] == '\n') { i = j - 1; continue; }
            }
            out.push_back(s[i]);
        }
        s.swap(out);
    }
    // Left-strip spaces/tabs.
    size_t p = 0;
    while (p < s.size() && (s[p] == ' ' || s[p] == '\t')) ++p;
    return s.substr(p);
}

}  // namespace

std::string normalize_voice_command(std::string_view text) {
    return collapse_ws_lower(strip_edges(text));
}

std::vector<VoiceAction> parse_voice_commands(std::string_view text) {
    std::string norm = normalize_voice_command(text);
    if (norm.empty()) return {};
    std::string candidate = strip_polite(norm);
    if (candidate.empty()) return {};
    VoiceAction single;
    if (parse_single_clause(candidate, false, &single)) return {single};
    auto parts = split_chain(candidate);
    if (parts.size() < 2 || parts.size() > static_cast<size_t>(kMaxChainSteps)) return {};
    std::vector<VoiceAction> actions;
    for (const auto& part : parts) {
        VoiceAction act;
        if (!parse_single_clause(part, true, &act)) return {};
        actions.push_back(act);
    }
    return actions;
}

bool parse_voice_command(std::string_view text, VoiceAction* out) {
    auto actions = parse_voice_commands(text);
    if (actions.size() != 1) return false;
    if (out) *out = actions[0];
    return true;
}

std::string apply_spoken_punctuation(std::string_view text) {
    std::string input(text);
    std::string norm = normalize_voice_command(input);
    std::string collapsed = collapse_ws_lower(trim(input));
    bool has_leading_punct = false;
    if (!collapsed.empty()) {
        char32_t cp = 0;
        size_t n = 0;
        decode_utf8_at(collapsed, 0, &cp, &n);
        if (cp == '.' || cp == ',' || cp == '!' || cp == '?' || cp == ';' || cp == ':' ||
            cp == '"' || cp == '\'' || is_cjk_punct(cp) || cp == 0x201C || cp == 0x201D ||
            cp == 0x2018 || cp == 0x2019 || cp == 0x300C || cp == 0x300D || cp == 0x300E ||
            cp == 0x300F) {
            has_leading_punct = true;
        }
    }
    if (!has_leading_punct) {
        auto it = kStandalonePunctuation.find(norm);
        if (it != kStandalonePunctuation.end()) return it->second;
    }
    std::string out = apply_en_rules(input);
    out = apply_zh_rules(out);
    return cleanup_punctuation(out);
}

}  // namespace deckvox

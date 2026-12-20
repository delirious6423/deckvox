#include "deckvox/chinese.hpp"

#include "deckvox/common.hpp"

#include <algorithm>
#include <atomic>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace deckvox {

namespace {

#include "chinese_tables.inc"

struct OpenccDict {
    std::vector<char32_t> key_storage;
    std::unordered_map<std::u32string_view, std::u32string> map;
    size_t max_key_len = 1;

    OpenccDict() = default;
    OpenccDict(const OpenccDict&) = delete;
    OpenccDict& operator=(const OpenccDict&) = delete;
    OpenccDict(OpenccDict&&) noexcept = default;
    OpenccDict& operator=(OpenccDict&&) noexcept = default;
};

std::u32string to_u32(std::string_view utf8) {
    auto cps = utf8_codepoints(utf8);
    return std::u32string(cps.begin(), cps.end());
}

std::string from_u32(const std::u32string& s) {
    std::string out;
    out.reserve(s.size() * 3);
    for (char32_t cp : s) {
        if (cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) cp = 0xFFFD;
        if (cp <= 0x7F) {
            out.push_back(static_cast<char>(cp));
        } else if (cp <= 0x7FF) {
            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp <= 0xFFFF) {
            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    }
    return out;
}

OpenccDict parse_dict(const char* const* chunks) {
    struct Entry {
        size_t key_offset = 0;
        size_t key_len = 0;
        std::u32string val;
    };
    std::vector<Entry> entries;
    entries.reserve(4096);
    OpenccDict d;
    d.key_storage.reserve(16384);
    for (size_t ci = 0; chunks[ci] != nullptr; ++ci) {
        const char* p = chunks[ci];
        while (*p) {
            const char* line_end = p;
            while (*line_end && *line_end != '\n') ++line_end;
            std::string_view line(p, static_cast<size_t>(line_end - p));
            if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
            size_t tab = line.find('\t');
            if (tab != std::string_view::npos && tab > 0) {
                std::u32string key = to_u32(line.substr(0, tab));
                std::string_view val_sv = line.substr(tab + 1);
                // Dictionary values may offer space-separated alternatives; OpenCC's
                // Python implementation uses the first mapping.
                size_t space = val_sv.find(' ');
                if (space != std::string_view::npos) val_sv = val_sv.substr(0, space);
                std::u32string val = to_u32(val_sv);
                if (!key.empty() && !val.empty()) {
                    size_t offset = d.key_storage.size();
                    d.key_storage.insert(d.key_storage.end(), key.begin(), key.end());
                    d.max_key_len = std::max(d.max_key_len, key.size());
                    entries.push_back({offset, key.size(), std::move(val)});
                }
            }
            p = *line_end ? line_end + 1 : line_end;
        }
    }
    d.map.reserve(entries.size());
    for (auto& e : entries) {
        std::u32string_view key_sv(d.key_storage.data() + e.key_offset, e.key_len);
        d.map[key_sv] = std::move(e.val);
    }
    return d;
}

struct OpenccData {
    OpenccDict st_phrases = parse_dict(kOpenccSTPhrases);
    OpenccDict st_characters = parse_dict(kOpenccSTCharacters);
    OpenccDict tw_phrases = parse_dict(kOpenccTWPhrases);
    OpenccDict tw_variants = parse_dict(kOpenccTWVariants);
    OpenccDict hk_variants = parse_dict(kOpenccHKVariants);
    OpenccDict ts_phrases = parse_dict(kOpenccTSPhrases);
    OpenccDict ts_characters = parse_dict(kOpenccTSCharacters);
};

const OpenccData& opencc_data() {
    static const OpenccData data;
    return data;
}

// Apply one or more dictionaries in priority order using a single work stack.
// Matches from an earlier dictionary are marked literal = false so later
// dictionaries (e.g. characters after phrases) never re-convert them, preserving
// identity/blocking phrase entries such as 北斗, 白术, 厚朴, 干戈, and 万俟.
std::u32string apply_dicts(std::u32string_view input, const OpenccDict* const* dicts,
                           size_t n_dicts) {
    struct Piece {
        bool literal = true;
        size_t dict_idx = 0;
        std::u32string_view text;
    };
    std::u32string out;
    out.reserve(input.size());
    std::vector<Piece> stack;
    stack.push_back({true, 0, input});
    while (!stack.empty()) {
        Piece piece = stack.back();
        stack.pop_back();
        if (piece.text.empty()) continue;
        if (!piece.literal || piece.dict_idx >= n_dicts) {
            out.append(piece.text);
            continue;
        }
        const OpenccDict& dict = *dicts[piece.dict_idx];
        const std::u32string_view s = piece.text;
        const size_t max_len = std::min(dict.max_key_len, s.size());
        bool found = false;
        for (size_t len = max_len; len >= 1 && !found; --len) {
            for (size_t i = 0; i + len <= s.size(); ++i) {
                auto it = dict.map.find(s.substr(i, len));
                if (it == dict.map.end()) continue;
                found = true;
                // Push in reverse output order: right remainder, replacement, left remainder.
                if (i + len < s.size()) stack.push_back({true, piece.dict_idx, s.substr(i + len)});
                stack.push_back({false, n_dicts, it->second});
                if (i > 0) stack.push_back({true, piece.dict_idx, s.substr(0, i)});
                break;
            }
        }
        if (!found) {
            if (piece.dict_idx + 1 < n_dicts) {
                stack.push_back({true, piece.dict_idx + 1, s});
            } else {
                out.append(s);
            }
        }
    }
    return out;
}

std::u32string apply_dict(std::u32string_view input, const OpenccDict& dict) {
    const OpenccDict* dicts[1] = {&dict};
    return apply_dicts(input, dicts, 1);
}

std::u32string apply_group(std::u32string_view input, const OpenccDict& phrases,
                           const OpenccDict& chars) {
    const OpenccDict* dicts[2] = {&phrases, &chars};
    return apply_dicts(input, dicts, 2);
}

}  // namespace

std::string convert_chinese_variant(const std::string& text, const std::string& variant) {
    std::string v = lower(trim(variant));
    if (v.empty() || v == "none" || v == "off" || v == "0" || v == "false") return text;
    const bool known = v == "s2t" || v == "s2tw" || v == "s2twp" || v == "s2hk" || v == "t2s";
    if (!known) {
        static std::atomic<bool> warned{false};
        if (!warned.exchange(true)) {
            log_warn("DICTATION_CHINESE_VARIANT=" + v +
                     " is not supported (choose s2t, s2tw, s2twp, s2hk, t2s, or none)");
        }
        return text;
    }
    const OpenccData& data = opencc_data();
    if (text.empty()) return text;
    std::u32string s = to_u32(text);
    if (v == "t2s") {
        s = apply_group(s, data.ts_phrases, data.ts_characters);
    } else {
        s = apply_group(s, data.st_phrases, data.st_characters);
        if (v == "s2tw" || v == "s2twp") {
            if (v == "s2twp") s = apply_dict(s, data.tw_phrases);
            s = apply_dict(s, data.tw_variants);
        } else if (v == "s2hk") {
            s = apply_dict(s, data.hk_variants);
        }
    }
    return from_u32(s);
}

}  // namespace deckvox

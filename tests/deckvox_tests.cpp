// Native unit/behavioral tests for Deckvox (no external test framework).
#include "deckvox/commands.hpp"
#include "deckvox/common.hpp"
#include "deckvox/config.hpp"
#include "deckvox/daemon_helpers.hpp"

#include <chrono>
#include <cmath>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {

int g_failures = 0;
int g_checks = 0;

void check(bool ok, const std::string& msg) {
    ++g_checks;
    if (!ok) {
        ++g_failures;
        std::cerr << "FAIL: " << msg << "\n";
    }
}

template <typename T, typename U>
void check_eq(const T& got, const U& want, const std::string& msg) {
    ++g_checks;
    if (!(got == want)) {
        ++g_failures;
        std::cerr << "FAIL: " << msg << " (got '" << got << "', want '" << want << "')\n";
    }
}

void check_single(const std::string& in, const std::string& key, int repeat = 1,
                  bool ctrl = false, const std::string& kind = "key") {
    deckvox::VoiceAction a;
    if (!deckvox::parse_voice_command(in, &a)) {
        ++g_failures;
        std::cerr << "FAIL: expected command: " << in << "\n";
        return;
    }
    ++g_checks;
    if (a.key != key || a.repeat != repeat || a.ctrl != ctrl || a.kind != kind) {
        ++g_failures;
        std::cerr << "FAIL: command '" << in << "' got kind=" << a.kind << " key=" << a.key
                  << " rep=" << a.repeat << " ctrl=" << a.ctrl << "\n";
    }
}

std::vector<std::string> keys(const std::string& in) {
    std::vector<std::string> out;
    for (const auto& a : deckvox::parse_voice_commands(in)) out.push_back(a.key);
    return out;
}

using namespace deckvox;

void test_commands() {
    check_single("Backspace.", "backspace");
    check_single("退格。", "backspace");
    check_single("backspace 4", "backspace", 4);
    check_single("Press enter!", "enter");
    check_single("回车", "enter");
    check_single("Space.", "space");
    check_single("press space", "space");
    check_single("空格", "space");
    check_single("空白鍵", "space");
    check_single("space 3", "space", 3);
    check_single("空格两次", "space", 2);
    check(keys("paste, space, then paste") == (std::vector<std::string>{"v", "space", "v"}),
          "paste chain");
    check_single("Scratch that.", "", 1, false, "delete_last");
    check_single("删掉刚才那句。", "", 1, false, "delete_last");
    check_single("Undo", "z", 1, true);
    check(keys("全選並刪除。") == (std::vector<std::string>{"a", "backspace"}), "chain zh");
    check(keys("全选并删除") == (std::vector<std::string>{"a", "backspace"}), "chain zh2");
    check(keys("Select all and delete.") == (std::vector<std::string>{"a", "backspace"}),
          "chain en");
    check(keys("全選、複製、再貼上。") == (std::vector<std::string>{"a", "c", "v"}), "chain 3");
    check(keys("幫我全選、複製、移到結尾、換行、再貼上") ==
              (std::vector<std::string>{"a", "c", "end", "enter", "v"}),
          "chain 5");
    check(keys("please select all, copy, then paste and press enter") ==
              (std::vector<std::string>{"a", "c", "v", "enter"}),
          "chain en 4");
    check(parse_voice_commands("我想要複製這段文字然後貼上").empty(), "prose");
    check_single("刪掉三個字。", "backspace", 3);
    check_single("退格兩次", "backspace", 2);
    check_single("backspace five", "backspace", 5);
    check_single("往左移三個字", "left", 3);
    check_single("刪掉兩個詞", "backspace", 2, true);
    check_single("delete 3 words", "backspace", 3, true);
    check_single("剛才講錯了。", "", 1, false, "delete_last");
    check_single("重講。", "", 1, false, "delete_last");
    check_single("整行刪掉", "", 1, false, "delete_line");
    check_single("全部複製", "", 1, false, "copy_all");
    check_single("拷貝", "c", 1, true);
    check_single("貼上去", "v", 1, true);
    check_single("幫我存檔", "s", 1, true);
    check_single("帮我存档", "s", 1, true);
    check_single("储存档案", "s", 1, true);
    check_single("刚刚讲错了", "", 1, false, "delete_last");
    check_single("复原一下", "z", 1, true);
    check_single("往上卷", "pageup");
    check_single("往上滑兩次", "pageup", 2);
    check_single("下一頁三次", "pagedown", 3);
    check_single("往上移两行", "up", 2);
    check_single("up 3 lines", "up", 3);
    check_single("down 2 times", "down", 2);
    check_single("move left 50", "left", 20);
    check_single("undo 3", "z", 3, true);
    check_single("撤銷兩次", "z", 2, true);
    check_single("拉到最上面", "home", 1, true);
    check_single("往下滑", "pagedown");
    check_single("Stop dictation.", "", 1, false, "stop_dictation");
    check(!parse_voice_command("Please delete this file and press enter.", nullptr), "prose en");
    check(!parse_voice_command("我想删除这个文件再按回车。", nullptr), "prose zh");
    check(!parse_voice_command("Do not undo my changes.", nullptr), "prose undo");
    check(!parse_voice_command("I need more space.", nullptr), "prose space");
    check(!parse_voice_command("最上面。", nullptr), "prose top");
    check(!parse_voice_command("up one", nullptr), "up one");
    check(!parse_voice_command("backspace三", nullptr), "backspace followed by CJK rejected");

    auto punct = [](const std::string& s) { return apply_spoken_punctuation(s); };
    check_eq(punct("Question mark."), "?", "punct question");
    check_eq(punct("句號"), "。", "punct zh full stop");
    check_eq(punct("驚嘆號"), "！", "punct zh exclaim");
    check_eq(punct("Wait comma are you sure question mark"), "Wait, are you sure?",
             "punct en inline");
    check_eq(punct("Well ellipsis maybe dot dot dot"), "Well... maybe...", "punct ellipsis");
    check_eq(punct("我要分段处理这个问题"), "我要分段处理这个问题", "punct no split");
    check_eq(punct("分段"), "\n\n", "punct standalone split");
    check_eq(punct("左引号 测试 右引号"), "“测试”", "punct quotes simplified");
    check_eq(punct("你好 逗號 這是測試 句號"), "你好，這是測試。", "punct zh inline");
    check_eq(punct("Hello new line world"), "Hello\nworld", "punct newline");
    check_eq(punct("第一行 換行 第二行"), "第一行\n第二行", "punct zh newline");
    check_eq(punct("左書名號 三體 右書名號"), "《三體》", "punct book title");
    check_eq(punct("左引號 測試 右引號"), "「測試」", "punct zh quotes");
    check_eq(punct("换行符是多少"), "换行符是多少", "punct suffix guard newline");
    check_eq(punct("逗号键"), "逗号键", "punct suffix guard comma");
    check_eq(punct("左括号键"), "左括号键", "punct suffix guard paren");
    check_eq(punct("新段落标题"), "新段落标题", "punct suffix guard paragraph");
    check_eq(punct("你好逗号世界"), "你好，世界", "punct glued zh");
    check_eq(punct("你好。逗号世界"), "你好。，世界", "punct after punctuation");
    check_eq(punct("are you sure question mark。"), "are you sure?", "punct trailing dup");
    check_eq(punct("hashtag trending"), "#trending", "punct hashtag");
    check_eq(punct("hello open parenthesis world"), "hello(world", "punct open paren");
    check_eq(punct("... full stop"), "....", "punct existing dots");

    std::string huge(5000, '9');
    VoiceAction a;
    check(parse_voice_command("backspace " + huge, &a) && a.repeat == 20, "huge repeat");
    check(parse_voice_command("backspace 999", &a) && a.repeat == 20, "999 repeat");
    check(parse_voice_command("delete 999 words", &a) && a.repeat == 20, "words repeat");
    check(parse_voice_command("move left 999", &a) && a.repeat == 20, "move repeat");
    check(parse_voice_command("space 999", &a) && a.repeat == 20, "space repeat");
    check(parse_voice_command("backspace ００３", &a) && a.repeat == 3, "fullwidth digits");
    check(!parse_voice_command("backspace ٠", &a), "zero count");
    check(!parse_voice_command("backspace 0", &a), "ascii zero count");
    check(!parse_voice_command("undo 0", &a), "undo zero count");

    auto c = parse_voice_commands("全选、再贴一次");
    check(c.size() == 2 && c[0].key == "a" && c[1].kind == "paste_last" && c[1].key == "",
          "zai paste_last");
    auto p1 = parse_voice_commands("please please copy");
    check(p1.size() == 1 && p1[0].key == "c", "polite repeated");
    auto p2 = parse_voice_commands("please can you copy");
    check(p2.size() == 1 && p2[0].key == "c", "polite can you");
    check_single("paste last", "", 1, false, "paste_last");
    check_single("重貼上一句。", "", 1, false, "paste_last");
}

void test_common() {
    check_eq(trim("  hi \t\n"), "hi", "trim");
    check_eq(lower("AbC"), "abc", "lower");
    check_eq(upper("AbC"), "ABC", "upper");
    check(starts_with("hello", "he") && ends_with("hello", "lo"), "prefix/suffix");
    check_eq(replace_all("a-b-c", "-", "_"), "a_b_c", "replace_all");
    check_eq(utf8_length("你好a"), static_cast<size_t>(3), "utf8_length");
    check(needs_trailing_space("hello"), "trailing space latin");
    check(!needs_trailing_space("你好"), "no trailing space cjk");
    check(!needs_trailing_space("你好，"), "no trailing space cjk punct");
    check(needs_trailing_space("hello."), "trailing space after period");
    check(is_cjk_char_at_end("abc你"), "cjk at end");
    check(!is_cjk_char_at_end("你abc"), "not cjk at end");
    check_eq(map_language_to_code("Chinese"), "zh", "lang zh");
    check_eq(map_language_to_code("en-US"), "en", "lang en");
    check(is_loopback_host("127.0.0.1") && is_loopback_host("127.0.0.2") &&
              is_loopback_host("::1") && is_loopback_host("[::1]") &&
              is_loopback_host("localhost"),
          "loopback");
    check(!is_loopback_host("0.0.0.0") && !is_loopback_host("192.168.1.4") &&
              !is_loopback_host("127.evil.com") &&
              !is_loopback_host("127.0.0.1.attacker.com") &&
              !is_loopback_host("127.999.999.999"),
          "non-loopback");
    check_eq(expand_user("~//foo"), (home_dir() / "foo").string(), "expand_user strips extra slashes");
    {
        // Reject overlong 2-byte '/', UTF-16 surrogate U+D800, and > U+10FFFF.
        auto overlong = utf8_codepoints(std::string("\xC0\xAF", 2));
        check(!overlong.empty() && overlong[0] == 0xFFFD, "utf8 rejects overlong");
        auto surrogate = utf8_codepoints(std::string("\xED\xA0\x80", 3));
        check(!surrogate.empty() && surrogate[0] == 0xFFFD, "utf8 rejects surrogate");
        auto above_max = utf8_codepoints(std::string("\xF4\x90\x80\x80", 4));
        check(!above_max.empty() && above_max[0] == 0xFFFD, "utf8 rejects > U+10FFFF");
    }
    check_eq(strip_brackets("[::1]"), "::1", "strip brackets");
    check_eq(run_command({"true"}), 0, "run_command true");
    check(run_command({"false"}) != 0, "run_command false status");
    std::string out;
    int rc = run_command({"/bin/sh", "-c", "printf hello"}, &out);
    check_eq(rc, 0, "run_command echo rc");
    check_eq(out, "hello", "run_command echo out");
}

void test_config() {
    // Validation: valid config has no issues.
    {
        auto parsed = parse_toml_string(
            "[server]\nhost=\"127.0.0.1\"\nport=8765\nnum_threads=4\nlazy_load=true\n"
            "[dictation]\nmode=\"hybrid\"\nbutton=\"L4\"\ncancel_button=\"R4\"\n"
            "vad_threshold=0.45\npreroll_frames=15\nlog_transcripts=false\n"
            "[vocabulary]\n\"deck vox\" = \"Deckvox\"\n");
        check(parsed.ok, "toml parse valid");
        auto issues = validate_config_data(parsed.data);
        check(issues.empty(), "valid config no issues");
    }
    // Unknown keys/sections warn.
    {
        auto parsed = parse_toml_string("[dictation]\nhud_positon=\"top\"\n[bogus]\nx=1\n");
        check(parsed.ok, "toml parse warnings");
        auto issues = validate_config_data(parsed.data);
        bool unknown_section = false, typo_key = false, all_warn = true;
        for (const auto& i : issues) {
            if (i.level != "warning") all_warn = false;
            if (i.section == "bogus") unknown_section = true;
            if (i.key == "hud_positon") typo_key = true;
        }
        check(unknown_section && typo_key && all_warn, "unknown keys warn");
    }
    // Invalid values are errors.
    {
        auto parsed = parse_toml_string(
            "[server]\nport=70000\nnum_threads=0\nlazy_load=\"maybe\"\n"
            "[dictation]\nmode=\"sometimes\"\nvad_threshold=1.5\npreroll_frames=true\n"
            "hud_position=\"middle\"\n"
            "[vocabulary]\nok=3\n");
        auto issues = validate_config_data(parsed.data);
        auto has_error = [&](const std::string& sec, const std::string& key) {
            for (const auto& i : issues)
                if (i.level == "error" && i.section == sec && i.key == key) return true;
            return false;
        };
        check(has_error("server", "port"), "error port");
        check(has_error("server", "num_threads"), "error num_threads");
        check(has_error("server", "lazy_load"), "error lazy_load");
        check(has_error("dictation", "mode"), "error mode");
        check(has_error("dictation", "vad_threshold"), "error vad_threshold");
        check(has_error("dictation", "preroll_frames"), "error preroll_frames");
        check(has_error("dictation", "hud_position"), "error hud_position");
        check(has_error("vocabulary", "ok"), "error vocabulary value");
    }
    // Extreme / negative numeric bounds (must not trigger signed overflow UB).
    {
        auto parsed = parse_toml_string(
            "[server]\nport=1e30\nmax_upload_mb=-1\nmax_audio_seconds=100000\n");
        auto issues = validate_config_data(parsed.data);
        auto has_error = [&](const std::string& sec, const std::string& key) {
            for (const auto& i : issues)
                if (i.level == "error" && i.section == sec && i.key == key) return true;
            return false;
        };
        check(has_error("server", "port"), "error port 1e30");
        check(has_error("server", "max_upload_mb"), "error max_upload_mb -1");
        check(has_error("server", "max_audio_seconds"), "error max_audio_seconds huge");
        auto parsed2 = parse_toml_string("[server]\nmax_upload_mb=2000\n");
        auto issues2 = validate_config_data(parsed2.data);
        bool upload_hi = false;
        for (const auto& i : issues2)
            if (i.level == "error" && i.section == "server" && i.key == "max_upload_mb") upload_hi = true;
        check(upload_hi, "error max_upload_mb huge");
    }
    // Config file invalid TOML / missing file.
    {
        fs::path tmp = fs::temp_directory_path() / ("deckvox_test_" + std::to_string(::getpid()));
        fs::create_directories(tmp);
        fs::path bad = tmp / "config.toml";
        write_file_private(bad, "[dictation\nmode = 'hybrid'\n");
        auto issues = validate_config_file(bad);
        check(issues.size() == 1 && issues[0].level == "error" &&
                  issues[0].message.find("invalid TOML") != std::string::npos,
              "invalid toml issue");
        auto missing = validate_config_file(tmp / "nonexistent.toml");
        check(missing.empty(), "missing config clean");
        fs::remove_all(tmp);
    }
    // cfg_str precedence: non-empty env > empty env (reset default) > non-empty toml > default.
    {
        ConfigTable cfg;
        ConfigValue v;
        v.type = ConfigValue::Type::String;
        v.s = "English";
        cfg["language"] = v;
        ConfigValue empty;
        empty.type = ConfigValue::Type::String;
        empty.s = "";
        cfg["vad_model"] = empty;

        unsetenv("DECKVOX_TEST_LANG");
        check_eq(cfg_str(cfg, "DECKVOX_TEST_LANG", "language", ""), "English", "toml string");
        setenv("DECKVOX_TEST_LANG", "", 1);
        check_eq(cfg_str(cfg, "DECKVOX_TEST_LANG", "language", ""), "", "empty env resets");
        setenv("DECKVOX_TEST_LANG", " zh ", 1);
        check_eq(cfg_str(cfg, "DECKVOX_TEST_LANG", "language", ""), "zh", "env strips");
        unsetenv("DECKVOX_TEST_LANG");
        check_eq(cfg_str(cfg, "DECKVOX_TEST_VAD", "vad_model", "/default/vad.gguf"),
                 "/default/vad.gguf", "empty toml placeholder falls back");
        unsetenv("DECKVOX_TEST_VAD");
    }
    // cfg_int/float reject booleans and non-finite.
    {
        ConfigTable cfg;
        ConfigValue b;
        b.type = ConfigValue::Type::Bool;
        b.b = true;
        cfg["n"] = b;
        unsetenv("DECKVOX_TEST_NUM");
        check_eq(cfg_int(cfg, "DECKVOX_TEST_NUM", "n", 7), static_cast<int64_t>(7),
                 "cfg_int rejects bool");
        check_eq(cfg_float(cfg, "DECKVOX_TEST_NUM", "n", 2.5), 2.5, "cfg_float rejects bool");
        ConfigValue s;
        s.type = ConfigValue::Type::String;
        s.s = "nan";
        cfg["n"] = s;
        check_eq(cfg_float(cfg, "DECKVOX_TEST_NUM", "n", 2.5), 2.5, "cfg_float rejects nan");
        s.s = "12";
        cfg["n"] = s;
        check_eq(cfg_int(cfg, "DECKVOX_TEST_NUM", "n", 7), static_cast<int64_t>(12),
                 "cfg_int string coercion");
        setenv("DECKVOX_TEST_NUM", "0", 1);
        check_eq(cfg_bool(cfg, "DECKVOX_TEST_NUM", "n", true), false, "cfg_bool env false");
        setenv("DECKVOX_TEST_NUM", "", 1);
        check_eq(cfg_bool(cfg, "DECKVOX_TEST_NUM", "n", true), true, "cfg_bool env empty");
        unsetenv("DECKVOX_TEST_NUM");
    }
    // Section lookup ignores non-tables.
    {
        auto parsed = parse_toml_string("server = 3\n[dictation]\nmode=\"hold\"\n");
        check(section_dict(parsed.data, "server")->empty(), "non-table section ignored");
        check(!section_dict(parsed.data, "dictation")->empty(), "table section found");
    }
    // Version consistency.
    check(!version_string().empty() && version_string() == std::string(kVersion), "version string");
}

void test_daemon_helpers() {
    // RMS quantization / dead-mic silence flag.
    {
        std::vector<float> zeros(512, 0.0f);
        auto [lvl0, zero0] = compute_rms_level(zeros.data(), zeros.size());
        check(lvl0 == 0 && zero0, "rms zeros flag digital silence");
        std::vector<float> loud(512, 0.25f);
        auto [lvl_loud, zero_loud] = compute_rms_level(loud.data(), loud.size());
        check(!zero_loud && lvl_loud >= 7, "rms loud level");
    }
    // Audio segment merging: gaps, duration cap, generation mismatch.
    {
        CapturedSegment s1, s2, s3, s1b, s2_gen;
        s1.samples.assign(16000, 1.0f);
        s1.start_sample = 0;
        s2.samples.assign(16000, 2.0f);
        s2.gap_sec = 0.5;
        s2.start_sample = 24000;
        s3.samples.assign(16000, 3.0f);
        s3.gap_sec = 2.0;
        s3.start_sample = 72000;
        auto merged = merge_audio_segments(s1, s2, 1.2, 12.0);
        check(merged.has_value(), "merge short gap succeeds");
        check_eq(merged->samples.size(), static_cast<size_t>(16000 + static_cast<int>(std::lround(0.35 * 16000)) + 16000),
                 "merge silence clamp and length");
        check(!merge_audio_segments(s2, s3, 1.2, 12.0).has_value(), "merge long gap refused");
        check(!merge_audio_segments(s1, s2, 1.2, 1.5).has_value(), "merge duration cap refused");
        s1.utterance_gen = 1;
        s2_gen = s2;
        s2_gen.utterance_gen = 2;
        s1b = s1;
        s1b.gap_sec = 0.5;
        check(!merge_audio_segments(s1, s2_gen).has_value(), "merge generation mismatch refused");
        s1.gap_sec = 0.5;
        auto merged_same = merge_audio_segments(s1b, s1);
        check(merged_same.has_value() && merged_same->utterance_gen == 1, "merge preserves generation");
    }
    // Stitch transcript pair and join.
    {
        auto joined = join_stitched_transcripts({{"I went to the store.", std::nullopt},
                                                 {"And then I came home.", 0.6}},
                                                1.5, true);
        check_eq(joined, "I went to the store and then I came home.", "join strips period lowercases");
        auto long_pause = join_stitched_transcripts({{"We are done.", std::nullopt},
                                                     {"Next sentence.", 1.8}},
                                                    1.5, true);
        check_eq(long_pause, "We are done. Next sentence.", "join long pause keeps sentence");
        auto preserve = join_stitched_transcripts({{"I went to the store.", std::nullopt},
                                                   {"I'm back now.", 0.4},
                                                   {"API worked.", 0.5}},
                                                  1.5, true);
        check_eq(preserve, "I went to the store I'm back now API worked.", "join preserves I and API");
        auto punct = join_stitched_transcripts({{"Are you sure?", std::nullopt},
                                                {"Yes!", 0.4},
                                                {"Wait...", 0.4},
                                                {"Okay.", 0.4}},
                                               1.5, true);
        check_eq(punct, "Are you sure? Yes! Wait... Okay.", "join preserves ?, !, ellipsis");
        auto no_lower = join_stitched_transcripts({{"Go to the store.", std::nullopt},
                                                   {"And then.", 0.5}},
                                                  1.5, false);
        check_eq(no_lower, "Go to the store And then.", "join lowercase disabled");
        auto cjk = join_stitched_transcripts({{"我去商店。", std::nullopt},
                                              {"然後回家。", 0.5}},
                                             1.5, true);
        check_eq(cjk, "我去商店。然後回家。", "join CJK punctuation untouched");
        auto pair = stitch_transcript_pair("Hello.", "World", 0.4, 1.5, true);
        check_eq(pair.first, "Hello", "stitch pair prev");
        check_eq(pair.second, "world", "stitch pair next");
        auto pair_long = stitch_transcript_pair("Hello.", "World", 1.6, 1.5, true);
        check_eq(pair_long.first, "Hello.", "stitch long pause unchanged");
    }
    // Preview formatting and vocabulary aliases.
    {
        check_eq(format_preview_text("  HELLO   WORLD "), "hello world", "preview upper");
        check_eq(format_preview_text("昨天是 MONDAY"), "昨天是 monday", "preview cjk upper");
        check_eq(format_preview_text("Mixed Case"), "Mixed Case", "preview mixed");
        check_eq(format_preview_text("   "), "", "preview blank");
        check_eq(format_preview_text("abcdef", 1), "…", "preview max 1");
        auto clipped = format_preview_text(std::string(120, 'a'), 20);
        check_eq(utf8_length(clipped), static_cast<size_t>(20), "preview clipped len");
        check(clipped.rfind("…", 0) == 0, "preview clipped ellipsis");
        std::map<std::string, std::string> vocab = {
            {"deck vox", "Deckvox"}, {"cube control", "kubectl"}, {"语音助手", "Deckvox語音"}};
        check_eq(apply_vocabulary_aliases("Run cube control with deck vox and 语音助手.", vocab),
                 "Run kubectl with Deckvox and Deckvox語音.", "vocabulary aliases");
        check_eq(apply_vocabulary_aliases("deck voxels deck vox", vocab), "deck voxels Deckvox",
                 "vocabulary ascii word boundaries");
    }
    // Chinese script conversion profiles (bundled OpenCC dictionaries).
    {
        check_eq(convert_chinese_variant("软件和内存测试。", "s2twp"), "軟體和記憶體測試。",
                 "chinese s2twp phrases");
        check_eq(convert_chinese_variant("鼠标和键盘", "s2twp"), "滑鼠和鍵盤", "chinese s2twp input");
        check_eq(convert_chinese_variant("台湾", "s2twp"), "臺灣", "chinese s2twp variant");
        check_eq(convert_chinese_variant("视频", "s2twp"), "影片", "chinese s2twp video");
        check_eq(convert_chinese_variant("软件和内存测试。", "s2tw"), "軟件和內存測試。",
                 "chinese s2tw");
        check_eq(convert_chinese_variant("里面", "s2tw"), "裡面", "chinese s2tw variant");
        check_eq(convert_chinese_variant("软件和内存测试。", "s2t"), "軟件和內存測試。",
                 "chinese s2t");
        check_eq(convert_chinese_variant("台湾", "s2hk"), "台灣", "chinese s2hk variant");
        check_eq(convert_chinese_variant("語音識別測試。", "t2s"), "语音识别测试。",
                 "chinese t2s");
        check_eq(convert_chinese_variant("测试 VIDEO 内存", "s2twp"), "測試 VIDEO 記憶體",
                 "chinese preserves ASCII");
        check_eq(convert_chinese_variant("测试", "none"), "测试", "chinese none unchanged");
        check_eq(convert_chinese_variant("测试", "bogus"), "测试", "chinese unknown unchanged");
        check_eq(convert_chinese_variant("一出戏一发千钧一周年一周天", "s2t"),
                 "一齣戲一髮千鈞一週年一周天", "chinese s2t disambiguating phrases");
    }
    // Speaker profile normalization/similarity and JSON roundtrip.
    {
        auto n = normalize_embedding({3.0f, 4.0f});
        check(std::fabs(n[0] - 0.6f) < 1e-6f && std::fabs(n[1] - 0.8f) < 1e-6f,
              "speaker normalize embedding");
        check(std::fabs(cosine_similarity({1.0f, 0.0f}, {1.0f, 0.0f}) - 1.0f) < 1e-6f,
              "speaker cosine identical");
        check(std::fabs(cosine_similarity({1.0f, 0.0f}, {0.0f, 1.0f})) < 1e-6f,
              "speaker cosine orthogonal");
        {
            const float nan_v = std::numeric_limits<float>::quiet_NaN();
            const float inf_v = std::numeric_limits<float>::infinity();
            auto z = normalize_embedding({0.0f, 0.0f});
            check(z.size() == 2 && z[0] == 0.0f && z[1] == 0.0f, "speaker normalize zero");
            auto nn = normalize_embedding({nan_v, 1.0f});
            check(nn.size() == 2 && std::isfinite(nn[0]) && std::isfinite(nn[1]),
                  "speaker normalize nan finite");
            auto ni = normalize_embedding({inf_v, 1.0f});
            check(ni.size() == 2 && std::isfinite(ni[0]) && std::isfinite(ni[1]),
                  "speaker normalize inf finite");
            check(cosine_similarity({0.0f, 0.0f}, {1.0f, 0.0f}) == 0.0f,
                  "speaker cosine zero");
            check(cosine_similarity({nan_v, 1.0f}, {1.0f, 0.0f}) == 0.0f,
                  "speaker cosine nan");
            check(cosine_similarity({inf_v, 0.0f}, {1.0f, 0.0f}) == 0.0f,
                  "speaker cosine inf");
        }
        fs::path tmp = fs::temp_directory_path() / ("deckvox_voice_" + std::to_string(::getpid()));
        fs::create_directories(tmp);
        SpeakerProfile p;
        p.name = "tester";
        p.model = "model.onnx";
        p.dim = 2;
        p.threshold = 0.4;
        p.sample_count = 1234;
        p.embedding = normalize_embedding({3.0f, 4.0f});
        std::string err;
        fs::path path = tmp / "voice_profile.json";
        check(p.save(path, &err), "speaker profile save: " + err);
        SpeakerProfile q;
        check(q.load(path, &err), "speaker profile load: " + err);
        check_eq(q.name, "tester", "speaker profile name");
        check_eq(q.dim, 2, "speaker profile dim");
        check_eq(q.sample_count, 1234, "speaker profile count");
        check(std::fabs(cosine_similarity(p.embedding, q.embedding) - 1.0f) < 1e-5f,
              "speaker profile embedding roundtrip");
        fs::remove_all(tmp);
    }
    // Terminal class detection.
    {
        check(is_terminal_window_class("konsole org.kde.konsole"), "terminal konsole");
        check(is_terminal_window_class("Alacritty"), "terminal alacritty");
        check(is_terminal_window_class("com.mitchellh.ghostty"), "terminal ghostty");
        check(is_terminal_window_class("org.wezfurlong.wezterm"), "terminal wezterm");
        check(!is_terminal_window_class("Navigator firefox"), "non-terminal firefox");
        check(!is_terminal_window_class("discord"), "non-terminal discord");
        check(!is_terminal_window_class(std::nullopt), "non-terminal none");
    }
    // Steam Deck HID button contract + isolation.
    {
        check_eq(deck_button_map().at("DPAD_UP").first, 9, "dpad up byte");
        check_eq(deck_button_map().at("DPAD_RIGHT").second, static_cast<uint8_t>(1 << 1), "dpad right mask");
        check_eq(deck_button_map().at("DPAD_LEFT").second, static_cast<uint8_t>(1 << 2), "dpad left mask");
        check_eq(deck_button_map().at("DPAD_DOWN").second, static_cast<uint8_t>(1 << 3), "dpad down mask");
        check_eq(deck_button_map().at("L5").second, static_cast<uint8_t>(1 << 7), "l5 mask");
        std::array<uint8_t, 64> base{};
        base[2] = 0x09;
        base[3] = 0x40;
        for (const auto& [name, spec] : deck_button_map()) {
            auto pkt = base;
            auto off = decode_deck_button(pkt.data(), pkt.size(), name);
            check(off.has_value() && !*off, "button initially released " + name);
            pkt[static_cast<size_t>(spec.first)] |= spec.second;
            auto on = decode_deck_button(pkt.data(), pkt.size(), name);
            check(on.has_value() && *on, "button pressed " + name);
            for (const auto& [other, _] : deck_button_map()) {
                if (other == name) continue;
                auto o = decode_deck_button(pkt.data(), pkt.size(), other);
                check(o.has_value() && !*o, "button isolation " + name + "/" + other);
            }
        }
        std::array<uint8_t, 64> wrong{};
        wrong[2] = 0x01;
        check(!decode_deck_button(wrong.data(), wrong.size(), "R1").has_value(), "wrong hid packet ignored");
        check(!decode_deck_button(base.data(), 10, "R1").has_value(), "short hid packet ignored");
        auto report = build_haptic_feature_report(0, 1500, 10000, 2);
        check_eq(report.size(), static_cast<size_t>(65), "haptic report length");
        check_eq(report[1], static_cast<uint8_t>(0x8F), "haptic report id");
        check_eq(report[2], static_cast<uint8_t>(0x07), "haptic payload length");
        check_eq(report[4], static_cast<uint8_t>(1500 & 0xFF), "haptic amp low");
        check_eq(report[8], static_cast<uint8_t>(2), "haptic count low");
    }
    // WAV roundtrip and validation.
    {
        fs::path tmp = fs::temp_directory_path() / ("deckvox_helpers_" + std::to_string(::getpid()));
        fs::create_directories(tmp);
        std::vector<float> samples(1600);
        for (size_t i = 0; i < samples.size(); ++i)
            samples[i] = static_cast<float>(std::sin(static_cast<double>(i) * 0.05) * 0.5);
        fs::path wav = tmp / "tone.wav";
        write_pcm16_wav(wav, samples.data(), samples.size(), kSampleRate);
        std::vector<float> readback;
        std::string err;
        check(read_wav_mono_16k(wav, &readback, &err), "wav roundtrip read");
        check_eq(readback.size(), samples.size(), "wav roundtrip size");
        double max_err = 0.0;
        for (size_t i = 0; i < std::min(readback.size(), samples.size()); ++i)
            max_err = std::max(max_err, std::fabs(static_cast<double>(readback[i] - samples[i])));
        check(max_err < 0.001, "wav roundtrip tolerance");
        fs::path bad = tmp / "bad.wav";
        write_file_private(bad, "not a wav");
        check(!read_wav_mono_16k(bad, &readback, &err), "wav rejects invalid file");
        // Malformed chunk_len = 0xFFFFFFFF must fail cleanly without overflow/loop.
        {
            std::string raw;
            auto put16 = [&](uint16_t v) {
                raw.push_back(static_cast<char>(v & 0xFF));
                raw.push_back(static_cast<char>((v >> 8) & 0xFF));
            };
            auto put32 = [&](uint32_t v) {
                raw.push_back(static_cast<char>(v & 0xFF));
                raw.push_back(static_cast<char>((v >> 8) & 0xFF));
                raw.push_back(static_cast<char>((v >> 16) & 0xFF));
                raw.push_back(static_cast<char>((v >> 24) & 0xFF));
            };
            raw += "RIFF";
            put32(52);
            raw += "WAVE";
            raw += "JUNK";
            put32(0xFFFFFFFFu);
            put32(0);
            raw += "fmt ";
            put32(16);
            put16(1);      // PCM
            put16(1);      // mono
            put32(16000);  // sample rate
            put32(32000);  // byte rate
            put16(2);      // block align
            put16(16);     // bits per sample
            raw += "data";
            put32(4);
            put32(0);
            fs::path huge_chunk = tmp / "huge_chunk.wav";
            write_file_private(huge_chunk, raw);
            check(!read_wav_mono_16k(huge_chunk, &readback, &err), "wav rejects 0xFFFFFFFF chunk");
        }
        // Valid WAV with 'data' chunk appearing before 'fmt ' chunk.
        {
            std::string raw;
            auto put16 = [&](uint16_t v) {
                raw.push_back(static_cast<char>(v & 0xFF));
                raw.push_back(static_cast<char>((v >> 8) & 0xFF));
            };
            auto put32 = [&](uint32_t v) {
                raw.push_back(static_cast<char>(v & 0xFF));
                raw.push_back(static_cast<char>((v >> 8) & 0xFF));
                raw.push_back(static_cast<char>((v >> 16) & 0xFF));
                raw.push_back(static_cast<char>((v >> 24) & 0xFF));
            };
            raw += "RIFF";
            put32(4 + 8 + 4 + 8 + 16);
            raw += "WAVE";
            raw += "data";
            put32(4);
            put16(0);
            put16(16384);
            raw += "fmt ";
            put32(16);
            put16(1);      // PCM
            put16(1);      // mono
            put32(16000);  // sample rate
            put32(32000);  // byte rate
            put16(2);      // block align
            put16(16);     // bits per sample
            fs::path reordered = tmp / "data_before_fmt.wav";
            write_file_private(reordered, raw);
            check(read_wav_mono_16k(reordered, &readback, &err), "wav data before fmt");
            check_eq(readback.size(), static_cast<size_t>(2), "wav data before fmt size");
            if (readback.size() == 2) {
                check(std::fabs(readback[1] - 0.5f) < 0.001f, "wav data before fmt sample");
            }
        }
        fs::remove_all(tmp);
    }
    // Daemon config loading and CLI override semantics.
    {
        std::string old_cfg = env_or("DECKVOX_CONFIG", "");
        std::optional<std::string> old_token = env_value("VOICE_API_TOKEN");
        fs::path tmp = fs::temp_directory_path() / ("deckvox_cfg_" + std::to_string(::getpid()));
        fs::create_directories(tmp);
        fs::path cfg_file = tmp / "config.toml";
        write_file_private(cfg_file,
                           "[server]\napi_token=\"tok\"\n"
                           "[dictation]\nserver_url=\"http://127.0.0.1:9999\"\nmode=\"hold\"\n"
                           "button=\"R4\"\ncancel_button=\"L4\"\nwarm_mic=false\nhistory_size=3\n"
                           "vad_threshold=0.6\n"
                           "[vocabulary]\n\"deck vox\" = \"Deckvox\"\n");
        setenv("DECKVOX_CONFIG", cfg_file.c_str(), 1);
        unsetenv("VOICE_API_TOKEN");
        unsetenv("DICTATION_BUTTON");
        unsetenv("DICTATION_MODE");
        unsetenv("DICTATION_WARM_MIC");
        unsetenv("DICTATION_HISTORY_SIZE");
        unsetenv("VOICE_SERVER_URL");
        DaemonConfig cfg = load_daemon_config();
        check_eq(cfg.mode, "hold", "daemon cfg mode");
        check_eq(cfg.button, "R4", "daemon cfg button");
        check_eq(cfg.cancel_button, "L4", "daemon cfg cancel");
        check(!cfg.warm_mic, "daemon cfg warm_mic");
        check_eq(cfg.history_max_items, 3, "daemon cfg history size");
        check(std::fabs(cfg.vad_threshold - 0.6) < 1e-9, "daemon cfg vad threshold");
        check_eq(cfg.server_url, "http://127.0.0.1:9999", "daemon cfg server url");
        check_eq(cfg.api_token, "tok", "daemon cfg api token");
        check_eq(cfg.vocabulary.at("deck vox"), "Deckvox", "daemon cfg vocabulary");
        apply_config_cli_overrides(cfg, {{"button", "l4"}, {"mode", "toggle"}, {"warm_mic", "true"},
                                         {"server_url", "http://127.0.0.1:7777/"}});
        check_eq(cfg.button, "L4", "override button upper");
        check_eq(cfg.mode, "toggle", "override mode");
        check(cfg.warm_mic, "override warm_mic");
        check_eq(cfg.server_url, "http://127.0.0.1:7777", "override server url strips slash");
        fs::remove_all(tmp);
        if (old_cfg.empty()) unsetenv("DECKVOX_CONFIG");
        else setenv("DECKVOX_CONFIG", old_cfg.c_str(), 1);
        if (old_token) setenv("VOICE_API_TOKEN", old_token->c_str(), 1);
        else unsetenv("VOICE_API_TOKEN");
    }
}

}  // namespace

int main() {
    init_logging("DECKVOX_TEST_LOG_LEVEL");
    test_commands();
    test_common();
    test_config();
    test_daemon_helpers();
    if (g_failures) {
        std::cerr << g_failures << " failure(s) out of " << g_checks << " checks\n";
        return 1;
    }
    std::cout << "All " << g_checks << " native checks passed\n";
    return 0;
}

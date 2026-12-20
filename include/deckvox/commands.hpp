#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace deckvox {

struct VoiceAction {
    std::string kind;   // key, delete_last, clear_all, copy_all, delete_line,
                        // paste_last, cancel_dictation, stop_dictation
    std::string label;
    std::string key;
    bool ctrl = false;
    bool shift = false;
    int repeat = 1;
};

constexpr int kMaxChainSteps = 8;
constexpr int kMaxRepeat = 20;

// Parse a standalone command or an all-or-nothing multi-step command chain.
std::vector<VoiceAction> parse_voice_commands(std::string_view text);
bool parse_voice_command(std::string_view text, VoiceAction* out);

// Convert standalone or inline English/Chinese spoken punctuation into symbols.
std::string apply_spoken_punctuation(std::string_view text);

// Normalize helper exposed for tests / callers that need the same cleaning rules.
std::string normalize_voice_command(std::string_view text);

}  // namespace deckvox

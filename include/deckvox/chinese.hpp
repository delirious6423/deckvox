#pragma once

#include <string>

namespace deckvox {

// Convert Chinese text between simplified/traditional script profiles using
// the bundled OpenCC dictionaries. Supported variants:
//   none/off/0/false, s2t, s2tw, s2twp (Taiwan phrases), s2hk, t2s.
// Unknown variants leave the text unchanged and log a one-time warning.
std::string convert_chinese_variant(const std::string& text, const std::string& variant);

}  // namespace deckvox

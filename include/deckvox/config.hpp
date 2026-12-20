#pragma once

#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace deckvox {

namespace fs = std::filesystem;

struct ConfigValue;
using ConfigTable = std::map<std::string, ConfigValue>;

struct ConfigValue {
    enum class Type { Null, Bool, Int, Float, String, Array, Table };
    Type type = Type::Null;
    bool b = false;
    int64_t i = 0;
    double f = 0.0;
    std::string s;
    std::vector<ConfigValue> array;
    ConfigTable table;

    bool is_table() const { return type == Type::Table; }
    bool is_string() const { return type == Type::String; }
    bool is_bool() const { return type == Type::Bool; }
    bool is_int() const { return type == Type::Int; }
    bool is_number() const { return type == Type::Int || type == Type::Float; }
};

struct ParsedToml {
    bool ok = true;
    bool present = false;
    std::string error;
    ConfigTable data;
};

// Parse a TOML file. Missing/unreadable/invalid files return empty data with ok=false
// (present is false only when the file does not exist).
ParsedToml parse_toml_file(const fs::path& path);
ParsedToml parse_toml_string(std::string_view text);

struct ConfigIssue {
    std::string level;  // "error" | "warning"
    std::string section;
    std::string key;
    std::string message;
    std::string format() const;
};

// Coercion helpers implementing env > TOML > default precedence and leniency.
std::string cfg_str(const ConfigTable& cfg, const std::string& env_key,
                    const std::string& toml_key, const std::string& def);
bool cfg_bool(const ConfigTable& cfg, const std::string& env_key,
              const std::string& toml_key, bool def);
double cfg_float(const ConfigTable& cfg, const std::string& env_key,
                 const std::string& toml_key, double def);
int64_t cfg_int(const ConfigTable& cfg, const std::string& env_key,
                const std::string& toml_key, int64_t def);

const ConfigTable* section_dict(const ConfigTable& data, const std::string& name);

std::vector<ConfigIssue> validate_config_data(const ConfigTable& data);
std::vector<ConfigIssue> validate_config_file(const fs::path& path);

const std::vector<std::string>& valid_buttons();
const std::vector<std::string>& valid_modes();
const std::vector<std::string>& valid_paste_shortcuts();
const std::vector<std::string>& valid_chinese_variants();
const std::vector<std::string>& valid_hud_positions();

}  // namespace deckvox

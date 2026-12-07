#pragma once
// A stored setting as the core reads it (core_v4.cpp read_setting): the Win32 profile reader trims the text and drops one
// pair of matching quotes around it, then the schema decodes it. The launcher shows a setting from this, so its tick
// matches what the mod gets ("True", "yes" or a quoted string value used to show differently from what the game used).
#include "settings_schema.h"

#include <optional>
#include <string>

namespace swml_settings_value {
// GetPrivateProfileString's view of the stored text (Windows' GetPrivateProfileSection keeps the quotes).
inline std::wstring profile_text(const std::wstring& raw) {
    const auto begin = raw.find_first_not_of(L" \t");
    if (begin == raw.npos) return {};
    std::wstring value = raw.substr(begin, raw.find_last_not_of(L" \t") - begin + 1);
    if (value.size() >= 2 && (value.front() == L'"' || value.front() == L'\'') && value.back() == value.front())
        value = value.substr(1, value.size() - 2);
    return value;
}
// The value the mod gets, or nothing when the core rejects the stored text (the mod then gets the field's default).
inline std::optional<swml_json::Value> as_core_reads(const swml_settings::Field& field, const std::string& profile_utf8) {
    try { return swml_settings::decode(field, profile_utf8); }
    catch (const std::exception&) { return std::nullopt; }
}
// Text for a non-checkbox field: strings as they are, other values as JSON (numbers).
inline std::string display(const swml_json::Value& value) {
    return value.is_string() ? value.string() : swml_json::dump(value);
}
} // namespace swml_settings_value

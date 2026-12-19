#pragma once
// Reads values out of the runtime's status JSON, without building a tree of it.
#include <charconv>
#include <string>
#include <string_view>
#include <vector>

namespace cheeky::companion {
// The raw text after "key": in this object, not in nested ones. Empty when absent.
inline std::string_view json_member(std::string_view object, std::string_view key) {
    const auto white = [](char c) { return c == ' ' || c == '\r' || c == '\n' || c == '\t'; };
    std::size_t i = object.find('{');
    const auto skip_string = [&] { for (++i; i < object.size() && object[i] != '"'; ++i) if (object[i] == '\\') ++i; };
    if (i == object.npos) return {};
    for (++i; i < object.size();) {
        while (i < object.size() && (object[i] == ',' || white(object[i]))) ++i;
        if (i >= object.size() || object[i] != '"') return {};
        const auto name = i + 1;
        skip_string();
        if (i >= object.size()) return {};
        const bool found = object.substr(name, i - name) == key;
        for (++i; i < object.size() && white(object[i]); ++i) {}
        if (i >= object.size() || object[i] != ':') return {};
        for (++i; i < object.size() && white(object[i]); ++i) {}
        const auto begin = i;
        for (int depth = 0; i < object.size(); ++i) {
            const char c = object[i];
            if (c == '"') skip_string();
            else if (c == '{' || c == '[') ++depth;
            else if ((c == '}' || c == ']') && depth-- == 0) break;
            else if (c == ',' && depth == 0) break;
        }
        if (i > object.size()) return {};
        if (found) {
            auto end = i;
            while (end > begin && white(object[end - 1])) --end;
            return object.substr(begin, end - begin);
        }
        if (i < object.size() && object[i] != ',') return {};
    }
    return {};
}
// The objects of an array, in order.
inline std::vector<std::string_view> json_objects(std::string_view array) {
    std::vector<std::string_view> objects;
    std::size_t start{};
    int depth{};
    bool quoted{};
    for (std::size_t i = 0; i < array.size(); ++i) {
        const char c = array[i];
        if (quoted) { if (c == '\\') ++i; else quoted = c != '"'; }
        else if (c == '"') quoted = true;
        else if (c == '{') { if (!depth++) start = i; }
        else if (c == '}' && depth > 0 && !--depth) objects.push_back(array.substr(start, i + 1 - start));
    }
    return objects;
}
inline std::string json_text(std::string_view raw) {
    if (raw.size() < 2 || raw.front() != '"') return {};
    std::string text;
    for (std::size_t i = 1; i + 1 < raw.size(); ++i) {
        if (raw[i] != '\\' || i + 2 >= raw.size()) { text += raw[i]; continue; }
        const char c = raw[++i];
        if (c == 'u') { text += ' '; i += 4; } // Only control characters are written this way.
        else text += c == 'n' || c == 't' || c == 'r' ? ' ' : c;
    }
    return text;
}
inline double parse_number(std::string_view raw) {
    if (raw == "true") return 1;
    double value{};
    std::from_chars(raw.data(), raw.data() + raw.size(), value);
    return value;
}
}

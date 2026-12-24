#include "LegacyDispatch.hpp"

#include <format>

#include <hyprutils/memory/Casts.hpp>

using Hyprutils::Memory::sc;

static bool isSpace(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v';
}

static std::string_view trim(std::string_view s) {
    while (!s.empty() && isSpace(s.front()))
        s.remove_prefix(1);
    while (!s.empty() && isSpace(s.back()))
        s.remove_suffix(1);
    return s;
}

// Splits off the first whitespace-delimited word; `rest` is what follows it, trimmed.
static std::string_view firstWord(std::string_view s, std::string_view& rest) {
    s           = trim(s);
    size_t wEnd = 0;
    while (wEnd < s.size() && !isSpace(s[wEnd]))
        ++wEnd;

    rest = trim(s.substr(wEnd));
    return s.substr(0, wEnd);
}

std::string Config::Lua::luaQuote(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 2);
    out += '"';

    for (const char c : s) {
        const auto byte = sc<unsigned char>(c);
        // \ddd is always exactly three digits, so a following digit can never extend it
        if (c == '"' || c == '\\' || byte < 0x20 || byte == 0x7f)
            out += std::format("\\{:03d}", byte);
        else
            out += c;
    }

    out += '"';
    return out;
}

static std::optional<std::string> translateTagWindow(std::string_view args) {
    std::string_view selector;
    const auto       tag = firstWord(args, selector);
    if (tag.empty())
        return std::nullopt; // nothing to tag: let the normal path report the error

    if (selector.empty())
        return std::format("hl.dsp.window.tag({{ tag = {} }})", Config::Lua::luaQuote(tag));

    return std::format("hl.dsp.window.tag({{ tag = {}, window = {} }})", Config::Lua::luaQuote(tag), Config::Lua::luaQuote(selector));
}

std::optional<std::string> Config::Lua::translateLegacyDispatch(std::string_view in) {
    std::string_view args;
    const auto       name = firstWord(in, args);

    if (name == "tagwindow")
        return translateTagWindow(args);

    return std::nullopt;
}

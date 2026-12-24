#pragma once

#include <optional>
#include <string>
#include <string_view>

// HypXRland fork-only: classic-syntax `hyprctl dispatch` under the Lua config provider.
//
// Under Lua, `hyprctl dispatch <x>` evaluates `return hl.dispatch(<x>)`, so the classic form
// `dispatch tagwindow +stereo-sbs pid:1234` is a Lua syntax error and silently does nothing. That
// form is a published ABI here: mpv-hypxr-stereo.lua and game mods (Torchbearer, Alan Wake
// Remastered) tag their own window `stereo-<layout>` with it over socket1. A small allowlist of
// classic dispatchers is translated to its Lua equivalent instead; anything else is left alone.
// See docs/openxr/05-configuration.md §8.6.
namespace Config::Lua {
    // A Lua string literal that evaluates to exactly `s`. Every byte that could end the literal or
    // change its meaning (quote, backslash, control bytes, DEL) is written as a decimal escape, so
    // the result is always one complete literal: an argument cannot inject Lua.
    std::string luaQuote(std::string_view s);

    // `in` is the request after the `dispatch ` keyword. Returns the Lua expression to pass to
    // hl.dispatch(...) when `in` is classic syntax for an allowlisted dispatcher (the first
    // whitespace-delimited word IS the dispatcher name), otherwise nullopt.
    //
    // Allowlist:
    //   tagwindow <tag> [selector]  ->  hl.dsp.window.tag({ tag = <tag>, window = <selector> })
    //                                   the selector is the rest of the line, trimmed; omitted
    //                                   means the focused window, as in the classic dispatcher.
    std::optional<std::string> translateLegacyDispatch(std::string_view in);
}

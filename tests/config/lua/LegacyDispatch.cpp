#include <config/lua/LegacyDispatch.hpp>

#include <gtest/gtest.h>

#include <optional>
#include <string>

extern "C" {
#include <lualib.h>
#include <lauxlib.h>
}

using namespace Config::Lua;

// Evaluates the translated expression in a bare Lua state whose hl.dsp.window.tag records the
// table it was called with, so the tests check what Lua actually SEES, not the string's shape.
class CTagProbe {
  public:
    CTagProbe() : m_lua(luaL_newstate()) {
        luaL_openlibs(m_lua);
        luaL_dostring(m_lua,
                      "pwned = false\n"
                      "hl = { dsp = { window = { tag = function(t) called = t; return 'closure' end } } }");
    }

    ~CTagProbe() {
        lua_close(m_lua);
    }

    CTagProbe(const CTagProbe&)            = delete;
    CTagProbe& operator=(const CTagProbe&) = delete;

    // true if the chunk `return <expr>` compiled and ran
    bool run(const std::string& expr) {
        return luaL_dostring(m_lua, ("return " + expr).c_str()) == LUA_OK;
    }

    std::optional<std::string> field(const char* name) {
        lua_getglobal(m_lua, "called");
        if (!lua_istable(m_lua, -1)) {
            lua_pop(m_lua, 1);
            return std::nullopt;
        }
        lua_getfield(m_lua, -1, name);
        std::optional<std::string> out;
        if (lua_isstring(m_lua, -1)) {
            size_t      len = 0;
            const char* s   = lua_tolstring(m_lua, -1, &len);
            out             = std::string(s, len);
        }
        lua_pop(m_lua, 2);
        return out;
    }

    bool global(const char* name) {
        lua_getglobal(m_lua, name);
        const bool v = lua_toboolean(m_lua, -1);
        lua_pop(m_lua, 1);
        return v;
    }

    std::optional<std::string> evalString(const std::string& expr) {
        if (luaL_dostring(m_lua, ("return " + expr).c_str()) != LUA_OK || !lua_isstring(m_lua, -1))
            return std::nullopt;
        size_t      len = 0;
        const char* s   = lua_tolstring(m_lua, -1, &len);
        std::string out(s, len);
        lua_pop(m_lua, 1);
        return out;
    }

  private:
    lua_State* m_lua = nullptr;
};

TEST(LegacyDispatch, TagWindowWithSelector) {
    const auto out = translateLegacyDispatch("tagwindow +stereo-sbs pid:1234");
    ASSERT_TRUE(out.has_value());
    EXPECT_EQ(*out, R"(hl.dsp.window.tag({ tag = "+stereo-sbs", window = "pid:1234" }))");

    CTagProbe probe;
    ASSERT_TRUE(probe.run(*out));
    EXPECT_EQ(probe.field("tag"), "+stereo-sbs");
    EXPECT_EQ(probe.field("window"), "pid:1234");
}

TEST(LegacyDispatch, TagWindowWithoutSelectorTargetsFocused) {
    const auto out = translateLegacyDispatch("tagwindow -stereo-htab");
    ASSERT_TRUE(out.has_value());
    EXPECT_EQ(*out, R"(hl.dsp.window.tag({ tag = "-stereo-htab" }))");

    CTagProbe probe;
    ASSERT_TRUE(probe.run(*out));
    EXPECT_EQ(probe.field("tag"), "-stereo-htab");
    EXPECT_EQ(probe.field("window"), std::nullopt);
}

TEST(LegacyDispatch, SelectorIsTheRestOfTheLineTrimmed) {
    const auto out = translateLegacyDispatch("  tagwindow\t+stereo-sbs   title:My Movie (2024)  ");
    ASSERT_TRUE(out.has_value());

    CTagProbe probe;
    ASSERT_TRUE(probe.run(*out));
    EXPECT_EQ(probe.field("tag"), "+stereo-sbs");
    EXPECT_EQ(probe.field("window"), "title:My Movie (2024)");
}

TEST(LegacyDispatch, CraftedArgumentsCannotInjectLua) {
    // each would run `pwned = true` if it escaped its string literal
    for (const std::string tag : {
             R"(+x"}) pwned = true --)",
             R"(+x\"}) pwned = true --)",
             R"(+x]]..(function() pwned = true end)()..[[)",
             "+x\n}) pwned = true --",
             "+x\\",
         }) {
        for (const bool withSelector : {false, true}) {
            const std::string in  = "tagwindow " + tag + (withSelector ? " " + tag : "");
            const auto        out = translateLegacyDispatch(in);
            ASSERT_TRUE(out.has_value()) << in;

            CTagProbe probe;
            ASSERT_TRUE(probe.run(*out)) << *out;
            EXPECT_FALSE(probe.global("pwned")) << *out;

            // the tag is the first whitespace-delimited word, byte for byte
            const auto firstWord = tag.substr(0, tag.find_first_of(" \n"));
            EXPECT_EQ(probe.field("tag"), firstWord) << *out;
        }
    }
}

TEST(LegacyDispatch, LuaQuoteRoundTripsEveryByte) {
    std::string all;
    for (int c = 1; c < 256; ++c)
        all += static_cast<char>(c);
    all += std::string("\0"
                       "9",
                       2); // NUL followed by a digit: \000 must not swallow the 9

    CTagProbe probe;
    EXPECT_EQ(probe.evalString(luaQuote(all)), all);
    EXPECT_EQ(probe.evalString(luaQuote("")), "");
}

TEST(LegacyDispatch, NonAllowlistedIsLeftAlone) {
    EXPECT_EQ(translateLegacyDispatch("exec kitty"), std::nullopt);
    EXPECT_EQ(translateLegacyDispatch("killactive"), std::nullopt);
    EXPECT_EQ(translateLegacyDispatch("tagwindowx +a"), std::nullopt);
    EXPECT_EQ(translateLegacyDispatch("tagwindow"), std::nullopt); // no tag: normal error path
    EXPECT_EQ(translateLegacyDispatch("tagwindow   "), std::nullopt);
    EXPECT_EQ(translateLegacyDispatch(""), std::nullopt);
}

TEST(LegacyDispatch, LuaSyntaxIsLeftAlone) {
    EXPECT_EQ(translateLegacyDispatch("hl.dsp.window.tag({ tag = '+stereo-sbs', window = 'pid:1' })"), std::nullopt);
    EXPECT_EQ(translateLegacyDispatch("hl.dsp.exec_cmd('kitty')"), std::nullopt);
}

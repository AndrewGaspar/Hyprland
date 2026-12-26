// The XR keywords had two config front ends: the classic `xrmonitor =` / `xrrule =` lines and
// Lua's hl.xr_monitor / hl.xr_rule. v0.57 removed the classic .conf layer, but its value grammar
// lives on as the string form of hl.xr_monitor / hl.xr_rule (and as what `hyprctl openxr layout`
// prints). The entire design of the Lua table form is that it is NOT a second parser — it names
// fields, emits the shared grammar's tokens, and hands them to that one parser. These tests exist to
// keep that true: every one of them writes the same declaration both ways and asserts the two land
// on identical state. If someone ever "optimizes" the table path into its own parse, these fail
// immediately rather than a year later in a headset.

#include <config/lua/ConfigManager.hpp>
#include <config/shared/xr/XRDeclarationManager.hpp>
#include <config/shared/monitor/MonitorRuleManager.hpp>
#include <config/shared/monitor/MonitorRule.hpp>
#include <config/shared/monitor/Parser.hpp>

#include <openxr/XRMonitorConfig.hpp>
#include <openxr/XRRule.hpp>

#include <re2/re2.h>

#include <openxr/XRDispatch.hpp>

#include <Compositor.hpp>
#include <keybinds/Manager.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>

extern "C" {
#include <lualib.h>
#include <lauxlib.h>
}

using namespace Config::Lua;

namespace Config::Lua {
    class CConfigManagerXRLuaTestAccessor {
      public:
        static void initializeOwnedLuaState(CConfigManager& mgr, const std::filesystem::path& mainConfigPath) {
            mgr.m_mainConfigPath = mainConfigPath.string();
            mgr.m_configPaths.clear();
            mgr.m_configPaths.emplace_back(mgr.m_mainConfigPath);
            mgr.reinitLuaState();
        }

        static lua_State* luaState(CConfigManager& mgr) {
            return mgr.m_lua;
        }

        // Errors raised outside a parse pop a desktop notification instead of joining the config
        // error list, so a test that wants to READ the error has to be inside one. This also makes
        // the tests exercise the file-parse path rather than the `hyprctl eval` one.
        static void setParsingConfig(CConfigManager& mgr, bool parsing) {
            mgr.m_isParsingConfig = parsing;
        }
    };
}

namespace {
    class CScopedCompositor {
      public:
        CScopedCompositor() : m_prevCompositor(std::move(g_pCompositor)), m_prevKeybindManager(std::move(Keybinds::mgr())) {
            g_pCompositor   = makeUnique<CCompositor>(true);
            Keybinds::mgr() = makeUnique<Keybinds::CKeybindManager>();
        }

        ~CScopedCompositor() {
            Keybinds::mgr() = std::move(m_prevKeybindManager);
            g_pCompositor   = std::move(m_prevCompositor);
        }

      private:
        UP<CCompositor>               m_prevCompositor;
        UP<Keybinds::CKeybindManager> m_prevKeybindManager;
    };

    class CTempDir {
      public:
        CTempDir() {
            const auto NOW = std::chrono::steady_clock::now().time_since_epoch().count();
            m_path         = std::filesystem::temp_directory_path() / std::format("hyprland-lua-xr-{}", NOW);
            std::filesystem::create_directories(m_path);
        }

        ~CTempDir() {
            std::error_code ec;
            std::filesystem::remove_all(m_path, ec);
        }

        const std::filesystem::path& path() const {
            return m_path;
        }

      private:
        std::filesystem::path m_path;
    };

    // One Lua config manager on a scratch config, with the declared-XR store wiped so a test only
    // ever sees what it declared itself (the store is a process-global, like the monitor-rule one).
    class CXRLuaFixture {
      public:
        CXRLuaFixture() {
            Config::xrDeclarationMgr()->clear();
            m_mainConfig = m_tmp.path() / "hyprland.lua";
            std::ofstream(m_mainConfig) << "";
            CConfigManagerXRLuaTestAccessor::initializeOwnedLuaState(m_mgr, m_mainConfig);
            CConfigManagerXRLuaTestAccessor::setParsingConfig(m_mgr, true);
        }

        ~CXRLuaFixture() {
            CConfigManagerXRLuaTestAccessor::setParsingConfig(m_mgr, false);
            Config::xrDeclarationMgr()->clear();
        }

        // Runs a chunk and requires that Lua itself was happy. A rejected DECLARATION is not a Lua
        // error — the bindings report those the way every other binding does, through the config
        // error list, so one bad rule does not take the rest of the config down with it.
        void run(const char* code) {
            const auto L = CConfigManagerXRLuaTestAccessor::luaState(m_mgr);
            ASSERT_EQ(luaL_dostring(L, code), LUA_OK) << lua_tostring(L, -1);
        }

        std::string errors() {
            return m_mgr.getErrors();
        }

        // What `hyprctl eval '<code>'` runs, outside any parse. The error, or "".
        std::string eval(const std::string& code) {
            CConfigManagerXRLuaTestAccessor::setParsingConfig(m_mgr, false);
            const auto ERR = m_mgr.eval(code);
            CConfigManagerXRLuaTestAccessor::setParsingConfig(m_mgr, true);
            return ERR.value_or("");
        }

        // A config reload: a brand-new Lua state with freshly registered bindings.
        void reload() {
            CConfigManagerXRLuaTestAccessor::initializeOwnedLuaState(m_mgr, m_mainConfig);
        }

      private:
        CScopedCompositor     m_compositor;
        CTempDir              m_tmp;
        std::filesystem::path m_mainConfig;
        CConfigManager        m_mgr;
    };

    const std::vector<SXRMonitorParams>& declaredMonitors() {
        return Config::xrDeclarationMgr()->monitors();
    }

    const std::vector<OpenXR::SXRRule>& declaredRules() {
        return Config::xrDeclarationMgr()->rules();
    }

    // What the classic front end would have produced for the same line. handleXRMonitor is a thin
    // wrapper around exactly this call plus the store append, so this IS the classic result.
    SXRMonitorParams classicMonitor(const std::string& value) {
        auto parsed = OpenXR::parseXRMonitorLine(value);
        EXPECT_TRUE(parsed.has_value()) << (parsed.has_value() ? std::string{} : parsed.error());
        return parsed.value_or(SXRMonitorParams{});
    }

    OpenXR::SXRRule classicRule(const std::string& value) {
        auto parsed = OpenXR::parseXRRuleLine(value);
        EXPECT_TRUE(parsed.has_value()) << (parsed.has_value() ? std::string{} : parsed.error());
        return parsed.value_or(OpenXR::SXRRule{});
    }

    void expectSameMonitor(const SXRMonitorParams& lua, const SXRMonitorParams& classic) {
        EXPECT_EQ(lua.m_name, classic.m_name);
        EXPECT_EQ(lua.m_resolution.has_value(), classic.m_resolution.has_value());
        if (lua.m_resolution && classic.m_resolution) {
            EXPECT_EQ(*lua.m_resolution, *classic.m_resolution);
        }
        EXPECT_EQ(lua.m_refreshRate, classic.m_refreshRate);
        EXPECT_EQ(lua.m_sizeMeters, classic.m_sizeMeters);
        EXPECT_EQ(lua.m_anchorProvided, classic.m_anchorProvided);
        // SXRAnchorState::operator== covers mode, device, the full pose quaternion and every
        // adaptive field — the whole reason the parser builds the quaternion rather than storing
        // degrees.
        EXPECT_TRUE(lua.m_anchor == classic.m_anchor);
        EXPECT_EQ(lua.m_curve, classic.m_curve);
    }

    std::string rePattern(const std::shared_ptr<const re2::RE2>& re) {
        return re ? re->pattern() : std::string{"<none>"};
    }

    void expectSameRule(const OpenXR::SXRRule& lua, const OpenXR::SXRRule& classic) {
        EXPECT_EQ(lua.effects.alpha, classic.effects.alpha);
        EXPECT_EQ(lua.effects.blackAlpha, classic.effects.blackAlpha);
        EXPECT_EQ(lua.effects.blackKnee, classic.effects.blackKnee);
        EXPECT_EQ(rePattern(lua.conds.monitorRe), rePattern(classic.conds.monitorRe));
        EXPECT_EQ(rePattern(lua.conds.focusClassRe), rePattern(classic.conds.focusClassRe));
        EXPECT_EQ(rePattern(lua.conds.focusTitleRe), rePattern(classic.conds.focusTitleRe));
        EXPECT_EQ(lua.conds.anchorState, classic.conds.anchorState);
        EXPECT_EQ(lua.conds.fullscreen, classic.conds.fullscreen);
    }
}

// ---- hl.features ----

// hl.version() is the upstream version for every HypXRland build, so a shared config guards newer
// config surface on hl.features instead. The guard documented in docs/openxr/13-stereo-sr.md §14
// must take the "supported" branch here.
TEST(ConfigLuaFeatures, stereoSrIsAdvertised) {
    CXRLuaFixture fx;

    fx.run(R"LUA(
        assert(type(hl.features) == "table", "hl.features is missing")
        assert(hl.features.stereo_sr == true, "hl.features.stereo_sr is not true")
        assert(hl.features.no_such_feature == nil, "unknown features must read as nil")
        if not (hl.features and hl.features.stereo_sr) then error("documented guard took the old-build branch") end
    )LUA");
    EXPECT_EQ(fx.errors(), "");
}

// stereo_sr:capture came after the stereo_sr surface, so it has a key of its own.
TEST(ConfigLuaFeatures, stereoSrCaptureIsAdvertised) {
    CXRLuaFixture fx;

    fx.run(R"LUA(
        assert(hl.features.stereo_sr_capture == true, "hl.features.stereo_sr_capture is not true")
        if hl.features and hl.features.stereo_sr_capture then hl.config({ stereo_sr = { capture = "sbs" } }) end
    )LUA");
    EXPECT_EQ(fx.errors(), "");
}

// The same-frame present added two options together: one key covers both.
TEST(ConfigLuaFeatures, stereoSrPresentIsAdvertised) {
    CXRLuaFixture fx;

    fx.run(R"LUA(
        assert(hl.features.stereo_sr_present == true, "hl.features.stereo_sr_present is not true")
        if hl.features and hl.features.stereo_sr_present then hl.config({ stereo_sr = { present_wait_us = 2000, reweave = false } }) end
    )LUA");
    EXPECT_EQ(fx.errors(), "");
}

// VRR while weaving added two options together: one key covers both.
TEST(ConfigLuaFeatures, stereoSrVrrIsAdvertised) {
    CXRLuaFixture fx;

    fx.run(R"LUA(
        assert(hl.features.stereo_sr_vrr == true, "hl.features.stereo_sr_vrr is not true")
        if hl.features and hl.features.stereo_sr_vrr then hl.config({ stereo_sr = { vrr_in_3d = false, vrr_min_hz = 48 } }) end
    )LUA");
    EXPECT_EQ(fx.errors(), "");
}

// The eye-prediction offset. Also pins the live-tuning command documented in
// docs/openxr/13-stereo-sr.md §5.7, through the same CConfigManager::eval that `hyprctl eval` calls.
TEST(ConfigLuaFeatures, stereoSrPredictIsAdvertised) {
    CXRLuaFixture fx;

    fx.run(R"LUA(
        assert(hl.features.stereo_sr_predict == true, "hl.features.stereo_sr_predict is not true")
        assert(hl.get_config("stereo_sr.predict_offset_us") == 0, "the default is not 0")
        if hl.features and hl.features.stereo_sr_predict then hl.config({ stereo_sr = { predict_offset_us = -8000 } }) end
        assert(hl.get_config("stereo_sr.predict_offset_us") == -8000, "a negative offset did not stick")
    )LUA");
    EXPECT_EQ(fx.errors(), "");

    EXPECT_EQ(fx.eval("hl.config({ stereo_sr = { predict_offset_us = 8000 } })"), "");
    EXPECT_EQ(fx.eval("assert(hl.get_config('stereo_sr.predict_offset_us') == 8000)"), "");
}

// The anti-crosstalk options: one key covers all three. Also pins the live-tuning commands
// documented in docs/openxr/13-stereo-sr.md §5.8.
TEST(ConfigLuaFeatures, stereoSrActIsAdvertised) {
    CXRLuaFixture fx;

    fx.run(R"LUA(
        assert(hl.features.stereo_sr_act == true, "hl.features.stereo_sr_act is not true")
        assert(hl.get_config("stereo_sr.act_static") == -1, "act_static does not default to the runtime's own")
        assert(hl.get_config("stereo_sr.act_dynamic") == -1, "act_dynamic does not default to the runtime's own")
        if hl.features and hl.features.stereo_sr_act then hl.config({ stereo_sr = { act_mode = "dynamic", act_static = 0.1, act_dynamic = 0.05 } }) end
    )LUA");
    EXPECT_EQ(fx.errors(), "");

    for (const auto* MODE : {"off", "static", "dynamic", "default"}) {
        EXPECT_EQ(fx.eval(std::format("hl.config({{ stereo_sr = {{ act_mode = '{}' }} }})", MODE)), "") << MODE;
    }
    EXPECT_EQ(fx.eval("hl.config({ stereo_sr = { act_static = 0.075 } })"), "");
    EXPECT_EQ(fx.eval("assert(math.abs(hl.get_config('stereo_sr.act_static') - 0.075) < 1e-6)"), "");
    EXPECT_EQ(fx.eval("hl.config({ stereo_sr = { act_mode = 'default', act_static = -1, act_dynamic = -1 } })"), "");

    EXPECT_NE(fx.eval("hl.config({ stereo_sr = { act_static = 0.6 } })"), "");
    EXPECT_NE(fx.eval("hl.config({ stereo_sr = { act_mode = 'strong' } })"), "");
}

TEST(ConfigLuaFeatures, realtimeSchedulingIsAdvertised) {
    CXRLuaFixture fx;

    fx.run(R"LUA(
        assert(hl.features.realtime_scheduling == true, "hl.features.realtime_scheduling is not true")
    )LUA");
    EXPECT_EQ(fx.errors(), "");
}

// A config scribbling on the table only affects its own run: the next reload starts clean.
TEST(ConfigLuaFeatures, writesDoNotSurviveAReload) {
    CXRLuaFixture fx;

    fx.run(R"LUA(
        hl.features.stereo_sr = nil
        hl.features.made_up   = true
    )LUA");

    fx.reload();

    fx.run(R"LUA(
        assert(hl.features.stereo_sr == true, "stereo_sr was not restored on reload")
        assert(hl.features.made_up == nil, "a config-written key leaked into the next reload")
    )LUA");
}

// ---- hl.xr_monitor ----

// The real thing: the adaptive XR-main line out of a working session config, written both ways.
TEST(ConfigLuaXRMonitor, tableFormMatchesTheClassicKeywordLine) {
    CXRLuaFixture fx;

    fx.run(R"LUA(
        hl.xr_monitor({
            name     = "XR-main",
            mode     = "2560x1440@90",
            anchor   = "local",
            pos      = { 0.017, 1.457, -1.408 },
            yaw      = 5.3,
            pitch    = 3.0,
            adaptive = true,
            roam     = "body",
            size     = 2.23,
        })
    )LUA");

    EXPECT_EQ(fx.errors(), "");
    ASSERT_EQ(declaredMonitors().size(), 1u);
    expectSameMonitor(declaredMonitors()[0], classicMonitor("XR-main, 2560x1440@90, anchor:local pos:0.017,1.457,-1.408 yaw:5.3 pitch:3.0 adaptive:on roam:body, size:2.23"));
}

// The string overload takes the value half of a classic line verbatim — the paste target for
// `hyprctl openxr layout`.
TEST(ConfigLuaXRMonitor, stringFormIsTheClassicKeywordLine) {
    CXRLuaFixture     fx;
    const std::string LINE = "XR-main, 2560x1440@90, anchor:local pos:0.017,1.457,-1.408 yaw:5.3 pitch:3.0 adaptive:on roam:body, size:2.23";

    fx.run(std::format("hl.xr_monitor([[{}]])", LINE).c_str());

    EXPECT_EQ(fx.errors(), "");
    ASSERT_EQ(declaredMonitors().size(), 1u);
    expectSameMonitor(declaredMonitors()[0], classicMonitor(LINE));
}

// What `hyprctl openxr layout` prints must paste straight into a Lua config and declare the monitor
// it was printed from — the serializer's line, run as-is, lands on the same state as its value
// parsed by the shared grammar.
TEST(ConfigLuaXRMonitor, layoutDumpLineIsPasteReadyLua) {
    CXRLuaFixture          fx;
    OpenXR::SXRAnchorState anchor;
    anchor.mode             = OpenXR::XR_ANCHOR_LOCAL;
    anchor.adaptive.enabled = true;
    OpenXR::SXRPose pose;
    pose.pos = OpenXR::Vec3{0.017f, 1.457f, -1.408f};

    const auto VALUE = OpenXR::serializeXRMonitorValue("XR-main", Vector2D(2560, 1440), 90.f, anchor, pose, 2.23f);
    const auto LINE  = OpenXR::serializeXRMonitorLine("XR-main", Vector2D(2560, 1440), 90.f, anchor, pose, 2.23f);

    fx.run(LINE.c_str());

    EXPECT_EQ(fx.errors(), "");
    ASSERT_EQ(declaredMonitors().size(), 1u);
    expectSameMonitor(declaredMonitors()[0], classicMonitor(VALUE));
}

// A pose written as a string and as a table must not be two different poses.
TEST(ConfigLuaXRMonitor, vec3StringAndTableFormsAgree) {
    CXRLuaFixture fx;

    fx.run(R"LUA(
        hl.xr_monitor({ name = "A", mode = "1920x1080@60", anchor = "local", pos = "0.5,1.2,-1.75" })
        hl.xr_monitor({ name = "B", mode = "1920x1080@60", anchor = "local", pos = { 0.5, 1.2, -1.75 } })
    )LUA");

    EXPECT_EQ(fx.errors(), "");
    ASSERT_EQ(declaredMonitors().size(), 2u);
    EXPECT_TRUE(declaredMonitors()[0].m_anchor == declaredMonitors()[1].m_anchor);
    expectSameMonitor(declaredMonitors()[1], classicMonitor("B, 1920x1080@60, anchor:local pos:0.5,1.2,-1.75"));
}

// The grammar spells the mode token `anchor:local`; the table field is just `local`. A spec copied
// out of a .conf keeps working when pasted into a table, so accept both.
TEST(ConfigLuaXRMonitor, anchorAcceptsBareAndPrefixedMode) {
    CXRLuaFixture fx;

    fx.run(R"LUA(
        hl.xr_monitor({ name = "A", mode = "1920x1080@60", anchor = "local",        pos = { 0, 1, -1 } })
        hl.xr_monitor({ name = "B", mode = "1920x1080@60", anchor = "anchor:local", pos = { 0, 1, -1 } })
    )LUA");

    EXPECT_EQ(fx.errors(), "");
    ASSERT_EQ(declaredMonitors().size(), 2u);
    EXPECT_TRUE(declaredMonitors()[0].m_anchor == declaredMonitors()[1].m_anchor);
}

// Head/body/device anchors take `offset:` rather than `pos:`, and their stored rotation is built
// differently (head is lookAt-driven, body is yaw-only). All of that is the shared parser's job.
TEST(ConfigLuaXRMonitor, bodyAnchorMatchesTheClassicLine) {
    CXRLuaFixture fx;

    fx.run(R"LUA(
        hl.xr_monitor({ name = "XR-hud", mode = "1080x1920@72", anchor = "body", offset = { 0, -0.2, -1.1 }, yaw = 12.5, size = 0.8 })
    )LUA");

    EXPECT_EQ(fx.errors(), "");
    ASSERT_EQ(declaredMonitors().size(), 1u);
    expectSameMonitor(declaredMonitors()[0], classicMonitor("XR-hud, 1080x1920@72, anchor:body offset:0,-0.2,-1.1 yaw:12.5 size:0.8"));
}

// `return` is a Lua keyword. Both spellings must reach the same `return:` token.
TEST(ConfigLuaXRMonitor, returnRadiusAliasMatchesTheReservedSpelling) {
    CXRLuaFixture fx;

    fx.run(R"LUA(
        hl.xr_monitor({ name = "A", mode = "1920x1080@60", anchor = "local", pos = { 0, 1, -1 },
                        adaptive = true, leave = 1.5, return_radius = 1.0 })
        hl.xr_monitor({ name = "B", mode = "1920x1080@60", anchor = "local", pos = { 0, 1, -1 },
                        adaptive = true, leave = 1.5, ["return"] = 1.0 })
    )LUA");

    EXPECT_EQ(fx.errors(), "");
    ASSERT_EQ(declaredMonitors().size(), 2u);
    EXPECT_TRUE(declaredMonitors()[0].m_anchor == declaredMonitors()[1].m_anchor);
    expectSameMonitor(declaredMonitors()[1], classicMonitor("B, 1920x1080@60, anchor:local pos:0,1,-1 adaptive:on leave:1.5 return:1.0"));
}

// Name-keyed, exactly as the classic keyword is: a second declaration of a name replaces the first
// rather than materializing two monitors.
TEST(ConfigLuaXRMonitor, laterDeclarationOfTheSameNameReplacesTheEarlierOne) {
    CXRLuaFixture fx;

    fx.run(R"LUA(
        hl.xr_monitor({ name = "XR-main", mode = "1920x1080@60", anchor = "local", pos = { 0, 1, -1 } })
        hl.xr_monitor({ name = "XR-main", mode = "2560x1440@90", anchor = "local", pos = { 0, 1.5, -2 } })
    )LUA");

    EXPECT_EQ(fx.errors(), "");
    ASSERT_EQ(declaredMonitors().size(), 1u);
    EXPECT_EQ(declaredMonitors()[0].m_resolution, (Vector2D{2560, 1440}));
}

// ---- hl.xr_monitor, malformed ----

// Cross-field validation lives in the shared parser, so the Lua front end inherits it: `pos:` on a
// body anchor is rejected with the parser's own words, as a config error, with nothing stored.
TEST(ConfigLuaXRMonitor, posOnANonLocalAnchorIsAConfigErrorNotACrash) {
    CXRLuaFixture fx;

    fx.run(R"LUA( hl.xr_monitor({ name = "A", mode = "1920x1080@60", anchor = "body", pos = { 0, 1, -1 } }) )LUA");

    EXPECT_TRUE(declaredMonitors().empty());
    EXPECT_NE(fx.errors().find("only valid for anchor:local"), std::string::npos) << fx.errors();
}

TEST(ConfigLuaXRMonitor, adaptiveHysteresisIsValidatedByTheSharedParser) {
    CXRLuaFixture fx;

    // return >= leave is not hysteresis, it is an oscillator. The parser says so; Lua must not have
    // its own opinion.
    fx.run(R"LUA( hl.xr_monitor({ name = "A", mode = "1920x1080@60", anchor = "local", pos = { 0, 1, -1 },
                                  adaptive = true, leave = 1.0, return_radius = 1.5 }) )LUA");

    EXPECT_TRUE(declaredMonitors().empty());
    EXPECT_NE(fx.errors().find("hysteresis"), std::string::npos) << fx.errors();
}

TEST(ConfigLuaXRMonitor, unknownFieldIsRejected) {
    CXRLuaFixture fx;

    fx.run(R"LUA( hl.xr_monitor({ name = "A", mode = "1920x1080@60", anchor = "local", pos = { 0, 1, -1 }, wobble = 3 }) )LUA");

    EXPECT_TRUE(declaredMonitors().empty());
    EXPECT_NE(fx.errors().find("unknown field 'wobble'"), std::string::npos) << fx.errors();
}

TEST(ConfigLuaXRMonitor, missingNameIsRejected) {
    CXRLuaFixture fx;

    fx.run(R"LUA( hl.xr_monitor({ mode = "1920x1080@60", anchor = "local", pos = { 0, 1, -1 } }) )LUA");

    EXPECT_TRUE(declaredMonitors().empty());
    EXPECT_NE(fx.errors().find("'name' field is required"), std::string::npos) << fx.errors();
}

TEST(ConfigLuaXRMonitor, badModeIsRejected) {
    CXRLuaFixture fx;

    fx.run(R"LUA( hl.xr_monitor({ name = "A", mode = "not-a-mode", anchor = "local", pos = { 0, 1, -1 } }) )LUA");

    EXPECT_TRUE(declaredMonitors().empty());
    EXPECT_NE(fx.errors().find("invalid mode"), std::string::npos) << fx.errors();
}

TEST(ConfigLuaXRMonitor, malformedVec3IsRejected) {
    CXRLuaFixture fx;

    fx.run(R"LUA( hl.xr_monitor({ name = "A", mode = "1920x1080@60", anchor = "local", pos = { 0, 1 } }) )LUA");

    EXPECT_TRUE(declaredMonitors().empty());
    EXPECT_NE(fx.errors().find("element 3 is not a number"), std::string::npos) << fx.errors();
}

TEST(ConfigLuaXRMonitor, malformedStringFormIsAConfigError) {
    CXRLuaFixture fx;

    fx.run(R"LUA( hl.xr_monitor("XR-main, 2560x1440@90") )LUA");

    EXPECT_TRUE(declaredMonitors().empty());
    EXPECT_NE(fx.errors().find("expected <name>, <mode>, <anchor-spec>"), std::string::npos) << fx.errors();
}

TEST(ConfigLuaXRMonitor, wrongArgumentTypeIsAConfigError) {
    CXRLuaFixture fx;

    fx.run("hl.xr_monitor(42)");

    EXPECT_TRUE(declaredMonitors().empty());
    EXPECT_NE(fx.errors().find("must be a table"), std::string::npos) << fx.errors();
}

// ---- hl.xr_monitor `when` (doc 05 §3.3) ----

TEST(ConfigLuaXRMonitor, sameNameWithDifferentWhenCoexists) {
    CXRLuaFixture fx;

    fx.run(R"LUA(
        hl.xr_monitor({ name = "XR-main", mode = "1920x1080@60", anchor = "local", pos = { 0, 1, -1 },
                        when = { hmd = "desc:Nreal Air 2 Ultra 0x88888800" } })
        hl.xr_monitor({ name = "XR-main", mode = "2560x1440@90", anchor = "local", pos = { 0, 1, -1 },
                        when = { hmd = "Quest 3" } })
    )LUA");

    EXPECT_EQ(fx.errors(), "");
    ASSERT_EQ(declaredMonitors().size(), 2u);
    EXPECT_EQ(declaredMonitors()[0].m_when.hmdDesc, "Nreal Air 2 Ultra 0x88888800");
    EXPECT_TRUE(declaredMonitors()[1].m_when.hmdRe != nullptr);
}

TEST(ConfigLuaXRMonitor, sameNameAndSameWhenStillReplaces) {
    CXRLuaFixture fx;

    fx.run(R"LUA(
        hl.xr_monitor({ name = "XR-main", mode = "1920x1080@60", anchor = "local", pos = { 0, 1, -1 }, when = { hmd = "Quest 3" } })
        hl.xr_monitor({ name = "XR-main", mode = "2560x1440@90", anchor = "local", pos = { 0, 1, -1 }, when = { hmd = "Quest 3" } })
    )LUA");

    EXPECT_EQ(fx.errors(), "");
    ASSERT_EQ(declaredMonitors().size(), 1u);
    EXPECT_EQ(declaredMonitors()[0].m_resolution, (Vector2D{2560, 1440}));
}

TEST(ConfigLuaXRMonitor, modeIsOptional) {
    CXRLuaFixture fx;

    fx.run(R"LUA( hl.xr_monitor({ name = "XR-main", anchor = "local", pos = { 0, 1, -1 } }) )LUA");

    EXPECT_EQ(fx.errors(), "");
    ASSERT_EQ(declaredMonitors().size(), 1u);
    EXPECT_FALSE(declaredMonitors()[0].m_resolution.has_value()) << "the mode then comes from hl.xr_defaults";
}

TEST(ConfigLuaXRMonitor, unknownWhenKeyIsRejected) {
    CXRLuaFixture fx;

    fx.run(R"LUA( hl.xr_monitor({ name = "A", anchor = "local", pos = { 0, 1, -1 }, when = { headset = "Quest" } }) )LUA");

    EXPECT_TRUE(declaredMonitors().empty());
    EXPECT_NE(fx.errors().find("unknown when key 'headset'"), std::string::npos) << fx.errors();
}

TEST(ConfigLuaXRMonitor, whenMustBeATable) {
    CXRLuaFixture fx;

    fx.run(R"LUA( hl.xr_monitor({ name = "A", anchor = "local", pos = { 0, 1, -1 }, when = "Quest" }) )LUA");

    EXPECT_TRUE(declaredMonitors().empty());
    EXPECT_NE(fx.errors().find("'when' must be a table"), std::string::npos) << fx.errors();
}

// `curve` (docs/openxr/02 "Curved monitors"): every Lua spelling lands on the classic token.
TEST(ConfigLuaXRMonitor, curveSpellingsMatchTheClassicToken) {
    CXRLuaFixture fx;

    fx.run(R"LUA(
        hl.xr_monitor({ name = "XR-a", mode = "5120x1440", anchor = "local", pos = { 0, 1.2, -1.9 }, size = 3.0, curve = "auto" })
        hl.xr_monitor({ name = "XR-b", mode = "5120x1440", anchor = "local", pos = { 0, 1.2, -1.9 }, size = 3.0, curve = 2.5 })
        hl.xr_monitor({ name = "XR-c", mode = "5120x1440", anchor = "local", pos = { 0, 1.2, -1.9 }, size = 3.0, curve = true })
        hl.xr_monitor({ name = "XR-d", mode = "5120x1440", anchor = "local", pos = { 0, 1.2, -1.9 }, size = 3.0, curve = false })
    )LUA");

    EXPECT_EQ(fx.errors(), "");
    ASSERT_EQ(declaredMonitors().size(), 4u);
    expectSameMonitor(declaredMonitors()[0], classicMonitor("XR-a, 5120x1440, anchor:local pos:0,1.2,-1.9 size:3.0 curve:auto"));
    expectSameMonitor(declaredMonitors()[1], classicMonitor("XR-b, 5120x1440, anchor:local pos:0,1.2,-1.9 size:3.0 curve:2.5"));
    expectSameMonitor(declaredMonitors()[2], classicMonitor("XR-c, 5120x1440, anchor:local pos:0,1.2,-1.9 size:3.0 curve:auto"));
    expectSameMonitor(declaredMonitors()[3], classicMonitor("XR-d, 5120x1440, anchor:local pos:0,1.2,-1.9 size:3.0 curve:flat"));
}

TEST(ConfigLuaXRMonitor, badCurveIsAConfigError) {
    CXRLuaFixture fx;

    fx.run(R"LUA( hl.xr_monitor({ name = "XR-a", anchor = "local", pos = { 0, 1.2, -1.9 }, curve = "wobbly" }) )LUA");

    EXPECT_TRUE(declaredMonitors().empty());
    EXPECT_NE(fx.errors().find("curve: expected auto, flat or a radius"), std::string::npos) << fx.errors();
}

// ---- hl.xr_defaults (doc 05 §3.3) ----

namespace {
    const std::vector<OpenXR::SXRDefaultsBlock>& declaredDefaults() {
        return Config::xrDeclarationMgr()->defaults();
    }
}

TEST(ConfigLuaXRDefaults, theDocumentedXRealAndQuestBlocks) {
    CXRLuaFixture fx;

    fx.run(R"LUA(
        hl.xr_defaults({ size = 1.8 })
        hl.xr_defaults({ when = { hmd = "desc:Nreal Air 2 Ultra 0x88888800" }, mode = "1920x1080@60", scale = 1.6, size = 1.4, distance = 1.2 })
        hl.xr_defaults({ when = { hmd = "Quest 3", hand_tracking = true }, mode = "2560x1440", scale = 1.25, size = 2.2 })
        hl.xr_defaults({ profile = "tall", mode = "1080x1920", size = 0.9 })
    )LUA");

    EXPECT_EQ(fx.errors(), "");
    ASSERT_EQ(declaredDefaults().size(), 4u);

    const auto& base = declaredDefaults()[0];
    EXPECT_TRUE(base.when.empty());
    EXPECT_TRUE(base.profile.empty());
    EXPECT_FLOAT_EQ(*base.size, 1.8F);
    EXPECT_FALSE(base.resolution.has_value());

    const auto& xreal = declaredDefaults()[1];
    EXPECT_EQ(xreal.when.hmdDesc, "Nreal Air 2 Ultra 0x88888800");
    EXPECT_EQ(*xreal.resolution, (Vector2D{1920, 1080}));
    EXPECT_FLOAT_EQ(*xreal.refreshRate, 60.F);
    EXPECT_FLOAT_EQ(*xreal.scale, 1.6F);
    EXPECT_FLOAT_EQ(*xreal.distance, 1.2F);

    const auto& quest = declaredDefaults()[2];
    ASSERT_TRUE(quest.when.handTracking.has_value());
    EXPECT_TRUE(*quest.when.handTracking);
    EXPECT_FALSE(quest.refreshRate.has_value()) << "no @Hz: the resolver supplies 60";

    EXPECT_EQ(declaredDefaults()[3].profile, "tall");
    EXPECT_EQ(*declaredDefaults()[3].resolution, (Vector2D{1080, 1920}));
}

TEST(ConfigLuaXRDefaults, curveInBlocksAndProfiles) {
    CXRLuaFixture fx;

    fx.run(R"LUA(
        hl.xr_defaults({ profile = "ultrawide", mode = "5120x1440@60", size = 3.0, curve = "auto" })
        hl.xr_defaults({ profile = "arc", curve = 2.5 })
        hl.xr_defaults({ curve = true })
        hl.xr_defaults({ curve = "flat" })
    )LUA");

    EXPECT_EQ(fx.errors(), "");
    ASSERT_EQ(declaredDefaults().size(), 4u);
    EXPECT_EQ(declaredDefaults()[0].curve->mode, OpenXR::XR_CURVE_AUTO);
    EXPECT_EQ(declaredDefaults()[1].curve->mode, OpenXR::XR_CURVE_RADIUS);
    EXPECT_FLOAT_EQ(declaredDefaults()[1].curve->radius, 2.5F);
    EXPECT_EQ(declaredDefaults()[2].curve->mode, OpenXR::XR_CURVE_AUTO);
    EXPECT_EQ(declaredDefaults()[3].curve->mode, OpenXR::XR_CURVE_FLAT);
}

TEST(ConfigLuaXRDefaults, badCurveIsAConfigError) {
    CXRLuaFixture fx;

    fx.run(R"LUA(
        hl.xr_defaults({ curve = "wobbly" })
        hl.xr_defaults({ curve = 0.05 })
        hl.xr_defaults({ curve = {} })
    )LUA");

    EXPECT_TRUE(declaredDefaults().empty());
    const auto ERRS = fx.errors();
    EXPECT_NE(ERRS.find("curve: expected auto, flat or a radius"), std::string::npos) << ERRS;
    EXPECT_NE(ERRS.find("curve: radius must be between"), std::string::npos) << ERRS;
    EXPECT_NE(ERRS.find("'curve' must be a radius"), std::string::npos) << ERRS;
}

TEST(ConfigLuaXRDefaults, unknownFieldIsAConfigError) {
    CXRLuaFixture fx;

    fx.run(R"LUA( hl.xr_defaults({ size = 1.8, width = 2 }) )LUA");

    EXPECT_TRUE(declaredDefaults().empty());
    EXPECT_NE(fx.errors().find("hl.xr_defaults: unknown field 'width'"), std::string::npos) << fx.errors();
}

TEST(ConfigLuaXRDefaults, malformedFieldsAreConfigErrors) {
    CXRLuaFixture fx;

    fx.run(R"LUA(
        hl.xr_defaults({ mode = "wide" })
        hl.xr_defaults({ size = -1 })
        hl.xr_defaults({ scale = "big" })
        hl.xr_defaults({ profile = "" })
        hl.xr_defaults({ when = { hmd = "Quest (3" } })
        hl.xr_defaults({ when = { eye_gaze = "yes" } })
        hl.xr_defaults("size = 2")
    )LUA");

    EXPECT_TRUE(declaredDefaults().empty());
    const auto ERRS = fx.errors();
    EXPECT_NE(ERRS.find("size must be > 0"), std::string::npos) << ERRS;
    EXPECT_NE(ERRS.find("'scale' must be a number"), std::string::npos) << ERRS;
    EXPECT_NE(ERRS.find("'profile' must be a non-empty string"), std::string::npos) << ERRS;
    EXPECT_NE(ERRS.find("invalid regex"), std::string::npos) << ERRS;
    EXPECT_NE(ERRS.find("when.eye_gaze must be a boolean"), std::string::npos) << ERRS;
    EXPECT_NE(ERRS.find("argument must be a table"), std::string::npos) << ERRS;
}

// ---- hl.xr_rule ----

// The three rules a real session ships with, written both ways.
TEST(ConfigLuaXRRule, tableFormMatchesTheClassicKeywordLines) {
    CXRLuaFixture fx;

    fx.run(R"LUA(
        hl.xr_rule({ alpha = 0.55, match = { anchorstate = "follow" } })
        hl.xr_rule({ alpha = 1.0, blackalpha = "off",
                     match = { anchorstate = "docked", focusclass = "^(steam_app_|steam_proton)", fullscreen = true } })
        hl.xr_rule({ blackalpha = "off", match = { focusclass = "(mpv|vlc)" } })
    )LUA");

    EXPECT_EQ(fx.errors(), "");
    ASSERT_EQ(declaredRules().size(), 3u);
    expectSameRule(declaredRules()[0], classicRule("alpha 0.55, anchorstate:follow"));
    expectSameRule(declaredRules()[1], classicRule("alpha 1.0 blackalpha off, anchorstate:docked focusclass:^(steam_app_|steam_proton) fullscreen:1"));
    expectSameRule(declaredRules()[2], classicRule("blackalpha off, focusclass:(mpv|vlc)"));
}

// Order is the whole precedence model for xrrule (a later match overrides an earlier one PER
// effect), so the store must append, never key.
TEST(ConfigLuaXRRule, configOrderIsPreserved) {
    CXRLuaFixture fx;

    fx.run(R"LUA(
        hl.xr_rule({ alpha = 0.1, match = { monitor = "first" } })
        hl.xr_rule({ alpha = 0.2, match = { monitor = "second" } })
        hl.xr_rule({ alpha = 0.3, match = { monitor = "third" } })
    )LUA");

    EXPECT_EQ(fx.errors(), "");
    ASSERT_EQ(declaredRules().size(), 3u);
    EXPECT_EQ(rePattern(declaredRules()[0].conds.monitorRe), "first");
    EXPECT_EQ(rePattern(declaredRules()[1].conds.monitorRe), "second");
    EXPECT_EQ(rePattern(declaredRules()[2].conds.monitorRe), "third");
}

// `hyprctl openxr rules` prints SXRRule::raw back at the user, so a Lua rule has to be able to name
// itself in the same language a .conf rule does: the emitted line must re-parse to itself.
TEST(ConfigLuaXRRule, theEmittedRawLineRoundTrips) {
    CXRLuaFixture fx;

    fx.run(R"LUA( hl.xr_rule({ alpha = 0.55, blackalpha_knee = 0.25, match = { anchorstate = "follow", fullscreen = false } }) )LUA");

    EXPECT_EQ(fx.errors(), "");
    ASSERT_EQ(declaredRules().size(), 1u);
    expectSameRule(declaredRules()[0], classicRule(declaredRules()[0].raw));
}

// A title regex with spaces has to survive the trip through the token line.
TEST(ConfigLuaXRRule, conditionValuesWithSpacesAreQuoted) {
    CXRLuaFixture fx;

    fx.run(R"LUA( hl.xr_rule({ alpha = 0.5, match = { focustitle = "Mozilla Firefox" } }) )LUA");

    EXPECT_EQ(fx.errors(), "");
    ASSERT_EQ(declaredRules().size(), 1u);
    EXPECT_EQ(rePattern(declaredRules()[0].conds.focusTitleRe), "Mozilla Firefox");
    expectSameRule(declaredRules()[0], classicRule("alpha 0.5, focustitle:\"Mozilla Firefox\""));
}

TEST(ConfigLuaXRRule, stringFormIsTheClassicKeywordLine) {
    CXRLuaFixture fx;

    fx.run(R"LUA( hl.xr_rule("alpha 1.0 blackalpha off, anchorstate:docked fullscreen:1") )LUA");

    EXPECT_EQ(fx.errors(), "");
    ASSERT_EQ(declaredRules().size(), 1u);
    expectSameRule(declaredRules()[0], classicRule("alpha 1.0 blackalpha off, anchorstate:docked fullscreen:1"));
    EXPECT_EQ(declaredRules()[0].raw, "alpha 1.0 blackalpha off, anchorstate:docked fullscreen:1");
}

// ---- hl.xr_rule, malformed ----

TEST(ConfigLuaXRRule, noEffectsIsAConfigError) {
    CXRLuaFixture fx;

    fx.run(R"LUA( hl.xr_rule({ match = { anchorstate = "follow" } }) )LUA");

    EXPECT_TRUE(declaredRules().empty());
    EXPECT_NE(fx.errors().find("no effects given"), std::string::npos) << fx.errors();
}

TEST(ConfigLuaXRRule, alphaOutOfRangeIsRejectedByTheSharedParser) {
    CXRLuaFixture fx;

    fx.run(R"LUA( hl.xr_rule({ alpha = 4.0, match = { anchorstate = "follow" } }) )LUA");

    EXPECT_TRUE(declaredRules().empty());
    EXPECT_FALSE(fx.errors().empty());
}

TEST(ConfigLuaXRRule, unknownAnchorStateIsRejected) {
    CXRLuaFixture fx;

    fx.run(R"LUA( hl.xr_rule({ alpha = 0.5, match = { anchorstate = "sideways" } }) )LUA");

    EXPECT_TRUE(declaredRules().empty());
    EXPECT_NE(fx.errors().find("unknown anchorstate"), std::string::npos) << fx.errors();
}

TEST(ConfigLuaXRRule, unknownEffectIsRejected) {
    CXRLuaFixture fx;

    fx.run(R"LUA( hl.xr_rule({ alpha = 0.5, sparkle = 1 }) )LUA");

    EXPECT_TRUE(declaredRules().empty());
    EXPECT_NE(fx.errors().find("unknown effect 'sparkle'"), std::string::npos) << fx.errors();
}

TEST(ConfigLuaXRRule, unknownMatchConditionIsRejected) {
    CXRLuaFixture fx;

    fx.run(R"LUA( hl.xr_rule({ alpha = 0.5, match = { phase_of_moon = "waxing" } }) )LUA");

    EXPECT_TRUE(declaredRules().empty());
    EXPECT_NE(fx.errors().find("unknown match condition 'phase_of_moon'"), std::string::npos) << fx.errors();
}

TEST(ConfigLuaXRRule, badRegexIsAConfigErrorNotACrash) {
    CXRLuaFixture fx;

    fx.run(R"LUA( hl.xr_rule({ alpha = 0.5, match = { focusclass = "^(unclosed" } }) )LUA");

    EXPECT_TRUE(declaredRules().empty());
    EXPECT_FALSE(fx.errors().empty());
}

TEST(ConfigLuaXRRule, wrongArgumentTypeIsAConfigError) {
    CXRLuaFixture fx;

    fx.run("hl.xr_rule(42)");

    EXPECT_TRUE(declaredRules().empty());
    EXPECT_NE(fx.errors().find("must be a table"), std::string::npos) << fx.errors();
}

// ---- the rest of the XR session surface, from Lua ----
//
// xrmonitor and xrrule were the two keywords with no Lua form at all. The other four things an XR
// session config does already had one — but "already had one" was an assumption nobody had run, and
// the whole point of this work is that a session can be written in Lua without a .conf. So run it.

// `monitor = …, stereo:sbs` — the XReal SBS pack. hl.monitor has had a `stereo` field since the
// flat-SBS work; this pins that it parses rather than landing in "unknown field".
TEST(ConfigLuaXRSurface, monitorTakesTheStereoToken) {
    CXRLuaFixture fx;

    fx.run(R"LUA(
        hl.monitor({ output = "desc:Nreal Air 2 Ultra 0x88888800", mode = "3840x1080@60", position = "auto", scale = "1", stereo = "sbs" })
    )LUA");

    EXPECT_EQ(fx.errors(), "");
    const auto& rules = Config::monitorRuleMgr()->all();
    const auto  IT    = std::ranges::find_if(rules, [](const auto& r) { return r.m_name == "desc:Nreal Air 2 Ultra 0x88888800"; });
    ASSERT_NE(IT, rules.end());
    EXPECT_EQ(IT->m_stereo, Config::STEREO_SBS);
}

// `monitor = DP-5, preferred, auto, 1, lease` — the XReal DRM-lease direct-mode flag. Before the Lua
// field existed a Lua-config session could not mark an output leasable at all. Every downstream lease
// protection (MonitorRuleManager's m_isBeingLeased / WANT_LEASE pass, CMonitor::onConnect's offer
// gate) keys on CMonitorRule::m_lease, so parity here is parity there.
static std::optional<Config::CMonitorRule> luaMonitorRule(const std::string& name) {
    const auto& rules = Config::monitorRuleMgr()->all();
    const auto  IT    = std::ranges::find_if(rules, [&name](const auto& r) { return r.m_name == name; });
    if (IT == rules.end())
        return std::nullopt;
    return *IT;
}

// What the classic `DP-5, preferred, auto, 1[, lease]` line builds: the same shared parser calls the
// legacy handler makes, in the same order.
static Config::CMonitorRule classicLeaseRule(bool lease) {
    Config::CMonitorRuleParser parser("DP-5");
    EXPECT_TRUE(parser.parseMode("preferred"));
    EXPECT_TRUE(parser.parsePosition("auto"));
    EXPECT_TRUE(parser.parseScale("1"));
    if (lease)
        parser.setLease();
    return parser.rule();
}

TEST(ConfigLuaXRSurface, monitorLeaseTrueMatchesTheClassicLeaseFlag) {
    CXRLuaFixture fx;
    Config::monitorRuleMgr()->clear();

    fx.run(R"LUA( hl.monitor({ output = "DP-5", mode = "preferred", position = "auto", scale = "1", lease = true }) )LUA");

    EXPECT_EQ(fx.errors(), "");
    const auto RULE = luaMonitorRule("DP-5");
    ASSERT_TRUE(RULE.has_value());
    EXPECT_TRUE(RULE->m_lease);
    EXPECT_EQ(RULE->compare(classicLeaseRule(true)), Config::COMPARISON_FULL_MATCH);
    Config::monitorRuleMgr()->clear();
}

TEST(ConfigLuaXRSurface, monitorLeaseDefaultsOff) {
    CXRLuaFixture fx;
    Config::monitorRuleMgr()->clear();

    fx.run(R"LUA( hl.monitor({ output = "DP-5", mode = "preferred", position = "auto", scale = "1" }) )LUA");

    EXPECT_EQ(fx.errors(), "");
    const auto RULE = luaMonitorRule("DP-5");
    ASSERT_TRUE(RULE.has_value());
    EXPECT_FALSE(RULE->m_lease);
    EXPECT_EQ(RULE->compare(classicLeaseRule(false)), Config::COMPARISON_FULL_MATCH);
    Config::monitorRuleMgr()->clear();
}

TEST(ConfigLuaXRSurface, monitorLeaseFalseIsTheDesktopRule) {
    CXRLuaFixture fx;
    Config::monitorRuleMgr()->clear();

    fx.run(R"LUA( hl.monitor({ output = "DP-5", mode = "preferred", position = "auto", scale = "1", lease = false }) )LUA");

    EXPECT_EQ(fx.errors(), "");
    const auto RULE = luaMonitorRule("DP-5");
    ASSERT_TRUE(RULE.has_value());
    EXPECT_FALSE(RULE->m_lease);
    EXPECT_EQ(RULE->compare(classicLeaseRule(false)), Config::COMPARISON_FULL_MATCH);
    Config::monitorRuleMgr()->clear();
}

// hl.monitor merges onto the output's existing rule (unlike a classic line, which builds a fresh one),
// so `lease = false` has to actively clear the flag — this is how `xreal-mode.sh flat` reclaims the
// connector under a Lua config. Omitting the field keeps whatever was there.
TEST(ConfigLuaXRSurface, monitorLeaseFalseReclaimsAndOmittedKeeps) {
    CXRLuaFixture fx;
    Config::monitorRuleMgr()->clear();

    fx.run(R"LUA( hl.monitor({ output = "DP-5", mode = "preferred", position = "auto", scale = "1", lease = true }) )LUA");
    fx.run(R"LUA( hl.monitor({ output = "DP-5", mode = "1920x1080@90" }) )LUA");
    ASSERT_TRUE(luaMonitorRule("DP-5").has_value());
    EXPECT_TRUE(luaMonitorRule("DP-5")->m_lease);

    fx.run(R"LUA( hl.monitor({ output = "DP-5", mode = "1920x1080@90", lease = false }) )LUA");
    EXPECT_EQ(fx.errors(), "");
    ASSERT_TRUE(luaMonitorRule("DP-5").has_value());
    EXPECT_FALSE(luaMonitorRule("DP-5")->m_lease);
    Config::monitorRuleMgr()->clear();
}

// Regression (fishfood 2026-10-13): `xreal-mode off` sent `hl.monitor({ output = X, disabled = true })`,
// and every later `hl.monitor({ output = X, mode = … })` merged onto that rule and stayed disabled —
// not even a physical replug recovered it. A mode re-enables; an explicit `disabled` in the same call
// still wins, and a call without a mode keeps the earlier state.
TEST(ConfigLuaXRSurface, monitorModeReEnablesADisabledOutput) {
    CXRLuaFixture fx;
    Config::monitorRuleMgr()->clear();

    fx.run(R"LUA( hl.monitor({ output = "DP-5", mode = "preferred", position = "auto", scale = "1" }) )LUA");
    fx.run(R"LUA( hl.monitor({ output = "DP-5", disabled = true }) )LUA");
    ASSERT_TRUE(luaMonitorRule("DP-5").has_value());
    EXPECT_TRUE(luaMonitorRule("DP-5")->m_disabled);

    fx.run(R"LUA( hl.monitor({ output = "DP-5", scale = "1" }) )LUA");
    EXPECT_TRUE(luaMonitorRule("DP-5")->m_disabled);

    fx.run(R"LUA( hl.monitor({ output = "DP-5", mode = "3840x1080@60", position = "auto", scale = "1", stereo = "sbs" }) )LUA");
    EXPECT_EQ(fx.errors(), "");
    EXPECT_FALSE(luaMonitorRule("DP-5")->m_disabled);

    fx.run(R"LUA( hl.monitor({ output = "DP-5", mode = "3840x1080@60", disabled = true }) )LUA");
    EXPECT_TRUE(luaMonitorRule("DP-5")->m_disabled);

    fx.run(R"LUA( hl.monitor({ output = "DP-5", mode = "3840x1080@60", disabled = false }) )LUA");
    EXPECT_FALSE(luaMonitorRule("DP-5")->m_disabled);
    Config::monitorRuleMgr()->clear();
}

TEST(ConfigLuaXRSurface, monitorLeaseRejectsANonBoolean) {
    CXRLuaFixture fx;
    Config::monitorRuleMgr()->clear();

    fx.run(R"LUA( hl.monitor({ output = "DP-5", lease = "yes please" }) )LUA");

    EXPECT_NE(fx.errors().find("field 'lease'"), std::string::npos) << fx.errors();
    Config::monitorRuleMgr()->clear();
}

// The per-window stereo layout and the viewpoint-portal authorization, both fork window-rule
// effects. A missing entry in the Lua effect table is silent (it is name-keyed), which is exactly
// the failure mode the table's own comment warns about — so assert, do not assume.
TEST(ConfigLuaXRSurface, windowRuleTakesStereoAndViewpoint) {
    CXRLuaFixture fx;

    fx.run(R"LUA(
        hl.window_rule({ name = "xr-stereo",    stereo = "hsbs always", match = { tag = "stereo-hsbs" } })
        hl.window_rule({ name = "xr-viewpoint", viewpoint = true,       match = { class = "^(hypxr-viewpoint-demo)$" } })
    )LUA");

    EXPECT_EQ(fx.errors(), "");
}

// Every `openxr:` key is reachable as hl.config({ openxr = { … } }), including the hot ones that
// under the classic front end need `hyprctl keyword` — which does not exist for a Lua config
// (`hyprctl keyword` refuses anything but the legacy parser and points at `eval`). Under Lua the
// hot path is `hyprctl eval` running this same call, and hl.config schedules the refresh that
// COpenXRManager listens for.
TEST(ConfigLuaXRSurface, openxrSectionKeysAreSettableFromLua) {
    CXRLuaFixture fx;

    fx.run(R"LUA(
        hl.config({
            openxr = {
                enabled       = true,
                overlay       = true,
                gpu           = "/dev/dri/renderD129",
                blend_mode    = "alpha",
                black_alpha   = 0.2,
                hand_input    = "off",
                depth_desktop = true,
            },
        })
    )LUA");

    EXPECT_EQ(fx.errors(), "");
}

// research/32: the surfaces options, as the docs tell a Lua user to set them (hyprctl eval of this).
TEST(ConfigLuaXRSurface, surfacesKeysAreSettableFromLua) {
    CXRLuaFixture fx;

    fx.run(R"LUA(
        hl.config({
            openxr = {
                surfaces               = true,
                surfaces_synthetic     = "table pos:0,0.74,-0.7 size:1.2,0.7; wall pos:0,1.2,-2.5 size:3,2.4",
                surfaces_detect        = false,
                surfaces_snap_distance = 0.06,
                surfaces_stand_tilt    = 15,
                surfaces_walls         = false,
                surfaces_poll_ms       = 500,
            },
        })
    )LUA");

    EXPECT_EQ(fx.errors(), "");
}

// A bad key must be named, not swallowed — the classic front end errors on an unknown `openxr:`
// keyword and Lua has to as well, or a typo silently disables half a session.
TEST(ConfigLuaXRSurface, unknownOpenxrKeyIsAConfigError) {
    CXRLuaFixture fx;

    fx.run(R"LUA( hl.config({ openxr = { not_a_real_key = 1 } }) )LUA");

    EXPECT_NE(fx.errors().find("unknown config key 'openxr.not_a_real_key'"), std::string::npos) << fx.errors();
}

// The xrmonitor DISPATCHER, bound from Lua. hl.dsp is curated and xrmonitor is a fork dispatcher,
// so without hl.dsp.xrmonitor every XR keybind would have to shell out to hyprctl per press.
TEST(ConfigLuaXRSurface, xrmonitorDispatcherIsBindableFromLua) {
    CXRLuaFixture fx;

    fx.run(R"LUA(
        hl.bind("SUPER + SHIFT + G",   hl.dsp.xrmonitor("gazegrab"))
        hl.bind("SUPER + ALT + equal", hl.dsp.xrmonitor("gazepush 0.1"), { repeating = true })
        hl.bind("SUPER + ALT + H",     hl.dsp.xrmonitor("handinput toggle"), { description = "Toggle XR hand input" })
    )LUA");

    EXPECT_EQ(fx.errors(), "");
    ASSERT_TRUE(Keybinds::mgr());
    ASSERT_EQ(Keybinds::mgr()->registry().size(), 3u);
    for (const auto& bind : Keybinds::mgr()->registry().binds()) {
        EXPECT_EQ(bind->metadata().handler, "HL.Dispatcher(xrmonitor)");
    }
}

// The action behind hl.dsp.xrmonitor has no front end of its own (v0.57 deleted the legacy
// dispatcher table it used to live in). With no XR manager — a build without OpenXR, or before the
// manager exists — it must fail cleanly as UNAVAILABLE, never crash or pretend to succeed.
TEST(ConfigLuaXRSurface, xrmonitorActionWithoutAManagerIsUnavailable) {
    const auto RESULT = OpenXR::xrmonitorAction("gazegrab");
    ASSERT_FALSE(RESULT.has_value());
    EXPECT_EQ(RESULT.error().code, Config::Actions::eActionErrorCode::UNAVAILABLE);
    EXPECT_FALSE(RESULT.error().message.empty());
}

// ---- the shipped example ----

// contrib/hyprland-xr.lua is the worked translation of a real XR session config, and a worked
// example that does not load is worse than none at all — it teaches the wrong spelling. Load the
// actual shipped file (not a copy of it in this test) and require it to produce zero config errors
// and the XR state it claims to.
//
// The example opens with `require("hyprland")`, its analogue of the classic
// `source = ~/.config/hypr/hyprland.conf`, so the fixture drops a stub of that next to it; `require`
// resolves against the MAIN config's directory, which is what makes the composition work at all.
TEST(ConfigLuaXRSurface, theShippedExampleConfigLoadsClean) {
    const std::filesystem::path EXAMPLE = std::filesystem::path(HYPRLAND_SOURCE_ROOT) / "contrib" / "hyprland-xr.lua";
    ASSERT_TRUE(std::filesystem::exists(EXAMPLE)) << EXAMPLE.string();

    CScopedCompositor compositor;
    CTempDir          tmp;
    Config::xrDeclarationMgr()->clear();

    const auto MAIN = tmp.path() / "hyprland-xr.lua";
    std::filesystem::copy_file(EXAMPLE, MAIN);
    std::ofstream(tmp.path() / "hyprland.lua") << "-- stands in for the Omarchy desktop config\n";

    CConfigManager mgr;
    CConfigManagerXRLuaTestAccessor::initializeOwnedLuaState(mgr, MAIN);
    CConfigManagerXRLuaTestAccessor::setParsingConfig(mgr, true);

    const auto L = CConfigManagerXRLuaTestAccessor::luaState(mgr);
    ASSERT_EQ(luaL_dofile(L, MAIN.c_str()), LUA_OK) << lua_tostring(L, -1);
    EXPECT_EQ(mgr.getErrors(), "");

    // The declarations the example is actually FOR.
    ASSERT_EQ(Config::xrDeclarationMgr()->monitors().size(), 1u);
    EXPECT_EQ(Config::xrDeclarationMgr()->monitors()[0].m_name, "XR-main");
    // XR-main takes its mode and size from the per-headset hl.xr_defaults blocks (doc 05 §3.3).
    EXPECT_FALSE(Config::xrDeclarationMgr()->monitors()[0].m_resolution.has_value());
    EXPECT_FALSE(Config::xrDeclarationMgr()->monitors()[0].m_sizeMeters.has_value());
    EXPECT_TRUE(Config::xrDeclarationMgr()->monitors()[0].m_anchor.adaptive.enabled);
    EXPECT_EQ(Config::xrDeclarationMgr()->rules().size(), 3u);
    ASSERT_EQ(Config::xrDeclarationMgr()->defaults().size(), 3u);
    EXPECT_EQ(Config::xrDeclarationMgr()->defaults()[0].when.hmdDesc, "Nreal Air 2 Ultra 0x88888800");
    EXPECT_FLOAT_EQ(*Config::xrDeclarationMgr()->defaults()[0].scale, 1.6F);
    EXPECT_EQ(Config::xrDeclarationMgr()->defaults()[2].profile, "tall");

    CConfigManagerXRLuaTestAccessor::setParsingConfig(mgr, false);
    Config::xrDeclarationMgr()->clear();
}

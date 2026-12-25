#include <config/shared/monitor/Parser.hpp>
#include <output/StereoPacking.hpp>

#include <gtest/gtest.h>

using namespace Config;

TEST(Config, monitorParserName) {
    CMonitorRuleParser parser("DP-1");
    EXPECT_EQ(parser.name(), "DP-1");
    EXPECT_FALSE(parser.getError().has_value());
}

TEST(Config, monitorParserDefaults) {
    // when a field's key is absent entirely
    CMonitorRuleParser parser("DP-1");
    EXPECT_EQ(parser.rule().m_resolution, Vector2D());                   // preferred
    EXPECT_EQ(parser.rule().m_offset, Vector2D(-INT32_MAX, -INT32_MAX)); // auto
    EXPECT_FALSE(parser.rule().m_resolutionOwnedByXR);
    EXPECT_FALSE(parser.rule().m_offsetOwnedByXR);
    EXPECT_FALSE(parser.rule().m_scaleOwnedByXR);
    EXPECT_FLOAT_EQ(parser.rule().m_scale, -1.0f); // auto
    EXPECT_FALSE(parser.getError().has_value());
}

TEST(Config, monitorParserModeStandard) {
    CMonitorRuleParser parser("DP-1");
    EXPECT_TRUE(parser.parseMode("1920x1080"));
    EXPECT_EQ(parser.rule().m_resolution, Vector2D(1920, 1080));
    EXPECT_FALSE(parser.rule().m_resolutionOwnedByXR);

    CMonitorRuleParser parser2("DP-2");
    EXPECT_TRUE(parser2.parseMode("2560x1440@144"));
    EXPECT_EQ(parser2.rule().m_resolution, Vector2D(2560, 1440));
    EXPECT_FLOAT_EQ(parser2.rule().m_refreshRate, 144.0f);

    CMonitorRuleParser parser3("DP-3");
    EXPECT_TRUE(parser3.parseMode("3840x2160@60.0"));
    EXPECT_EQ(parser3.rule().m_resolution, Vector2D(3840, 2160));
    EXPECT_FLOAT_EQ(parser3.rule().m_refreshRate, 60.0f);
}

TEST(Config, monitorParserModeKeywords) {
    CMonitorRuleParser p1("DP-1");
    EXPECT_TRUE(p1.parseMode("preferred"));
    EXPECT_EQ(p1.rule().m_resolution, Vector2D());

    CMonitorRuleParser p2("DP-1");
    EXPECT_TRUE(p2.parseMode("highrr"));
    EXPECT_EQ(p2.rule().m_resolution, Vector2D(-1, -1));

    CMonitorRuleParser p3("DP-1");
    EXPECT_TRUE(p3.parseMode("highres"));
    EXPECT_EQ(p3.rule().m_resolution, Vector2D(-1, -2));

    CMonitorRuleParser p4("DP-1");
    EXPECT_TRUE(p4.parseMode("maxwidth"));
    EXPECT_EQ(p4.rule().m_resolution, Vector2D(-1, -3));
}

TEST(Config, monitorParserModeOmitted) {
    CMonitorRuleParser parser("DP-1");
    EXPECT_TRUE(parser.parseMode("")); // defaults to "preferred"
    EXPECT_EQ(parser.rule().m_resolution, Vector2D());
    EXPECT_FALSE(parser.getError().has_value());
}

TEST(Config, monitorParserModeTakesOwnershipFromRuntimeRule) {
    CMonitorRuleParser parser("XR-2");
    parser.rule().m_resolution          = {1280, 720};
    parser.rule().m_resolutionOwnedByXR = true;

    EXPECT_TRUE(parser.parseMode("1600x900@75"));
    EXPECT_EQ(parser.rule().m_resolution, Vector2D(1600, 900));
    EXPECT_FALSE(parser.rule().m_resolutionOwnedByXR);
}

TEST(Config, monitorParserModeInvalid) {
    CMonitorRuleParser parser("DP-1");
    EXPECT_FALSE(parser.parseMode("notaresolution"));
    EXPECT_TRUE(parser.getError().has_value());
}

TEST(Config, monitorParserPositionExplicit) {
    CMonitorRuleParser parser("DP-1");
    EXPECT_TRUE(parser.parsePosition("1920x0"));
    EXPECT_EQ(parser.rule().m_offset, Vector2D(1920, 0));
    EXPECT_FALSE(parser.rule().m_offsetOwnedByXR);

    CMonitorRuleParser parser2("DP-2");
    EXPECT_TRUE(parser2.parsePosition("0x1080"));
    EXPECT_EQ(parser2.rule().m_offset, Vector2D(0, 1080));
    EXPECT_FALSE(parser2.rule().m_offsetOwnedByXR);
}

TEST(Config, monitorParserPositionTakesOwnershipFromRuntimeRule) {
    CMonitorRuleParser parser("XR-2");
    parser.rule().m_offset          = {2048, 1152};
    parser.rule().m_offsetOwnedByXR = true;

    EXPECT_TRUE(parser.parsePosition("4096x0"));
    EXPECT_EQ(parser.rule().m_offset, Vector2D(4096, 0));
    EXPECT_FALSE(parser.rule().m_offsetOwnedByXR);

    parser.rule().m_offsetOwnedByXR = true;
    EXPECT_TRUE(parser.parsePosition("auto"));
    EXPECT_EQ(parser.rule().m_offset, Vector2D(-INT32_MAX, -INT32_MAX));
    EXPECT_FALSE(parser.rule().m_offsetOwnedByXR);
}

TEST(Config, monitorParserPositionAuto) {
    CMonitorRuleParser p1("DP-1");
    EXPECT_TRUE(p1.parsePosition("auto"));
    EXPECT_EQ(p1.rule().m_autoDir, DIR_AUTO_RIGHT);

    CMonitorRuleParser p2("DP-1");
    EXPECT_TRUE(p2.parsePosition("auto-left"));
    EXPECT_EQ(p2.rule().m_autoDir, DIR_AUTO_LEFT);

    CMonitorRuleParser p3("DP-1");
    EXPECT_TRUE(p3.parsePosition("auto-up"));
    EXPECT_EQ(p3.rule().m_autoDir, DIR_AUTO_UP);

    CMonitorRuleParser p4("DP-1");
    EXPECT_TRUE(p4.parsePosition("auto-down"));
    EXPECT_EQ(p4.rule().m_autoDir, DIR_AUTO_DOWN);

    CMonitorRuleParser p5("DP-1");
    EXPECT_TRUE(p5.parsePosition("auto-right"));
    EXPECT_EQ(p5.rule().m_autoDir, DIR_AUTO_RIGHT);
}

TEST(Config, monitorParserPositionOmitted) {
    CMonitorRuleParser parser("DP-1");
    EXPECT_TRUE(parser.parsePosition("")); // defaults to "auto"
    EXPECT_EQ(parser.rule().m_offset, Vector2D(-INT32_MAX, -INT32_MAX));
    EXPECT_EQ(parser.rule().m_autoDir, DIR_AUTO_RIGHT);
    EXPECT_FALSE(parser.getError().has_value());
}

TEST(Config, monitorParserPositionAutoCenter) {
    CMonitorRuleParser p1("DP-1");
    EXPECT_TRUE(p1.parsePosition("auto-center-right"));
    EXPECT_EQ(p1.rule().m_autoDir, DIR_AUTO_CENTER_RIGHT);

    CMonitorRuleParser p2("DP-1");
    EXPECT_TRUE(p2.parsePosition("auto-center-left"));
    EXPECT_EQ(p2.rule().m_autoDir, DIR_AUTO_CENTER_LEFT);

    CMonitorRuleParser p3("DP-1");
    EXPECT_TRUE(p3.parsePosition("auto-center-up"));
    EXPECT_EQ(p3.rule().m_autoDir, DIR_AUTO_CENTER_UP);

    CMonitorRuleParser p4("DP-1");
    EXPECT_TRUE(p4.parsePosition("auto-center-down"));
    EXPECT_EQ(p4.rule().m_autoDir, DIR_AUTO_CENTER_DOWN);
}

TEST(Config, monitorParserScaleValid) {
    CMonitorRuleParser p1("DP-1");
    EXPECT_TRUE(p1.parseScale("1.5"));
    EXPECT_FLOAT_EQ(p1.rule().m_scale, 1.5f);
    EXPECT_FALSE(p1.rule().m_scaleOwnedByXR);

    CMonitorRuleParser p2("DP-1");
    EXPECT_TRUE(p2.parseScale("2"));
    EXPECT_FLOAT_EQ(p2.rule().m_scale, 2.0f);

    CMonitorRuleParser p3("DP-1");
    EXPECT_TRUE(p3.parseScale("auto"));
    EXPECT_FLOAT_EQ(p3.rule().m_scale, -1.0f);

    CMonitorRuleParser p4("DP-1");
    EXPECT_TRUE(p4.parseScale("0.25"));
    EXPECT_FLOAT_EQ(p4.rule().m_scale, 0.25f);
}

TEST(Config, monitorParserScaleTakesOwnershipFromRuntimeRule) {
    CMonitorRuleParser parser("XR-2");
    parser.rule().m_scale          = 1.25F;
    parser.rule().m_scaleOwnedByXR = true;

    EXPECT_TRUE(parser.parseScale("1.5"));
    EXPECT_FLOAT_EQ(parser.rule().m_scale, 1.5F);
    EXPECT_FALSE(parser.rule().m_scaleOwnedByXR);
}

TEST(Config, monitorParserScaleOmitted) {
    CMonitorRuleParser parser("DP-1");
    EXPECT_TRUE(parser.parseScale("")); // defaults to "auto"
    EXPECT_FLOAT_EQ(parser.rule().m_scale, -1.0f);
    EXPECT_FALSE(parser.getError().has_value());
}

TEST(Config, monitorParserScaleInvalid) {
    CMonitorRuleParser parser("DP-1");
    EXPECT_FALSE(parser.parseScale("notanumber"));
    EXPECT_TRUE(parser.getError().has_value());
}

TEST(Config, monitorParserTransformValid) {
    for (int i = 0; i <= 7; i++) {
        CMonitorRuleParser parser("DP-1");
        EXPECT_TRUE(parser.parseTransform(std::to_string(i)));
        EXPECT_EQ(parser.rule().m_transform, sc<wl_output_transform>(i));
    }
}

TEST(Config, monitorParserTransformInvalid) {
    CMonitorRuleParser p1("DP-1");
    EXPECT_FALSE(p1.parseTransform("8"));

    CMonitorRuleParser p2("DP-1");
    EXPECT_FALSE(p2.parseTransform("-1"));

    CMonitorRuleParser p3("DP-1");
    EXPECT_FALSE(p3.parseTransform("abc"));
}

TEST(Config, monitorParserBitdepth) {
    CMonitorRuleParser p1("DP-1");
    EXPECT_TRUE(p1.parseBitdepth("10"));
    EXPECT_TRUE(p1.rule().m_enable10bit);

    CMonitorRuleParser p2("DP-1");
    EXPECT_TRUE(p2.parseBitdepth("8"));
    EXPECT_FALSE(p2.rule().m_enable10bit);
}

TEST(Config, monitorParserCM) {
    CMonitorRuleParser p1("DP-1");
    EXPECT_TRUE(p1.parseCM("srgb"));
    EXPECT_EQ(p1.rule().m_cmType, NCMType::CM_SRGB);

    CMonitorRuleParser p2("DP-1");
    EXPECT_TRUE(p2.parseCM("wide"));
    EXPECT_EQ(p2.rule().m_cmType, NCMType::CM_WIDE);

    CMonitorRuleParser p3("DP-1");
    EXPECT_FALSE(p3.parseCM("invalid"));
    EXPECT_TRUE(p3.getError().has_value());
}

TEST(Config, monitorParserVRR) {
    CMonitorRuleParser p1("DP-1");
    EXPECT_TRUE(p1.parseVRR("1"));
    EXPECT_EQ(p1.rule().m_vrr, 1);

    CMonitorRuleParser p2("DP-1");
    EXPECT_TRUE(p2.parseVRR("0"));
    EXPECT_EQ(p2.rule().m_vrr, 0);

    CMonitorRuleParser p3("DP-1");
    EXPECT_FALSE(p3.parseVRR("abc"));
    EXPECT_TRUE(p3.getError().has_value());

    // -1 clears the per-monitor override so the monitor follows misc:vrr again
    CMonitorRuleParser p4("DP-1");
    EXPECT_TRUE(p4.parseVRR("-1"));
    EXPECT_FALSE(p4.rule().m_vrr.has_value());
}

TEST(Config, monitorParserSDRBrightness) {
    CMonitorRuleParser parser("DP-1");
    EXPECT_TRUE(parser.parseSDRBrightness("1.5"));
    EXPECT_FLOAT_EQ(parser.rule().m_sdrBrightness, 1.5f);

    CMonitorRuleParser p2("DP-1");
    EXPECT_FALSE(p2.parseSDRBrightness("notanumber"));
    EXPECT_TRUE(p2.getError().has_value());
}

TEST(Config, monitorParserICC) {
    CMonitorRuleParser p1("DP-1");
    EXPECT_TRUE(p1.parseICC("/path/to/profile.icc"));
    EXPECT_EQ(p1.rule().m_iccFile, "/path/to/profile.icc");

    CMonitorRuleParser p2("DP-1");
    EXPECT_FALSE(p2.parseICC(""));
    EXPECT_TRUE(p2.getError().has_value());
}

TEST(Config, monitorParserSetDisabled) {
    CMonitorRuleParser parser("DP-1");
    parser.setDisabled();
    EXPECT_TRUE(parser.rule().m_disabled);
}

TEST(Config, monitorParserSetLease) {
    // HypXRland XREAL V2.2: the `lease` flag opts a named desktop output into drm-lease-v1. Default off.
    CMonitorRuleParser parser("DP-1");
    EXPECT_FALSE(parser.rule().m_lease);
    parser.setLease();
    EXPECT_TRUE(parser.rule().m_lease);
}

TEST(Config, monitorParserSetMirror) {
    CMonitorRuleParser parser("DP-1");
    parser.setMirror("HDMI-A-1");
    EXPECT_EQ(parser.rule().m_mirrorOf, "HDMI-A-1");
}

// --- stereo output packing (research/24 §3.10, WP F1/F3) ---

TEST(Config, monitorParserStereoDefaultsOff) {
    // the whole "stereo:off is bit-identical to today" promise starts here: a rule that never
    // mentions stereo must carry STEREO_OFF.
    CMonitorRuleParser parser("DP-1");
    EXPECT_EQ(parser.rule().m_stereo, STEREO_OFF);
    EXPECT_FALSE(parser.getError().has_value());
}

TEST(Config, monitorParserStereoAccepts) {
    CMonitorRuleParser p1("DP-1");
    EXPECT_TRUE(p1.parseStereo("sbs"));
    EXPECT_EQ(p1.rule().m_stereo, STEREO_SBS);
    EXPECT_FALSE(p1.getError().has_value());

    CMonitorRuleParser p2("DP-1");
    EXPECT_TRUE(p2.parseStereo("off"));
    EXPECT_EQ(p2.rule().m_stereo, STEREO_OFF);

    CMonitorRuleParser psr("DP-4");
    EXPECT_TRUE(psr.parseStereo("sr"));
    EXPECT_EQ(psr.rule().m_stereo, STEREO_SR);
    EXPECT_FALSE(psr.getError().has_value());
    EXPECT_STREQ(stereoModeToString(STEREO_SR), "sr");

    // an empty value (monitorv2's unset `stereo =` key) is "off", not an error
    CMonitorRuleParser p3("DP-1");
    EXPECT_TRUE(p3.parseStereo(""));
    EXPECT_EQ(p3.rule().m_stereo, STEREO_OFF);
    EXPECT_FALSE(p3.getError().has_value());
}

TEST(Config, monitorParserStereoTogglesBackOff) {
    // the live-reload path: the same parser being driven off→on→off must land back on off.
    CMonitorRuleParser parser("DP-1");
    EXPECT_TRUE(parser.parseStereo("sbs"));
    EXPECT_EQ(parser.rule().m_stereo, STEREO_SBS);
    EXPECT_TRUE(parser.parseStereo("off"));
    EXPECT_EQ(parser.rule().m_stereo, STEREO_OFF);
}

TEST(Config, monitorParserStereoRejectsUnimplementedLayouts) {
    // hsbs/tab/htab are WP F5. They must FAIL loudly rather than silently packing as sbs.
    for (const auto* LAYOUT : {"hsbs", "tab", "htab"}) {
        CMonitorRuleParser parser("DP-1");
        EXPECT_FALSE(parser.parseStereo(LAYOUT)) << LAYOUT;
        EXPECT_TRUE(parser.getError().has_value()) << LAYOUT;
        EXPECT_EQ(parser.rule().m_stereo, STEREO_OFF) << LAYOUT;
    }
}

TEST(Config, monitorParserStereoRejectsGarbage) {
    for (const auto* VALUE : {"SBS", "on", "1", "true", "sbs2", " sbs", "SR", "leia"}) {
        CMonitorRuleParser parser("DP-1");
        EXPECT_FALSE(parser.parseStereo(VALUE)) << VALUE;
        EXPECT_TRUE(parser.getError().has_value()) << VALUE;
        EXPECT_EQ(parser.rule().m_stereo, STEREO_OFF) << VALUE;
    }
}

// The hot-reload ordering guard: a stereo flip changes the logical size derivation, the render
// resource sizes and the matrices, so it must be a HARD mismatch (full applyMonitorRule), never a
// soft one — a soft-applied flip would leave pane-sized buffers behind a mode-sized scanout.
TEST(Config, monitorRuleStereoChangeIsAHardMismatch) {
    CMonitorRule a;
    a.m_name       = "DP-1";
    a.m_resolution = {3840, 1080};
    a.m_scale      = 1.F;

    CMonitorRule b = a;
    EXPECT_EQ(a.compare(b), COMPARISON_FULL_MATCH);

    b.m_stereo = STEREO_SBS;
    EXPECT_EQ(a.compare(b), COMPARISON_NO_MATCH);
    EXPECT_EQ(b.compare(a), COMPARISON_NO_MATCH);

    // and a soft-only difference on top of an equal stereo mode stays soft
    CMonitorRule c = a;
    c.m_offset     = {100, 100};
    EXPECT_EQ(a.compare(c), COMPARISON_SOFT_MISMATCH);
}

TEST(Config, monitorRuleRuntimeOwnershipIsMetadataOnly) {
    CMonitorRule configured;
    configured.m_resolution = {1600, 900};
    configured.m_offset     = {320, 240};
    configured.m_scale      = 1.25F;

    CMonitorRule runtime          = configured;
    runtime.m_resolutionOwnedByXR = true;
    runtime.m_offsetOwnedByXR     = true;
    runtime.m_scaleOwnedByXR      = true;

    EXPECT_EQ(configured.compare(runtime), COMPARISON_FULL_MATCH);
    EXPECT_EQ(runtime.compare(configured), COMPARISON_FULL_MATCH);
}

// The un-stereo guard on the wlr-output-management write-back path (MonitorRuleManager) and the
// sanitizer in applyMonitorRule both ask Monitor::Stereo::modeIsAsRequested whether a committed
// mode is the mode the pack was configured for. What they hand it is a rule field straight out of
// THIS parser — and that field is a mode REQUEST, not a resolution. Driving the predicate with
// values the real parser produced is what pins the bug it was written for: `preferred` (Vector2D())
// skipped the guard entirely, and the high* sentinels (-1,-N) fired it unconditionally.
TEST(Config, monitorParserStereoModeGuardTakesParsedRequests) {
    const auto REQUEST = [](const char* mode) {
        CMonitorRuleParser parser("DP-1");
        parser.parseMode(mode);
        parser.parseStereo("sbs");
        EXPECT_EQ(parser.rule().m_stereo, STEREO_SBS) << mode;
        return parser.rule().m_resolution;
    };

    using Monitor::Stereo::modeIsAsRequested;

    // an explicit resolution is a contract: the pack survives exactly its own mode
    EXPECT_TRUE(modeIsAsRequested({3840, 1080}, REQUEST("3840x1080@60")));
    EXPECT_FALSE(modeIsAsRequested({1920, 1080}, REQUEST("3840x1080@60")));
    EXPECT_FALSE(modeIsAsRequested({2560, 1440}, REQUEST("3840x1080@60")));

    // `preferred` names no mode, so whatever was committed IS what was asked for — unless the
    // search gave up and took any mode it could commit
    EXPECT_TRUE(modeIsAsRequested({3840, 1080}, REQUEST("preferred")));
    EXPECT_FALSE(modeIsAsRequested({3840, 1080}, REQUEST("preferred"), true));

    // highrr / highres / maxwidth are sentinels, not resolutions; reading them as a mode would drop
    // the pack on every stereo output configured with one of them
    for (const auto* MODE : {"highrr", "highres", "maxwidth"}) {
        EXPECT_TRUE(modeIsAsRequested({3840, 1080}, REQUEST(MODE))) << MODE;
        EXPECT_FALSE(modeIsAsRequested({3840, 1080}, REQUEST(MODE), true)) << MODE;
    }
}

#include <output/srweave/ActControl.hpp>

#include <gtest/gtest.h>

#include <array>
#include <cmath>
#include <limits>
#include <string>
#include <vector>

// docs/openxr/13-stereo-sr.md §5.8 — the anti-crosstalk overrides. The LeiaSR helper runs this exact
// CActControl over the runtime's setters and getters; here a double stands in for the runtime.

using namespace SrWeave;
using namespace SrWeave::Proto;

class CActRuntime : public IActBackend {
  public:
    std::string getMode(uint32_t& mode) override {
        mode = m_mode;
        return m_modeError;
    }

    std::string setMode(uint32_t mode) override {
        ++m_modeSets;
        if (m_modeError.empty())
            m_mode = mode;
        return m_modeError;
    }

    std::string getFactor(eActFactor which, float& factor) override {
        factor = m_factors[which];
        return m_getError;
    }

    std::string setFactor(eActFactor which, float factor) override {
        ++m_factorSets[which];
        if (m_setError.empty())
            m_factors[which] = factor;
        return m_setError;
    }

    uint32_t             m_mode       = ACT_MODE_DYNAMIC;
    std::array<float, 2> m_factors    = {0.025F, 0.01F};
    int                  m_modeSets   = 0;
    std::array<int, 2>   m_factorSets = {0, 0};
    std::string          m_modeError  = "";
    std::string          m_getError   = "";
    std::string          m_setError   = "";
};

struct SActFixture {
    CActRuntime              runtime;
    CActControl              control;
    std::vector<std::string> log;

    void                     weave(int n = 1) {
        for (int i = 0; i < n; ++i) {
            control.apply(runtime, [this](const std::string& line) { log.push_back(line); });
        }
    }
};

TEST(SrWeaveAct, SanitizeClampsAndDropsWhatNoRuntimeMayGet) {
    constexpr uint32_t ALL = ACT_MODE | ACT_STATIC | ACT_DYNAMIC;
    const SSetAct      GOOD{.mask = ALL, .mode = ACT_MODE_OFF, .staticFactor = 0.F, .dynamicFactor = ACT_FACTOR_MAX};
    EXPECT_EQ(sanitizeAct(GOOD), GOOD);

    EXPECT_EQ(sanitizeAct({.mask = ALL, .mode = 3, .staticFactor = 7.F, .dynamicFactor = -0.1F}), (SSetAct{.mask = ACT_STATIC, .staticFactor = ACT_FACTOR_MAX}));
    for (const float BAD : {std::numeric_limits<float>::quiet_NaN(), std::numeric_limits<float>::infinity(), -std::numeric_limits<float>::infinity()}) {
        EXPECT_EQ(sanitizeAct({.mask = ACT_STATIC | ACT_DYNAMIC, .staticFactor = BAD, .dynamicFactor = BAD}), SSetAct{});
    }
    // fields without their bit and unknown bits do not get through, so equal requests compare equal
    EXPECT_EQ(sanitizeAct({.mask = 0xF0, .mode = 1, .staticFactor = 0.1F, .dynamicFactor = 0.1F}), SSetAct{});
}

TEST(SrWeaveAct, NegativeOptionsAreTheRuntimesOwn) {
    EXPECT_EQ(actRequest(-1, -1.F, -1.F), SSetAct{});
    EXPECT_EQ(actRequest(-1, -0.001F, 0.F), (SSetAct{.mask = ACT_DYNAMIC}));
    EXPECT_EQ(actRequest(0, -1.F, -1.F), (SSetAct{.mask = ACT_MODE, .mode = ACT_MODE_OFF}));
    EXPECT_EQ(actRequest(2, 0.1F, 0.05F), (SSetAct{.mask = ACT_MODE | ACT_STATIC | ACT_DYNAMIC, .mode = ACT_MODE_DYNAMIC, .staticFactor = 0.1F, .dynamicFactor = 0.05F}));
}

TEST(SrWeaveAct, WithoutOverridesNothingIsEverSet) {
    SActFixture fx;
    fx.weave(5);
    fx.control.request({});
    fx.weave(5);
    EXPECT_EQ(fx.runtime.m_modeSets, 0);
    EXPECT_EQ(fx.runtime.m_factorSets, (std::array<int, 2>{0, 0}));
    EXPECT_TRUE(fx.log.empty());
    const auto ST = fx.control.state(fx.runtime);
    EXPECT_EQ(ST.known, ACT_MODE | ACT_STATIC | ACT_DYNAMIC);
    EXPECT_EQ(ST.staticFactor, 0.025F);
    EXPECT_EQ(ST.ownStatic, 0.025F);
}

TEST(SrWeaveAct, CoefficientsAreSetEveryWeaveAndSurviveAReload) {
    SActFixture fx;
    fx.control.request({.mask = ACT_MODE | ACT_STATIC, .mode = ACT_MODE_STATIC, .staticFactor = 0.1F});
    fx.weave(3);
    EXPECT_EQ(fx.runtime.m_factorSets, (std::array<int, 2>{3, 0}));
    EXPECT_EQ(fx.runtime.m_modeSets, 1) << "the mode is set only when it differs";

    fx.runtime.m_factors[ACT_FACTOR_STATIC] = 0.03F; // a configuration reload
    fx.weave();
    EXPECT_EQ(fx.runtime.m_factors[ACT_FACTOR_STATIC], 0.1F);
    EXPECT_EQ(fx.log.size(), 2u) << "one line per override, not per weave";
}

TEST(SrWeaveAct, DefaultRestoresTheValueFromBeforeTheFirstOverride) {
    SActFixture fx;
    fx.control.request({.mask = ACT_MODE | ACT_STATIC | ACT_DYNAMIC, .mode = ACT_MODE_OFF, .staticFactor = 0.1F, .dynamicFactor = 0.2F});
    fx.weave(2);
    fx.control.request({.mask = ACT_MODE | ACT_STATIC, .mode = ACT_MODE_STATIC, .staticFactor = 0.3F});
    fx.weave(2);
    // one value goes back while the others stay
    EXPECT_EQ(fx.runtime.m_factors[ACT_FACTOR_DYNAMIC], 0.01F);
    auto st = fx.control.state(fx.runtime);
    EXPECT_EQ(st.staticFactor, 0.3F);
    EXPECT_EQ(st.ownStatic, 0.025F);
    EXPECT_EQ(st.ownMode, ACT_MODE_DYNAMIC);

    fx.control.request({});
    fx.weave();
    EXPECT_EQ(fx.runtime.m_mode, ACT_MODE_DYNAMIC);
    EXPECT_EQ(fx.runtime.m_factors, (std::array<float, 2>{0.025F, 0.01F}));
    const auto SETS = fx.runtime.m_factorSets;
    fx.weave(5);
    EXPECT_EQ(fx.runtime.m_factorSets, SETS) << "restored once, then the runtime is left alone";
}

TEST(SrWeaveAct, AnUnsupportedRuntimeIsLoggedOnceAndReported) {
    SActFixture fx;
    fx.runtime.m_getError = fx.runtime.m_setError = "FEATURE_NOT_SUPPORTED";
    fx.control.request({.mask = ACT_MODE | ACT_STATIC, .mode = ACT_MODE_STATIC, .staticFactor = 0.1F});
    fx.weave(10);
    fx.control.request({.mask = ACT_MODE | ACT_STATIC, .mode = ACT_MODE_STATIC, .staticFactor = 0.2F});
    fx.weave(10);
    EXPECT_EQ(fx.log.size(), 2u) << "the refusal once, plus the mode that did work";
    EXPECT_EQ(fx.runtime.m_factorSets, (std::array<int, 2>{0, 0})) << "no value to go back to: never overridden";
    auto st = fx.control.state(fx.runtime);
    EXPECT_EQ(st.refused, static_cast<uint32_t>(ACT_STATIC));
    EXPECT_EQ(st.known, static_cast<uint32_t>(ACT_MODE));
    EXPECT_EQ(st.mode, ACT_MODE_STATIC);

    // dropping the override clears the refusal
    fx.control.request({});
    fx.weave();
    EXPECT_EQ(fx.control.state(fx.runtime).refused, 0u);

    // readable but not settable: tried once per value, nothing to restore
    SActFixture ro;
    ro.runtime.m_setError = "FEATURE_NOT_SUPPORTED";
    ro.control.request({.mask = ACT_DYNAMIC, .dynamicFactor = 0.1F});
    ro.weave(5);
    EXPECT_EQ(ro.runtime.m_factorSets[ACT_FACTOR_DYNAMIC], 1);
    ro.control.request({});
    ro.weave(5);
    EXPECT_EQ(ro.runtime.m_factorSets[ACT_FACTOR_DYNAMIC], 1);
}

TEST(SrWeaveAct, ANonFiniteReadingIsUnknown) {
    SActFixture fx;
    fx.runtime.m_factors[ACT_FACTOR_STATIC] = std::numeric_limits<float>::quiet_NaN();
    const auto ST                           = fx.control.state(fx.runtime);
    EXPECT_EQ(ST.known, ACT_MODE | ACT_DYNAMIC);
    EXPECT_EQ(ST, fx.control.state(fx.runtime)) << "a report that never equals itself would be sent every weave";
}

TEST(SrWeaveAct, DescribeShowsRequestedAndEffective) {
    const auto WANT = actRequest(-1, 0.1F, -1.F);
    const auto NONE = describeAct(WANT, std::nullopt, false, true);
    EXPECT_TRUE(NONE.contains("\"srActStatus\": \"helper too old\""));
    EXPECT_TRUE(NONE.contains("\"srActStaticRequested\": 0.1000,"));
    EXPECT_TRUE(NONE.contains("\"srActStatic\": null,"));
    EXPECT_TRUE(describeAct(WANT, std::nullopt, true, true).contains("\"srActStatus\": \"unknown\""));

    SActFixture fx;
    fx.control.request(WANT);
    fx.weave();
    const auto ST   = fx.control.state(fx.runtime);
    const auto JSON = describeAct(WANT, ST, true, true);
    EXPECT_TRUE(JSON.contains("\"srActStatus\": \"ok\""));
    EXPECT_TRUE(JSON.contains("\"srActModeRequested\": \"default\""));
    EXPECT_TRUE(JSON.contains("\"srActMode\": \"dynamic\""));
    EXPECT_TRUE(JSON.contains("\"srActStatic\": 0.1000,"));
    EXPECT_TRUE(JSON.contains("\"srActStaticOwn\": 0.0250,"));
    EXPECT_TRUE(describeAct(WANT, ST, true, false).contains("static 0.1000 (requested 0.1000, runtime's own 0.0250)"));
}

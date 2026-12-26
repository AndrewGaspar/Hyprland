#include "ActControl.hpp"

#include <hyprutils/memory/Casts.hpp>

#include <cmath>
#include <format>

using namespace SrWeave;
using namespace SrWeave::Proto;
using Hyprutils::Memory::sc;

template <typename T>
static void setWant(std::optional<T>& want, bool& refused, bool overridden, T value) {
    const auto NEXT = overridden ? std::optional<T>{value} : std::nullopt;
    if (NEXT == want)
        return;
    want    = NEXT;
    refused = false; // another value is worth another try
}

void CActControl::request(const SSetAct& raw) {
    const auto WANT = sanitizeAct(raw);
    setWant(m_mode.want, m_mode.refused, WANT.mask & ACT_MODE, WANT.mode);
    setWant(m_static.want, m_static.refused, WANT.mask & ACT_STATIC, WANT.staticFactor);
    setWant(m_dynamic.want, m_dynamic.refused, WANT.mask & ACT_DYNAMIC, WANT.dynamicFactor);
}

template <typename T, typename Get, typename Set>
void CActControl::applyField(SField<T>& f, const char* name, bool onlyOnChange, Get&& get, Set&& set, const LogFn& log) {
    const auto REFUSE = [&](const std::string& what) {
        f.refused = true;
        if (what != f.logged)
            log(what);
        f.logged = what;
    };

    if (!f.want) {
        if (!f.own)
            return;
        if (const auto ERR = set(*f.own); !ERR.empty())
            log(std::format("anti-crosstalk: cannot put the runtime's own {} {} back: {}", name, *f.own, ERR));
        else
            log(std::format("anti-crosstalk: {} back to the runtime's own {}", name, *f.own));
        f.own.reset();
        return;
    }
    if (f.refused)
        return;

    T current{};
    if (!f.own || onlyOnChange) {
        if (const auto ERR = get(current); !ERR.empty()) {
            // no value to go back to: do not start overriding
            REFUSE(std::format("anti-crosstalk: {} not available: {}", name, ERR));
            return;
        }
    }
    const bool FIRST = !f.own;
    if (FIRST)
        f.own = current;
    if (onlyOnChange && current == *f.want)
        return;
    if (const auto ERR = set(*f.want); !ERR.empty()) {
        REFUSE(std::format("anti-crosstalk: {} {} refused: {}", name, *f.want, ERR));
        if (FIRST)
            f.own.reset(); // nothing was changed, so there is nothing to put back
        return;
    }
    if (FIRST)
        log(std::format("anti-crosstalk: {} overridden (the runtime's own is {})", name, *f.own));
}

void CActControl::apply(IActBackend& backend, const LogFn& log) {
    // only the coefficients are subject to a configuration reload (sr_weaver.h); the mode is set
    // when it is not already the wanted one
    applyField(m_mode, "mode", true, [&](uint32_t& v) { return backend.getMode(v); }, [&](uint32_t v) { return backend.setMode(v); }, log);
    applyField(
        m_static, "static coefficient", false, [&](float& v) { return backend.getFactor(ACT_FACTOR_STATIC, v); }, [&](float v) { return backend.setFactor(ACT_FACTOR_STATIC, v); },
        log);
    applyField(
        m_dynamic, "dynamic coefficient", false, [&](float& v) { return backend.getFactor(ACT_FACTOR_DYNAMIC, v); },
        [&](float v) { return backend.setFactor(ACT_FACTOR_DYNAMIC, v); }, log);
}

SActState CActControl::state(IActBackend& backend) const {
    SActState st;
    st.refused = (m_mode.refused ? ACT_MODE : 0U) | (m_static.refused ? ACT_STATIC : 0U) | (m_dynamic.refused ? ACT_DYNAMIC : 0U);

    if (backend.getMode(st.mode).empty()) {
        st.known |= ACT_MODE;
        st.ownMode = m_mode.own.value_or(st.mode);
    } else
        st.mode = 0;

    const auto FACTOR = [&](eActFactor which, eActMask bit, const SField<float>& f, float& value, float& own) {
        // a non-finite value would never compare equal to itself, and is no answer anyway
        if (!backend.getFactor(which, value).empty() || !std::isfinite(value)) {
            value = 0.F;
            return;
        }
        st.known |= bit;
        own = f.own.value_or(value);
    };
    FACTOR(ACT_FACTOR_STATIC, ACT_STATIC, m_static, st.staticFactor, st.ownStatic);
    FACTOR(ACT_FACTOR_DYNAMIC, ACT_DYNAMIC, m_dynamic, st.dynamicFactor, st.ownDynamic);
    return st;
}

SSetAct SrWeave::actRequest(int64_t mode, float staticFactor, float dynamicFactor) {
    SSetAct want;
    if (mode >= 0) {
        want.mask |= ACT_MODE;
        want.mode = sc<uint32_t>(mode);
    }
    want.mask |= ACT_STATIC | ACT_DYNAMIC;
    want.staticFactor  = staticFactor;
    want.dynamicFactor = dynamicFactor;
    return sanitizeAct(want); // drops the negative ones
}

std::string SrWeave::describeAct(const SSetAct& want, const std::optional<SActState>& state, bool supported, bool json) {
    const SActState   ST = state.value_or(SActState{});

    const auto        MODE   = [&](uint32_t mask, uint32_t bit, uint32_t mode, const char* none) { return std::string{mask & bit ? actModeName(mode) : none}; };
    const auto        FACTOR = [&](uint32_t mask, uint32_t bit, float f, const char* none) { return mask & bit ? std::format("{:.4f}", f) : std::string{none}; };

    std::string       refused;
    const std::string STATUS = [&]() -> std::string {
        if (!supported)
            return "helper too old";
        if (!state)
            return "unknown";
        for (const auto& [bit, name] : {std::pair{ACT_MODE, "mode"}, std::pair{ACT_STATIC, "static"}, std::pair{ACT_DYNAMIC, "dynamic"}}) {
            if (ST.refused & bit)
                refused += std::format("{}{}", refused.empty() ? "refused: " : ", ", name);
        }
        return refused.empty() ? "ok" : refused;
    }();

    if (json)
        return std::format("\n    \"srActStatus\": \"{}\",\n    \"srActModeRequested\": \"{}\",\n    \"srActMode\": \"{}\",\n    \"srActModeOwn\": \"{}\",\n    "
                           "\"srActStaticRequested\": {},\n    \"srActStatic\": {},\n    \"srActStaticOwn\": {},\n    "
                           "\"srActDynamicRequested\": {},\n    \"srActDynamic\": {},\n    \"srActDynamicOwn\": {},",
                           STATUS, MODE(want.mask, ACT_MODE, want.mode, "default"), MODE(ST.known, ACT_MODE, ST.mode, "unknown"), MODE(ST.known, ACT_MODE, ST.ownMode, "unknown"),
                           FACTOR(want.mask, ACT_STATIC, want.staticFactor, "null"), FACTOR(ST.known, ACT_STATIC, ST.staticFactor, "null"),
                           FACTOR(ST.known, ACT_STATIC, ST.ownStatic, "null"), FACTOR(want.mask, ACT_DYNAMIC, want.dynamicFactor, "null"),
                           FACTOR(ST.known, ACT_DYNAMIC, ST.dynamicFactor, "null"), FACTOR(ST.known, ACT_DYNAMIC, ST.ownDynamic, "null"));

    return std::format("\n\tsr anti-crosstalk: mode {} (requested {}, runtime's own {}), static {} (requested {}, runtime's own {}), dynamic {} (requested {}, runtime's own "
                       "{}), {}",
                       MODE(ST.known, ACT_MODE, ST.mode, "?"), MODE(want.mask, ACT_MODE, want.mode, "default"), MODE(ST.known, ACT_MODE, ST.ownMode, "?"),
                       FACTOR(ST.known, ACT_STATIC, ST.staticFactor, "?"), FACTOR(want.mask, ACT_STATIC, want.staticFactor, "default"),
                       FACTOR(ST.known, ACT_STATIC, ST.ownStatic, "?"), FACTOR(ST.known, ACT_DYNAMIC, ST.dynamicFactor, "?"),
                       FACTOR(want.mask, ACT_DYNAMIC, want.dynamicFactor, "default"), FACTOR(ST.known, ACT_DYNAMIC, ST.ownDynamic, "?"), STATUS);
}

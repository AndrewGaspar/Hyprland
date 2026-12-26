#pragma once

// Anti-crosstalk (ACT) overrides for a `stereo:sr` monitor (docs/openxr/13-stereo-sr.md §5.8), as
// plain logic over an abstract runtime: which of Leia's ACT mode and two coefficients the user
// overrides, setting them again before every weave, and putting the runtime's own values back.
// Like Protocol.cpp it is compiled into the helper, the fake helper and the unit tests; the
// compositor uses only the two free functions.

#include "Protocol.hpp"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>

namespace SrWeave {
    enum eActFactor : uint8_t {
        ACT_FACTOR_STATIC = 0,
        ACT_FACTOR_DYNAMIC,
    };

    // The runtime's ACT calls: LeiaSR's in the helper, a test double elsewhere. "" on success.
    class IActBackend {
      public:
        virtual ~IActBackend() = default;

        virtual std::string getMode(uint32_t& mode)                    = 0;
        virtual std::string setMode(uint32_t mode)                     = 0;
        virtual std::string getFactor(eActFactor which, float& factor) = 0;
        virtual std::string setFactor(eActFactor which, float factor)  = 0;
    };

    class CActControl {
      public:
        using LogFn = std::function<void(const std::string&)>;

        // the overrides the client wants from the next weave on (sanitized here)
        void request(const Proto::SSetAct& want);

        // Right before every weave. Each override is set again every time: the runtime drops a
        // coefficient when it reloads its configuration, and asks applications to do this. The
        // runtime's own value is read before its first override and set back once when the override
        // goes away. A value the runtime refuses is logged once and left alone until it changes.
        void apply(IActBackend& backend, const LogFn& log);

        // the values in effect and the runtime's own ones, read from the runtime
        Proto::SActState state(IActBackend& backend) const;

      private:
        template <typename T>
        struct SField {
            std::optional<T> want;            // the override
            std::optional<T> own;             // the runtime's value from before it, while overridden
            bool             refused = false; // the runtime refused `want`
            std::string      logged  = "";    // the last refusal logged
        };

        template <typename T, typename Get, typename Set>
        static void      applyField(SField<T>& f, const char* name, bool onlyOnChange, Get&& get, Set&& set, const LogFn& log);

        SField<uint32_t> m_mode;
        SField<float>    m_static;
        SField<float>    m_dynamic;
    };

    // The request the stereo_sr:act_* options ask for. Negative = no override.
    Proto::SSetAct actRequest(int64_t mode, float staticFactor, float dynamicFactor);

    // The anti-crosstalk part of `hyprctl monitors`. `state`: what the helper last reported;
    // `supported`: the helper speaks a revision with the ACT messages.
    std::string describeAct(const Proto::SSetAct& want, const std::optional<Proto::SActState>& state, bool supported, bool json);
}

#pragma once

// Everything the helper does with the LeiaSR runtime, through the documented v2 C API only
// (docs/openxr/13-stereo-sr.md §§5–6). One SR instance, the active SR display, one Vulkan weaver in
// SR_WEAVER_ROUTING_EXTERNAL mode, and — only when the compositor allows it — one lens handle.
// SR callbacks arrive on runtime threads; they only set atomics and poke an eventfd that the
// helper's single-threaded loop polls.

#include "ActControl.hpp"
#include "Protocol.hpp"

#include <sr/sr.h>
#include <sr/sr_vk.h>

#include <hyprutils/os/FileDescriptor.hpp>

#include <atomic>
#include <cstdint>
#include <optional>
#include <string>

namespace SrWeave {
    class CVulkanContext;

    std::string srResultString(SrResult r);

    class CSrSession : public IActBackend {
      public:
        CSrSession() = default;
        ~CSrSession() override;

        CSrSession(const CSrSession&)            = delete;
        CSrSession& operator=(const CSrSession&) = delete;

        // "" on success
        std::string createInstance(bool verbose);

        // One step of the readiness protocol (sr_display.h): srDisplayIsValid + a non-empty
        // srDisplayGetLocation on the same handle. Fills the display fields of `status`.
        // `acceptNoLocation`: a valid display with no desktop location counts as ready too.
        bool pollDisplay(Proto::SStatus& status, bool acceptNoLocation);

        // The external-routing Vulkan weaver, then srInitialize. Adds CAP_* bits to `caps`.
        std::string createWeaver(CVulkanContext& vk, uint32_t& caps);

        // lens control, created only on request; "" on success
        std::string createLens();
        bool        hasLens() const;
        std::string setLens(bool on);
        bool        lensRequestedOn() const;
        // srLensIsEnabledByPreference: does ANY connected client want 3D? nullopt = no answer
        std::optional<bool> lensWantedByService() const;

        // fixed eyes instead of the tracker (deterministic self-tests); nullopt = tracked viewer
        std::string setSimulatedViewer(const std::optional<std::pair<Proto::SVec3, Proto::SVec3>>& eyes);

        // the prediction target for the next weave, from a CLOCK_MONOTONIC instant (0 = leave as is)
        void     setTarget(uint64_t targetPresentNs);

        // the weaver's anti-crosstalk settings, for CActControl; "" on success
        std::string getMode(uint32_t& mode) override;
        std::string setMode(uint32_t mode) override;
        std::string getFactor(eActFactor which, float& factor) override;
        std::string setFactor(eActFactor which, float factor) override;

        uint16_t    trackingState() const;
        uint32_t    horizonUs() const;

        // readable when an SR event arrived; drain() returns true if lens or display state changed
        int        eventFd() const;
        bool       drain();
        uint16_t   lensState() const;
        bool       displayLost() const;

        SrInstance m_instance = nullptr;
        SrDisplay  m_display  = nullptr;
        SrWeaver   m_weaver   = nullptr;

      private:
        static void SR_CALL            onLog(SrLogLevel level, const char* message, void* user);
        static void SR_CALL            onEvent(const SrSystemEvent* event, void* user);

        SrLens                         m_lens          = nullptr;
        SrSystemMonitor                m_monitor       = nullptr;
        bool                           m_verbose       = false;
        bool                           m_targetTime    = false;
        bool                           m_lensRequested = false;
        bool                           m_simulated     = false;
        int64_t                        m_srMinusMonoUs = 0;
        uint64_t                       m_offsetAtNs    = 0;
        Hyprutils::OS::CFileDescriptor m_eventFd;
        std::atomic<uint16_t>          m_lensState   = Proto::LENS_UNKNOWN;
        std::atomic<bool>              m_displayLost = false;
        std::atomic<bool>              m_changed     = false;
    };
}

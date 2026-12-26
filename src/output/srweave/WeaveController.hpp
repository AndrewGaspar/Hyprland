#pragma once

// The compositor side of a `stereo:sr` monitor (docs/openxr/13-stereo-sr.md §§3–7): spawns and
// supervises the hypxr-srweave helper, owns the weave-input and woven-output dmabuf rings, speaks
// the protocol from the event loop (never blocking), and answers the renderer's three per-frame
// questions — weave this frame? into which buffers? what do I present? — with CWeaveState's
// decisions. Owned by the CMonitor (UP), main thread only.

#include "Protocol.hpp"
#include "WeaveState.hpp"

#include "../../helpers/memory/Memory.hpp"
#include "../../desktop/DesktopTypes.hpp"
#include "../../helpers/signal/Signal.hpp"

#include <array>
#include <optional>
#include <string>
#include <vector>

#include <sys/types.h>

struct wl_event_source;
class CEventLoopTimer;

namespace Aquamarine {
    class IBuffer;
    class CSwapchain;
}

namespace Render {
    class ITexture;
}

namespace SrWeave {
    class CWeaveController {
      public:
        explicit CWeaveController(PHLMONITOR monitor);
        ~CWeaveController();

        CWeaveController(const CWeaveController&)            = delete;
        CWeaveController& operator=(const CWeaveController&) = delete;

        // --- the frame (renderMonitor → CHyprOpenGLImpl::end) ---

        // `want3D`: stereo content is visible on this output and it may show it (DPMS on, session
        // unlocked). Returns whether this frame packs both panes and weaves.
        bool beginFrame(bool want3D);

        struct SFrameSlots {
            SP<Aquamarine::IBuffer> input;
            uint32_t                inputFormat = 0;
            size_t                  inputIdx    = 0;
            size_t                  outputIdx   = 0;
            int                     paneW = 0, paneH = 0;
        };
        // the weave-input buffer to pack this frame's panes into, and the output the helper will
        // weave it into; nullopt when this frame does not weave or every slot is busy
        std::optional<SFrameSlots> acquireSlots();
        // the newest woven output whose release fence has signalled, or null: present 2D
        SP<Render::ITexture> presentableTexture();
        // hand the packed input to the helper; `acquire` signals when the GL work that wrote it
        // (and every earlier read of an output slot) is done
        void submit(const SFrameSlots& slots, Hyprutils::OS::CFileDescriptor&& acquire);
        // after the frame went out: drives the lens (ON only behind a woven frame, OFF only behind 2D)
        void framePresented(bool woven);
        // weaving, or a debounce running: keep full-damage frames coming every vblank
        bool wantsContinuousFrames() const;

        // --- the self-gates (docs/openxr/13-stereo-sr.md §5.4) ---
        // what the monitor gives up right now (software cursor, no direct scanout or tearing, no
        // VRR). Changes only through updateGates(), so every reader sees the same set between two
        // evaluations.
        const SGateSet& gates() const;
        // re-evaluate the gates and apply an edge to the monitor: the cursor lock and the solitary
        // candidate at once (safe before a frame is begun; renderMonitor calls beginFrame there),
        // VRR from the event loop (ensureVRR commits). Arms a timer for a hold that runs out.
        void updateGates();

        // --- introspection (hyprctl monitors) ---
        std::string describe(bool json) const;
        pid_t       helperPid() const;

        // event-loop callbacks
        void onSocketReadable();
        void onStderrReadable();
        void onHelperExited();

      private:
        enum eSlotState : uint8_t {
            SLOT_EMPTY = 0,
            SLOT_IMPORTING,
            SLOT_FREE,
            SLOT_BUSY,  // in a WEAVE the helper has not answered
            SLOT_DONE,  // answered; its release fence may still be pending
            SLOT_READY, // outputs only: the presentable one
        };

        struct SSlot {
            SP<Aquamarine::IBuffer>        buffer;
            uint32_t                       id      = 0;
            eSlotState                     state   = SLOT_EMPTY;
            uint64_t                       frameId = 0;
            Hyprutils::OS::CFileDescriptor fence;
            SP<Render::ITexture>           texture;
        };

        // process
        void spawn();
        void lost(const std::string& reason);
        void teardownProcess();
        void armSpawnTimer();
        void handle(Proto::SDecoded& msg);
        void onStatus(const Proto::SStatus& st);
        void onImportResult(const Proto::SImportResult& res);
        void onWeaveDone(Proto::SWeaveDone& done);
        template <typename T>
        bool send(const T& msg);

        // rings
        bool        buildRings();
        void        releaseRings(bool tellHelper);
        bool        canWeave() const;
        void        reapSlots();

        int64_t     nowMs() const;
        std::string tag() const;

        // gates and notices
        void                           queueGateUpdate();
        void                           notifyIfDue(const std::string& reason);

        PHLMONITORREF                  m_monitor;
        CWeaveState                    m_state;

        pid_t                          m_pid = -1;
        Hyprutils::OS::CFileDescriptor m_pidfd;
        Hyprutils::OS::CFileDescriptor m_socket;
        Hyprutils::OS::CFileDescriptor m_stderr;
        wl_event_source*               m_socketSource = nullptr;
        wl_event_source*               m_stderrSource = nullptr;
        wl_event_source*               m_pidfdSource  = nullptr;
        std::string                    m_stderrPartial;
        SP<CEventLoopTimer>            m_spawnTimer;
        SP<CEventLoopTimer>            m_gateTimer;
        int64_t                        m_gateTimerAt = -1; // the deadline m_gateTimer is armed for
        SGateSet                       m_gates;
        CHyprSignalListener            m_dpmsListener;
        uint32_t                       m_seq           = 0;
        bool                           m_reportedSpawn = false;
        std::string                    m_lastLoss;

        Proto::SStatus                 m_status;

        SP<Aquamarine::CSwapchain>     m_inputChain;
        SP<Aquamarine::CSwapchain>     m_outputChain;
        std::array<SSlot, 3>           m_inputs;
        std::array<SSlot, 3>           m_outputs;
        uint32_t                       m_nextBufferId = 1;
        SPaneSize                      m_pane;
        bool                           m_ringsReady   = false;
        bool                           m_ringsFailed  = false;
        bool                           m_forceLinear  = false;
        uint64_t                       m_frameCounter = 0;
        bool                           m_frameWeaves  = false;
        bool                           m_modeWarned   = false;
    };
}

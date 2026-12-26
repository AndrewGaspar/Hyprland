#pragma once

// The compositor side of a `stereo:sr` monitor (docs/openxr/13-stereo-sr.md §§3–7): spawns and
// supervises the hypxr-srweave helper, owns the weave-input and woven-output dmabuf rings, speaks
// the protocol from the event loop (never blocking), and answers the renderer's three per-frame
// questions — weave this frame? into which buffers? what do I present? — with CWeaveState's
// decisions. Owned by the CMonitor (UP), main thread only.

#include "Protocol.hpp"
#include "WeaveState.hpp"

#include "../../helpers/math/Math.hpp"
#include "../../helpers/memory/Memory.hpp"
#include "../../desktop/DesktopTypes.hpp"
#include "../../helpers/signal/Signal.hpp"

#include <array>
#include <deque>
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

        // Before tearing and direct scanout. `want3D`: stereo content is visible on this output and
        // it may show it (DPMS on, session unlocked). Returns whether this frame weaves (the lens
        // hysteresis), and applies the self-gates that follow (updateGates).
        bool beginFrame(bool want3D);
        // After beginFrame, once the frame is begun and before its damage is shaped. `sceneChanged`:
        // the output has damage this frame. Returns what the frame does: 2D, composite both panes
        // and weave them, or (nothing changed) re-weave the last packed input for the eyes' new
        // position without compositing anything.
        eWeaveFrame frameKind(bool sceneChanged);
        // the first 2D frame after weaving (or after a loss while weaving): repaint in full
        bool stoppedWeaving() const;

        struct SFrameSlots {
            SP<Aquamarine::IBuffer> input;
            uint32_t                inputFormat = 0;
            size_t                  inputIdx    = 0;
            size_t                  outputIdx   = 0;
            int                     paneW = 0, paneH = 0;
            bool                    reweave = false; // the input already holds the scene: pack nothing
        };
        // the weave-input buffer to pack this frame's panes into (on a re-weave, the last packed
        // one), and the output the helper will weave it into; nullopt when this frame does not
        // weave or every slot is busy
        std::optional<SFrameSlots> acquireSlots();
        // hand the input to the helper; `acquire` signals when the GL work that wrote it (and every
        // earlier read of an output slot) is done
        void submit(const SFrameSlots& slots, Hyprutils::OS::CFileDescriptor&& acquire);

        struct SPresent {
            SP<Render::ITexture>           texture;         // null: nothing woven to show, present 2D
            Hyprutils::OS::CFileDescriptor waitFence;       // the GL draw of `texture` must wait on this (may be invalid)
            bool                           current = false; // it is this frame's weave
        };
        // waits (at most stereo_sr:present_wait_us) for this frame's WEAVE_DONE, then picks the
        // newest woven output: this frame's when it is in, else the previous one (one refresh
        // behind, still a valid stereo image). `gpuWait`: the renderer can make its draw wait on
        // a sync_file on the GPU; without it nothing is waited for and only finished weaves are
        // shown (one refresh behind)
        SPresent takePresent(bool gpuWait);
        // after the frame went out: drives the lens (ON only behind a woven frame, OFF only behind 2D)
        void framePresented(const SPresent& presented);
        // weaving, or a debounce running: keep frames coming
        bool wantsContinuousFrames() const;
        // renderMonitor's tail, after every frame on this output: keeps the frames coming while
        // wantsContinuousFrames(). At a fixed refresh that is every vblank. Under VRR in 3D
        // (docs/openxr/13-stereo-sr.md §5.6) content frames come from damage as on any monitor,
        // and one timer re-weaves when no frame came for 1 / stereo_sr:vrr_min_hz.
        void scheduleNextFrame();
        // this output's weave is paced for VRR: VRR in 3D is allowed and adaptive sync is on
        bool vrrPacing() const;
        // the frame being rendered re-weaves (frameKind's answer)
        bool frameReweaves() const;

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
        void onActState(const Proto::SActState& st);
        // before a WEAVE: tell the helper the stereo_sr:act_* overrides if they changed
        void syncAct();
        template <typename T>
        bool send(const T& msg);

        // rings
        bool                           buildRings();
        SPaneSize                      wantedPane() const;                                                    // what stereo_sr:view_scale and the panel imply now
        SP<Aquamarine::CSwapchain>     makeChain(size_t length, const Vector2D& size, uint32_t format) const; // null on failure
        bool                           importSlot(SSlot& slot, const SP<Aquamarine::CSwapchain>& chain, uint16_t role);
        // a live view_scale change (§5.9): new inputs next to the ones in use, adopted once imported.
        // Never between acquireSlots and submit
        void                           stepPaneSwitch();
        void                           retireSlots(std::array<SSlot, 3>& slots);
        void                           reapRetired();
        void                           releaseRings(bool tellHelper);
        bool                           canWeave() const;
        void                           reapSlots();
        bool                           haveReweaveSource() const;
        void                           waitForWeave(uint64_t frameId, int64_t budgetUs);
        int64_t                        scanoutNs(bool sameFrame) const;       // when this frame's weave starts scanning out
        uint64_t                       targetPresentNs(bool sameFrame) const; // ...plus stereo_sr:predict_offset_us: the weave's prediction target
        bool                           computeVrrPacing() const;
        double                         vrrMinHz() const;
        void                           onPacingTimer();

        int64_t                        nowMs() const;
        std::string                    tag() const;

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
        CHyprSignalListener            m_presentedListener;
        CHyprSignalListener            m_configListener;
        int64_t                        m_lastPresentNs = 0;    // CLOCK_MONOTONIC, the output's last vblank
        // VRR in 3D (§5.6): decided per frame in beginFrame; the re-weave timer; when the last
        // frame went out (steady µs); the send time of a same-frame weave whose presentation is
        // still to come, and the measured commit-to-scanout estimate it feeds
        bool                           m_vrrPacing = false;
        SP<CEventLoopTimer>            m_pacingTimer;
        int64_t                        m_lastFrameUs = 0;
        int64_t                        m_vrrSubmitNs = 0;
        std::optional<int64_t>         m_vrrLatencyNs;
        bool                           m_gpuWait       = true; // the renderer's last takePresent capability
        uint32_t                       m_seq           = 0;
        bool                           m_reportedSpawn = false;
        std::string                    m_lastLoss;
        int                            m_helperLosses = 0; // in this controller's lifetime, never reset (Realtime::helperMode)

        Proto::SStatus                 m_status;

        // anti-crosstalk (§5.8), per helper process: what it was last told (nothing yet = no
        // overrides) and what it last reported
        Proto::SSetAct                  m_actSent;
        std::optional<Proto::SActState> m_actState;

        SP<Aquamarine::CSwapchain>     m_inputChain;
        SP<Aquamarine::CSwapchain>     m_outputChain;
        std::array<SSlot, 3>           m_inputs;
        std::array<SSlot, 3>           m_outputs;
        uint32_t                       m_nextBufferId = 1;
        SPaneSize                      m_pane;
        SPaneSize                       m_builtFor; // the wanted size when the rings were last built from nothing
        CPaneSwitch                     m_paneSwitch;
        std::array<SSlot, 3>            m_nextInputs; // the set m_paneSwitch has in flight, of m_nextPane
        SPaneSize                       m_nextPane;
        SP<Aquamarine::CSwapchain>      m_nextInputChain;
        std::vector<SSlot>              m_retired; // replaced inputs a weave may still read: released once it is done
        bool                           m_ringsReady   = false;
        bool                           m_ringsFailed  = false;
        bool                           m_forceLinear  = false;
        uint64_t                       m_frameCounter = 0;
        eWeaveFrame                    m_frameKind    = WEAVE_FRAME_NONE;
        bool                           m_modeWarned   = false;

        // the input the last FULL frame packed: what a re-weave reads (it holds the current scene)
        std::optional<size_t> m_lastInput;
        // this frame's WEAVE (0 = none sent) and the send times of unanswered ones, oldest first
        uint64_t                                 m_frameWeave        = 0;
        uint64_t                                 m_lastAnswered      = 0;
        int64_t                                  m_presentWaitBudget = 0;
        std::deque<std::pair<uint64_t, int64_t>> m_sentUs;

        struct SCounters {
            uint64_t woven     = 0; // frames that showed a woven image
            uint64_t sameFrame = 0; // ...of them, the weave of the frame itself
            uint64_t reweaves  = 0; // frames that composited nothing: the last input re-woven (or, helper behind, the newest weave shown)
            uint64_t lastRttUs = 0; // WEAVE -> WEAVE_DONE of the latest answer
            uint32_t horizonUs = 0; // how far ahead the weaver predicted the eyes in the latest finished weave (its own report)
        } m_counters;
    };
}

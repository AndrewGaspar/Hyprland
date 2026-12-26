#pragma once

#include "../defines.hpp"
#include <stack>
#include <vector>
#include "../SharedDefs.hpp"
#include "../helpers/MiscFunctions.hpp"
#include "../helpers/WLClasses.hpp"
#include <array>
#include <span>
#include "../helpers/AnimatedVariable.hpp"
#include "../helpers/CMType.hpp"
#include "IMonitorArrangeable.hpp"
#include "IMonitorQueryable.hpp"
#include "MonitorTypes.hpp"

#include <xf86drmMode.h>
#include "MonitorZoomController.hpp"
#include "../render/Texture.hpp"
#include "../render/Framebuffer.hpp"
#include "MonitorResources.hpp"
#include "../helpers/time/Timer.hpp"
#include "../helpers/math/Math.hpp"
#include "../desktop/reserved/ReservedArea.hpp"
#include <optional>
#include "../helpers/cm/ColorManagement.hpp"
#include "../helpers/signal/Signal.hpp"
#include "DamageRing.hpp"
#include <aquamarine/output/Output.hpp>
#include <aquamarine/allocator/Swapchain.hpp>
#include <hyprutils/os/FileDescriptor.hpp>
#include <sys/types.h>

#include "../helpers/TransferFunction.hpp"
#include "../config/shared/monitor/MonitorRule.hpp"

class CSyncTimeline;
class CEventLoopTimer;

namespace SrWeave {
    class CWeaveController;
}

namespace Monitor {
    class CMonitorResources;
    class CMonitorFrameScheduler;
    class COutputCommitCoordinator;
    class CMonitor;

    class CMonitorState {
      public:
        CMonitorState(CMonitor* owner);
        ~CMonitorState() = default;

        bool commit();
        bool test();
        bool updateSwapchain();
        void applyModeWithSwapchain(const SP<Aquamarine::SOutputMode>& mode);
        void applyCustomModeWithSwapchain(const SP<Aquamarine::SOutputMode>& mode);

      private:
        void      ensureBufferPresent();

        CMonitor* m_owner = nullptr;
    };

    class CMonitor : public IMonitorQueryable, public IMonitorArrangeable {
      public:
        CMonitor(SP<Aquamarine::IOutput> output);
        virtual ~CMonitor() override;

        Vector2D                    m_position         = Vector2D(-1, -1); // means unset
        Vector2D                    m_xwaylandPosition = Vector2D(-1, -1); // means unset
        Config::eAutoDirs           m_autoDir          = Config::DIR_AUTO_NONE;
        Vector2D                    m_size             = Vector2D(0, 0);
        Vector2D                    m_pixelSize        = Vector2D(0, 0);
        Vector2D                    m_transformedSize  = Vector2D(0, 0);

        MONITORID                   m_id                     = MONITOR_INVALID;
        PHLWORKSPACE                m_activeWorkspace        = nullptr;
        PHLWORKSPACE                m_activeSpecialWorkspace = nullptr;
        float                       m_setScale               = 1; // scale set by cfg
        float                       m_scale                  = 1; // real scale

        std::string                 m_name             = "";
        std::string                 m_description      = "";
        std::string                 m_shortDescription = "";

        drmModeModeInfo             m_customDrmMode = {};

        Desktop::CReservedArea      m_reservedArea;

        CMonitorState               m_state;
        CDamageRing                 m_damage;

        SP<Aquamarine::IOutput>     m_output;
        float                       m_refreshRate     = 60; // Hz
        int                         m_forceFullFrames = 0;
        bool                        m_scheduledRecalc = false;
        wl_output_transform         m_transform       = WL_OUTPUT_TRANSFORM_NORMAL;
        float                       m_xwaylandScale   = 1.f;

        std::optional<Vector2D>     m_forceSize;
        SP<Aquamarine::SOutputMode> m_currentMode;
        SP<Aquamarine::CSwapchain>  m_cursorSwapchain;
        uint32_t                    m_drmFormat     = DRM_FORMAT_INVALID;
        uint32_t                    m_prevDrmFormat = DRM_FORMAT_INVALID;

        // Stereo output packing (research/24 §3): the mode is packed from N identical per-eye panes
        // and everything above the final blit — logical size, transformedSize, damage ring, render
        // resources, matrices, capture — works at PANE size. m_pixelSize stays the true mode. When
        // STEREO_OFF, paneSize() == m_pixelSize and every pane-aware call site is bit-identical to
        // stock. Set from the active monitor rule in applyMonitorRule/Soft (before the size derivation).
        Config::eMonitorStereoMode  m_stereoMode = Config::STEREO_OFF;

        // …and whether that pack is VIRTUAL (research/24 WP X3): the mode was DERIVED from the rule's
        // per-pane resolution rather than named by a panel. Mirrors Config::CMonitorRule::
        // m_stereoVirtualMode and is set beside m_stereoMode on both apply paths.
        //
        // Three behaviours key off it, and all three exist because a virtual pack has no physical
        // per-eye pixel grid to respect: the scale is NOT pinned to 1.0 (an XR monitor keeps
        // openxr:default_monitor_scale — pinning it would resize every XR desktop the moment depth
        // engaged), a scale != 1 is not warned about, and the mode-list watch stays disarmed (there
        // is no EDID that can fall out from under us).
        bool m_stereoVirtualMode = false;

        // stereo CONTENT (research/24 §5.3, WP S1): the last frame actually cropped a stereo-declared
        // window into a pane — the declaration survived the fullscreen gate, the window was on this
        // output, and it was not occluded away. Written by the pack in CHyprOpenGLImpl::end() from
        // what the crop raised, read by `hyprctl monitors` as `stereoContent`, and always false on a
        // monitor that is not stereo.
        //
        // Distinct from m_stereoComposites below, which counts what the frame COST: the pane loop is
        // entered from a predicate over the scene, so a declared-but-invisible window is 2 composites
        // with this false.
        bool                        m_stereoContentPanes = false;

        // stereo:sr (docs/openxr/13-stereo-sr.md): the weave helper, its rings and the lens policy.
        // Exists exactly while m_stereoMode == STEREO_SR on an enabled output.
        UP<SrWeave::CWeaveController> m_srWeave;

        // stereo (§3.4 item 15): the last mode search did not land on a mode the rule asked for —
        // the emergency any-available-mode fallback, or a total failure that kept the old mode.
        // The pack cannot be trusted on such a mode, so sanitizeStereoMode() drops it.
        bool                        m_modeSearchFellBack = false;

        // Force this output's render swapchain to allocate LINEAR (multi-GPU-shareable) buffers.
        // Set by the OpenXR integration on a headless XR output when the XR runtime's GPU differs
        // from the buffer allocator's GPU (cross-GPU import needs linear). Honored in
        // CMonitorState::updateSwapchain via SSwapchainOptions::multigpu. Default false = native tiling.
        bool                        m_forceLinearSwapchain = false;

        CMonitorZoomController      m_zoomController;

        bool                        m_dpmsStatus       = true;
        bool                        m_vrrActive        = false; // this can be TRUE even if VRR is not active in the case that this display does not support it.
        bool                        m_enabled10bit     = false; // as above, this can be TRUE even if 10 bit failed.
        NCMType::eCMType            m_cmType           = NCMType::CM_SRGB;
        NTransferFunction::eTF      m_sdrEotf          = NTransferFunction::TF_DEFAULT;
        float                       m_sdrSaturation    = 1.0f;
        float                       m_sdrBrightness    = 1.0f;
        float                       m_sdrMinLuminance  = 0.2f;
        int                         m_sdrMaxLuminance  = 80;
        bool                        m_createdByUser    = false;
        bool                        m_isUnsafeFallback = false;
        // OpenXR (report-20 issue A): true for a headless output whose plugged/enabled state is owned
        // by COpenXRManager (an XR virtual monitor that unplugs when the headset is doffed). The
        // monitor-rule manager must NOT re-enable such an output while it is intentionally held
        // disabled — its config rule says "enabled" (no `monitor=NAME,disable` line), so the ordinary
        // ensureMonitorStatus refresh would otherwise onConnect() it right back (the phantom-plug leak).
        bool                        m_xrManagedPlug    = false;

        SP<CEventLoopTimer>         m_dpmsRetryTimer;

        bool                        m_pendingFrame    = false; // if we schedule a frame during rendering, reschedule it after
        bool                        m_renderingActive = false;

        bool                        m_ratsScheduled = false;
        CTimer                      m_lastPresentationTimer;

        bool                        m_isBeingLeased = false;

        Config::CMonitorRule        m_activeMonitorRule;

        SP<Render::ITexture>        m_splash;
        SP<Render::ITexture>        m_background;

        // explicit sync
        Hyprutils::OS::CFileDescriptor m_inFence; // TODO: remove when aq uses CFileDescriptor

        PHLMONITORREF                  m_self;

        UP<CMonitorFrameScheduler>     m_frameScheduler;
        UP<COutputCommitCoordinator>   m_commitCoordinator;

        // mirroring
        PHLMONITORREF              m_mirrorOf;
        std::vector<PHLMONITORREF> m_mirrors;

        // ctm
        Mat3x3 m_ctm        = Mat3x3::identity();
        bool   m_ctmUpdated = false;

        // for tearing
        PHLWINDOWREF m_solitaryClient;

        // for direct scanout
        PHLWINDOWREF m_lastScanout;
        bool m_directScanoutIsActive    = false; // for cleanup logic. m_lastScanout.expired() can become true before the DS cleanup if client crashes/exits while DS is active.
        bool m_scanoutNeedsCursorUpdate = false;

        // for special fade/blur
        PHLANIMVAR<float> m_specialFade;
        PHLANIMVAR<float> m_specialDim;
        PHLANIMVAR<float> m_specialBlur;

        // for dpms off anim
        PHLANIMVAR<float> m_dpmsBlackOpacity;
        bool              m_pendingDpmsAnimation        = false;
        int               m_pendingDpmsAnimationCounter = 0;

        PHLANIMVAR<float> m_cursorZoom;

        // for fading in the wallpaper because it doesn't happen instantly (it's loaded async)
        PHLANIMVAR<float> m_backgroundOpacity;

        // for initial zoom anim
        PHLANIMVAR<float> m_zoomAnimProgress;
        CTimer            m_newMonitorAnimTimer;
        int               m_zoomAnimFrameCounter = 0;

        struct {
            bool canTear         = false;
            bool nextRenderTorn  = false;
            bool activelyTearing = false;

            bool busy                    = false;
            bool frameScheduledWhileBusy = false;
        } m_tearingState;

        struct {
            CSignalT<>                commit;
            CSignalT<>                destroy;
            CSignalT<>                connect;
            CSignalT<>                disconnect;
            CSignalT<>                dpmsChanged;
            CSignalT<>                modeChanged;
            CSignalT<Time::steady_tp> presented;
        } m_events;

        std::array<std::vector<PHLLSREF>, 4> m_layerSurfaceLayers;

        // keep in sync with socket1 output
        enum eDSBlockReason : uint16_t {
            DS_OK = 0,

            DS_BLOCK_UNKNOWN   = (1 << 0),
            DS_BLOCK_USER      = (1 << 1),
            DS_BLOCK_WINDOWED  = (1 << 2),
            DS_BLOCK_CONTENT   = (1 << 3),
            DS_BLOCK_MIRROR    = (1 << 4),
            DS_BLOCK_RECORD    = (1 << 5),
            DS_BLOCK_SW        = (1 << 6),
            DS_BLOCK_CANDIDATE = (1 << 7),
            DS_BLOCK_SURFACE   = (1 << 8),
            DS_BLOCK_TRANSFORM = (1 << 9),
            DS_BLOCK_DMA       = (1 << 10),
            DS_BLOCK_FAILED    = (1 << 11),
            DS_BLOCK_CM        = (1 << 12),
            DS_BLOCK_STEREO    = (1 << 13), // stereo pack: a client buffer can never be the packed scanout frame

            DS_CHECKS_COUNT = 14,
        };

        // keep in sync with socket1 output
        enum eSolitaryCheck : uint32_t {
            SC_OK = 0,

            SC_UNKNOWN      = (1 << 0),
            SC_NOTIFICATION = (1 << 1),
            SC_LOCK         = (1 << 2),
            SC_WORKSPACE    = (1 << 3),
            SC_WINDOWED     = (1 << 4),
            SC_DND          = (1 << 5),
            SC_SPECIAL      = (1 << 6),
            SC_ALPHA        = (1 << 7),
            SC_OFFSET       = (1 << 8),
            SC_CANDIDATE    = (1 << 9),
            SC_OPAQUE       = (1 << 10),
            SC_TRANSFORM    = (1 << 11),
            SC_OVERLAYS     = (1 << 12),
            SC_FLOAT        = (1 << 13),
            SC_WORKSPACES   = (1 << 14),
            SC_SURFACES     = (1 << 15),
            SC_ERRORBAR     = (1 << 16),
            SC_FADEOUT      = (1 << 17),
            SC_STEREO       = (1 << 18), // stereo pack: never take the single-surface shortcut on a packed output

            SC_CHECKS_COUNT = 19,
        };

        // keep in sync with socket1 output
        enum eTearingCheck : uint8_t {
            TC_OK = 0,

            TC_UNKNOWN   = (1 << 0),
            TC_NOT_TORN  = (1 << 1),
            TC_USER      = (1 << 2),
            TC_ZOOM      = (1 << 3),
            TC_SUPPORT   = (1 << 4),
            TC_CANDIDATE = (1 << 5),
            TC_WINDOW    = (1 << 6),
            TC_HW_CURSOR = (1 << 7),

            TC_CHECKS_COUNT = 8,
        };

        // methods
        void         onConnect(bool noRule);
        void         onDisconnect(bool destroy = false);
        void         applyCMType(NCMType::eCMType cmType, NTransferFunction::eTF cmSdrEotf);
        void         addDamage(const pixman_region32_t* rg);
        void         addDamage(const CRegion& rg);
        void         addDamage(const CBox& box);
        void         scheduleFrame(Aquamarine::IOutput::scheduleFrameReason reason = Aquamarine::IOutput::AQ_SCHEDULE_CLIENT_UNKNOWN);
        bool         shouldSkipScheduleFrameOnMouseEvent();
        void         setMirror(const std::string&);
        bool         isMirror();
        float        getDefaultScale();
        void         changeWorkspace(const PHLWORKSPACE& pWorkspace, bool internal = false, bool noMouseMove = false, bool noFocus = false);
        void         setSpecialWorkspace(const PHLWORKSPACE& pWorkspace, bool noFocus = false);
        PHLWORKSPACE getCurrentWorkspace();
        void         scheduleDone();
        uint32_t     isSolitaryBlocked(bool full = false);
        void         recheckSolitary();
        uint8_t      isTearingBlocked(bool full = false);
        void         updateSurfaceScaleTransformDetails();
        bool         updateTearing();
        uint16_t     isDSBlocked(bool full = false);
        bool         attemptDirectScanout();
        void         handleDSleave();
        bool         canAttemptDirectScanoutFast() const;
        bool         isMultiGPU();
        void         setCTM(const Mat3x3& ctm);
        void         onCursorMovedOnMonitor();
        void         setDPMS(bool on);
        bool         shouldUseSoftwareCursors();

        // stereo output (research/24 §3) — all return the trivial identity when m_stereoMode is off
        bool         isStereo() const;
        Vector2D     stereoPackDivisor() const; // {2,1} for sbs, {1,1} for off; F5 layouts are new divisors
        Vector2D     paneSize() const;          // m_pixelSize / divisor, scanout orientation; == m_pixelSize when off
        int          stereoPaneCount() const;
        CBox         stereoPaneDestBox(int idx) const; // pane idx's destination box inside the mode-sized scanout buffer
        // the MODE a rule asks this output for — the rule's resolution, doubled when the pack is
        // virtual (research/24 WP X3). The one expression that knows a virtual pack's resolution is
        // per-PANE, and the input to every mode comparison the pack makes.
        Vector2D     stereoRequestedMode(const Config::CMonitorRule& rule) const;

        // the stereo self-gates (research/24 §3.4 items 7–8, §3.7; docs/openxr/13-stereo-sr.md §5.4).
        // A packed stereo:sbs output holds them for the life of the rule; a stereo:sr output only
        // while its weave controller says so (weaving, about to, or just done) — in 2D it is a plain
        // monitor. VRR is the stereo:sr gate only: stereo:sbs never touched it.
        bool stereoHoldsSoftwareCursor() const;
        bool stereoBlocksScanout() const; // direct scanout and the solitary fast path (and with it tearing)
        bool stereoBlocksVRR() const;
        // the VRR mode the user asked for on this monitor: the rule's `vrr`, else misc:vrr (0 off,
        // 1 on, 2 fullscreen, 3 fullscreen games and video), before any self-gate
        int64_t configuredVRR() const;
        // take or drop the per-monitor software-cursor lock to match stereoHoldsSoftwareCursor();
        // the rule-apply paths and the stereo:sr weave controller's gate edges call it
        void updateStereoCursorLock();

        // the stereo per-eye producer (research/24 §5.3 WP S1 + §6 WP D2)
        //
        // m_stereoComposites is how many composites the last frame cost — 1 is §6.4.1's fast path
        // (nothing on this output is raised AND nothing on it is declared stereo, so both panes are
        // the same image), 2 is the pane loop running, for either reason or for both. Surfaced in
        // `hyprctl monitors`; otherwise invisible from outside the process.
        bool depthIsAnimating() const; // any view on this output easing between depth tiers
        // ...and its counterpart for the depth change that never eases at all (animations off, a
        // `noanim` rule): the setter books a full repaint, because an AVARDAMAGE_NONE var that
        // warps produces neither an animation to watch nor any damage of its own.
        void bookDepthRepaint();
        int  m_stereoComposites = 1;

        // IMonitorQueryable / IMonitorArrangeable
        virtual MONITORID                   id() const override;
        virtual std::string_view            name() const override;
        virtual std::string_view            description() const override;
        virtual std::string_view            shortDescription() const override;
        virtual bool                        matchesStaticSelector(std::string_view selector) const override;
        virtual Vector2D                    position() const override;
        virtual Vector2D                    size() const override;
        virtual Vector2D                    pixelSize() const override;
        virtual Vector2D                    transformedSize() const override;
        virtual float                       scale() const override;
        virtual Hyprutils::Math::eTransform transform() const override;
        virtual CBox                        logicalBox() const override;
        virtual CBox                        logicalBoxMinusReserved() const override;
        virtual Vector2D                    middle() const override;
        virtual void                        moveTo(const Vector2D& pos) override;
        virtual bool                        enabled() const override;
        virtual bool                        hasOutput() const override;
        virtual SP<Aquamarine::IOutput>     output() const override;
        virtual std::optional<Vector2D>     explicitPosition() const override;
        virtual Config::eAutoDirs           autoDirection() const override;
        virtual Vector2D                    xwaylandPosition() const override;
        virtual float                       xwaylandScale() const override;
        virtual void                        setXWaylandPosition(const Vector2D& pos) override;
        virtual void                        setXWaylandScale(float scale) override;

        //
        bool applyMonitorRule(Config::CMonitorRule&& pMonitorRule);
        bool applyMonitorRuleSoft(Config::CMonitorRule&& pMonitorRule);

        //
        const Mat3x3&                                               getTransformMatrix();
        const Mat3x3&                                               getScaleMatrix();

        void                                                        debugLastPresentation(const std::string& message);

        bool                                                        supportsWideColor();
        bool                                                        supportsHDR();
        float                                                       minLuminance(float defaultValue = 0);
        int                                                         maxLuminance(int defaultValue = 80);
        int                                                         maxAvgLuminance(int defaultValue = 80);
        float                                                       maxFALL();
        float                                                       maxCLL();

        bool                                                        wantsWideColor();
        bool                                                        wantsHDR();

        bool                                                        inHDR();
        bool                                                        gammaRampsInUse();

        std::optional<NColorManagement::PImageDescription>          getFSImageDescription();
        std::optional<NColorManagement::PImageDescription>          getAutoHDRImageDescription(const SP<CWLSurfaceResource>& surface);

        NColorManagement::SPCPRimaries                              getMasteringPrimaries();
        NColorManagement::SImageDescription::SPCMasteringLuminances getMasteringLuminances();
        NColorManagement::PImageDescription                         getHDRImageDescription(NCMType::eCMType cmType);

        uint32_t                                                    getPreferredReadFormat();

        bool                                                        needsCM();
        /// Can do CM without shader (forDSmode ? check output image description : check workbuffer image description)
        bool                                canNoShaderCM(bool forDSmode = false);
        bool                                doesNoShaderCM();

        bool                                m_enabled             = false;
        bool                                m_renderingInitPassed = false;

        PHLWINDOWREF                        m_previousFSWindow;
        PHLWINDOWREF                        m_autoHDRWindow;
        bool                                m_needsHDRupdate         = false;
        bool                                m_hdrMetadataFromSurface = false;

        std::optional<dev_t>                m_cachedAllocatorDRMDev;
        std::optional<dev_t>                m_cachedCompositorDRMDev;
        int                                 m_cachedAllocatorDRMFD  = -1;
        int                                 m_cachedCompositorDRMFD = -1;
        std::optional<bool>                 m_cachedSameGPU;

        NColorManagement::PImageDescription m_imageDescription = NColorManagement::CImageDescription::from(NColorManagement::SImageDescription{});
        bool                                m_noShaderCTM      = false; // sets drm CTM, restore needed

        bool                                m_blurFBDirty        = true;
        bool                                m_blurFBShouldRender = false;

        // For the list lookup

        bool operator==(const CMonitor& rhs) {
            return m_position == rhs.m_position && m_size == rhs.m_size && m_name == rhs.m_name;
        }

        bool                                needsACopyFB();
        bool                                needsUnmodifiedCopy();
        bool                                useFP16();
        NColorManagement::PImageDescription workBufferImageDescription();
        WP<Monitor::CMonitorResources>      resources();

      private:
        void                updateMatrix();
        Mat3x3              m_projMatrix;
        Mat3x3              m_projOutputMatrix;

        // stereo output (research/24 §3.7/§3.4): sanitizing (the committed mode must divide into
        // panes AND be the mode `requestedMode` asked for) + the per-monitor software-cursor lock
        // (a hardware cursor plane would be visible to one eye only)
        void                sanitizeStereoMode(const Vector2D& requestedMode);
        void                updateSrWeave();
        bool                m_stereoSWCursorLocked = false;

        // stereo output (research/24 §3.4 item 15b): the pack is a rule-apply-time decision, but a
        // display can leave the mode it was packed for without any event this compositor can see
        // (the XREAL 3D→2D personality fall re-enumerates under the same connector). This watch
        // re-asks the connector's mode list once a second and re-applies the rule when the answer
        // changed. Armed ONLY while the monitor is packed or its rule wants it to be, so a
        // stereo:off monitor never allocates the timer and stays bit-identical to stock.
        void                  updateStereoWatch();
        void                  clearStereoWatch();
        SP<CEventLoopTimer>   m_stereoWatchTimer;
        // the advertised mode list the watch last acted on. A re-apply that cannot commit leaves the
        // monitor in the same state the watch fired for, so without this the watch would re-modeset
        // every second forever; scheduleModeRetry() owns retrying a failed modeset, the watch owns
        // reacting to the panel CHANGING. Cleared with the timer.
        std::vector<Vector2D> m_stereoWatchActedOn;

        void                setSpecialWorkspaceVisualState(bool active);
        void                commitDPMSState(bool state);
        void                scheduleModeRetry();
        void                clearModeRetry();
        void                updateVCGTRamps();
        bool                trySetFormat(std::span<const uint32_t> formats);

        bool                m_doneScheduled  = false;
        bool                m_vcgtRampsSet   = false;
        int                 m_modeRetryCount = 0;
        SP<CEventLoopTimer> m_modeRetryTimer;

        // Resources
        UP<Monitor::CMonitorResources> m_resources;
        // cached should contain one of predefined descriptions for FP16: sRGB primaries with either linear TF by default and in HDR mode or monitor's TF in SDR with render:fp16_sdr_tf = 0
        // avoids lookup for an id when ::from is used
        NColorManagement::PImageDescription m_cachedInternalDescription = NColorManagement::CImageDescription::from(NColorManagement::SImageDescription{});

        struct {
            CHyprSignalListener frame;
            CHyprSignalListener destroy;
            CHyprSignalListener state;
            CHyprSignalListener needsFrame;
            CHyprSignalListener presented;
            CHyprSignalListener commit;
            CHyprSignalListener commitResult;
        } m_listeners;

        int   m_supportsWideColor = 0;
        int   m_supportsHDR       = 0;
        float m_minLuminance      = -1.0f;
        int   m_maxLuminance      = -1;
        int   m_maxAvgLuminance   = -1;
    };
}

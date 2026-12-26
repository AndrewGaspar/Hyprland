#pragma once

// The helper's protocol server and per-frame weave (docs/openxr/13-stereo-sr.md §§4–5).
// Single-threaded: one poll() loop over the socket, the SR event fd and a signalfd.

#include "ActControl.hpp"
#include "GpuSelect.hpp"
#include "Protocol.hpp"
#include "RealtimePolicy.hpp"
#include "SrSession.hpp"
#include "VulkanContext.hpp"

#include <hyprutils/memory/UniquePtr.hpp>
#include <hyprutils/os/FileDescriptor.hpp>

#include <array>
#include <chrono>
#include <map>
#include <optional>
#include <string>

namespace SrWeave {
    struct SHelperOptions {
        Hyprutils::OS::CFileDescriptor                       socket;
        Gpu::SRenderNode                                     renderNode;
        bool                                                 allowLens = false;
        bool                                                 verbose   = false;
        Realtime::eMode                                      realtime  = Realtime::MODE_REALTIME; // --realtime (misc:realtime_scheduling)
        std::optional<std::pair<Proto::SVec3, Proto::SVec3>> simulatedViewer;
    };

    class CHelper {
      public:
        explicit CHelper(SHelperOptions&& opts);
        ~CHelper();

        CHelper(const CHelper&)            = delete;
        CHelper& operator=(const CHelper&) = delete;

        // returns the process exit code
        int run();

      private:
        struct SFrame {
            VkCommandBuffer cmd     = VK_NULL_HANDLE;
            VkFence         fence   = VK_NULL_HANDLE;
            VkSemaphore     acquire = VK_NULL_HANDLE; // temporary sync_file imports
            VkSemaphore     release = VK_NULL_HANDLE; // exported as sync_file after submit
            bool            pending = false;
        };

        void startup();
        void tryBecomeReady();
        void fail(uint16_t reason, std::string_view why);
        bool handle(Proto::SDecoded& msg);
        void onHello(const Proto::SHello& msg);
        void onImport(Proto::SImportBuffer& msg);
        void onRelease(const Proto::SReleaseBuffer& msg);
        void onWeave(Proto::SWeave& msg);
        void onSetLens(const Proto::SSetLens& msg);
        void onSetParams(const Proto::SSetParams& msg);
        void onSetAct(const Proto::SSetAct& msg);
        // ACT_STATE, if the client speaks revision 3 and a value differs from the last one sent
        void reportAct();
        void sendStatus();
        void checkLensRelease();
        void sendFormats();
        template <typename T>
        void                                                                send(const T& msg);

        int                                                                 weave(Proto::SWeave& msg, const CDmabufImage& in, const CDmabufImage& out, Proto::SWeaveDone& done);
        std::string                                                         createFrames();

        SHelperOptions                                                      m_opts;
        CVulkanContext                                                      m_vk;
        std::map<uint32_t, Hyprutils::Memory::CUniquePointer<CDmabufImage>> m_buffers;
        CSrSession                                                          m_sr;
        std::array<SFrame, 3>                                               m_frames;
        size_t                                                              m_nextFrame = 0;
        Proto::SStatus                                                      m_status;
        Hyprutils::OS::CFileDescriptor                                      m_signalFd;
        uint32_t                                                            m_seq         = 0;
        bool                                                                m_helloSeen   = false;
        bool                                                                m_formatsSent = false;
        bool                                                                m_quit        = false;
        int                                                                 m_exitCode    = 0;
        int32_t                                                             m_originX     = 0;
        int32_t                                                             m_originY     = 0;
        uint64_t                                                            m_weaves      = 0;
        uint64_t                                                            m_reweaves    = 0;
        uint32_t                                                            m_lastInputId = 0;
        CActControl                                                         m_act;
        std::optional<Proto::SActState>                                     m_actSent;
        bool                                                                m_actChanged = false; // a SET_ACT since the last report
        std::chrono::steady_clock::time_point                               m_actReadAt;
        std::chrono::steady_clock::time_point                               m_waitStart;
        bool                                                                m_waitHinted = false;
        std::optional<std::chrono::steady_clock::time_point>                m_lensCheckAt;
    };
}

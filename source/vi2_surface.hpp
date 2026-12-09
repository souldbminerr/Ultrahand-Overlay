// SPDX-License-Identifier: GPL-2.0-only
// Switch 2 global 1280x720 transparent Pitch-Linear RGBA8888 hardware overlay
// surface via vi2:v (IGrvisorSession sel=7) and vi2:m2 (sel=0x8001).
#pragma once

#include <cstdint>
#include <switch.h>

namespace kaihen::overlay {

class Vi2Surface {
public:
    using LogFn = void (*)(void* user, const char* line);

    static constexpr uint32_t kWidth          = 1280;
    static constexpr uint32_t kHeight         = 720;
    static constexpr uint32_t kPitchBytes     = kWidth * 4;
    static constexpr uint32_t kSingleBufBytes = kPitchBytes * kHeight;      // 0x384000 (4 KiB aligned)
    static constexpr uint32_t kNumBufs        = 2;
    static constexpr uint32_t kTotalBufBytes  = kSingleBufBytes * kNumBufs; // 0x708000

    Result initialize(LogFn log_fn, void* log_user);
    void   shutdown();

    bool isReady() const { return m_ready; }

    // Enables/disables the vi2:m2(0x8001) hardware overlay route on demand.
    // Kept OFF at idle so screen0 stays 100% under am's control; turned ON
    // whenever a toast, registered badge, or ovlloader frame is visible.
    void setRouteEnabled(bool enable, bool prefer_home = false);
    void refreshScreen0(bool prefer_home = false);
    bool hasActiveApp() const {
#if defined(__SWITCH2__)
        return m_last_app_pid != 0;
#else
        return false;
#endif
    }
    u64 activeAppPid() const {
#if defined(__SWITCH2__)
        return m_last_app_pid;
#else
        return 0;
#endif
    }
    bool isRouteEnabled() const {
#if defined(__SWITCH2__)
        return m_vi2m2_enabled;
#else
        return false;
#endif
    }

    uint32_t* beginFrame(uint32_t* out_stride_px);
    Result    presentFrame();

private:
#if defined(__SWITCH2__)
    TipcService m_vi2v_root{};
    TipcService m_grv{};
    TipcService m_uqs{};
    TipcService m_vi2m2_root{};
    TipcService m_vi2m2{};
    Handle      m_notif_event = INVALID_HANDLE;

    bool m_vi2v_open       = false;
    bool m_grv_open        = false;
    bool m_uqs_open        = false;
    bool m_vi2m2_root_open = false;
    bool m_vi2m2_open      = false;
    bool m_vi2m2_enabled   = false;
    bool m_nvmap_ok        = false;
    bool m_display_open    = false;
    bool m_layer_open      = false;
    bool m_layer_attach    = false;
    bool m_layer_select    = false;

    u32  m_uqs_slot      = 0;
    u32  m_nvmap_handle  = 0;
    u8*  m_fb_mem        = nullptr;
    u64  m_display_name  = 0;
    u64  m_endpoint_name = 0;
    u64  m_layer_token   = 0;
    u64  m_last_s0_id    = 0;
    u64  m_last_app_pid  = 0;
    u8   m_cur_buf       = 0;
    u32  m_present_count = 0;
#endif
    LogFn m_log_fn   = nullptr;
    void* m_log_user = nullptr;
    bool  m_ready    = false;
};

} // namespace kaihen::overlay

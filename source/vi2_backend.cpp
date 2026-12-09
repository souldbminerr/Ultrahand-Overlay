// SPDX-License-Identifier: GPL-2.0-only
// Standalone Switch 2 host for the ULTRAHAND_LIBINJECT_BACKEND build: ovlmenu.ovl
// is loaded by nx-ovlloader and hosts its own VI2 surface.
//
// Ported from okaihen:
//   overlay/source/main.cpp           HID, combos, input blocking, VI2 routing
//   overlay/source/ovl_host.cpp       uhBackend* functions
//   overlay/ovlloader/source/ovl_fb.cpp  RGBA4444 deswizzle and input/visibility state
//
// Differences from okaihen, which runs Ultrahand inside its overlay plugin:
//   - the host loop is a thread, torn down completely before the NRO returns,
//     because nx-ovlloader reuses this heap for the next overlay;
//   - layer positions are scaled from Tesla's 1920x1080 space to 1280x720;
//   - Ultrahand's configured combo opens the menu, as well as okaihen's two;
//   - Ultrahand gets no buttons while hidden, or until the combo is released.
#ifdef ULTRAHAND_LIBINJECT_BACKEND

#include <switch.h>

#include <atomic>
#include <cstdarg>
#include <cstddef>
#include <cstdio>
#include <cstring>

#include "ultrahand_ounce_backend.h"
#include "vi2_surface.hpp"

extern "C" void __libnx_init_time(void);

// The configured open combo (tesla.hpp; ZL+ZR+D-Down by default).
namespace tsl::cfg {
extern u64 launchCombo;
}

namespace {

using kaihen::overlay::Vi2Surface;

constexpr u32 kFbMaxW = 448;
constexpr u32 kFbMaxH = 720;

//-----------------------------------------------------------------------------
// Log (/kaihen/vi2.log, truncated on each load)
//-----------------------------------------------------------------------------

constexpr char kLogDir[]  = "/kaihen";
constexpr char kLogPath[] = "/kaihen/vi2.log";

Mutex        g_logLock{};
FsFileSystem g_logSd{};
bool         g_logOk = false;
s64          g_logSize = 0;
// FS IPC always reads FS_MAX_PATH bytes from a path pointer.
char         g_fsPath[FS_MAX_PATH];

const char* fsPath(const char* path) {
    std::memset(g_fsPath, 0, sizeof(g_fsPath));
    std::strncpy(g_fsPath, path, sizeof(g_fsPath) - 1);
    return g_fsPath;
}

void logOpen() {
    if (R_FAILED(fsOpenSdCardFileSystem(&g_logSd)))
        return;
    (void)fsFsCreateDirectory(&g_logSd, fsPath(kLogDir));
    (void)fsFsDeleteFile(&g_logSd, fsPath(kLogPath));
    (void)fsFsCreateFile(&g_logSd, fsPath(kLogPath), 0, 0);
    g_logSize = 0;
    g_logOk = true;
}

void logClose() {
    mutexLock(&g_logLock);
    if (g_logOk) {
        fsFsClose(&g_logSd);
        g_logOk = false;
    }
    mutexUnlock(&g_logLock);
}

void logLine(const char* line) {
    if (!line)
        return;
    mutexLock(&g_logLock);
    if (g_logOk) {
        FsFile f{};
        if (R_SUCCEEDED(fsFsOpenFile(&g_logSd, fsPath(kLogPath),
                                     FsOpenMode_Write | FsOpenMode_Append, &f))) {
            const size_t len = std::strlen(line);
            if (R_SUCCEEDED(fsFileWrite(&f, g_logSize, line, len, FsWriteOption_Flush)))
                g_logSize += static_cast<s64>(len);
            fsFileClose(&f);
        }
    }
    mutexUnlock(&g_logLock);
}

void surfaceLog(void*, const char* line) {
    logLine(line);
}

[[gnu::format(printf, 1, 2)]] void logf(const char* fmt, ...) {
    char line[160];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    logLine(line);
}

//-----------------------------------------------------------------------------
// State shared between Ultrahand's threads and the host thread
//-----------------------------------------------------------------------------

Mutex g_stateLock{};
u16   g_pixels[kFbMaxW * kFbMaxH];   // linear RGBA4444 copy of the last frame
u32   g_frameW = 0, g_frameH = 0;
s32   g_layerX = 0, g_layerY = 0;    // 1280x720 coordinates
bool  g_visible = false;
bool  g_togglePending = false;
bool  g_waitRelease = false;         // set on a combo press, until all buttons are up
UltrahandBackendInput g_input{};

bool isVisible() {
    mutexLock(&g_stateLock);
    const bool v = g_visible;
    mutexUnlock(&g_stateLock);
    return v;
}

void publishInput(u64 buttons, s32 lx, s32 ly, s32 rx, s32 ry, bool togglePressed) {
    mutexLock(&g_stateLock);
    g_input.buttons     = buttons;
    g_input.lstick_x    = lx;
    g_input.lstick_y    = ly;
    g_input.rstick_x    = rx;
    g_input.rstick_y    = ry;
    g_input.swapchain_w = Vi2Surface::kWidth;
    g_input.swapchain_h = Vi2Surface::kHeight;
    if (togglePressed) {
        g_visible       = !g_visible;
        g_togglePending = true;
        g_waitRelease   = true;
    } else if (buttons == 0) {
        g_waitRelease = false;
    }
    mutexUnlock(&g_stateLock);
}

void blitFrame(uint32_t* dst, uint32_t strideP) {
    mutexLock(&g_stateLock);
    for (u32 y = 0; y < g_frameH; ++y) {
        const s32 dy = g_layerY + static_cast<s32>(y);
        if (dy < 0 || dy >= static_cast<s32>(Vi2Surface::kHeight))
            continue;
        const u16* srow = g_pixels + static_cast<size_t>(y) * g_frameW;
        uint32_t*  drow = dst + static_cast<size_t>(dy) * strideP;
        for (u32 x = 0; x < g_frameW; ++x) {
            const s32 dx = g_layerX + static_cast<s32>(x);
            if (dx < 0 || dx >= static_cast<s32>(Vi2Surface::kWidth))
                continue;
            const u16 p = srow[x];
            if (p == 0)
                continue;
            const uint32_t r = (p & 0x000Fu) * 17u;
            const uint32_t g = ((p >> 4) & 0x000Fu) * 17u;
            const uint32_t b = ((p >> 8) & 0x000Fu) * 17u;
            const uint32_t a = ((p >> 12) & 0x000Fu) * 17u;
            drow[dx] = r | (g << 8) | (b << 16) | (a << 24);
        }
    }
    mutexUnlock(&g_stateLock);
}

//-----------------------------------------------------------------------------
// HID
//-----------------------------------------------------------------------------

bool  g_hidOk = false;
bool  g_hidsysOk = false;
Event g_homeEvent{};
bool  g_homeEventOk = false;

u64    g_blockedAruids[32];
size_t g_blockedAruidCount = 0;

Result hidsysSetAruidInput(bool permit, u64 aruid) {
    const struct {
        u8  permit;
        u8  pad[7];
        u64 aruid;
    } in = { static_cast<u8>(permit ? 1 : 0), {0, 0, 0, 0, 0, 0, 0}, aruid };
    return serviceDispatchIn(hidsysGetServiceSession(), 503, in);
}

void setBackgroundInputBlocked(bool block) {
    if (!g_hidsysOk)
        return;
    if (!block) {
        for (size_t i = 0; i < g_blockedAruidCount; ++i) {
            if (g_blockedAruids[i] != 0)
                (void)hidsysSetAruidInput(true, g_blockedAruids[i]);
        }
        g_blockedAruidCount = 0;
        if (R_SUCCEEDED(pmdmntInitialize())) {
            u64 pid = 0;
            if (R_SUCCEEDED(pmdmntGetApplicationProcessId(&pid)) && pid != 0)
                (void)hidsysSetAruidInput(true, pid);
            pid = 0;
            if (R_SUCCEEDED(pmdmntGetProcessId(&pid, 0x0400000000001000ULL)) && pid != 0)
                (void)hidsysSetAruidInput(true, pid);
            pmdmntExit();
        }
        (void)hidsysSetAruidInput(true, 0);
        return;
    }

    g_blockedAruidCount = 0;
    auto blockPid = [](u64 pid) {
        if (pid == 0)
            return;
        for (size_t i = 0; i < g_blockedAruidCount; ++i) {
            if (g_blockedAruids[i] == pid)
                return;
        }
        if (g_blockedAruidCount < (sizeof(g_blockedAruids) / sizeof(g_blockedAruids[0])))
            g_blockedAruids[g_blockedAruidCount++] = pid;
        (void)hidsysSetAruidInput(false, pid);
    };

    if (R_SUCCEEDED(pmdmntInitialize())) {
        u64 appPid = 0;
        if (R_SUCCEEDED(pmdmntGetApplicationProcessId(&appPid)) && appPid != 0)
            blockPid(appPid);

        // Switch 2 native system/library applets (0400000000001000..1025 + 1042)
        for (u64 tid = 0x0400000000001000ULL; tid <= 0x0400000000001025ULL; ++tid) {
            u64 pid = 0;
            if (R_SUCCEEDED(pmdmntGetProcessId(&pid, tid)) && pid != 0)
                blockPid(pid);
        }
        {
            u64 pid = 0;
            if (R_SUCCEEDED(pmdmntGetProcessId(&pid, 0x0400000000001042ULL)) && pid != 0)
                blockPid(pid);
        }
        // Switch 1 compat applets (0100000000001000..1020)
        for (u64 tid = 0x0100000000001000ULL; tid <= 0x0100000000001020ULL; ++tid) {
            u64 pid = 0;
            if (R_SUCCEEDED(pmdmntGetProcessId(&pid, tid)) && pid != 0)
                blockPid(pid);
        }
        pmdmntExit();
    }
    // Keep ARUID 0 (overlay) enabled for HID input.
    (void)hidsysSetAruidInput(true, 0);
}

bool initOverlayHid() {
    if (R_FAILED(hidInitialize()))
        return false;
    constexpr u32 kNativeNpadRevision = 5;
    const u32 styles = HidNpadStyleSet_NpadStandard | HidNpadStyleTag_NpadSystemExt;
    const HidNpadIdType ids[] = {
        HidNpadIdType_No1, HidNpadIdType_No2, HidNpadIdType_No3,
        HidNpadIdType_No4, HidNpadIdType_No5, HidNpadIdType_No6,
        HidNpadIdType_No7, HidNpadIdType_No8, HidNpadIdType_Handheld,
    };
    if (R_FAILED(hidActivateNpadWithRevision(kNativeNpadRevision)) ||
        R_FAILED(hidSetSupportedNpadStyleSet(styles)) ||
        R_FAILED(hidSetSupportedNpadIdType(ids, sizeof(ids) / sizeof(ids[0])))) {
        hidExit();
        return false;
    }
    return true;
}

void pollHid(u64* outBtns, s32* outLx, s32* outLy, s32* outRx, s32* outRy) {
    u64 btns = 0;
    s32 lx = 0, ly = 0, rx = 0, ry = 0;
    auto merge = [&](const auto& st) {
        btns |= st.buttons;
        if (st.analog_stick_l.x || st.analog_stick_l.y) { lx = st.analog_stick_l.x; ly = st.analog_stick_l.y; }
        if (st.analog_stick_r.x || st.analog_stick_r.y) { rx = st.analog_stick_r.x; ry = st.analog_stick_r.y; }
    };
    if (g_hidOk) {
        constexpr HidNpadIdType ids[] = {
            HidNpadIdType_No1, HidNpadIdType_No2, HidNpadIdType_No3,
            HidNpadIdType_No4, HidNpadIdType_No5, HidNpadIdType_No6,
            HidNpadIdType_No7, HidNpadIdType_No8, HidNpadIdType_Handheld,
        };
        for (HidNpadIdType id : ids) {
            HidNpadSystemExtState st{};
            if (hidGetNpadStatesSystemExt(id, &st, 1) == 1 &&
                (st.attributes & HidNpadAttribute_IsConnected)) {
                merge(st);
                continue;
            }
            if (id == HidNpadIdType_Handheld) {
                HidNpadHandheldState hh{};
                if (hidGetNpadStatesHandheld(id, &hh, 1) == 1 &&
                    (hh.attributes & HidNpadAttribute_IsConnected))
                    merge(hh);
            } else {
                HidNpadFullKeyState fk{};
                if (hidGetNpadStatesFullKey(id, &fk, 1) == 1 &&
                    (fk.attributes & HidNpadAttribute_IsConnected)) {
                    merge(fk);
                } else {
                    HidNpadJoyDualState jd{};
                    if (hidGetNpadStatesJoyDual(id, &jd, 1) == 1 &&
                        (jd.attributes & HidNpadAttribute_IsConnected))
                        merge(jd);
                }
            }
        }
    }
    *outBtns = btns;
    *outLx = lx;
    *outLy = ly;
    *outRx = rx;
    *outRy = ry;
}

//-----------------------------------------------------------------------------
// Host thread: the only user of the VI2 surface once it has started
//-----------------------------------------------------------------------------

Vi2Surface        g_surface;
Thread            g_hostThread{};
bool              g_hostRunning = false;
std::atomic<bool> g_hostStop{false};

u64 nowMs() {
    return armTicksToNs(armGetSystemTick()) / 1000000ULL;
}

void hostThreadEntry(void*) {
    u64  nextViRetryMs       = 0;
    u64  nextScreen0Ms       = 0;
    u64  nextHidRetryMs      = 0;
    u64  appLaunchGraceUntil = 0;
    u64  lastAppPid          = 0;
    bool prevCombo           = false;
    bool prevHomeDown        = false;
    bool preferHome          = false;
    bool wasDisplaying       = false;
    bool inputBlocked        = false;
    // One-time diagnostics
    bool loggedInput         = false;
    bool loggedPresent       = false;
    bool loggedRoute         = false;

    while (!g_hostStop.load(std::memory_order_acquire)) {
        const u64 tMs = nowMs();

        if (!g_hidOk && tMs >= nextHidRetryMs) {
            g_hidOk = initOverlayHid();
            nextHidRetryMs = tMs + 500;
        }

        if (!g_surface.isReady() && tMs >= nextViRetryMs) {
            if (R_FAILED(g_surface.initialize(surfaceLog, nullptr)))
                nextViRetryMs = tMs + 500;
        }

        // HOME while an app runs: switch screen0 between Home Menu and the app,
        // so the overlay stays visible over Home Menu.
        bool homeEdge = false;
        if (g_hidsysOk) {
            if (g_homeEventOk)
                (void)eventWait(&g_homeEvent, 0);
            HidHomeButtonState hb{};
            if (hidGetHomeButtonStates(&hb, 1) == 1) {
                const bool down = (hb.buttons != 0);
                homeEdge = down && !prevHomeDown;
                prevHomeDown = down;
            }
        }
        if (homeEdge && g_surface.hasActiveApp()) {
            preferHome = !preferHome;
            g_surface.refreshScreen0(preferHome);
            nextScreen0Ms = tMs + 250;
        }

        if (g_surface.isReady() && tMs >= nextScreen0Ms) {
            g_surface.refreshScreen0(preferHome || (tMs < appLaunchGraceUntil));
            nextScreen0Ms = tMs + 250;
            const u64 curApp = g_surface.activeAppPid();
            if (curApp != lastAppPid) {
                const u64 prevApp = lastAppPid;
                lastAppPid = curApp;
                preferHome = false;
                if (prevApp == 0 && curApp != 0) {
                    // New app launching: leave the splash->first-frame handoff
                    // alone so screen0 never flashes black.
                    appLaunchGraceUntil = tMs + 1200;
                } else {
                    appLaunchGraceUntil = 0;
                    g_surface.refreshScreen0(false);
                }
            }
        }

        if (g_surface.isReady()) {
            u64 btns = 0;
            s32 lx = 0, ly = 0, rx = 0, ry = 0;
            pollHid(&btns, &lx, &ly, &rx, &ry);
            constexpr u64 kComboTesla = HidNpadButton_L | HidNpadButton_Down | HidNpadButton_StickR;
            constexpr u64 kComboQuick = HidNpadButton_Right | HidNpadButton_ZR;
            const u64 userCombo = tsl::cfg::launchCombo;
            const bool comboNow = (userCombo && (btns & userCombo) == userCombo) ||
                                  ((btns & kComboTesla) == kComboTesla) ||
                                  ((btns & kComboQuick) == kComboQuick);
            const bool toggleEdge = comboNow && !prevCombo;
            prevCombo = comboNow;
            publishInput(btns, lx, ly, rx, ry, toggleEdge);
            if (btns && !loggedInput) {
                loggedInput = true;
                logf("[vi2] first input: buttons=0x%llx, open combo=0x%llx\n",
                     static_cast<unsigned long long>(btns),
                     static_cast<unsigned long long>(userCombo));
            }
            if (toggleEdge)
                logf("[vi2] combo pressed, visible=%d\n", isVisible() ? 1 : 0);
        } else {
            prevCombo = false;
        }

        // Never take input away from the app without a surface to show.
        const bool ovlVisible  = g_surface.isReady() && isVisible();
        const bool needDisplay = ovlVisible && tMs >= appLaunchGraceUntil;

        if (ovlVisible != inputBlocked) {
            setBackgroundInputBlocked(ovlVisible);
            inputBlocked = ovlVisible;
        }

        if (g_surface.isReady()) {
            if (needDisplay) {
                uint32_t stridePx = 0;
                uint32_t* fb = g_surface.beginFrame(&stridePx);
                if (fb) {
                    std::memset(fb, 0, Vi2Surface::kSingleBufBytes);
                    blitFrame(fb, stridePx);
                    const Result rc = g_surface.presentFrame();
                    if (!loggedPresent) {
                        loggedPresent = true;
                        logf("[vi2] first present rc=0x%08x frame=%ux%u at %d,%d\n", rc,
                             g_frameW, g_frameH, g_layerX, g_layerY);
                    }
                }
                if (!g_surface.isRouteEnabled()) {
                    g_surface.setRouteEnabled(true, preferHome);
                    if (!loggedRoute) {
                        loggedRoute = true;
                        logf("[vi2] route enabled=%d\n", g_surface.isRouteEnabled() ? 1 : 0);
                    }
                }
                wasDisplaying = true;
            } else if (wasDisplaying) {
                // Present one clean transparent frame before disabling the route.
                uint32_t stridePx = 0;
                uint32_t* fb = g_surface.beginFrame(&stridePx);
                if (fb) {
                    std::memset(fb, 0, Vi2Surface::kSingleBufBytes);
                    (void)g_surface.presentFrame();
                }
                g_surface.setRouteEnabled(false);
                wasDisplaying = false;
            }
        }

        svcSleepThread(33000000LL);
    }

    if (inputBlocked)
        setBackgroundInputBlocked(false);
}

void hostStart() {
    g_hidOk = initOverlayHid();
    if (R_SUCCEEDED(hidsysInitialize())) {
        g_hidsysOk = true;
        (void)hidsysActivateHomeButton();
        g_homeEventOk = R_SUCCEEDED(hidsysAcquireHomeButtonEventHandle(&g_homeEvent, true));
    }

    // Before Ultrahand starts, so its allocations cannot fragment the heap
    // ahead of the 7 MiB framebuffer. The host thread retries on failure.
    (void)g_surface.initialize(surfaceLog, nullptr);

    g_hostStop.store(false, std::memory_order_release);
    Result rc = threadCreate(&g_hostThread, hostThreadEntry, nullptr, nullptr, 0x4000, 0x2C, -2);
    if (R_SUCCEEDED(rc)) {
        rc = threadStart(&g_hostThread);
        if (R_SUCCEEDED(rc))
            g_hostRunning = true;
        else
            threadClose(&g_hostThread);
    }
    if (R_FAILED(rc)) {
        char line[64];
        std::snprintf(line, sizeof(line), "[vi2] host thread failed rc=0x%08x\n", rc);
        logLine(line);
    }
}

// Safe to call twice. Nothing may stay behind: nx-ovlloader keeps this process
// and hands the same heap to the next overlay.
void hostStop() {
    if (g_hostRunning) {
        g_hostStop.store(true, std::memory_order_release);
        threadWaitForExit(&g_hostThread);
        threadClose(&g_hostThread);
        g_hostRunning = false;
    }
    g_surface.shutdown();
    if (g_homeEventOk) {
        eventClose(&g_homeEvent);
        g_homeEventOk = false;
    }
    if (g_hidsysOk) {
        hidsysExit();
        g_hidsysOk = false;
    }
    if (g_hidOk) {
        hidExit();
        g_hidOk = false;
    }
}

} // namespace

//-----------------------------------------------------------------------------
// Backend interface used by tesla.hpp / tesla.cpp
//-----------------------------------------------------------------------------

extern "C" {

void uhBackendSubmitFrame(const uint16_t* swizzled, uint16_t width, uint16_t height) {
    if (!swizzled || width == 0 || height == 0)
        return;

    const u32 w = width  > kFbMaxW ? kFbMaxW : width;
    const u32 h = height > kFbMaxH ? kFbMaxH : height;
    // Tesla draws in 16Bx2 block-linear order (Renderer::getPixelOffset).
    const u32 owv = ((static_cast<u32>(width) / 2u) >> 4u) << 3u;

    mutexLock(&g_stateLock);
    for (u32 y = 0; y < h; ++y) {
        u16* dst = &g_pixels[y * w];
        const u32 yHi = ((((y & 127u) >> 4u) + ((y >> 7u) * owv)) << 9u) +
                        ((y & 8u) << 5u) + ((y & 6u) << 4u) + ((y & 1u) << 3u);
        u32 x = 0;
        for (; x + 8u <= w; x += 8u) {
            const u32 off = yHi + (((x >> 5u) << 3u) << 9u) +
                            ((x & 16u) << 3u) + ((x & 8u) << 1u);
            std::memcpy(dst + x, swizzled + off, 8u * sizeof(u16));
        }
        for (; x < w; ++x) {
            const u32 off = yHi + (((x >> 5u) << 3u) << 9u) +
                            ((x & 16u) << 3u) + ((x & 8u) << 1u) + (x & 7u);
            dst[x] = swizzled[off];
        }
    }
    g_frameW = w;
    g_frameH = h;
    mutexUnlock(&g_stateLock);
}

void uhBackendSetVisible(bool visible) {
    mutexLock(&g_stateLock);
    g_visible = visible;
    mutexUnlock(&g_stateLock);
}

void uhBackendSetLayerPos(int16_t x, int16_t y) {
    // Tesla positions layers in vi's 1920x1080 space; the surface is 1280x720.
    mutexLock(&g_stateLock);
    g_layerX = static_cast<s32>(x) * 2 / 3;
    g_layerY = static_cast<s32>(y) * 2 / 3;
    mutexUnlock(&g_stateLock);
}

void uhBackendGetInput(UltrahandBackendInput* out) {
    if (!out)
        return;
    mutexLock(&g_stateLock);
    *out = g_input;
    if (!g_visible || g_waitRelease) {
        out->buttons  = 0;
        out->lstick_x = out->lstick_y = 0;
        out->rstick_x = out->rstick_y = 0;
    }
    out->visible = g_visible ? 1u : 0u;
    out->toggle_requested = g_togglePending ? 1u : 0u;
    g_togglePending = false;
    mutexUnlock(&g_stateLock);
}

bool uhBackendShouldExit(void) {
    return false;
}

void uhBackendLog(const char* msg) {
    logLine(msg);
}

void uhBackendSetNextOverlay(const char* path, const char* args) {
    // nx-ovlloader supports chainloading natively.
    envSetNextLoad(path, args);
}

//-----------------------------------------------------------------------------
// Process setup (replaces libtesla's __appInit in the backend build)
//-----------------------------------------------------------------------------

u32 __nx_applet_type = AppletType_None;
u32 __nx_fs_num_sessions = 1;

void __appInit(void) {
    Result rc = smInitialize();
    if (R_FAILED(rc))
        diagAbortWithResult(rc);
    rc = fsInitialize();
    if (R_FAILED(rc))
        diagAbortWithResult(rc);

    if (R_SUCCEEDED(setsysInitialize())) {
        SetSysFirmwareVersion fw{};
        if (R_SUCCEEDED(setsysGetFirmwareVersion(&fw)))
            hosversionSet(MAKEHOSVERSION(fw.major, fw.minor, fw.micro));
        setsysExit();
    }
    if (R_SUCCEEDED(timeInitialize())) {
        __libnx_init_time();
        timeExit();
    }
    (void)pmdmntInitialize();
}

void __appExit(void) {
    hostStop(); // in case something called exit() instead of returning from main
    logClose();
    pmdmntExit();
    fsdevUnmountAll();
    fsExit();
    smExit();
}

} // extern "C"

int main(int argc, char* argv[]) {
    logOpen();
    logLine("[vi2] ovlmenu start\n");
    hostStart();

    const int rc = ultrahandOunceMain(argc, argv);

    logLine("[vi2] ultrahand returned, releasing VI2\n");
    hostStop();
    logClose();
    return rc;
}

#endif // ULTRAHAND_LIBINJECT_BACKEND

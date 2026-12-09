// SPDX-License-Identifier: MIT
// Native Switch 2 backend bridge between libtesla-ounce (Ultrahand-Overlay)
// and libinject-plugin.nso's VirtualFramebuffer (448x720 RGBA4444 composited
// onto the game's NVN swapchain by subsdk9).
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct UltrahandBackendInput {
    uint64_t buttons;
    int32_t  lstick_x;
    int32_t  lstick_y;
    int32_t  rstick_x;
    int32_t  rstick_y;
    uint16_t swapchain_w;
    uint16_t swapchain_h;
    uint8_t  toggle_requested;
    uint8_t  visible;
} UltrahandBackendInput;

/// Implemented by libinject-plugin.nso (overlay/source/ovl_host.cpp).
void uhBackendSubmitFrame(const uint16_t* rgba4444, uint16_t width, uint16_t height);
void uhBackendSetVisible(bool visible);
void uhBackendSetLayerPos(int16_t x, int16_t y);
void uhBackendGetInput(UltrahandBackendInput* out);
bool uhBackendShouldExit(void);
void uhBackendLog(const char* msg);
void uhBackendSetNextOverlay(const char* path, const char* args);

/// Embedded Bitstream Vera Sans TTF fallback (defined in switch2_payload_stubs.cpp).
extern const uint8_t uhFallbackFontData[];
extern const size_t  uhFallbackFontSize;

/// Entry point exported by libultrahand_ounce.a.
int  ultrahandOunceMain(int argc, char* argv[]);

#ifdef __cplusplus
}
#endif

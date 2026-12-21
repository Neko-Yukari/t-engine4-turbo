/*
    Temporary Vulkan backend stub for Phase 2 link verification.
    Replaced by src/rhi/rhi_vk.c in Phase 3b.
*/
#include "rhi_internal.h"

#ifdef TE4_ENABLE_VULKAN
static bool vk_stub_init(SDL_Window *window, bool vsync, bool vk_validation) {
    (void)window; (void)vsync; (void)vk_validation;
    return false;
}

const RhiBackendOps g_rhi_vk_ops = {
    "Vulkan (stub)",
    RHI_BACKEND_VULKAN,
    vk_stub_init,
    NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL,
    NULL, NULL, NULL,
    NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL,
    NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL,
    NULL, NULL, NULL, NULL, NULL, NULL,
    NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL,
    NULL, NULL, NULL, NULL, NULL,
    NULL, NULL, NULL
};
#endif

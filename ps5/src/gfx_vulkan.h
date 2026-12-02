#ifndef GFX_VULKAN_H
#define GFX_VULKAN_H

#include <stdint.h>
#include "pc/gfx/gfx_rendering_api.h"
#include "pc/gfx/gfx_window_manager_api.h"

extern struct GfxRenderingAPI gfx_vulkan_api;
extern struct GfxWindowManagerAPI gfx_ps5;

void gfx_vulkan_get_extent(uint32_t *w, uint32_t *h);

#endif

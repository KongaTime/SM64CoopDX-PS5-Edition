/* sm64coopdx's renderer on Vulkan, for the PS5 (RADV linked into the title, VK_KHR_display on VideoOut).
 *
 * The same GfxRenderingAPI as gfx_opengl.c: gfx_pc.c hands over triangles in clip space with the colour-combiner
 * inputs per vertex; every combiner gets a generated GLSL 450 program (the OpenGL backend's generator, rewritten for
 * Vulkan) compiled to SPIR-V on the console by glslang and kept in a disk cache. Textures are RGBA8 images; draws go
 * straight into the swapchain image (dynamic rendering), vertices into a per-frame ring, the per-draw values into
 * push constants, the textures into push descriptors. */
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <unistd.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#ifndef _LANGUAGE_C
# define _LANGUAGE_C
#endif
#include <PR/gbi.h>

#include "pc/platform.h"
#include "pc/configfile.h"
#include "pc/gfx/gfx_cc.h"
#include "pc/gfx/gfx_rendering_api.h"
#include "pc/gfx/gfx_pc.h"

#include "gfx_vulkan.h"

extern PFN_vkVoidFunction vk_icdGetInstanceProcAddr(VkInstance instance, const char* name);
int ps5_spirv_compile(int fragment, const char* src, uint32_t** out_words, size_t* out_count);

#define VKLOG(...) fprintf(stderr, "[vk] " __VA_ARGS__)
#define VKCHECK(x) do { VkResult r_ = (x); if (r_ != VK_SUCCESS) { VKLOG("%s failed: %d\n", #x, (int)r_); sys_fatal("Vulkan: %s failed (%d)", #x, (int)r_); } } while (0)

/* ------------------------------------------------------------------ function table */
#define VK_GLOBAL(X) X(vkCreateInstance) X(vkEnumerateInstanceExtensionProperties)
#define VK_INSTANCE(X) \
    X(vkEnumeratePhysicalDevices) X(vkGetPhysicalDeviceProperties) X(vkGetPhysicalDeviceQueueFamilyProperties) \
    X(vkGetPhysicalDeviceMemoryProperties) X(vkCreateDevice) X(vkGetDeviceProcAddr) \
    X(vkGetPhysicalDeviceDisplayPropertiesKHR) X(vkGetDisplayModePropertiesKHR) X(vkCreateDisplayPlaneSurfaceKHR) \
    X(vkGetPhysicalDeviceSurfaceCapabilitiesKHR) X(vkGetPhysicalDeviceSurfaceFormatsKHR) \
    X(vkGetPhysicalDeviceSurfaceSupportKHR) X(vkGetPhysicalDeviceFormatProperties)
#define VK_DEVICE(X) \
    X(vkGetDeviceQueue) X(vkCreateSwapchainKHR) X(vkGetSwapchainImagesKHR) X(vkAcquireNextImageKHR) X(vkQueuePresentKHR) \
    X(vkCreateImageView) X(vkDestroyImageView) X(vkCreateImage) X(vkDestroyImage) X(vkGetImageMemoryRequirements) \
    X(vkBindImageMemory) X(vkAllocateMemory) X(vkMapMemory) X(vkCreateBuffer) X(vkGetBufferMemoryRequirements) \
    X(vkBindBufferMemory) X(vkCreateCommandPool) X(vkAllocateCommandBuffers) X(vkResetCommandPool) \
    X(vkBeginCommandBuffer) X(vkEndCommandBuffer) X(vkQueueSubmit) X(vkQueueWaitIdle) X(vkDeviceWaitIdle) \
    X(vkCreateFence) X(vkWaitForFences) X(vkResetFences) X(vkCreateSemaphore) X(vkCreateSampler) \
    X(vkCreateDescriptorSetLayout) X(vkCreatePipelineLayout) X(vkCreateShaderModule) X(vkDestroyShaderModule) \
    X(vkCreateGraphicsPipelines) X(vkDestroyPipeline) X(vkCreatePipelineCache) \
    X(vkCmdPipelineBarrier) X(vkCmdCopyBufferToImage) X(vkCmdBeginRendering) X(vkCmdEndRendering) \
    X(vkCmdBindPipeline) X(vkCmdBindVertexBuffers) X(vkCmdDraw) X(vkCmdSetViewport) X(vkCmdSetScissor) \
    X(vkCmdPushConstants) X(vkCmdPushDescriptorSetKHR) X(vkCmdCopyImageToBuffer)

#define DECL(n) static PFN_##n p##n;
VK_GLOBAL(DECL) VK_INSTANCE(DECL) VK_DEVICE(DECL)
#undef DECL

/* ------------------------------------------------------------------ state */
#define FRAMES 2
#define VTX_RING (32u << 20)
#define STAGE_RING (48u << 20)
#define MAX_SWAP 8
#define MEM_BLOCK (64u << 20)
#define MAX_BLOCKS 64
#define MAX_FREE 1024

struct MemBlock {
    VkDeviceMemory mem;
    uint32_t nfree;
    struct { VkDeviceSize off, size; } fr[MAX_FREE];
};
struct MemRange { int block; VkDeviceSize off, size; };

struct VkTex {
    VkImage img;
    VkImageView view;
    struct MemRange mem;
    float size[2];
    bool filter;
    uint8_t samp;
};

struct ShaderProgram {
    uint64_t hash;
    uint8_t num_inputs;
    bool used_textures[2];
    uint8_t num_floats;
    uint8_t attrib_sizes[7];
    uint8_t num_attribs;
    bool used_noise, used_lightmap, world_geometry;
    VkShaderModule vs, fs;
    VkPipeline pipes[16];
};

struct PushConsts {
    float tex_size[2][2];
    float lightmap[4];
    float frame_count;
    int32_t filter;
    int32_t tex_filter[2];
    int32_t flags[SHADER_FLAG_MAX];
    float flag_values[SHADER_FLAG_MAX];
};
_Static_assert(sizeof(struct PushConsts) <= 128, "push constants");

struct Deferred { VkImage img; VkImageView view; struct MemRange mem; VkPipeline pipe; VkShaderModule mod; };

struct Frame {
    VkCommandPool pool;
    VkCommandBuffer cmd, up;
    VkFence fence;
    VkSemaphore acquired;
    VkBuffer vbuf, sbuf;
    uint8_t *vmap, *smap;
    uint32_t voff, soff;
    bool up_used;
    struct Deferred *del;
    int ndel, cap_del;
};

static struct {
    VkInstance inst;
    VkPhysicalDevice pd;
    VkPhysicalDeviceMemoryProperties memprops;
    VkDevice dev;
    VkQueue queue;
    uint32_t qfam;
    VkSurfaceKHR surface;
    VkSwapchainKHR swapchain;
    VkFormat swap_format;
    VkExtent2D extent;
    uint32_t nswap;
    VkImage swap_img[MAX_SWAP];
    VkImageView swap_view[MAX_SWAP];
    VkSemaphore rendered[MAX_SWAP];
    VkImage depth_img;
    VkImageView depth_view;
    VkFormat depth_format;
    VkSampler samplers[18];
    VkDescriptorSetLayout dsl;
    VkPipelineLayout layout;
    VkPipelineCache pcache;
    struct Frame fr[FRAMES];
    uint32_t cur, img_index;
    bool in_frame;
    uint32_t frame_count;
    struct MemBlock *blocks[MAX_BLOCKS];
    int nblocks;
    uint32_t dev_local_type, host_type;
    struct VkTex white;
    bool can_shot;
} s;

static struct ShaderProgram shader_program_pool[CC_MAX_SHADERS];
static uint8_t shader_program_pool_size = 0;
static uint8_t shader_program_pool_index = 0;

static struct VkTex *tex_cache = NULL;
static int tex_cache_size = 0, num_textures = 0;
static int tex_bound[2] = { -1, -1 };
static int cur_tile = 0;
static struct ShaderProgram *cur_prg = NULL;
static VkPipeline cur_pipe = VK_NULL_HANDLE;
static bool st_depth_test, st_depth_mask = true, st_decal, st_alpha;
static struct PushConsts pc;
static uint32_t st_draws, st_uploads, st_up_bytes, st_last_draws, st_last_uploads;

void gfx_vulkan_get_extent(uint32_t *w, uint32_t *h) {
    *w = s.extent.width ? s.extent.width : 1920;
    *h = s.extent.height ? s.extent.height : 1080;
}

/* ------------------------------------------------------------------ memory */
static uint32_t find_mem_type(uint32_t bits, VkMemoryPropertyFlags want) {
    for (uint32_t i = 0; i < s.memprops.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (s.memprops.memoryTypes[i].propertyFlags & want) == want) return i;
    sys_fatal("Vulkan: no memory type for flags 0x%x", want);
    return 0;
}

static void free_range(struct MemRange r);

static bool block_alloc(struct MemBlock *b, VkDeviceSize size, VkDeviceSize align, VkDeviceSize *out) {
    for (uint32_t i = 0; i < b->nfree; i++) {
        VkDeviceSize off = (b->fr[i].off + align - 1) & ~(align - 1);
        VkDeviceSize end = b->fr[i].off + b->fr[i].size;
        if (off + size > end) continue;
        VkDeviceSize head = off - b->fr[i].off, tail = end - (off + size);
        if (head && tail) {
            if (b->nfree >= MAX_FREE) return false;
            memmove(&b->fr[i + 2], &b->fr[i + 1], (b->nfree - i - 1) * sizeof b->fr[0]);
            b->fr[i + 1].off = off + size; b->fr[i + 1].size = tail;
            b->fr[i].size = head;
            b->nfree++;
        } else if (head) {
            b->fr[i].size = head;
        } else if (tail) {
            b->fr[i].off = off + size; b->fr[i].size = tail;
        } else {
            memmove(&b->fr[i], &b->fr[i + 1], (b->nfree - i - 1) * sizeof b->fr[0]);
            b->nfree--;
        }
        *out = off;
        return true;
    }
    return false;
}

static struct MemRange dev_alloc(VkMemoryRequirements req) {
    struct MemRange r = { -1, 0, 0 };
    if (req.size > MEM_BLOCK) sys_fatal("Vulkan: allocation of %llu bytes", (unsigned long long)req.size);
    for (int pass = 0; pass < 2; pass++) {
        for (int i = 0; i < s.nblocks; i++) {
            if (block_alloc(s.blocks[i], req.size, req.alignment, &r.off)) { r.block = i; r.size = req.size; return r; }
        }
        if (s.nblocks >= MAX_BLOCKS) break;
        struct MemBlock *b = calloc(1, sizeof *b);
        VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, MEM_BLOCK, s.dev_local_type };
        VKCHECK(pvkAllocateMemory(s.dev, &ai, NULL, &b->mem));
        b->nfree = 1; b->fr[0].off = 0; b->fr[0].size = MEM_BLOCK;
        s.blocks[s.nblocks++] = b;
        VKLOG("texture memory block %d (64 MB)\n", s.nblocks);
    }
    sys_fatal("Vulkan: out of texture memory");
    return r;
}

static void free_range(struct MemRange r) {
    if (r.block < 0) return;
    struct MemBlock *b = s.blocks[r.block];
    uint32_t i = 0;
    while (i < b->nfree && b->fr[i].off < r.off) i++;
    bool merge_prev = i > 0 && b->fr[i - 1].off + b->fr[i - 1].size == r.off;
    bool merge_next = i < b->nfree && r.off + r.size == b->fr[i].off;
    if (merge_prev && merge_next) {
        b->fr[i - 1].size += r.size + b->fr[i].size;
        memmove(&b->fr[i], &b->fr[i + 1], (b->nfree - i - 1) * sizeof b->fr[0]);
        b->nfree--;
    } else if (merge_prev) {
        b->fr[i - 1].size += r.size;
    } else if (merge_next) {
        b->fr[i].off = r.off; b->fr[i].size += r.size;
    } else if (b->nfree < MAX_FREE) {
        memmove(&b->fr[i + 1], &b->fr[i], (b->nfree - i) * sizeof b->fr[0]);
        b->fr[i].off = r.off; b->fr[i].size = r.size;
        b->nfree++;
    } /* else: the range is lost (fragmentation cap) */
}

static void make_host_buffer(VkDeviceSize size, VkBufferUsageFlags usage, VkBuffer *buf, uint8_t **map) {
    VkBufferCreateInfo bi = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
    bi.size = size; bi.usage = usage; bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VKCHECK(pvkCreateBuffer(s.dev, &bi, NULL, buf));
    VkMemoryRequirements req;
    pvkGetBufferMemoryRequirements(s.dev, *buf, &req);
    VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, req.size,
                                find_mem_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) };
    VkDeviceMemory mem;
    VKCHECK(pvkAllocateMemory(s.dev, &ai, NULL, &mem));
    VKCHECK(pvkBindBufferMemory(s.dev, *buf, mem, 0));
    VKCHECK(pvkMapMemory(s.dev, mem, 0, VK_WHOLE_SIZE, 0, (void **)map));
}

static void defer(struct Deferred d) {
    struct Frame *f = &s.fr[s.cur];
    if (f->ndel == f->cap_del) {
        f->cap_del = f->cap_del ? f->cap_del * 2 : 64;
        f->del = realloc(f->del, f->cap_del * sizeof *f->del);
    }
    f->del[f->ndel++] = d;
}

static void run_deferred(struct Frame *f) {
    for (int i = 0; i < f->ndel; i++) {
        struct Deferred *d = &f->del[i];
        if (d->view) pvkDestroyImageView(s.dev, d->view, NULL);
        if (d->img) pvkDestroyImage(s.dev, d->img, NULL);
        free_range(d->mem);
        if (d->pipe) pvkDestroyPipeline(s.dev, d->pipe, NULL);
        if (d->mod) pvkDestroyShaderModule(s.dev, d->mod, NULL);
    }
    f->ndel = 0;
}

/* ------------------------------------------------------------------ shaders */
static void append_str(char *buf, size_t *len, const char *str) { while (*str != '\0') buf[(*len)++] = *str++; }
static void append_line(char *buf, size_t *len, const char *str) { append_str(buf, len, str); buf[(*len)++] = '\n'; }

static const char *shader_item_to_str(uint32_t item, bool with_alpha, bool only_alpha, bool inputs_have_alpha, bool hint_single_element) {
    static const char *const in4[8] = { "vInput1", "vInput2", "vInput3", "vInput4", "vInput5", "vInput6", "vInput7", "vInput8" };
    static const char *const in3[8] = { "vInput1.rgb", "vInput2.rgb", "vInput3.rgb", "vInput4.rgb", "vInput5.rgb", "vInput6.rgb", "vInput7.rgb", "vInput8.rgb" };
    static const char *const ina[8] = { "vInput1.a", "vInput2.a", "vInput3.a", "vInput4.a", "vInput5.a", "vInput6.a", "vInput7.a", "vInput8.a" };
    if (!only_alpha) {
        switch (item) {
            case SHADER_0: return with_alpha ? "vec4(0.0, 0.0, 0.0, 0.0)" : "vec3(0.0, 0.0, 0.0)";
            case SHADER_1: return with_alpha ? "vec4(1.0, 1.0, 1.0, 1.0)" : "vec3(1.0, 1.0, 1.0)";
            case SHADER_INPUT_1: case SHADER_INPUT_2: case SHADER_INPUT_3: case SHADER_INPUT_4:
            case SHADER_INPUT_5: case SHADER_INPUT_6: case SHADER_INPUT_7: case SHADER_INPUT_8:
                return (with_alpha || !inputs_have_alpha) ? in4[item - SHADER_INPUT_1] : in3[item - SHADER_INPUT_1];
            case SHADER_TEXEL0: return with_alpha ? "texVal0" : "texVal0.rgb";
            case SHADER_TEXEL0A: return hint_single_element ? "texVal0.a" :
                (with_alpha ? "vec4(texVal0.a, texVal0.a, texVal0.a, texVal0.a)" : "vec3(texVal0.a, texVal0.a, texVal0.a)");
            case SHADER_TEXEL1: return with_alpha ? "texVal1" : "texVal1.rgb";
            case SHADER_TEXEL1A: return hint_single_element ? "texVal1.a" :
                (with_alpha ? "vec4(texVal1.a, texVal1.a, texVal1.a, texVal1.a)" : "vec3(texVal1.a, texVal1.a, texVal1.a)");
            case SHADER_COMBINED: return with_alpha ? "texel" : "texel.rgb";
            case SHADER_COMBINEDA: return hint_single_element ? "texel.a" :
                (with_alpha ? "vec4(texel.a, texel.a, texel.a, texel.a)" : "vec3(texel.a, texel.a, texel.a)");
            case SHADER_NOISE: return with_alpha ? "vec4(noise)" : "vec3(noise)";
        }
    } else {
        switch (item) {
            case SHADER_0: return "0.0";
            case SHADER_1: return "1.0";
            case SHADER_INPUT_1: case SHADER_INPUT_2: case SHADER_INPUT_3: case SHADER_INPUT_4:
            case SHADER_INPUT_5: case SHADER_INPUT_6: case SHADER_INPUT_7: case SHADER_INPUT_8:
                return ina[item - SHADER_INPUT_1];
            case SHADER_TEXEL0: case SHADER_TEXEL0A: return "texVal0.a";
            case SHADER_TEXEL1: case SHADER_TEXEL1A: return "texVal1.a";
            case SHADER_COMBINED: case SHADER_COMBINEDA: return "texel.a";
            case SHADER_NOISE: return "noise";
        }
    }
    return "unknown";
}

static void append_formula(char *buf, size_t *len, uint8_t *cmd, bool do_single, bool do_multiply, bool do_mix, bool with_alpha, bool only_alpha, bool opt_alpha) {
    if (do_single) {
        append_str(buf, len, shader_item_to_str(cmd[only_alpha * 4 + 3], with_alpha, only_alpha, opt_alpha, false));
    } else if (do_multiply) {
        append_str(buf, len, shader_item_to_str(cmd[only_alpha * 4 + 0], with_alpha, only_alpha, opt_alpha, false));
        append_str(buf, len, " * ");
        append_str(buf, len, shader_item_to_str(cmd[only_alpha * 4 + 2], with_alpha, only_alpha, opt_alpha, true));
    } else if (do_mix) {
        append_str(buf, len, "mix(");
        append_str(buf, len, shader_item_to_str(cmd[only_alpha * 4 + 1], with_alpha, only_alpha, opt_alpha, false));
        append_str(buf, len, ", ");
        append_str(buf, len, shader_item_to_str(cmd[only_alpha * 4 + 0], with_alpha, only_alpha, opt_alpha, false));
        append_str(buf, len, ", ");
        append_str(buf, len, shader_item_to_str(cmd[only_alpha * 4 + 2], with_alpha, only_alpha, opt_alpha, true));
        append_str(buf, len, ")");
    } else {
        append_str(buf, len, "(");
        append_str(buf, len, shader_item_to_str(cmd[only_alpha * 4 + 0], with_alpha, only_alpha, opt_alpha, false));
        append_str(buf, len, " - ");
        append_str(buf, len, shader_item_to_str(cmd[only_alpha * 4 + 1], with_alpha, only_alpha, opt_alpha, false));
        append_str(buf, len, ") * ");
        append_str(buf, len, shader_item_to_str(cmd[only_alpha * 4 + 2], with_alpha, only_alpha, opt_alpha, true));
        append_str(buf, len, " + ");
        append_str(buf, len, shader_item_to_str(cmd[only_alpha * 4 + 3], with_alpha, only_alpha, opt_alpha, false));
    }
}

static uint64_t fnv1a(const char *a, size_t n) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < n; i++) { h ^= (uint8_t)a[i]; h *= 0x100000001b3ull; }
    return h;
}

/* SPIR-V for one stage: from the disk cache (keyed by the source text), else compiled and stored. */
static VkShaderModule make_module(int fragment, const char *src, size_t len) {
    char path[SYS_MAX_PATH];
    const uint64_t h = fnv1a(src, len) ^ (fragment ? 0x5a5a5a5a5a5a5a5aull : 0);
    snprintf(path, sizeof path, "%s/spvcache/%016llx.spv", sys_user_path(), (unsigned long long)h);
    uint32_t *words = NULL;
    size_t count = 0;
    FILE *f = fopen(path, "rb");
    if (f) {
        fseek(f, 0, SEEK_END);
        long sz = ftell(f);
        fseek(f, 0, SEEK_SET);
        if (sz > 0 && (sz % 4) == 0) {
            words = malloc(sz);
            if (fread(words, 1, sz, f) == (size_t)sz && words[0] == 0x07230203u) count = sz / 4;
            else { free(words); words = NULL; }
        }
        fclose(f);
    }
    if (!words) {
        if (!ps5_spirv_compile(fragment, src, &words, &count)) sys_fatal("Vulkan: shader compilation failed (see sm64-log.txt)");
        char dir[SYS_MAX_PATH];
        snprintf(dir, sizeof dir, "%s/spvcache", sys_user_path());
        mkdir(dir, 0777);
        if ((f = fopen(path, "wb"))) { fwrite(words, 4, count, f); fclose(f); }
    }
    VkShaderModuleCreateInfo ci = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
    ci.codeSize = count * 4;
    ci.pCode = words;
    VkShaderModule m;
    VKCHECK(pvkCreateShaderModule(s.dev, &ci, NULL, &m));
    free(words);
    return m;
}

static struct ShaderProgram *gfx_vk_create_and_load_new_shader(struct ColorCombiner *cc) {
    struct CCFeatures ccf = { 0 };
    gfx_cc_get_features(cc, &ccf);

    const bool opt_alpha = cc->cm.use_alpha;
    const bool opt_fog = cc->cm.use_fog;
    const bool opt_texture_edge = cc->cm.texture_edge;
    const bool opt_2cycle = cc->cm.use_2cycle;
    const bool opt_light_map = cc->cm.light_map;
    const bool world_geometry = cc->cm.world_geometry;
    const bool opt_dither = cc->cm.use_dither;

    static char vs_buf[16384], fs_buf[16384];
    size_t vs_len = 0, fs_len = 0;
    size_t num_floats = 4;
    int loc = 1;

    /* vertex shader */
    append_line(vs_buf, &vs_len, "#version 450");
    append_line(vs_buf, &vs_len, "layout(location = 0) in vec4 aVtxPos;");
    for (int t = 0; t < 2; t++) {
        if (ccf.used_textures[t]) {
            vs_len += sprintf(vs_buf + vs_len, "layout(location = %d) in vec2 aTexCoord%d;\n", loc++, t);
            vs_len += sprintf(vs_buf + vs_len, "layout(location = %d) out vec2 vTexCoord%d;\n", t, t);
            num_floats += 2;
        }
    }
    if (opt_fog) {
        vs_len += sprintf(vs_buf + vs_len, "layout(location = %d) in vec4 aFog;\nlayout(location = 2) out vec4 vFog;\n", loc++);
        num_floats += 4;
    }
    if (opt_light_map) {
        vs_len += sprintf(vs_buf + vs_len, "layout(location = %d) in vec2 aLightMap;\nlayout(location = 3) out vec2 vLightMap;\n", loc++);
        num_floats += 2;
    }
    for (int i = 0; i < ccf.num_inputs; i++) {
        vs_len += sprintf(vs_buf + vs_len, "layout(location = %d) in vec%d aInput%d;\n", loc++, opt_alpha ? 4 : 3, i + 1);
        vs_len += sprintf(vs_buf + vs_len, "layout(location = %d) out vec%d vInput%d;\n", 4 + i, opt_alpha ? 4 : 3, i + 1);
        num_floats += opt_alpha ? 4 : 3;
    }
    append_line(vs_buf, &vs_len, "void main() {");
    for (int t = 0; t < 2; t++) {
        if (ccf.used_textures[t]) vs_len += sprintf(vs_buf + vs_len, "vTexCoord%d = aTexCoord%d;\n", t, t);
    }
    if (opt_fog) append_line(vs_buf, &vs_len, "vFog = aFog;");
    if (opt_light_map) append_line(vs_buf, &vs_len, "vLightMap = aLightMap;");
    for (int i = 0; i < ccf.num_inputs; i++) vs_len += sprintf(vs_buf + vs_len, "vInput%d = aInput%d;\n", i + 1, i + 1);
    append_line(vs_buf, &vs_len, "gl_Position = aVtxPos;");
    append_line(vs_buf, &vs_len, "}");

    /* fragment shader: the OpenGL backend's, with its uniforms in push constants */
    append_line(fs_buf, &fs_len, "#version 450");
    fs_len += sprintf(fs_buf + fs_len,
        "layout(push_constant) uniform PC { vec2 tex0Size; vec2 tex1Size; vec4 lightmap; float frameCount; int filt;"
        " int tex0Filter; int tex1Filter; int flags[%d]; float flagValues[%d]; } pc;\n", SHADER_FLAG_MAX, SHADER_FLAG_MAX);
    append_line(fs_buf, &fs_len, "#define uTex0Size pc.tex0Size");
    append_line(fs_buf, &fs_len, "#define uTex1Size pc.tex1Size");
    append_line(fs_buf, &fs_len, "#define uTex0Filter (pc.tex0Filter != 0)");
    append_line(fs_buf, &fs_len, "#define uTex1Filter (pc.tex1Filter != 0)");
    append_line(fs_buf, &fs_len, "#define uFrameCount pc.frameCount");
    append_line(fs_buf, &fs_len, "#define uLightmapColor pc.lightmap.rgb");
    append_line(fs_buf, &fs_len, "#define uShaderFlags pc.flags");
    append_line(fs_buf, &fs_len, "#define uShaderFlagValues pc.flagValues");
    append_line(fs_buf, &fs_len, "#define uFilter pc.filt");
    append_line(fs_buf, &fs_len, "layout(location = 0) out vec4 outColor;");
    for (int t = 0; t < 2; t++) {
        if (ccf.used_textures[t]) {
            fs_len += sprintf(fs_buf + fs_len, "layout(location = %d) in vec2 vTexCoord%d;\n", t, t);
            fs_len += sprintf(fs_buf + fs_len, "layout(set = 0, binding = %d) uniform sampler2D uTex%d;\n", t, t);
        }
    }
    if (opt_fog) append_line(fs_buf, &fs_len, "layout(location = 2) in vec4 vFog;");
    if (opt_light_map) append_line(fs_buf, &fs_len, "layout(location = 3) in vec2 vLightMap;");
    for (int i = 0; i < ccf.num_inputs; i++)
        fs_len += sprintf(fs_buf + fs_len, "layout(location = %d) in vec%d vInput%d;\n", 4 + i, opt_alpha ? 4 : 3, i + 1);

    if (ccf.used_textures[0] || ccf.used_textures[1]) {
        append_line(fs_buf, &fs_len, "#define TEX_OFFSET(off) texture(tex, texCoord - (off)/texSize)");
        append_line(fs_buf, &fs_len, "vec4 filter3point(in sampler2D tex, in vec2 texCoord, in vec2 texSize) {");
        append_line(fs_buf, &fs_len, "    vec2 offset = fract(texCoord*texSize - vec2(0.5));");
        append_line(fs_buf, &fs_len, "    offset -= step(1.0, offset.x + offset.y);");
        append_line(fs_buf, &fs_len, "    vec4 c0 = TEX_OFFSET(offset);");
        append_line(fs_buf, &fs_len, "    vec4 c1 = TEX_OFFSET(vec2(offset.x - sign(offset.x), offset.y));");
        append_line(fs_buf, &fs_len, "    vec4 c2 = TEX_OFFSET(vec2(offset.x, offset.y - sign(offset.y)));");
        append_line(fs_buf, &fs_len, "    return c0 + abs(offset.x)*(c1-c0) + abs(offset.y)*(c2-c0);");
        append_line(fs_buf, &fs_len, "}");
        append_line(fs_buf, &fs_len, "vec4 sampleTex(in sampler2D tex, in vec2 uv, in vec2 texSize, in bool dofilter, in int filt) {");
        append_line(fs_buf, &fs_len, "    if (dofilter && filt == 2) return filter3point(tex, uv, texSize);");
        append_line(fs_buf, &fs_len, "    return texture(tex, uv);");
        append_line(fs_buf, &fs_len, "}");
    }
    if (world_geometry) {
        append_line(fs_buf, &fs_len, "float dither4x4(vec2 position, float brightness) {");
        append_line(fs_buf, &fs_len, "    const float lim[16] = float[16](0.0625, 0.5625, 0.1875, 0.6875, 0.8125, 0.3125, 0.9375, 0.4375,");
        append_line(fs_buf, &fs_len, "                                    0.25, 0.75, 0.125, 0.625, 1.0, 0.5, 0.875, 0.375);");
        append_line(fs_buf, &fs_len, "    int x = int(mod(position.x, 4.0));");
        append_line(fs_buf, &fs_len, "    int y = int(mod(position.y, 4.0));");
        append_line(fs_buf, &fs_len, "    return brightness < lim[x + y * 4] ? 0.0 : 1.0;");
        append_line(fs_buf, &fs_len, "}");
        append_line(fs_buf, &fs_len, "vec3 rgb2hsv(vec3 c) {");
        append_line(fs_buf, &fs_len, "    vec4 K = vec4(0.0, -1.0/3.0, 2.0/3.0, -1.0);");
        append_line(fs_buf, &fs_len, "    vec4 p = mix(vec4(c.bg, K.wz), vec4(c.gb, K.xy), step(c.b, c.g));");
        append_line(fs_buf, &fs_len, "    vec4 q = mix(vec4(p.xyw, c.r), vec4(c.r, p.yzx), step(p.x, c.r));");
        append_line(fs_buf, &fs_len, "    float d = q.x - min(q.w, q.y);");
        append_line(fs_buf, &fs_len, "    float e = 1.0e-10;");
        append_line(fs_buf, &fs_len, "    return vec3(abs(q.z + (q.w - q.y) / (6.0 * d + e)), d / (q.x + e), q.x);");
        append_line(fs_buf, &fs_len, "}");
        append_line(fs_buf, &fs_len, "vec3 hsv2rgb(vec3 c) {");
        append_line(fs_buf, &fs_len, "    vec3 p = abs(fract(c.xxx + vec3(0.0, 2.0/3.0, 1.0/3.0)) * 6.0 - 3.0);");
        append_line(fs_buf, &fs_len, "    return c.z * mix(vec3(1.0), clamp(p - 1.0, 0.0, 1.0), c.y);");
        append_line(fs_buf, &fs_len, "}");
    }
    if ((opt_alpha && opt_dither) || ccf.do_noise) {
        append_line(fs_buf, &fs_len, "float random(in vec3 value) {");
        append_line(fs_buf, &fs_len, "    float r = dot(sin(value), vec3(12.9898, 78.233, 37.719));");
        append_line(fs_buf, &fs_len, "    return fract(sin(r) * 143758.5453);");
        append_line(fs_buf, &fs_len, "}");
    }

    append_line(fs_buf, &fs_len, "void main() {");
    if ((opt_alpha && opt_dither) || ccf.do_noise)
        append_line(fs_buf, &fs_len, "float noise = floor(random(floor(vec3(gl_FragCoord.xy, uFrameCount))) + 0.5);");
    if (ccf.used_textures[0])
        append_line(fs_buf, &fs_len, "vec4 texVal0 = sampleTex(uTex0, vTexCoord0, uTex0Size, uTex0Filter, uFilter);");
    if (ccf.used_textures[1]) {
        if (opt_light_map) {
            append_line(fs_buf, &fs_len, "vec4 texVal1 = sampleTex(uTex1, vLightMap, uTex1Size, uTex1Filter, uFilter);");
            append_line(fs_buf, &fs_len, "texVal0.rgb *= uLightmapColor.rgb;");
            append_line(fs_buf, &fs_len, "texVal1.rgb = texVal1.rgb * texVal1.rgb + texVal1.rgb;");
        } else {
            append_line(fs_buf, &fs_len, "vec4 texVal1 = sampleTex(uTex1, vTexCoord1, uTex1Size, uTex1Filter, uFilter);");
        }
    }
    append_str(fs_buf, &fs_len, opt_alpha ? "vec4 texel = " : "vec3 texel = ");
    for (int i = 0; i < (opt_2cycle + 1); i++) {
        uint8_t *cmd = &cc->shader_commands[i * 8];
        if (!ccf.color_alpha_same[i] && opt_alpha) {
            append_str(fs_buf, &fs_len, "vec4(");
            append_formula(fs_buf, &fs_len, cmd, ccf.do_single[i * 2 + 0], ccf.do_multiply[i * 2 + 0], ccf.do_mix[i * 2 + 0], false, false, true);
            append_str(fs_buf, &fs_len, ", ");
            append_formula(fs_buf, &fs_len, cmd, ccf.do_single[i * 2 + 1], ccf.do_multiply[i * 2 + 1], ccf.do_mix[i * 2 + 1], true, true, true);
            append_str(fs_buf, &fs_len, ")");
        } else {
            append_formula(fs_buf, &fs_len, cmd, ccf.do_single[i * 2 + 0], ccf.do_multiply[i * 2 + 0], ccf.do_mix[i * 2 + 0], opt_alpha, false, opt_alpha);
        }
        append_line(fs_buf, &fs_len, ";");
        if (i == 0 && opt_2cycle) append_str(fs_buf, &fs_len, "texel = ");
    }
    if (opt_texture_edge && opt_alpha) append_line(fs_buf, &fs_len, "if (texel.a > 0.3) texel.a = 1.0; else discard;");
    if (world_geometry) {
        append_line(fs_buf, &fs_len, "if (uShaderFlags[0] == 1) { vec3 hsv = rgb2hsv(texel.rgb); hsv.x = fract(hsv.x + uShaderFlagValues[0]); texel.rgb = hsv2rgb(hsv); }");
        append_line(fs_buf, &fs_len, "if (uShaderFlags[1] == 1) { const vec3 w = vec3(0.2125, 0.7154, 0.0721); vec3 intensity = vec3(dot(texel.rgb, w)); texel.rgb = mix(intensity, texel.rgb, uShaderFlagValues[1]); }");
        append_line(fs_buf, &fs_len, "if (uShaderFlags[2] == 1) { texel.rgb *= uShaderFlagValues[2]; }");
        append_line(fs_buf, &fs_len, "if (uShaderFlags[3] == 1) { texel.rgb = 0.5 + uShaderFlagValues[3] * (texel.rgb - 0.5); }");
        append_line(fs_buf, &fs_len, "if (uShaderFlags[4] == 1) { texel.rgb = texel.rgb + (uShaderFlagValues[4] - 2.0) * texel.rgb + texel.rgb; }");
        append_line(fs_buf, &fs_len, "if (uShaderFlags[5] == 1) { texel.rgb *= dither4x4(gl_FragCoord.xy, dot(texel.rgb, vec3(0.299, 0.587, 0.114))); }");
        append_line(fs_buf, &fs_len, "if (uShaderFlags[6] == 1) { float levels = float(int(max(1.0, uShaderFlagValues[6]))); texel.rgb = floor(texel.rgb * levels) / levels; }");
        append_line(fs_buf, &fs_len, "if (uShaderFlags[7] == 1) { float scan = sin(gl_FragCoord.y * 1.5) * 0.04; texel.rgb -= scan * uShaderFlagValues[7]; }");
    }
    if (opt_fog) {
        if (opt_alpha) append_line(fs_buf, &fs_len, "texel = vec4(mix(texel.rgb, vFog.rgb, vFog.a), texel.a);");
        else append_line(fs_buf, &fs_len, "texel = mix(texel, vFog.rgb, vFog.a);");
    }
    if (opt_alpha && opt_dither) append_line(fs_buf, &fs_len, "texel.a *= noise;");
    append_line(fs_buf, &fs_len, opt_alpha ? "outColor = texel;" : "outColor = vec4(texel, 1.0);");
    append_line(fs_buf, &fs_len, "}");
    vs_buf[vs_len] = '\0';
    fs_buf[fs_len] = '\0';

    struct ShaderProgram *prg = &shader_program_pool[shader_program_pool_index];
    shader_program_pool_index = (shader_program_pool_index + 1) % CC_MAX_SHADERS;
    if (shader_program_pool_size < CC_MAX_SHADERS) {
        shader_program_pool_size++;
    } else {
        /* the pool wrapped: this slot's old program may still be used by frames in flight */
        struct Deferred d = { 0 };
        for (int i = 0; i < 16; i++) if (prg->pipes[i]) { d.pipe = prg->pipes[i]; defer(d); d.pipe = VK_NULL_HANDLE; }
        d.mod = prg->vs; defer(d); d.mod = prg->fs; defer(d);
        if (cur_prg == prg) { cur_prg = NULL; cur_pipe = VK_NULL_HANDLE; }
    }
    memset(prg, 0, sizeof *prg);

    size_t cnt = 0;
    prg->attrib_sizes[cnt++] = 4;
    for (int t = 0; t < 2; t++) if (ccf.used_textures[t]) prg->attrib_sizes[cnt++] = 2;
    if (opt_fog) prg->attrib_sizes[cnt++] = 4;
    if (opt_light_map) prg->attrib_sizes[cnt++] = 2;
    for (int i = 0; i < ccf.num_inputs; i++) prg->attrib_sizes[cnt++] = opt_alpha ? 4 : 3;

    prg->hash = cc->hash;
    prg->num_inputs = ccf.num_inputs;
    prg->used_textures[0] = ccf.used_textures[0];
    prg->used_textures[1] = ccf.used_textures[1];
    prg->num_floats = num_floats;
    prg->num_attribs = cnt;
    prg->used_noise = (opt_alpha && opt_dither) || ccf.do_noise;
    prg->used_lightmap = opt_light_map;
    prg->world_geometry = world_geometry;
    prg->vs = make_module(0, vs_buf, vs_len);
    prg->fs = make_module(1, fs_buf, fs_len);

    cur_prg = prg;
    cur_pipe = VK_NULL_HANDLE;
    return prg;
}

static VkPipeline get_pipeline(struct ShaderProgram *prg) {
    const int key = (st_depth_test ? 1 : 0) | (st_depth_mask ? 2 : 0) | (st_decal ? 4 : 0) | (st_alpha ? 8 : 0);
    if (prg->pipes[key]) return prg->pipes[key];

    VkPipelineShaderStageCreateInfo stages[2] = {
        { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_VERTEX_BIT, prg->vs, "main", NULL },
        { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_FRAGMENT_BIT, prg->fs, "main", NULL },
    };
    VkVertexInputBindingDescription bind = { 0, prg->num_floats * sizeof(float), VK_VERTEX_INPUT_RATE_VERTEX };
    VkVertexInputAttributeDescription attrs[7];
    uint32_t pos = 0;
    static const VkFormat fmts[5] = { VK_FORMAT_UNDEFINED, VK_FORMAT_R32_SFLOAT, VK_FORMAT_R32G32_SFLOAT, VK_FORMAT_R32G32B32_SFLOAT, VK_FORMAT_R32G32B32A32_SFLOAT };
    for (int i = 0; i < prg->num_attribs; i++) {
        attrs[i].location = i;
        attrs[i].binding = 0;
        attrs[i].format = fmts[prg->attrib_sizes[i]];
        attrs[i].offset = pos * sizeof(float);
        pos += prg->attrib_sizes[i];
    }
    VkPipelineVertexInputStateCreateInfo vi = { VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
    vi.vertexBindingDescriptionCount = 1; vi.pVertexBindingDescriptions = &bind;
    vi.vertexAttributeDescriptionCount = prg->num_attribs; vi.pVertexAttributeDescriptions = attrs;
    VkPipelineInputAssemblyStateCreateInfo ia = { VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo vp = { VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
    vp.viewportCount = 1; vp.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rs = { VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = VK_CULL_MODE_NONE;
    rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    rs.lineWidth = 1.0f;
    if (st_decal) {
        /* glPolygonOffset(-2, -2) */
        rs.depthBiasEnable = VK_TRUE;
        rs.depthBiasConstantFactor = -2.0f;
        rs.depthBiasSlopeFactor = -2.0f;
    }
    VkPipelineMultisampleStateCreateInfo ms = { VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineDepthStencilStateCreateInfo ds = { VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO };
    ds.depthTestEnable = st_depth_test;
    ds.depthWriteEnable = st_depth_test && st_depth_mask;
    ds.depthCompareOp = VK_COMPARE_OP_LESS_OR_EQUAL;
    VkPipelineColorBlendAttachmentState cba = { 0 };
    cba.colorWriteMask = 0xF;
    if (st_alpha) {
        cba.blendEnable = VK_TRUE;
        cba.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
        cba.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        cba.colorBlendOp = VK_BLEND_OP_ADD;
        cba.srcAlphaBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
        cba.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        cba.alphaBlendOp = VK_BLEND_OP_ADD;
    }
    VkPipelineColorBlendStateCreateInfo cb = { VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
    cb.attachmentCount = 1; cb.pAttachments = &cba;
    static const VkDynamicState dyn[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    VkPipelineDynamicStateCreateInfo dy = { VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
    dy.dynamicStateCount = 2; dy.pDynamicStates = dyn;
    VkPipelineRenderingCreateInfo ri = { VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO };
    ri.colorAttachmentCount = 1;
    ri.pColorAttachmentFormats = &s.swap_format;
    ri.depthAttachmentFormat = s.depth_format;
    VkGraphicsPipelineCreateInfo gp = { VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
    gp.pNext = &ri;
    gp.stageCount = 2; gp.pStages = stages;
    gp.pVertexInputState = &vi; gp.pInputAssemblyState = &ia; gp.pViewportState = &vp;
    gp.pRasterizationState = &rs; gp.pMultisampleState = &ms; gp.pDepthStencilState = &ds;
    gp.pColorBlendState = &cb; gp.pDynamicState = &dy; gp.layout = s.layout;
    VKCHECK(pvkCreateGraphicsPipelines(s.dev, s.pcache, 1, &gp, NULL, &prg->pipes[key]));
    return prg->pipes[key];
}

static bool gfx_vk_z_is_from_0_to_1(void) { return true; }

static void gfx_vk_unload_shader(struct ShaderProgram *old_prg) {
    if (old_prg == NULL || old_prg == cur_prg) { cur_prg = NULL; cur_pipe = VK_NULL_HANDLE; }
}

static void gfx_vk_load_shader(struct ShaderProgram *new_prg) {
    if (cur_prg != new_prg) cur_pipe = VK_NULL_HANDLE;
    cur_prg = new_prg;
}

static struct ShaderProgram *gfx_vk_lookup_shader(struct ColorCombiner *cc) {
    for (size_t i = 0; i < shader_program_pool_size; i++)
        if (shader_program_pool[i].hash == cc->hash) return &shader_program_pool[i];
    return NULL;
}

static void gfx_vk_shader_get_info(struct ShaderProgram *prg, uint8_t *num_inputs, bool used_textures[2]) {
    *num_inputs = prg->num_inputs;
    used_textures[0] = prg->used_textures[0];
    used_textures[1] = prg->used_textures[1];
}

/* ------------------------------------------------------------------ textures */
static uint32_t gfx_vk_new_texture(void) {
    if (num_textures >= tex_cache_size) {
        tex_cache_size += 512;
        tex_cache = realloc(tex_cache, sizeof(struct VkTex) * tex_cache_size);
        if (!tex_cache) sys_fatal("out of memory allocating texture cache");
        memset(tex_cache + num_textures, 0, sizeof(struct VkTex) * (tex_cache_size - num_textures));
    }
    tex_cache[num_textures].mem.block = -1;
    return num_textures++;
}

static void gfx_vk_select_texture(int tile, uint32_t texture_id) {
    tex_bound[tile] = (int)texture_id;
    cur_tile = tile;
}

static void image_barrier(VkCommandBuffer cb, VkImage img, VkImageAspectFlags aspect, VkImageLayout from, VkImageLayout to,
                          VkPipelineStageFlags src, VkAccessFlags srca, VkPipelineStageFlags dst, VkAccessFlags dsta) {
    VkImageMemoryBarrier b = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
    b.srcAccessMask = srca; b.dstAccessMask = dsta;
    b.oldLayout = from; b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img;
    b.subresourceRange.aspectMask = aspect;
    b.subresourceRange.levelCount = 1;
    b.subresourceRange.layerCount = 1;
    pvkCmdPipelineBarrier(cb, src, dst, 0, 0, NULL, 0, NULL, 1, &b);
}

static void begin_up(struct Frame *f) {
    if (f->up_used) return;
    VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    VKCHECK(pvkBeginCommandBuffer(f->up, &bi));
    f->up_used = true;
}

/* Outside a frame (or with the frame's staging ring full) uploads go through at once. */
static void flush_up_now(void) {
    struct Frame *f = &s.fr[s.cur];
    if (!f->up_used) return;
    VKCHECK(pvkEndCommandBuffer(f->up));
    VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
    si.commandBufferCount = 1; si.pCommandBuffers = &f->up;
    VKCHECK(pvkQueueSubmit(s.queue, 1, &si, VK_NULL_HANDLE));
    VKCHECK(pvkQueueWaitIdle(s.queue));
    f->up_used = false;
    f->soff = 0;
}

static void upload_rgba(struct VkTex *t, const uint8_t *rgba, int width, int height) {
    if (t->img) {
        struct Deferred d = { t->img, t->view, t->mem, VK_NULL_HANDLE, VK_NULL_HANDLE };
        if (s.in_frame) defer(d);
        else { pvkDeviceWaitIdle(s.dev); pvkDestroyImageView(s.dev, d.view, NULL); pvkDestroyImage(s.dev, d.img, NULL); free_range(d.mem); }
        t->img = VK_NULL_HANDLE; t->view = VK_NULL_HANDLE; t->mem.block = -1;
    }
    VkImageCreateInfo ii = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
    ii.imageType = VK_IMAGE_TYPE_2D;
    ii.format = VK_FORMAT_R8G8B8A8_UNORM;
    ii.extent.width = width; ii.extent.height = height; ii.extent.depth = 1;
    ii.mipLevels = 1; ii.arrayLayers = 1; ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    VKCHECK(pvkCreateImage(s.dev, &ii, NULL, &t->img));
    VkMemoryRequirements req;
    pvkGetImageMemoryRequirements(s.dev, t->img, &req);
    t->mem = dev_alloc(req);
    VKCHECK(pvkBindImageMemory(s.dev, t->img, s.blocks[t->mem.block]->mem, t->mem.off));
    VkImageViewCreateInfo vi = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
    vi.image = t->img; vi.viewType = VK_IMAGE_VIEW_TYPE_2D; vi.format = ii.format;
    vi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    vi.subresourceRange.levelCount = 1; vi.subresourceRange.layerCount = 1;
    VKCHECK(pvkCreateImageView(s.dev, &vi, NULL, &t->view));

    const uint32_t bytes = (uint32_t)width * height * 4;
    struct Frame *f = &s.fr[s.cur];
    /* between frames this slot's last submission may still read its staging ring and command buffers */
    if (!s.in_frame && f->fence) VKCHECK(pvkWaitForFences(s.dev, 1, &f->fence, VK_TRUE, UINT64_MAX));
    if (bytes > STAGE_RING) sys_fatal("Vulkan: texture of %dx%d", width, height);
    uint32_t off = (f->soff + 15) & ~15u;
    if (off + bytes > STAGE_RING) {
        if (s.in_frame) VKLOG("staging ring full (frame %u): uploading at once\n", s.frame_count);
        flush_up_now();
        off = 0;
    }
    memcpy(f->smap + off, rgba, bytes);
    st_uploads++;
    st_up_bytes += bytes;
    f->soff = off + bytes;
    begin_up(f);
    image_barrier(f->up, t->img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                  VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
    VkBufferImageCopy c = { 0 };
    c.bufferOffset = off;
    c.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    c.imageSubresource.layerCount = 1;
    c.imageExtent = ii.extent;
    pvkCmdCopyBufferToImage(f->up, f->sbuf, t->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
    image_barrier(f->up, t->img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                  VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
    if (!s.in_frame) flush_up_now();
    t->size[0] = width;
    t->size[1] = height;
}

static void gfx_vk_upload_texture(const uint8_t *rgba32_buf, int width, int height) {
    if (tex_bound[cur_tile] < 0 || width <= 0 || height <= 0) return;
    upload_rgba(&tex_cache[tex_bound[cur_tile]], rgba32_buf, width, height);
}

static uint8_t cm_index(uint32_t val) {
    if (val & G_TX_CLAMP) return 2;
    return (val & G_TX_MIRROR) ? 1 : 0;
}

static void gfx_vk_set_sampler_parameters(int tile, bool linear_filter, uint32_t cms, uint32_t cmt) {
    cur_tile = tile;
    if (tex_bound[tile] < 0) return;
    struct VkTex *t = &tex_cache[tex_bound[tile]];
    t->filter = linear_filter;
    t->samp = (linear_filter ? 9 : 0) + cm_index(cms) * 3 + cm_index(cmt);
}

static void gfx_vk_set_depth_test(bool v) { if (st_depth_test != v) { st_depth_test = v; cur_pipe = VK_NULL_HANDLE; } }
static void gfx_vk_set_depth_mask(bool v) { if (st_depth_mask != v) { st_depth_mask = v; cur_pipe = VK_NULL_HANDLE; } }
static void gfx_vk_set_zmode_decal(bool v) { if (st_decal != v) { st_decal = v; cur_pipe = VK_NULL_HANDLE; } }
static void gfx_vk_set_use_alpha(bool v) { if (st_alpha != v) { st_alpha = v; cur_pipe = VK_NULL_HANDLE; } }

/* gfx_pc.c's rectangles are OpenGL's (origin bottom left); the viewport is flipped (negative height) so clip space
 * is OpenGL's too. */
static void gfx_vk_set_viewport(int x, int y, int width, int height) {
    if (!s.in_frame) return;
    VkViewport v = { (float)x, (float)((int)s.extent.height - y), (float)width, (float)-height, 0.0f, 1.0f };
    pvkCmdSetViewport(s.fr[s.cur].cmd, 0, 1, &v);
}

static void gfx_vk_set_scissor(int x, int y, int width, int height) {
    if (!s.in_frame) return;
    int top = (int)s.extent.height - y - height;
    int left = x;
    if (left < 0) { width += left; left = 0; }
    if (top < 0) { height += top; top = 0; }
    if (width < 0) width = 0;
    if (height < 0) height = 0;
    VkRect2D r = { { left, top }, { (uint32_t)width, (uint32_t)height } };
    pvkCmdSetScissor(s.fr[s.cur].cmd, 0, 1, &r);
}

static void gfx_vk_draw_triangles(float buf_vbo[], size_t buf_vbo_len, size_t buf_vbo_num_tris) {
    if (!s.in_frame || !cur_prg || buf_vbo_num_tris == 0) return;
    struct Frame *f = &s.fr[s.cur];
    const uint32_t bytes = (uint32_t)(buf_vbo_len * sizeof(float));
    if (f->voff + bytes > VTX_RING) {
        static uint32_t warned;
        if (warned != s.frame_count) { VKLOG("vertex ring full in frame %u\n", s.frame_count); warned = s.frame_count; }
        return;
    }
    memcpy(f->vmap + f->voff, buf_vbo, bytes);
    VkCommandBuffer cb = f->cmd;

    if (!cur_pipe) {
        cur_pipe = get_pipeline(cur_prg);
        pvkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, cur_pipe);
    }

    VkDescriptorImageInfo img[2];
    VkWriteDescriptorSet w[2];
    uint32_t nw = 0;
    for (int t = 0; t < 2; t++) {
        pc.tex_size[t][0] = pc.tex_size[t][1] = 1.0f;
        pc.tex_filter[t] = 0;
        if (!cur_prg->used_textures[t]) continue;
        struct VkTex *tx = (tex_bound[t] >= 0 && tex_cache[tex_bound[t]].img) ? &tex_cache[tex_bound[t]] : &s.white;
        pc.tex_size[t][0] = tx->size[0];
        pc.tex_size[t][1] = tx->size[1];
        pc.tex_filter[t] = tx->filter;
        img[nw].sampler = s.samplers[tx->samp];
        img[nw].imageView = tx->view;
        img[nw].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        memset(&w[nw], 0, sizeof w[nw]);
        w[nw].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        w[nw].dstBinding = t;
        w[nw].descriptorCount = 1;
        w[nw].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        w[nw].pImageInfo = &img[nw];
        nw++;
    }
    if (nw) pvkCmdPushDescriptorSetKHR(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, s.layout, 0, nw, w);

    pc.frame_count = (float)s.frame_count;
    pc.filter = configFiltering;
    pc.lightmap[0] = gVertexColor[0] / 255.0f;
    pc.lightmap[1] = gVertexColor[1] / 255.0f;
    pc.lightmap[2] = gVertexColor[2] / 255.0f;
    for (int i = 0; i < SHADER_FLAG_MAX; i++) { pc.flags[i] = gShaderFlags[i]; pc.flag_values[i] = gShaderFlagValues[i]; }
    pvkCmdPushConstants(cb, s.layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof pc, &pc);

    VkDeviceSize off = f->voff;
    pvkCmdBindVertexBuffers(cb, 0, 1, &f->vbuf, &off);
    pvkCmdDraw(cb, (uint32_t)(3 * buf_vbo_num_tris), 1, 0, 0);
    st_draws++;
    f->voff = (f->voff + bytes + 15) & ~15u;
}

/* ------------------------------------------------------------------ init */
static void create_swapchain(void) {
    VkSurfaceCapabilitiesKHR caps;
    VKCHECK(pvkGetPhysicalDeviceSurfaceCapabilitiesKHR(s.pd, s.surface, &caps));
    uint32_t nf = 0;
    pvkGetPhysicalDeviceSurfaceFormatsKHR(s.pd, s.surface, &nf, NULL);
    VkSurfaceFormatKHR fmts[32];
    if (nf > 32) nf = 32;
    pvkGetPhysicalDeviceSurfaceFormatsKHR(s.pd, s.surface, &nf, fmts);
    VkSurfaceFormatKHR pick = fmts[0];
    for (uint32_t i = 0; i < nf; i++)
        if (fmts[i].format == VK_FORMAT_B8G8R8A8_UNORM || fmts[i].format == VK_FORMAT_R8G8B8A8_UNORM) { pick = fmts[i]; break; }
    s.swap_format = pick.format;
    s.extent = caps.currentExtent;
    if (s.extent.width == 0xFFFFFFFFu) { s.extent.width = 1920; s.extent.height = 1080; }
    uint32_t count = caps.minImageCount + 1;
    if (caps.maxImageCount && count > caps.maxImageCount) count = caps.maxImageCount;
    if (count > MAX_SWAP) count = MAX_SWAP;
    VkSwapchainCreateInfoKHR ci = { VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR };
    ci.surface = s.surface;
    ci.minImageCount = count;
    ci.imageFormat = pick.format;
    ci.imageColorSpace = pick.colorSpace;
    ci.imageExtent = s.extent;
    ci.imageArrayLayers = 1;
    ci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    if (caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) ci.imageUsage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;   /* screenshots */
    s.can_shot = (ci.imageUsage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) != 0;
    ci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ci.preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    ci.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    ci.presentMode = VK_PRESENT_MODE_FIFO_KHR;
    ci.clipped = VK_TRUE;
    VKCHECK(pvkCreateSwapchainKHR(s.dev, &ci, NULL, &s.swapchain));
    s.nswap = 0;
    pvkGetSwapchainImagesKHR(s.dev, s.swapchain, &s.nswap, NULL);
    if (s.nswap > MAX_SWAP) s.nswap = MAX_SWAP;
    pvkGetSwapchainImagesKHR(s.dev, s.swapchain, &s.nswap, s.swap_img);
    for (uint32_t i = 0; i < s.nswap; i++) {
        VkImageViewCreateInfo vi = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
        vi.image = s.swap_img[i]; vi.viewType = VK_IMAGE_VIEW_TYPE_2D; vi.format = s.swap_format;
        vi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        vi.subresourceRange.levelCount = 1; vi.subresourceRange.layerCount = 1;
        VKCHECK(pvkCreateImageView(s.dev, &vi, NULL, &s.swap_view[i]));
        VkSemaphoreCreateInfo si = { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
        VKCHECK(pvkCreateSemaphore(s.dev, &si, NULL, &s.rendered[i]));
    }
    /* depth */
    VkImageCreateInfo ii = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
    ii.imageType = VK_IMAGE_TYPE_2D;
    ii.format = s.depth_format;
    ii.extent.width = s.extent.width; ii.extent.height = s.extent.height; ii.extent.depth = 1;
    ii.mipLevels = 1; ii.arrayLayers = 1; ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    VKCHECK(pvkCreateImage(s.dev, &ii, NULL, &s.depth_img));
    VkMemoryRequirements req;
    pvkGetImageMemoryRequirements(s.dev, s.depth_img, &req);
    VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, req.size, find_mem_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) };
    VkDeviceMemory mem;
    VKCHECK(pvkAllocateMemory(s.dev, &ai, NULL, &mem));
    VKCHECK(pvkBindImageMemory(s.dev, s.depth_img, mem, 0));
    VkImageViewCreateInfo vi = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
    vi.image = s.depth_img; vi.viewType = VK_IMAGE_VIEW_TYPE_2D; vi.format = s.depth_format;
    vi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
    vi.subresourceRange.levelCount = 1; vi.subresourceRange.layerCount = 1;
    VKCHECK(pvkCreateImageView(s.dev, &vi, NULL, &s.depth_view));
    VKLOG("swapchain %ux%u, %u images, format %d, depth format %d\n", s.extent.width, s.extent.height, s.nswap, s.swap_format, s.depth_format);
}

static void create_display_surface(void) {
    uint32_t nd = 1;
    VkDisplayPropertiesKHR dp;
    if (pvkGetPhysicalDeviceDisplayPropertiesKHR(s.pd, &nd, &dp) < 0 || nd == 0) sys_fatal("Vulkan: no display");
    uint32_t nm = 0;
    pvkGetDisplayModePropertiesKHR(s.pd, dp.display, &nm, NULL);
    if (nm == 0) sys_fatal("Vulkan: no display mode");
    VkDisplayModePropertiesKHR modes[32];
    if (nm > 32) nm = 32;
    pvkGetDisplayModePropertiesKHR(s.pd, dp.display, &nm, modes);
    /* SM64_RES=2160 picks 4K when the output has it; default 1080p */
    const char *res = getenv("SM64_RES");
    const uint32_t want_h = res ? (uint32_t)atoi(res) : 1080;
    uint32_t pick = 0;
    for (uint32_t i = 0; i < nm; i++) {
        VKLOG("display mode %u: %ux%u @ %u mHz\n", i, modes[i].parameters.visibleRegion.width,
              modes[i].parameters.visibleRegion.height, modes[i].parameters.refreshRate);
    }
    for (uint32_t i = 0; i < nm; i++)
        if (modes[i].parameters.visibleRegion.height == want_h) { pick = i; break; }
    VkDisplaySurfaceCreateInfoKHR ci = { VK_STRUCTURE_TYPE_DISPLAY_SURFACE_CREATE_INFO_KHR };
    ci.displayMode = modes[pick].displayMode;
    ci.transform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    ci.globalAlpha = 1.0f;
    ci.alphaMode = VK_DISPLAY_PLANE_ALPHA_OPAQUE_BIT_KHR;
    ci.imageExtent = modes[pick].parameters.visibleRegion;
    VKCHECK(pvkCreateDisplayPlaneSurfaceKHR(s.inst, &ci, NULL, &s.surface));
}

static void gfx_vk_init(void) {
    PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)vk_icdGetInstanceProcAddr;
#define LOADG(n) if (!(p##n = (PFN_##n)gipa(VK_NULL_HANDLE, #n))) sys_fatal("Vulkan: no " #n);
    VK_GLOBAL(LOADG)
#undef LOADG
    VkApplicationInfo app = { VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "sm64coopdx", 1, "sm64coopdx", 1, VK_API_VERSION_1_3 };
    const char *iext[] = { VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_DISPLAY_EXTENSION_NAME };
    VkInstanceCreateInfo ic = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO };
    ic.pApplicationInfo = &app;
    ic.enabledExtensionCount = 2; ic.ppEnabledExtensionNames = iext;
    VKCHECK(pvkCreateInstance(&ic, NULL, &s.inst));
#define LOADI(n) if (!(p##n = (PFN_##n)gipa(s.inst, #n))) sys_fatal("Vulkan: no " #n);
    VK_INSTANCE(LOADI)
#undef LOADI
    uint32_t n = 1;
    VKCHECK(pvkEnumeratePhysicalDevices(s.inst, &n, &s.pd) < 0 ? VK_ERROR_INITIALIZATION_FAILED : VK_SUCCESS);
    VkPhysicalDeviceProperties props;
    pvkGetPhysicalDeviceProperties(s.pd, &props);
    VKLOG("device: %s, API %u.%u\n", props.deviceName, VK_API_VERSION_MAJOR(props.apiVersion), VK_API_VERSION_MINOR(props.apiVersion));
    pvkGetPhysicalDeviceMemoryProperties(s.pd, &s.memprops);

    create_display_surface();

    uint32_t nq = 0;
    pvkGetPhysicalDeviceQueueFamilyProperties(s.pd, &nq, NULL);
    VkQueueFamilyProperties qp[16];
    if (nq > 16) nq = 16;
    pvkGetPhysicalDeviceQueueFamilyProperties(s.pd, &nq, qp);
    s.qfam = 0;
    for (uint32_t i = 0; i < nq; i++) if (qp[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) { s.qfam = i; break; }
    VkBool32 present = VK_FALSE;
    pvkGetPhysicalDeviceSurfaceSupportKHR(s.pd, s.qfam, s.surface, &present);
    if (!present) VKLOG("queue family %u does not report present support\n", s.qfam);

    const float prio = 1.0f;
    VkDeviceQueueCreateInfo qi = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, s.qfam, 1, &prio };
    const char *dext[] = { VK_KHR_SWAPCHAIN_EXTENSION_NAME, VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME };
    VkPhysicalDeviceVulkan13Features f13 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES };
    f13.dynamicRendering = VK_TRUE;
    f13.synchronization2 = VK_FALSE;
    VkDeviceCreateInfo dc = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO };
    dc.pNext = &f13;
    dc.queueCreateInfoCount = 1; dc.pQueueCreateInfos = &qi;
    dc.enabledExtensionCount = 2; dc.ppEnabledExtensionNames = dext;
    VKCHECK(pvkCreateDevice(s.pd, &dc, NULL, &s.dev));
#define LOADD(n) if (!(p##n = (PFN_##n)pvkGetDeviceProcAddr(s.dev, #n))) sys_fatal("Vulkan: no " #n);
    VK_DEVICE(LOADD)
#undef LOADD
    pvkGetDeviceQueue(s.dev, s.qfam, 0, &s.queue);

    s.depth_format = VK_FORMAT_D32_SFLOAT;
    {
        VkFormatProperties fp;
        pvkGetPhysicalDeviceFormatProperties(s.pd, VK_FORMAT_D24_UNORM_S8_UINT, &fp);
        if (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) s.depth_format = VK_FORMAT_D24_UNORM_S8_UINT;
    }
    s.dev_local_type = find_mem_type(~0u, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    create_swapchain();

    /* samplers: [linear][wrap s][wrap t] */
    static const VkSamplerAddressMode am[3] = { VK_SAMPLER_ADDRESS_MODE_REPEAT, VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE };
    for (int i = 0; i < 18; i++) {
        VkSamplerCreateInfo sc = { VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
        sc.magFilter = sc.minFilter = (i >= 9) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
        sc.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
        sc.addressModeU = am[(i % 9) / 3];
        sc.addressModeV = am[i % 3];
        sc.addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT;
        sc.maxLod = 0.0f;
        VKCHECK(pvkCreateSampler(s.dev, &sc, NULL, &s.samplers[i]));
    }
    VkDescriptorSetLayoutBinding b[2] = {
        { 0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL },
        { 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL },
    };
    VkDescriptorSetLayoutCreateInfo dl = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
    dl.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
    dl.bindingCount = 2; dl.pBindings = b;
    VKCHECK(pvkCreateDescriptorSetLayout(s.dev, &dl, NULL, &s.dsl));
    VkPushConstantRange pr = { VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(struct PushConsts) };
    VkPipelineLayoutCreateInfo pl = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
    pl.setLayoutCount = 1; pl.pSetLayouts = &s.dsl;
    pl.pushConstantRangeCount = 1; pl.pPushConstantRanges = &pr;
    VKCHECK(pvkCreatePipelineLayout(s.dev, &pl, NULL, &s.layout));
    VkPipelineCacheCreateInfo pcc = { VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO };
    VKCHECK(pvkCreatePipelineCache(s.dev, &pcc, NULL, &s.pcache));

    for (int i = 0; i < FRAMES; i++) {
        struct Frame *f = &s.fr[i];
        VkCommandPoolCreateInfo cp = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, s.qfam };
        VKCHECK(pvkCreateCommandPool(s.dev, &cp, NULL, &f->pool));
        VkCommandBuffer cbs[2];
        VkCommandBufferAllocateInfo ca = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, f->pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 2 };
        VKCHECK(pvkAllocateCommandBuffers(s.dev, &ca, cbs));
        f->cmd = cbs[0]; f->up = cbs[1];
        VkFenceCreateInfo fc = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, NULL, VK_FENCE_CREATE_SIGNALED_BIT };
        VKCHECK(pvkCreateFence(s.dev, &fc, NULL, &f->fence));
        VkSemaphoreCreateInfo sc = { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
        VKCHECK(pvkCreateSemaphore(s.dev, &sc, NULL, &f->acquired));
        make_host_buffer(VTX_RING, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, &f->vbuf, &f->vmap);
        make_host_buffer(STAGE_RING, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, &f->sbuf, &f->smap);
    }

    tex_cache_size = 512;
    tex_cache = calloc(tex_cache_size, sizeof(struct VkTex));
    s.white.mem.block = -1;
    s.white.samp = 0;
    const uint8_t white[4] = { 255, 255, 255, 255 };
    upload_rgba(&s.white, white, 1, 1);
    VKLOG("renderer ready\n");
}

static void gfx_vk_on_resize(void) {}

static void gfx_vk_end_frame(void);

static void gfx_vk_start_frame(void) {
    /* gfx_pc.c can start a frame without ending the last one (OpenGL does not mind). The open frame is ended here:
     * left open, its slot's fence stayed reset with nothing submitted, and the next wait on it never returned. */
    if (s.in_frame) {
        static int noted;
        if (noted++ < 3) VKLOG("frame %u started while frame %u was open: ending that one first\n", s.frame_count + 1, s.frame_count);
        gfx_vk_end_frame();
    }
    struct Frame *f = &s.fr[s.cur];
    for (int tries = 0;; tries++) {
        VkResult w = pvkWaitForFences(s.dev, 1, &f->fence, VK_TRUE, 3000000000ull);
        if (w == VK_SUCCESS) break;
        VKLOG("frame %u: GPU has not finished frame %u after %d s (result %d); that frame had %u draws, %u uploads "
              "(%u KB), %u textures, %d memory blocks\n", s.frame_count, s.frame_count - 1, (tries + 1) * 3, (int)w,
              st_last_draws, st_last_uploads, st_up_bytes >> 10, num_textures, s.nblocks);
        fflush(stderr);
    }
    if ((s.frame_count % 600) == 0)
        VKLOG("frame %u: %u draws, %u uploads, %u textures, %d memory blocks\n", s.frame_count, st_draws, st_uploads,
              num_textures, s.nblocks);
    st_last_draws = st_draws; st_last_uploads = st_uploads;
    st_draws = st_uploads = st_up_bytes = 0;
    run_deferred(f);
    /* uploads made since the last frame (outside one) went through at once; the pool is free now */
    VKCHECK(pvkResetCommandPool(s.dev, f->pool, 0));
    f->up_used = false;
    f->voff = 0;
    f->soff = 0;
    VkResult r = pvkAcquireNextImageKHR(s.dev, s.swapchain, UINT64_MAX, f->acquired, VK_NULL_HANDLE, &s.img_index);
    if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) sys_fatal("Vulkan: vkAcquireNextImageKHR %d", (int)r);
    VKCHECK(pvkResetFences(s.dev, 1, &f->fence));
    s.frame_count++;

    VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    VKCHECK(pvkBeginCommandBuffer(f->cmd, &bi));
    image_barrier(f->cmd, s.swap_img[s.img_index], VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                  VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
    const VkImageAspectFlags da = VK_IMAGE_ASPECT_DEPTH_BIT | (s.depth_format == VK_FORMAT_D24_UNORM_S8_UINT ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
    image_barrier(f->cmd, s.depth_img, da, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                  VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT, VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                  VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
                  VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
    VkRenderingAttachmentInfo ca = { VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO };
    ca.imageView = s.swap_view[s.img_index];
    ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    ca.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    ca.clearValue.color.float32[3] = 1.0f;
    VkRenderingAttachmentInfo za = { VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO };
    za.imageView = s.depth_view;
    za.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    za.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    za.storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    za.clearValue.depthStencil.depth = 1.0f;
    VkRenderingInfo ri = { VK_STRUCTURE_TYPE_RENDERING_INFO };
    ri.renderArea.extent = s.extent;
    ri.layerCount = 1;
    ri.colorAttachmentCount = 1; ri.pColorAttachments = &ca;
    ri.pDepthAttachment = &za;
    pvkCmdBeginRendering(f->cmd, &ri);
    s.in_frame = true;
    cur_pipe = VK_NULL_HANDLE;
    VkViewport v = { 0, (float)s.extent.height, (float)s.extent.width, -(float)s.extent.height, 0, 1 };
    pvkCmdSetViewport(f->cmd, 0, 1, &v);
    VkRect2D sc = { { 0, 0 }, s.extent };
    pvkCmdSetScissor(f->cmd, 0, 1, &sc);
}

/* Screenshots for debugging: create /app0/shot.txt and the next frame is written to /app0/shot.bmp. */
#define SHOT_REQUEST "/app0/shot.txt"
#define SHOT_FILE "/app0/shot.bmp"
static VkBuffer s_shot_buf;
static uint8_t *s_shot_map;

static void shot_write(void) {
    uint32_t w = s.extent.width, h = s.extent.height, row = (w * 3 + 3) & ~3u;
    uint8_t *out = malloc(54 + (size_t)row * h);
    if (!out) return;
    memset(out, 0, 54);
    uint32_t size = 54 + row * h;
    out[0] = 'B'; out[1] = 'M'; memcpy(out + 2, &size, 4); out[10] = 54; out[14] = 40;
    memcpy(out + 18, &w, 4); memcpy(out + 22, &h, 4); out[26] = 1; out[28] = 24;
    bool bgr = s.swap_format == VK_FORMAT_B8G8R8A8_UNORM || s.swap_format == VK_FORMAT_B8G8R8A8_SRGB;
    for (uint32_t y = 0; y < h; y++) {
        const uint8_t *src = s_shot_map + (size_t)y * s.extent.width * 4;
        uint8_t *dst = out + 54 + (size_t)(h - 1 - y) * row;   /* BMP rows go bottom-up */
        for (uint32_t x = 0; x < w; x++) {
            const uint8_t *p = src + x * 4;
            dst[x * 3 + 0] = bgr ? p[0] : p[2];
            dst[x * 3 + 1] = p[1];
            dst[x * 3 + 2] = bgr ? p[2] : p[0];
        }
    }
    FILE *fp = fopen(SHOT_FILE, "wb");
    if (fp) { fwrite(out, 1, size, fp); fclose(fp); }
    free(out);
    VKLOG("screenshot -> %s\n", SHOT_FILE);
}

static void gfx_vk_end_frame(void) {
    if (!s.in_frame) return;
    struct Frame *f = &s.fr[s.cur];
    pvkCmdEndRendering(f->cmd);
    bool shot = false;
    if (s.can_shot && s.frame_count % 30 == 0 && access(SHOT_REQUEST, F_OK) == 0) {
        remove(SHOT_REQUEST);
        if (!s_shot_buf) make_host_buffer((VkDeviceSize)s.extent.width * s.extent.height * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, &s_shot_buf, &s_shot_map);
        image_barrier(f->cmd, s.swap_img[s.img_index], VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                      VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        VkBufferImageCopy c = { 0 };
        c.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        c.imageSubresource.layerCount = 1;
        c.imageExtent.width = s.extent.width; c.imageExtent.height = s.extent.height; c.imageExtent.depth = 1;
        pvkCmdCopyImageToBuffer(f->cmd, s.swap_img[s.img_index], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, s_shot_buf, 1, &c);
        image_barrier(f->cmd, s.swap_img[s.img_index], VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                      VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0);
        shot = true;
    } else {
    image_barrier(f->cmd, s.swap_img[s.img_index], VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                  VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0);
    }
    VKCHECK(pvkEndCommandBuffer(f->cmd));
    VkCommandBuffer cbs[2];
    uint32_t ncb = 0;
    if (f->up_used) { VKCHECK(pvkEndCommandBuffer(f->up)); cbs[ncb++] = f->up; }
    cbs[ncb++] = f->cmd;
    const VkPipelineStageFlags wait = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
    si.waitSemaphoreCount = 1; si.pWaitSemaphores = &f->acquired; si.pWaitDstStageMask = &wait;
    si.commandBufferCount = ncb; si.pCommandBuffers = cbs;
    si.signalSemaphoreCount = 1; si.pSignalSemaphores = &s.rendered[s.img_index];
    VKCHECK(pvkQueueSubmit(s.queue, 1, &si, f->fence));
    s.in_frame = false;
    f->up_used = false;
    /* The frame is finished before it is presented, as the GoW PS5 backend does on this WSI: with a frame still
     * rendering at present (present waiting on its semaphore, the next frame queued behind it) the GPU stopped
     * finishing frames after a few seconds, or even 12 frames, and the title froze. */
    for (int tries = 0;; tries++) {
        VkResult w = pvkWaitForFences(s.dev, 1, &f->fence, VK_TRUE, 3000000000ull);
        if (w == VK_SUCCESS) break;
        VKLOG("frame %u: GPU has not finished it after %d s (result %d; %u draws, %u uploads)\n", s.frame_count,
              (tries + 1) * 3, (int)w, st_draws, st_uploads);
        fflush(stderr);
    }
    if (shot) shot_write();
    VkPresentInfoKHR pi = { VK_STRUCTURE_TYPE_PRESENT_INFO_KHR };
    pi.waitSemaphoreCount = 1; pi.pWaitSemaphores = &s.rendered[s.img_index];
    pi.swapchainCount = 1; pi.pSwapchains = &s.swapchain; pi.pImageIndices = &s.img_index;
    VkResult r = pvkQueuePresentKHR(s.queue, &pi);
    if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) VKLOG("present: %d\n", (int)r);
    /* With a launch backdrop (sce_sys/pic1.dds) the system keeps showing it over the title until the title says it is
     * ready: once a few frames are on screen, hide it. */
    static bool s_splash_hidden;
    if (!s_splash_hidden && s.frame_count >= 2) {
        extern int sceSystemServiceHideSplashScreen(void);
        int hr = sceSystemServiceHideSplashScreen();
        VKLOG("launch splash hidden (0x%08x)\n", (unsigned)hr);
        s_splash_hidden = true;
    }
    s.cur = (s.cur + 1) % FRAMES;
    /* The next slot's staging ring may already hold uploads made between frames. Those went through at once. */
}

static void gfx_vk_finish_render(void) {}
static const char *gfx_vk_get_name(void) { return "Vulkan (PS5)"; }
static void gfx_vk_shutdown(void) { if (s.dev) pvkDeviceWaitIdle(s.dev); }


/* ------------------------------------------------------------------ thread guard
 * gfx_pc.c is meant to be driven from one thread (OpenGL ignores calls from a thread without the context). Vulkan does
 * not: two threads recording at once corrupt a command buffer and hang the GPU. Every entry is serialized here, and a
 * call from a thread other than the one that ran init is logged (the first few per function). */
#include <pthread.h>
static pthread_mutex_t s_api_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_t s_render_thread;
static int s_render_thread_set;

static void guard_note(const char *name) {
    static int counts[32];
    static const char *names[32];
    if (!s_render_thread_set || pthread_equal(pthread_self(), s_render_thread)) return;
    for (int i = 0; i < 32; i++) {
        if (names[i] == name || names[i] == NULL) {
            names[i] = name;
            if (counts[i]++ < 5) { VKLOG("%s called from another thread (frame %u)\n", name, s.frame_count); fflush(stderr); }
            return;
        }
    }
}
#define G_ENTER(n) pthread_mutex_lock(&s_api_mu); guard_note(n)
#define G_LEAVE() pthread_mutex_unlock(&s_api_mu)
#define GV(name, params, args) static void g_##name params { G_ENTER(#name); gfx_vk_##name args; G_LEAVE(); }
#define GR(type, name, params, args) static type g_##name params { G_ENTER(#name); type r = gfx_vk_##name args; G_LEAVE(); return r; }

GR(bool, z_is_from_0_to_1, (void), ())
GV(unload_shader, (struct ShaderProgram *p), (p))
GV(load_shader, (struct ShaderProgram *p), (p))
GR(struct ShaderProgram *, create_and_load_new_shader, (struct ColorCombiner *cc), (cc))
GR(struct ShaderProgram *, lookup_shader, (struct ColorCombiner *cc), (cc))
GV(shader_get_info, (struct ShaderProgram *p, uint8_t *n, bool u[2]), (p, n, u))
GR(uint32_t, new_texture, (void), ())
GV(select_texture, (int tile, uint32_t id), (tile, id))
GV(upload_texture, (const uint8_t *b, int w, int h), (b, w, h))
GV(set_sampler_parameters, (int t, bool l, uint32_t s_, uint32_t t_), (t, l, s_, t_))
GV(set_depth_test, (bool v), (v))
GV(set_depth_mask, (bool v), (v))
GV(set_zmode_decal, (bool v), (v))
GV(set_viewport, (int x, int y, int w, int h), (x, y, w, h))
GV(set_scissor, (int x, int y, int w, int h), (x, y, w, h))
GV(set_use_alpha, (bool v), (v))
GV(draw_triangles, (float b[], size_t l, size_t n), (b, l, n))
static void g_init(void) {
    G_ENTER("init");
    s_render_thread = pthread_self();
    s_render_thread_set = 1;
    gfx_vk_init();
    G_LEAVE();
}
GV(on_resize, (void), ())
GV(start_frame, (void), ())
GV(end_frame, (void), ())
GV(finish_render, (void), ())
GR(const char *, get_name, (void), ())
GV(shutdown, (void), ())

struct GfxRenderingAPI gfx_vulkan_api = {
    g_z_is_from_0_to_1, g_unload_shader, g_load_shader, g_create_and_load_new_shader, g_lookup_shader,
    g_shader_get_info, g_new_texture, g_select_texture, g_upload_texture, g_set_sampler_parameters,
    g_set_depth_test, g_set_depth_mask, g_set_zmode_decal, g_set_viewport, g_set_scissor, g_set_use_alpha,
    g_draw_triangles, g_init, g_on_resize, g_start_frame, g_end_frame, g_finish_render, g_get_name, g_shutdown,
};

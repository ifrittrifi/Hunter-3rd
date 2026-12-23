/* psprecomp - Vulkan backend of the GE. See render_vk.h.
 *
 * Every PSP colour buffer the game draws to becomes an image ("target"); guest
 * VRAM is not written. A shadow copy of the guest bytes under each target
 * tells when the CPU or a block transfer wrote there, so those rows can be
 * uploaded, and a block transfer out of a target reads it back first. */
#include "psprecomp/render_vk.h"
#include "psprecomp/render.h"
#include "psprecomp/mem.h"
#include "shaders/ge_spv.h"
#include "texfilter.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define INSTANCE_FUNCS(X) \
    X(vkGetDeviceProcAddr) X(vkGetPhysicalDeviceMemoryProperties) X(vkGetPhysicalDeviceProperties)
#define DEVICE_FUNCS(X) \
    X(vkAllocateMemory) X(vkFreeMemory) X(vkMapMemory) X(vkCreateBuffer) X(vkDestroyBuffer) \
    X(vkGetBufferMemoryRequirements) X(vkBindBufferMemory) X(vkCreateImage) X(vkDestroyImage) \
    X(vkGetImageMemoryRequirements) X(vkBindImageMemory) X(vkCreateImageView) X(vkDestroyImageView) \
    X(vkCreateSampler) X(vkDestroySampler) X(vkCreateRenderPass) X(vkDestroyRenderPass) \
    X(vkCreateFramebuffer) X(vkDestroyFramebuffer) X(vkCreateShaderModule) X(vkDestroyShaderModule) \
    X(vkCreateDescriptorSetLayout) X(vkDestroyDescriptorSetLayout) X(vkCreatePipelineLayout) \
    X(vkDestroyPipelineLayout) X(vkCreateGraphicsPipelines) X(vkDestroyPipeline) \
    X(vkCreateDescriptorPool) X(vkDestroyDescriptorPool) X(vkAllocateDescriptorSets) \
    X(vkFreeDescriptorSets) X(vkUpdateDescriptorSets) X(vkCreateCommandPool) X(vkDestroyCommandPool) \
    X(vkAllocateCommandBuffers) X(vkBeginCommandBuffer) X(vkEndCommandBuffer) X(vkQueueSubmit) \
    X(vkCreateFence) X(vkDestroyFence) X(vkWaitForFences) X(vkResetFences) X(vkDeviceWaitIdle) \
    X(vkCmdPipelineBarrier) X(vkCmdCopyBufferToImage) X(vkCmdCopyImageToBuffer) X(vkCmdBlitImage) \
    X(vkCmdCopyImage) X(vkCmdClearColorImage) X(vkCmdClearDepthStencilImage) X(vkCmdBeginRenderPass) \
    X(vkCmdEndRenderPass) X(vkCmdBindPipeline) X(vkCmdBindDescriptorSets) X(vkCmdBindVertexBuffers) \
    X(vkCmdPushConstants) X(vkCmdSetViewport) X(vkCmdSetScissor) X(vkCmdSetBlendConstants) X(vkCmdDraw)
#define DECLARE(n) static PFN_##n n##_;
INSTANCE_FUNCS(DECLARE)
DEVICE_FUNCS(DECLARE)

#define FRAMES     2
static int g_texscale = 1;       /* pembesaran tekstur: 1, 2 atau 4 */

/* Filter tekstur dihitung CPU di tengah frame, jadi dibatasi supaya tidak bikin patah-patah:
 * tekstur besar dan yang berubah terus tidak difilter, dan per frame ada jatah piksel. */
#define FILTER_MAX_PX    (256 * 256)
#define FILTER_BUDGET_PX (32 * 1024)
static unsigned long long g_filter_frame;
static int g_filter_used;
static unsigned g_filter_count;
static unsigned long long g_filter_ns;
volatile int psp_vk_waiting;      /* 1 selagi menunggu GPU (dibaca pencatat macet) */

void psp_vk_filter_stats(unsigned *count, unsigned *ms) {
    *count = g_filter_count;
    *ms = (unsigned)(g_filter_ns / 1000000u);
    g_filter_count = 0;
    g_filter_ns = 0;
}
static uint32_t *g_up[2];
#define VERT_BYTES (6u << 20)
#define STAGE_BYTES (12u << 20)
#define MAX_TARGETS 16
#define MAX_DEPTHS  4
#define MAX_PIPES   512

typedef struct { VkImage image; VkDeviceMemory mem; VkImageView view; int w, h; } img;
typedef struct { VkBuffer buf; VkDeviceMemory mem; uint8_t *map; size_t used, cap; } ring;

typedef struct {
    int      used;
    uint32_t off;                 /* VRAM offset of the colour buffer */
    int      stride, rows, fmt, k;
    img      color, small;        /* small: 1x scratch for uploads and readback */
    uint8_t *shadow;              /* guest bytes as last seen */
    int      drawn;               /* the image holds GPU work the guest lacks */
    uint64_t tick, checked;
    VkDescriptorSet sets[8];
} target;

typedef struct { int used; uint32_t off; int w, h; img depth; uint64_t tick; } depth_buf;

typedef struct {
    img im; uint64_t gen; VkDescriptorSet sets[8];
    uint64_t seen, changed;       /* isi terakhir dan frame saat berubah */
    int churn, plain;             /* seberapa sering berubah; sudah diunggah tanpa filter */
} gpu_tex;

typedef struct { uint32_t key; VkPipeline pipe; } pipe_entry;

typedef struct { float scr[4], tex[4], box[4]; uint32_t flags, atest, env, fogc, fix, sten; } push;

static struct {
    psp_vk_host h;
    VkDevice dev;
    VkPhysicalDeviceMemoryProperties memory;
    int scale, ready;

    VkCommandPool pool;
    VkCommandBuffer cmd[FRAMES];
    VkFence fence[FRAMES];
    int fence_pending[FRAMES];
    ring verts[FRAMES], stage[FRAMES];
    int frame, recording;

    VkRenderPass pass;
    VkDescriptorSetLayout set_layout;
    VkPipelineLayout layout;
    VkDescriptorPool desc_pool;
    VkShaderModule vert, frag;
    VkSampler sampler[8];
    pipe_entry pipes[MAX_PIPES];
    int npipes;

    target targets[MAX_TARGETS];
    depth_buf depths[MAX_DEPTHS];
    gpu_tex tex[256];
    img white, copy;              /* copy: a target sampling itself */
    VkDescriptorSet white_set, copy_sets[8];
    VkFramebuffer fb[MAX_TARGETS][MAX_DEPTHS];

    /* state of the open render pass */
    int in_pass, cur_t, cur_d;
    VkPipeline bound;
    VkDescriptorSet bound_set, bound_st;

    uint64_t tick, frame_no;
} g;

/* ---- memory and images --------------------------------------------------- */

static int allocate(const VkMemoryRequirements *r, VkMemoryPropertyFlags want, VkDeviceMemory *out) {
    for (uint32_t i = 0; i < g.memory.memoryTypeCount; i++) {
        if (!(r->memoryTypeBits & (1u << i))) continue;
        if ((g.memory.memoryTypes[i].propertyFlags & want) != want) continue;
        VkMemoryAllocateInfo a = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                   .allocationSize = r->size, .memoryTypeIndex = i };
        return vkAllocateMemory_(g.dev, &a, NULL, out) == VK_SUCCESS ? 0 : -1;
    }
    return -1;
}

static int make_ring(ring *r, size_t cap, VkBufferUsageFlags usage) {
    VkBufferCreateInfo bi = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = cap, .usage = usage };
    VkMemoryRequirements mr;
    if (vkCreateBuffer_(g.dev, &bi, NULL, &r->buf) != VK_SUCCESS) return -1;
    vkGetBufferMemoryRequirements_(g.dev, r->buf, &mr);
    if (allocate(&mr, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &r->mem) ||
        vkBindBufferMemory_(g.dev, r->buf, r->mem, 0) != VK_SUCCESS ||
        vkMapMemory_(g.dev, r->mem, 0, VK_WHOLE_SIZE, 0, (void **)&r->map) != VK_SUCCESS) return -1;
    r->cap = cap; r->used = 0;
    return 0;
}

static void destroy_image(img *i) {
    if (i->view) vkDestroyImageView_(g.dev, i->view, NULL);
    if (i->image) vkDestroyImage_(g.dev, i->image, NULL);
    if (i->mem) vkFreeMemory_(g.dev, i->mem, NULL);
    memset(i, 0, sizeof *i);
}

static void barrier(void) {
    VkMemoryBarrier b = { .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                          .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
                          .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT };
    vkCmdPipelineBarrier_(g.cmd[g.frame], VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                          VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &b, 0, NULL, 0, NULL);
}

static unsigned long long g_wait_ns;    /* CPU menunggu GPU */

static unsigned long long now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (unsigned long long)t.tv_sec * 1000000000ull + (unsigned long long)t.tv_nsec;
}

unsigned psp_vk_wait_ms(void) {
    const unsigned ms = (unsigned)(g_wait_ns / 1000000u);
    g_wait_ns = 0;
    return ms;
}

static void wait_fence(int f) {
    const unsigned long long t = now_ns();
    psp_vk_waiting = 1;
    vkWaitForFences_(g.dev, 1, &g.fence[f], VK_TRUE, UINT64_MAX);
    psp_vk_waiting = 0;
    g_wait_ns += now_ns() - t;
}

/* ---- command buffers ----------------------------------------------------- */

static void begin(void) {
    if (g.recording) return;
    const int f = g.frame;
    if (g.fence_pending[f]) {
        wait_fence(f);
        vkResetFences_(g.dev, 1, &g.fence[f]);
        g.fence_pending[f] = 0;
    }
    g.verts[f].used = g.stage[f].used = 0;
    VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                    .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    vkBeginCommandBuffer_(g.cmd[f], &bi);
    g.recording = 1;
    barrier();                    /* after whatever the queue still runs */
}

static void end_pass(void) {
    if (!g.in_pass) return;
    vkCmdEndRenderPass_(g.cmd[g.frame]);
    g.in_pass = 0;
    barrier();
}

static void submit(int wait) {
    if (!g.recording) return;
    end_pass();
    barrier();
    const int f = g.frame;
    vkEndCommandBuffer_(g.cmd[f]);
    VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1,
                        .pCommandBuffers = &g.cmd[f] };
    if (vkQueueSubmit_(g.h.queue, 1, &si, g.fence[f]) != VK_SUCCESS)
        fprintf(stderr, "vulkan: vkQueueSubmit failed\n");
    else g.fence_pending[f] = 1;
    g.recording = 0;
    if (wait && g.fence_pending[f]) {
        wait_fence(f);
        vkResetFences_(g.dev, 1, &g.fence[f]);
        g.fence_pending[f] = 0;
    }
    g.frame = (f + 1) % FRAMES;
}

/* Room in a ring of the current frame; starts a new command buffer if full. */
static uint8_t *take(ring *rings, size_t bytes, size_t *offset) {
    begin();
    ring *r = &rings[g.frame];
    if (bytes > r->cap) return NULL;
    if (r->used + bytes > r->cap) { submit(0); begin(); r = &rings[g.frame]; }
    *offset = r->used;
    r->used = (r->used + bytes + 15) & ~(size_t)15;
    return r->map + *offset;
}

/* A new image, already in the GENERAL layout (records into the command buffer). */
static int make_image(img *i, int w, int h, VkFormat fmt, VkImageUsageFlags usage) {
    const int depth = fmt == VK_FORMAT_D16_UNORM;
    VkImageCreateInfo ii = { .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
                             .format = fmt, .extent = { (uint32_t)w, (uint32_t)h, 1 }, .mipLevels = 1,
                             .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                             .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = usage };
    VkMemoryRequirements mr;
    memset(i, 0, sizeof *i);
    if (vkCreateImage_(g.dev, &ii, NULL, &i->image) != VK_SUCCESS) return -1;
    vkGetImageMemoryRequirements_(g.dev, i->image, &mr);
    if (allocate(&mr, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &i->mem) ||
        vkBindImageMemory_(g.dev, i->image, i->mem, 0) != VK_SUCCESS) { destroy_image(i); return -1; }
    const VkImageAspectFlags aspect = depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
    VkImageViewCreateInfo vi = { .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = i->image,
                                 .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = fmt,
                                 .subresourceRange = { aspect, 0, 1, 0, 1 } };
    if (vkCreateImageView_(g.dev, &vi, NULL, &i->view) != VK_SUCCESS) { destroy_image(i); return -1; }
    i->w = w; i->h = h;
    begin();
    end_pass();
    VkImageMemoryBarrier b = { .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                               .dstAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
                               .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                               .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                               .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = i->image,
                               .subresourceRange = { aspect, 0, 1, 0, 1 } };
    vkCmdPipelineBarrier_(g.cmd[g.frame], VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                          VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &b);
    return 0;
}

#define TEX_USAGE (VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT)

static void upload(const img *i, const uint32_t *px, int x, int y, int w, int h) {
    size_t off;
    uint8_t *to = take(g.stage, (size_t)w * (size_t)h * 4, &off);
    if (!to) return;
    memcpy(to, px, (size_t)w * (size_t)h * 4);
    end_pass();
    VkBufferImageCopy c = { .bufferOffset = off,
                            .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                            .imageOffset = { x, y, 0 }, .imageExtent = { (uint32_t)w, (uint32_t)h, 1 } };
    vkCmdCopyBufferToImage_(g.cmd[g.frame], g.stage[g.frame].buf, i->image, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
    barrier();
}

static void blit(const img *src, const img *dst, int sx, int sy, int sw, int sh, int dx, int dy, int dw, int dh) {
    begin();
    end_pass();
    VkImageBlit b = {
        .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .srcOffsets = { { sx, sy, 0 }, { sx + sw, sy + sh, 1 } },
        .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .dstOffsets = { { dx, dy, 0 }, { dx + dw, dy + dh, 1 } } };
    vkCmdBlitImage_(g.cmd[g.frame], src->image, VK_IMAGE_LAYOUT_GENERAL, dst->image,
                    VK_IMAGE_LAYOUT_GENERAL, 1, &b, VK_FILTER_NEAREST);
    barrier();
}

/* ---- descriptors --------------------------------------------------------- */

/* kind: bit 0 linear, bit 1 clamp u, bit 2 clamp v */
static VkDescriptorSet descriptor(VkDescriptorSet *sets, const img *i, int kind) {
    if (sets[kind]) return sets[kind];
    VkDescriptorSetAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                       .descriptorPool = g.desc_pool, .descriptorSetCount = 1,
                                       .pSetLayouts = &g.set_layout };
    if (vkAllocateDescriptorSets_(g.dev, &ai, &sets[kind]) != VK_SUCCESS) return sets[kind] = VK_NULL_HANDLE;
    VkDescriptorImageInfo ii = { g.sampler[kind], i->view, VK_IMAGE_LAYOUT_GENERAL };
    VkWriteDescriptorSet w = { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = sets[kind],
                               .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                               .pImageInfo = &ii };
    vkUpdateDescriptorSets_(g.dev, 1, &w, 0, NULL);
    return sets[kind];
}

/* Only once nothing in flight can use them: after submit(1). */
static void drop_sets(VkDescriptorSet *sets) {
    for (int i = 0; i < 8; i++)
        if (sets[i]) { vkFreeDescriptorSets_(g.dev, g.desc_pool, 1, &sets[i]); sets[i] = VK_NULL_HANDLE; }
}

static void idle(void) {
    submit(1);
    psp_vk_waiting = 1;
    vkDeviceWaitIdle_(g.dev);
    psp_vk_waiting = 0;
}

/* ---- guest pixels -------------------------------------------------------- */

static uint32_t expand(uint32_t p, int fmt) {
    int r, gr, b, a = 255;
    if (fmt == 0) {
        r = p & 31; gr = (p >> 5) & 63; b = (p >> 11) & 31;
        r = (r << 3) | (r >> 2); gr = (gr << 2) | (gr >> 4); b = (b << 3) | (b >> 2);
    } else if (fmt == 1) {
        r = p & 31; gr = (p >> 5) & 31; b = (p >> 10) & 31; a = (p & 0x8000) ? 255 : 0;
        r = (r << 3) | (r >> 2); gr = (gr << 3) | (gr >> 2); b = (b << 3) | (b >> 2);
    } else {
        r = (p & 15) * 17; gr = ((p >> 4) & 15) * 17; b = ((p >> 8) & 15) * 17; a = ((p >> 12) & 15) * 17;
    }
    return (uint32_t)r | (uint32_t)gr << 8 | (uint32_t)b << 16 | (uint32_t)a << 24;
}

static uint16_t pack(uint32_t c, int fmt) {
    const uint32_t r = c & 255, gr = (c >> 8) & 255, b = (c >> 16) & 255, a = c >> 24;
    if (fmt == 0) return (uint16_t)((r >> 3) | ((gr >> 2) << 5) | ((b >> 3) << 11));
    if (fmt == 1) return (uint16_t)((r >> 3) | ((gr >> 3) << 5) | ((b >> 3) << 10) | ((a >> 7) << 15));
    return (uint16_t)((r >> 4) | ((gr >> 4) << 4) | ((b >> 4) << 8) | ((a >> 4) << 12));
}

static int bytes_per(int fmt) { return fmt == 3 ? 4 : 2; }
static size_t row_bytes(const target *t) { return (size_t)t->stride * (size_t)bytes_per(t->fmt); }
static uint8_t *guest(const target *t) { return psp_mem.vram + t->off; }

/* ---- targets ------------------------------------------------------------- */

/* Upload the rows of the guest buffer that changed since last seen. */
static void sync_from_guest(target *t, int force) {
    const size_t rb = row_bytes(t);
    const uint8_t *src = guest(t);
    uint32_t *tmp = NULL;
    for (int y = 0; y < t->rows; ) {
        if (!force && !memcmp(src + (size_t)y * rb, t->shadow + (size_t)y * rb, rb)) { y++; continue; }
        int end = y + 1;
        while (end < t->rows && (force || memcmp(src + (size_t)end * rb, t->shadow + (size_t)end * rb, rb))) end++;
        const int n = end - y;
        tmp = (uint32_t *)malloc((size_t)t->stride * (size_t)n * 4);
        if (!tmp) return;
        for (int j = 0; j < n; j++) {
            const uint8_t *row = src + (size_t)(y + j) * rb;
            uint32_t *d = tmp + (size_t)j * (size_t)t->stride;
            memcpy(t->shadow + (size_t)(y + j) * rb, row, rb);
            if (t->fmt == 3) memcpy(d, row, rb);
            else for (int x = 0; x < t->stride; x++) {
                uint16_t v; memcpy(&v, row + 2 * x, 2);
                d[x] = expand(v, t->fmt);
            }
            if (t->fmt == 0) for (int x = 0; x < t->stride; x++) d[x] |= 0xFF000000u;
        }
        if (t->k == 1) upload(&t->color, tmp, 0, y, t->stride, n);
        else {
            upload(&t->small, tmp, 0, y, t->stride, n);
            blit(&t->small, &t->color, 0, y, t->stride, n, 0, y * t->k, t->stride * t->k, n * t->k);
        }
        free(tmp);
        y = end;
    }
}

/* The GPU's picture back into guest VRAM, for a block transfer that reads it. */
static void read_back(target *t) {
    if (!t->drawn) return;
    sync_from_guest(t, 0);
    if (t->k > 1)
        blit(&t->color, &t->small, 0, 0, t->stride * t->k, t->rows * t->k, 0, 0, t->stride, t->rows);
    size_t off;
    uint8_t *map = take(g.stage, (size_t)t->stride * (size_t)t->rows * 4, &off);
    if (!map) return;
    end_pass();
    const img *from = t->k > 1 ? &t->small : &t->color;
    VkBufferImageCopy c = { .bufferOffset = off,
                            .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                            .imageExtent = { (uint32_t)t->stride, (uint32_t)t->rows, 1 } };
    vkCmdCopyImageToBuffer_(g.cmd[g.frame], from->image, VK_IMAGE_LAYOUT_GENERAL, g.stage[g.frame].buf, 1, &c);
    submit(1);
    const uint32_t *px = (const uint32_t *)(const void *)map;
    const size_t rb = row_bytes(t);
    for (int y = 0; y < t->rows; y++) {
        uint8_t *row = guest(t) + (size_t)y * rb;
        const uint32_t *s = px + (size_t)y * (size_t)t->stride;
        if (t->fmt == 3) memcpy(row, s, rb);
        else for (int x = 0; x < t->stride; x++) {
            const uint16_t v = pack(s[x], t->fmt);
            memcpy(row + 2 * x, &v, 2);
        }
        memcpy(t->shadow + (size_t)y * rb, row, rb);
    }
    t->drawn = 0;
}

static void drop_target(int i) {
    target *t = &g.targets[i];
    if (!t->used) return;
    idle();
    for (int d = 0; d < MAX_DEPTHS; d++)
        if (g.fb[i][d]) { vkDestroyFramebuffer_(g.dev, g.fb[i][d], NULL); g.fb[i][d] = VK_NULL_HANDLE; }
    drop_sets(t->sets);
    destroy_image(&t->color);
    destroy_image(&t->small);
    free(t->shadow);
    memset(t, 0, sizeof *t);
}

static int find_target(uint32_t off, int stride) {
    for (int i = 0; i < MAX_TARGETS; i++)
        if (g.targets[i].used && g.targets[i].off == off && g.targets[i].stride == stride) return i;
    return -1;
}

static int get_target(uint32_t off, int stride, int rows, int fmt) {
    int i = find_target(off, stride);
    if (i >= 0 && g.targets[i].rows >= rows && g.targets[i].fmt == fmt) { g.targets[i].tick = ++g.tick; return i; }
    if (i >= 0) { read_back(&g.targets[i]); drop_target(i); }
    const size_t size = (size_t)stride * (size_t)rows * (size_t)bytes_per(fmt);
    if ((size_t)off + size > PSP_VRAM_SIZE) {
        rows = (int)((PSP_VRAM_SIZE - off) / ((size_t)stride * (size_t)bytes_per(fmt)));
        if (rows <= 0) return -1;
    }
    /* A buffer that overlaps this one holds nothing we can still use. */
    int slot = -1, oldest = 0;
    for (int j = 0; j < MAX_TARGETS; j++) {
        target *o = &g.targets[j];
        if (o->used) {
            const size_t end = o->off + row_bytes(o) * (size_t)o->rows;
            if (off < end && o->off < off + (size_t)stride * (size_t)rows * (size_t)bytes_per(fmt)) drop_target(j);
        }
        if (!g.targets[j].used) { if (slot < 0) slot = j; }
        else if (g.targets[j].tick < g.targets[oldest].tick) oldest = j;
    }
    if (slot < 0) { read_back(&g.targets[oldest]); drop_target(oldest); slot = oldest; }

    target *t = &g.targets[slot];
    t->off = off; t->stride = stride; t->rows = rows; t->fmt = fmt;
    t->k = stride == 512 && rows <= 272 ? g.scale : 1;
    t->shadow = (uint8_t *)malloc(row_bytes(t) * (size_t)rows);
    if (!t->shadow) return -1;
    if (make_image(&t->color, stride * t->k, rows * t->k, VK_FORMAT_R8G8B8A8_UNORM,
                   TEX_USAGE | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) ||
        (t->k > 1 && make_image(&t->small, stride, rows, VK_FORMAT_R8G8B8A8_UNORM, TEX_USAGE))) {
        free(t->shadow); destroy_image(&t->color); memset(t, 0, sizeof *t);
        return -1;
    }
    t->used = 1; t->tick = ++g.tick;
    sync_from_guest(t, 1);
    return slot;
}

static int get_depth(uint32_t off, int w, int h) {
    int slot = -1, oldest = 0;
    for (int i = 0; i < MAX_DEPTHS; i++) {
        depth_buf *d = &g.depths[i];
        if (d->used && d->off == off && d->w == w && d->h == h) { d->tick = ++g.tick; return i; }
        if (!d->used) { if (slot < 0) slot = i; }
        else if (d->tick < g.depths[oldest].tick) oldest = i;
    }
    if (slot < 0) {
        slot = oldest;
        idle();
        for (int t = 0; t < MAX_TARGETS; t++)
            if (g.fb[t][slot]) { vkDestroyFramebuffer_(g.dev, g.fb[t][slot], NULL); g.fb[t][slot] = VK_NULL_HANDLE; }
        destroy_image(&g.depths[slot].depth);
        g.depths[slot].used = 0;
    }
    depth_buf *d = &g.depths[slot];
    if (make_image(&d->depth, w, h, VK_FORMAT_D16_UNORM,
                   VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT)) return -1;
    VkClearDepthStencilValue zero = { 0.0f, 0 };
    VkImageSubresourceRange range = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1 };
    vkCmdClearDepthStencilImage_(g.cmd[g.frame], d->depth.image, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &range);
    barrier();
    d->used = 1; d->off = off; d->w = w; d->h = h; d->tick = ++g.tick;
    return slot;
}

static int begin_pass(int t, int d) {
    begin();
    if (g.in_pass && g.cur_t == t && g.cur_d == d) return 0;
    end_pass();
    const int w = g.targets[t].color.w, h = g.targets[t].color.h;
    if (!g.fb[t][d]) {
        VkImageView views[2] = { g.targets[t].color.view, g.depths[d].depth.view };
        VkFramebufferCreateInfo fi = { .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, .renderPass = g.pass,
                                       .attachmentCount = 2, .pAttachments = views,
                                       .width = (uint32_t)w, .height = (uint32_t)h, .layers = 1 };
        if (vkCreateFramebuffer_(g.dev, &fi, NULL, &g.fb[t][d]) != VK_SUCCESS) return -1;
    }
    VkRenderPassBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, .renderPass = g.pass,
                                 .framebuffer = g.fb[t][d], .renderArea = { { 0, 0 }, { (uint32_t)w, (uint32_t)h } } };
    vkCmdBeginRenderPass_(g.cmd[g.frame], &bi, VK_SUBPASS_CONTENTS_INLINE);
    VkViewport vp = { 0, 0, (float)w, (float)h, 0, 1 };
    vkCmdSetViewport_(g.cmd[g.frame], 0, 1, &vp);
    g.in_pass = 1; g.cur_t = t; g.cur_d = d;
    g.bound = VK_NULL_HANDLE; g.bound_set = g.bound_st = VK_NULL_HANDLE;
    return 0;
}

/* ---- pipelines ----------------------------------------------------------- */

/* key: 0 blend, 1-4 src, 5-8 dst, 9-11 op, 12-15 write mask, 16 ztest, 17 zwrite,
 * 18-20 compare, 21 alpha test, 22-23 alpha mode, 24 alpha cleared by blending,
 * 25 stencil test in the shader */
static VkPipeline pipeline(uint32_t key) {
    for (int i = 0; i < g.npipes; i++)
        if (g.pipes[i].key == key) return g.pipes[i].pipe;
    if (g.npipes == MAX_PIPES) return g.pipes[0].pipe;

    const VkBool32 atest = (key >> 21) & 1;
    const VkBool32 spec[2] = { atest, (key >> 25) & 1 };
    const VkSpecializationMapEntry me[2] = { { 0, 0, sizeof spec[0] }, { 1, sizeof spec[0], sizeof spec[0] } };
    VkSpecializationInfo sp = { 2, me, sizeof spec, spec };
    VkPipelineShaderStageCreateInfo st[2] = {
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT,
          .module = g.vert, .pName = "main" },
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
          .module = g.frag, .pName = "main", .pSpecializationInfo = &sp } };
    VkVertexInputBindingDescription vb = { 0, sizeof(psp_vertex), VK_VERTEX_INPUT_RATE_VERTEX };
    VkVertexInputAttributeDescription va[3] = {
        { 0, 0, VK_FORMAT_R32G32B32A32_SFLOAT, 0 }, { 1, 0, VK_FORMAT_R32G32B32_SFLOAT, 16 },
        { 2, 0, VK_FORMAT_R8G8B8A8_UNORM, 28 } };
    VkPipelineVertexInputStateCreateInfo vi = { .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
        .vertexBindingDescriptionCount = 1, .pVertexBindingDescriptions = &vb,
        .vertexAttributeDescriptionCount = 3, .pVertexAttributeDescriptions = va };
    VkPipelineInputAssemblyStateCreateInfo ia = { .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST };
    VkPipelineViewportStateCreateInfo vs = { .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        .viewportCount = 1, .scissorCount = 1 };
    VkPipelineRasterizationStateCreateInfo rs = { .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_NONE, .lineWidth = 1.0f };
    VkPipelineMultisampleStateCreateInfo ms = { .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT };
    VkPipelineDepthStencilStateCreateInfo ds = { .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
        .depthTestEnable = (key >> 16) & 1, .depthWriteEnable = (key >> 17) & 1,
        .depthCompareOp = (VkCompareOp)0 };
    /* PSP compare: never, always, ==, !=, <, <=, >, >= */
    static const VkCompareOp CMP[8] = { VK_COMPARE_OP_NEVER, VK_COMPARE_OP_ALWAYS, VK_COMPARE_OP_EQUAL,
        VK_COMPARE_OP_NOT_EQUAL, VK_COMPARE_OP_LESS, VK_COMPARE_OP_LESS_OR_EQUAL, VK_COMPARE_OP_GREATER,
        VK_COMPARE_OP_GREATER_OR_EQUAL };
    ds.depthCompareOp = CMP[(key >> 18) & 7];
    static const VkBlendOp OP[8] = { VK_BLEND_OP_ADD, VK_BLEND_OP_SUBTRACT, VK_BLEND_OP_REVERSE_SUBTRACT,
        VK_BLEND_OP_MIN, VK_BLEND_OP_MAX, VK_BLEND_OP_SUBTRACT, VK_BLEND_OP_ADD, VK_BLEND_OP_ADD };
    VkPipelineColorBlendAttachmentState at = {
        .blendEnable = key & 1,
        .srcColorBlendFactor = (VkBlendFactor)((key >> 1) & 15),
        .dstColorBlendFactor = VK_BLEND_FACTOR_ZERO,
        .colorBlendOp = OP[(key >> 9) & 7],
        .srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE, .dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO,
        .alphaBlendOp = VK_BLEND_OP_ADD,
        .colorWriteMask = (key >> 12) & 15 };
    /* alpha mode (the stencil): 0 as output, 1 invert, 2 add, 3 subtract */
    const int amode = (key >> 22) & 3;
    if (amode == 1) at.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
    if (amode >= 2) {
        at.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
        at.alphaBlendOp = amode == 2 ? VK_BLEND_OP_ADD : VK_BLEND_OP_REVERSE_SUBTRACT;
    }
    if (amode) at.blendEnable = VK_TRUE;
    if (amode && !(key & 1)) at.srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
    /* dst factor is stored as an index into this list */
    static const VkBlendFactor DST[16] = { VK_BLEND_FACTOR_ZERO, VK_BLEND_FACTOR_ONE,
        VK_BLEND_FACTOR_SRC_COLOR, VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR, VK_BLEND_FACTOR_SRC_ALPHA,
        VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, VK_BLEND_FACTOR_DST_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA,
        VK_BLEND_FACTOR_SRC1_COLOR, VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR, VK_BLEND_FACTOR_CONSTANT_COLOR };
    at.dstColorBlendFactor = DST[(key >> 5) & 15];
    if (amode && !(key & 1)) at.dstColorBlendFactor = VK_BLEND_FACTOR_ZERO;
    if ((key >> 24) & 1) at.srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
    VkPipelineColorBlendStateCreateInfo cb = { .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount = 1, .pAttachments = &at };
    VkDynamicState dyn[3] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_BLEND_CONSTANTS };
    VkPipelineDynamicStateCreateInfo dy = { .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
        .dynamicStateCount = 3, .pDynamicStates = dyn };
    VkGraphicsPipelineCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .stageCount = 2, .pStages = st, .pVertexInputState = &vi, .pInputAssemblyState = &ia,
        .pViewportState = &vs, .pRasterizationState = &rs, .pMultisampleState = &ms,
        .pDepthStencilState = &ds, .pColorBlendState = &cb, .pDynamicState = &dy,
        .layout = g.layout, .renderPass = g.pass };
    VkPipeline p = VK_NULL_HANDLE;
    if (vkCreateGraphicsPipelines_(g.dev, g.h.cache, 1, &ci, NULL, &p) != VK_SUCCESS) {
        fprintf(stderr, "vulkan: pipeline %06X failed\n", key);
        return VK_NULL_HANDLE;
    }
    g.pipes[g.npipes].key = key; g.pipes[g.npipes].pipe = p; g.npipes++;
    return p;
}

/* PSP blend setup -> key bits, the shader's "pre" mode and the constant. */
static uint32_t blend_key(const uint32_t *r, uint32_t *pre, uint32_t *fix, float constant[4]) {
    const int src = r[0xDF] & 15, dst = (r[0xDF] >> 4) & 15, op = (r[0xDF] >> 8) & 7;
    const uint32_t sfix = r[0xE0] & 0xFFFFFF, dfix = r[0xE1] & 0xFFFFFF;
    VkBlendFactor s = VK_BLEND_FACTOR_ONE;
    int d;
    *pre = 0; *fix = 0;
    switch (src) {
    case 0: s = VK_BLEND_FACTOR_DST_COLOR; break;
    case 1: s = VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR; break;
    case 2: s = VK_BLEND_FACTOR_SRC_ALPHA; break;
    case 3: s = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA; break;
    case 4: case 8: s = VK_BLEND_FACTOR_DST_ALPHA; break;
    case 5: case 9: s = VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA; break;
    case 6: *pre = 1; break;
    case 7: *pre = 2; break;
    default:
        if (!sfix) s = VK_BLEND_FACTOR_ZERO;
        else if (sfix != 0xFFFFFF) { *pre = 3; *fix = sfix; }
        break;
    }
    switch (dst) {
    case 0: d = 2; break;
    case 1: d = 3; break;
    case 2: d = 4; break;
    case 3: d = 5; break;
    case 4: case 8: d = 6; break;
    case 5: case 9: d = 7; break;
    case 6: d = g.h.dual_source ? 8 : 4; break;
    case 7: d = g.h.dual_source ? 9 : 5; break;
    default:
        if (!dfix) d = 0;
        else if (dfix == 0xFFFFFF) d = 1;
        else {
            d = 10;
            for (int i = 0; i < 3; i++) constant[i] = (float)((dfix >> (8 * i)) & 255) / 255.0f;
        }
        break;
    }
    return 1u | (uint32_t)s << 1 | (uint32_t)d << 5 | (uint32_t)op << 9;
}

/* ---- drawing ------------------------------------------------------------- */

static int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

static uint32_t vram_offset(uint32_t addr) { return addr & (PSP_VRAM_SIZE - 1); }
static int in_vram(uint32_t addr) { return (addr & 0x1F800000u) == PSP_VRAM_BASE; }

/* A copy of the colour buffer as it is now, for a draw that has to read it. */
static const img *copy_target(const img *im) {
    if (g.copy.w < im->w || g.copy.h < im->h) {
        idle();
        drop_sets(g.copy_sets);
        destroy_image(&g.copy);
        if (make_image(&g.copy, im->w, im->h, VK_FORMAT_R8G8B8A8_UNORM, TEX_USAGE)) return NULL;
    }
    blit(im, &g.copy, 0, 0, im->w, im->h, 0, 0, im->w, im->h);
    return &g.copy;
}

/* Is the texture a buffer the GPU has drawn? Then sample the image itself. */
static int target_texture(const uint32_t *r, int *dx, int *dy, int w, int h) {
    const uint32_t addr = (r[0xA0] & 0xFFFFF0) | ((r[0xA8] & 0x0F0000) << 8);
    const int bufw = r[0xA8] & 0x7FF, fmt = r[0xC3] & 15;
    if (fmt > 3 || (r[0xC2] & 1) || !in_vram(addr)) return -1;
    const uint32_t off = vram_offset(addr);
    for (int i = 0; i < MAX_TARGETS; i++) {
        target *t = &g.targets[i];
        if (!t->used || !t->drawn || t->stride != bufw || bytes_per(t->fmt) != bytes_per(fmt)) continue;
        if (off < t->off || off >= t->off + row_bytes(t) * (size_t)t->rows) continue;
        const uint32_t px = (off - t->off) / (uint32_t)bytes_per(fmt);
        *dx = (int)(px % (uint32_t)bufw); *dy = (int)(px / (uint32_t)bufw);
        /* Written over by the CPU since (memory reused for a texture)? */
        const size_t rb = row_bytes(t);
        int rows = h < t->rows - *dy ? h : t->rows - *dy;
        (void)w;
        if (rows <= 0 || memcmp(guest(t) + (size_t)*dy * rb, t->shadow + (size_t)*dy * rb, (size_t)rows * rb))
            return -1;
        return i;
    }
    return -1;
}

/* Hasil filter disimpan menurut isi piksel: tekstur yang dimuat ulang (pindah adegan,
 * buka menu, palet berputar) tidak dihitung lagi. */
#define CACHE_SLOTS 512
#define CACHE_BYTES (32u << 20)
static struct { uint64_t hash; uint32_t *px; uint32_t bytes, shape; uint64_t used; } g_cache[CACHE_SLOTS];
static size_t g_cache_bytes;
static uint64_t g_cache_clock;
static unsigned g_cache_hits;

unsigned psp_vk_filter_hits(void) {
    const unsigned n = g_cache_hits;
    g_cache_hits = 0;
    return n;
}

static uint64_t texture_hash(const uint32_t *px, size_t n) {
    uint64_t h = 0x9E3779B97F4A7C15ull ^ n;
    for (size_t i = 0; i < n; i++) h = (h ^ px[i]) * 0x100000001B3ull;
    return h;
}

static const uint32_t *cache_find(uint64_t hash, uint32_t shape) {
    for (int i = 0; i < CACHE_SLOTS; i++)
        if (g_cache[i].px && g_cache[i].hash == hash && g_cache[i].shape == shape) {
            g_cache[i].used = ++g_cache_clock;
            return g_cache[i].px;
        }
    return NULL;
}

static void cache_drop(int i) {
    g_cache_bytes -= g_cache[i].bytes;
    free(g_cache[i].px);
    g_cache[i].px = NULL;
}

/* Simpan salinan; yang paling lama tidak dipakai dibuang bila penuh. */
static void cache_keep(uint64_t hash, uint32_t shape, const uint32_t *px, size_t bytes) {
    if (bytes > CACHE_BYTES / 4) return;
    for (;;) {
        int empty = -1, old = -1;
        for (int i = 0; i < CACHE_SLOTS; i++) {
            if (!g_cache[i].px) empty = i;
            else if (old < 0 || g_cache[i].used < g_cache[old].used) old = i;
        }
        if (empty < 0 || g_cache_bytes + bytes > CACHE_BYTES) {
            if (old < 0) return;
            cache_drop(old);
            continue;
        }
        if (!(g_cache[empty].px = malloc(bytes))) return;
        memcpy(g_cache[empty].px, px, bytes);
        g_cache[empty].hash = hash;
        g_cache[empty].shape = shape;
        g_cache[empty].bytes = (uint32_t)bytes;
        g_cache[empty].used = ++g_cache_clock;
        g_cache_bytes += bytes;
        return;
    }
}

/* Filter dibagi rata per baris ke core penggambar CPU, yang menganggur di mode GPU. */
void psp_render_parallel(void (*job)(void *, int, int), void *ctx);
typedef struct { const uint32_t *src; uint32_t *dst; int w, h; } scale_job;

static void scale_band(void *ctx, int band, int bands) {
    const scale_job *j = ctx;
    tf_scale2x_rows(j->src, j->w, j->h, j->dst, j->h * band / bands, j->h * (band + 1) / bands);
}

static void scale2x(const uint32_t *src, int w, int h, uint32_t *dst) {
    scale_job j = { src, dst, w, h };
    if (w * h < 2048) tf_scale2x(src, w, h, dst);    /* terlalu kecil untuk membangunkan core lain */
    else psp_render_parallel(scale_band, &j);
}

/* Perbesar tekstur ke s kali lalu unggah. Bila filter tidak kebagian jatah, pikselnya
 * hanya digandakan (murah) dan gen dibiarkan, supaya difilter di frame berikutnya. */
static void upload_texture(gpu_tex *gt, const psp_texture_info *ti, int s) {
    if (s == 1) {
        upload(&gt->im, ti->px, 0, 0, ti->w, ti->h);
        gt->gen = ti->gen;
        return;
    }
    if (g_filter_frame != g.frame_no) { g_filter_frame = g.frame_no; g_filter_used = 0; }
    if (gt->seen != ti->gen) {                    /* isi baru: hitung seberapa sering berubah */
        gt->churn = gt->seen && g.frame_no - gt->changed < 8 ? gt->churn + 1 : 0;
        gt->seen = ti->gen;
        gt->changed = g.frame_no;
        gt->plain = 0;
    }
    const int px_count = ti->w * ti->h;
    const int animated = gt->churn >= 3;
    const uint64_t hash = texture_hash(ti->px, (size_t)px_count);
    const uint32_t shape = (uint32_t)ti->w | (uint32_t)ti->h << 12 | (uint32_t)s << 24;
    const uint32_t *kept = cache_find(hash, shape);
    if (kept) {
        g_cache_hits++;
        upload(&gt->im, kept, 0, 0, ti->w * s, ti->h * s);
        gt->gen = ti->gen;
        gt->plain = 0;
        return;
    }
    if (!animated && (!g_filter_used || g_filter_used + px_count <= FILTER_BUDGET_PX)) {
        struct timespec a, b;
        clock_gettime(CLOCK_MONOTONIC, &a);
        const uint32_t *px = ti->px;
        for (int k = 1, n = 0; k < s; k *= 2, n ^= 1) {
            scale2x(px, ti->w * k, ti->h * k, g_up[n]);
            px = g_up[n];
        }
        clock_gettime(CLOCK_MONOTONIC, &b);
        g_filter_ns += (unsigned long long)((b.tv_sec - a.tv_sec) * 1000000000ll + (b.tv_nsec - a.tv_nsec));
        g_filter_count++;
        g_filter_used += px_count;
        cache_keep(hash, shape, px, (size_t)px_count * (size_t)(s * s) * 4u);
        upload(&gt->im, px, 0, 0, ti->w * s, ti->h * s);
        gt->gen = ti->gen;
        return;
    }
    if (!gt->plain) {
        uint32_t *out = g_up[0];
        for (int y = 0; y < ti->h * s; y++) {
            const uint32_t *row = ti->px + (size_t)(y / s) * (size_t)ti->w;
            for (int x = 0; x < ti->w * s; x++) *out++ = row[x / s];
        }
        upload(&gt->im, g_up[0], 0, 0, ti->w * s, ti->h * s);
        gt->plain = 1;
    }
    if (animated) gt->gen = ti->gen;
}

static void vk_draw(const psp_draw_state *st, int prim, const psp_vertex *v, int count) {
    if (!g.ready || count <= 0) return;
    const uint32_t *r = st->reg;
    /* MHP workaround (same as render.c): null UI texture pointer -> dark quad */
    static psp_vertex dark[256];
    if ((r[0x1E] & 1) && !(r[0xD3] & 1) && count <= 256 &&
        ((r[0xA0] & 0xFFFFF0) | ((r[0xA8] & 0x0F0000) << 8)) < 0x10000) {
        for (int i = 0; i < count; i++) { dark[i] = v[i]; dark[i].rgba = 0xE0485E74u; }
        v = dark;
    }
    const int fbfmt = r[0xD2] & 3, fbw = r[0x9D] & 0x7FC;
    if (!fbw) return;
    int x0 = r[0xD4] & 1023, y0 = (r[0xD4] >> 10) & 1023;
    int x1 = r[0xD5] & 1023, y1 = (r[0xD5] >> 10) & 1023;
    if (!r[0xD5]) { x1 = 479; y1 = 271; }
    if (x1 >= fbw) x1 = fbw - 1;
    if (y1 > 511) y1 = 511;

    /* Vertices first: converting can't change what is bound. */
    const int clear = r[0xD3] & 1, gouraud = r[0x50] & 1;
    const int n = prim == PSP_PRIM_SPRITES ? count / 2 * 6 : count / 3 * 3;
    if (n <= 0) return;

    const uint32_t cbuf = vram_offset(r[0x9C] & ~15u);
    const int t = get_target(cbuf, fbw, y1 < 272 ? 272 : 512, fbfmt);
    if (t < 0) return;
    target *tg = &g.targets[t];
    if (tg->checked != g.frame_no) { sync_from_guest(tg, 0); tg->checked = g.frame_no; }
    const int k = tg->k;

    const int ztest = !clear && (r[0x23] & 1);
    const int zwrite = clear ? (r[0xD3] >> 10) & 1 : (ztest && !(r[0xE7] & 1));
    const uint32_t zbuf = vram_offset(r[0x9E] & ~15u);
    const int d = get_depth(zbuf, tg->color.w, tg->color.h);
    if (d < 0) return;

    push pc;
    memset(&pc, 0, sizeof pc);
    pc.scr[0] = 2.0f * (float)k / (float)tg->color.w;
    pc.scr[1] = 2.0f * (float)k / (float)tg->color.h;
    pc.tex[0] = pc.tex[1] = 1.0f;

    uint32_t key = 0, flags = 0;
    float constant[4] = { 0, 0, 0, 0 };
    VkDescriptorSet set = g.white_set, st_set = g.white_set;
    int copied = 0;

    if (!clear && (r[0x1E] & 1)) {
        const int lw = r[0xB8] & 15, lh = (r[0xB8] >> 8) & 15;
        const int tw = 1 << (lw > 9 ? 9 : lw), th = 1 << (lh > 9 ? 9 : lh);
        const int kind = ((r[0xC6] >> 8) & 1) | ((r[0xC7] & 1) << 1) | (((r[0xC7] >> 8) & 1) << 2);
        int dx = 0, dy = 0;
        const int src = target_texture(r, &dx, &dy, tw, th);
        if (src >= 0) {
            target *s = &g.targets[src];
            const img *im = &s->color;
            VkDescriptorSet *sets = s->sets;
            if (src == t) {           /* a buffer cannot sample itself */
                if (!(im = copy_target(im))) return;
                sets = g.copy_sets;
                copied = 1;
            }
            const float iw = (float)(im->w / s->k), ih = (float)(im->h / s->k);
            pc.tex[0] = 1.0f / iw; pc.tex[1] = 1.0f / ih;
            pc.tex[2] = (float)dx / iw; pc.tex[3] = (float)dy / ih;
            pc.box[0] = ((float)dx + 0.5f) / iw; pc.box[1] = ((float)dy + 0.5f) / ih;
            pc.box[2] = ((float)(dx + tw) - 0.5f) / iw; pc.box[3] = ((float)(dy + th) - 0.5f) / ih;
            end_pass();               /* its writes must be visible */
            set = descriptor(sets, im, kind);
            flags |= 1 | 64;
        } else {
            psp_texture_info ti;
            if (psp_render_texture(st, &ti) && ti.slot < 256) {
                gpu_tex *gt = &g.tex[ti.slot];
                /* Pembesaran tekstur: sampai g_texscale kali, paling besar 1024.
                 * Koordinat tekstur ternormalisasi, jadi shader tidak perlu tahu. */
                int s = 1;
                while (s < g_texscale && ti.w * ti.h <= FILTER_MAX_PX && ti.w * s * 2 <= 1024 &&
                       ti.h * s * 2 <= 1024 && g_up[0]) s *= 2;
                if (gt->im.image && (gt->im.w != ti.w * s || gt->im.h != ti.h * s)) {
                    idle();
                    drop_sets(gt->sets);
                    destroy_image(&gt->im);
                }
                if (!gt->im.image) {
                    if (make_image(&gt->im, ti.w * s, ti.h * s, VK_FORMAT_R8G8B8A8_UNORM, TEX_USAGE)) return;
                    gt->gen = 0;
                    gt->seen = 0;
                }
                if (gt->gen != ti.gen) upload_texture(gt, &ti, s);
                pc.tex[0] = 1.0f / (float)ti.w; pc.tex[1] = 1.0f / (float)ti.h;
                set = descriptor(gt->sets, &gt->im, kind);
                flags |= 1;
            }
        }
        flags |= (r[0xC9] & 7) << 1;
        flags |= ((r[0xC9] >> 8) & 1) << 4;
        flags |= ((r[0xC9] >> 16) & 1) << 5;
    }
    if (!set) return;

    uint32_t wmask = 15;
    if (clear) {
        wmask = ((r[0xD3] >> 8) & 1 ? 7u : 0u) | ((r[0xD3] >> 9) & 1 ? 8u : 0u);
        if (zwrite) key |= 1u << 16 | 1u << 17 | 1u << 18;   /* test ALWAYS */
    } else {
        const uint32_t pmask = (r[0xE8] & 0xFFFFFF) | ((r[0xE9] & 255) << 24);
        for (int c = 0; c < 4; c++)
            if (((pmask >> (8 * c)) & 255) == 255) wmask &= ~(1u << c);
        if (ztest) key |= 1u << 16 | (uint32_t)zwrite << 17 | (r[0xDE] & 7) << 18;
        if (r[0x22] & 1) {
            key |= 1u << 21;
            const uint32_t mask = (r[0xDB] >> 16) & 255;
            pc.atest = (((r[0xDB] >> 8) & 255) & mask) | mask << 8 | (r[0xDB] & 7) << 16;
        }
        if (r[0x21] & 1) {
            uint32_t pre, fix;
            key |= blend_key(r, &pre, &fix, constant);
            flags |= pre << 8;
            pc.fix = fix;
        }
        if (r[0x1F] & 1) flags |= 128;
    }
    /* Outside clear mode alpha is the stencil: the fragment's own alpha is
     * never written. Failed tests can update it too, but only for NEVER,
     * which the game uses to mark areas without drawing them. */
    uint32_t akey = 0, aflags = 0;    /* a first pass that writes only alpha */
    int alpha_pass = 0;
    if (!clear) {
        const int stest = r[0x24] & 1, sfunc = r[0xDC] & 7, ref = (r[0xDC] >> 8) & 255;
        const int never = stest && sfunc == 0;
        const int op = !stest ? 0 : never ? r[0xDD] & 7 : (r[0xDD] >> 16) & 7;
        int value = -1, amode = 0;
        if (op == 1) value = 0;
        else if (op == 2) value = fbfmt == 1 ? (ref & 0x80 ? 255 : 0) : fbfmt == 2 ? (ref >> 4) * 17 : ref;
        else if (op == 3) { amode = 1; value = 255; }
        else if ((op == 4 || op == 5) && fbfmt == 1) value = op == 4 ? 255 : 0;
        else if (op == 4 || op == 5) { amode = op == 4 ? 2 : 3; value = fbfmt == 2 ? 17 : 1; }
        if (never) { wmask = 0; key &= ~(1u << 17); }
        if (value < 0) wmask &= 7;
        else {
            pc.sten = (uint32_t)value << 24;
            if (!(key & 1) && !amode) {       /* opaque: the shader's alpha */
                wmask |= 8;
                flags |= 2048;
            } else if (value == 0 && !amode) {
                wmask |= 8;
                key |= 1u << 24;
            } else {
                /* Blending needs the fragment's own alpha, so the stencil
                 * value is written by a pass of its own. */
                alpha_pass = 1;
                wmask &= 7;
                akey = (uint32_t)amode << 22;
                aflags = 2048;
            }
        }
        if (stest && sfunc > 1) {             /* needs the buffer's alpha */
            key |= 1u << 25;
            pc.sten |= (uint32_t)ref | ((r[0xDC] >> 16) & 255) << 8 | (uint32_t)sfunc << 16;
            if (fbfmt == 0) flags |= 4096;    /* 5650 reads as 0 */
            else {
                const img *im = copied ? &g.copy : copy_target(&tg->color);
                if (!im) return;
                st_set = descriptor(g.copy_sets, im, 0);
                if (!st_set) return;
            }
        }
    }
    if (fbfmt == 0) wmask &= 7;                 /* 5650 has no alpha to change */
    key |= wmask << 12;
    if (alpha_pass) {                 /* same coverage, depth left alone */
        akey |= (key & (1u << 16 | 7u << 18 | 1u << 21 | 1u << 25)) | 8u << 12;
        aflags |= flags & ~(0xFu << 7);        /* no fog, no source factor */
    }
    pc.flags = flags; pc.env = r[0xCA]; pc.fogc = r[0xCF];

    size_t off;
    psp_vertex *out = (psp_vertex *)(void *)take(g.verts, (size_t)n * sizeof *out, &off);
    if (!out) return;
    if (prim == PSP_PRIM_SPRITES) {
        for (int i = 0, o = 0; i + 1 < count; i += 2, o += 6) {
            psp_vertex c[4];
            c[0] = v[i + 1];
            c[0].rhw = 1.0f;
            c[1] = c[2] = c[3] = c[0];
            c[0].x = v[i].x; c[0].y = v[i].y; c[0].u = v[i].u; c[0].v = v[i].v;
            c[1].y = v[i].y; c[1].v = v[i].v;                 /* right, top */
            c[2].x = v[i].x; c[2].u = v[i].u;                 /* left, bottom */
            out[o] = c[0]; out[o + 1] = c[1]; out[o + 2] = c[2];
            out[o + 3] = c[2]; out[o + 4] = c[1]; out[o + 5] = c[3];
        }
    } else {
        for (int i = 0; i < n; i += 3) {
            memcpy(&out[i], &v[i], 3 * sizeof *out);
            if (!gouraud) out[i].rgba = out[i + 1].rgba = v[i + 2].rgba;
        }
    }

    /* take() may have started a new command buffer; bind after it. */
    if (begin_pass(t, d)) return;
    VkCommandBuffer cmd = g.cmd[g.frame];
    const VkPipeline p = pipeline(key);
    if (!p) return;
    if (p != g.bound) { vkCmdBindPipeline_(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, p); g.bound = p; }
    if (set != g.bound_set || st_set != g.bound_st) {
        const VkDescriptorSet both[2] = { set, st_set };
        vkCmdBindDescriptorSets_(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, g.layout, 0, 2, both, 0, NULL);
        g.bound_set = set; g.bound_st = st_set;
    }
    const int sx0 = clampi(x0 * k, 0, tg->color.w), sy0 = clampi(y0 * k, 0, tg->color.h);
    const int sx1 = clampi((x1 + 1) * k, sx0, tg->color.w), sy1 = clampi((y1 + 1) * k, sy0, tg->color.h);
    VkRect2D sc = { { sx0, sy0 }, { (uint32_t)(sx1 - sx0), (uint32_t)(sy1 - sy0) } };
    vkCmdSetScissor_(cmd, 0, 1, &sc);
    vkCmdSetBlendConstants_(cmd, constant);
    vkCmdPushConstants_(cmd, g.layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                        0, sizeof pc, &pc);
    VkDeviceSize vo = off;
    vkCmdBindVertexBuffers_(cmd, 0, 1, &g.verts[g.frame].buf, &vo);
    if (alpha_pass) {
        const VkPipeline ap = pipeline(akey);
        if (ap) {
            push apc = pc;
            apc.flags = aflags;
            vkCmdBindPipeline_(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, ap);
            vkCmdPushConstants_(cmd, g.layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                                0, sizeof apc, &apc);
            vkCmdDraw_(cmd, (uint32_t)n, 1, 0, 0);
            vkCmdBindPipeline_(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
            vkCmdPushConstants_(cmd, g.layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                                0, sizeof pc, &pc);
        }
    }
    vkCmdDraw_(cmd, (uint32_t)n, 1, 0, 0);
    tg->drawn = 1;
}

/* ---- block transfers ----------------------------------------------------- */

static int overlaps(const target *t, uint32_t off, uint32_t len) {
    return t->used && off < t->off + row_bytes(t) * (size_t)t->rows && t->off < off + len;
}

static void before_read(uint32_t addr, uint32_t len) {
    if (!in_vram(addr)) return;
    for (int i = 0; i < MAX_TARGETS; i++)
        if (overlaps(&g.targets[i], vram_offset(addr), len)) read_back(&g.targets[i]);
}

static void after_write(uint32_t addr, uint32_t len) {
    if (!in_vram(addr)) return;
    for (int i = 0; i < MAX_TARGETS; i++)
        if (overlaps(&g.targets[i], vram_offset(addr), len)) sync_from_guest(&g.targets[i], 0);
}

/* ---- the screen ---------------------------------------------------------- */

static int display_target(uint32_t base, uint32_t stride, int fmt) {
    if (!g.ready || !base || !stride || stride > 2048 || !in_vram(base)) return -1;
    const int t = get_target(vram_offset(base & ~15u), (int)stride, 272, fmt);
    if (t >= 0) sync_from_guest(&g.targets[t], 0);      /* the CPU's own drawing */
    return t;
}

int psp_vk_display(uint32_t base, uint32_t stride, int fmt, VkImage *image, int *width, int *height) {
    const int t = display_target(base, stride, fmt);
    g.frame_no++;
    submit(0);
    if (t < 0) return 0;
    const target *tg = &g.targets[t];
    *image = tg->color.image;
    *width = 480 * tg->k < tg->color.w ? 480 * tg->k : tg->color.w;
    *height = 272 * tg->k < tg->color.h ? 272 * tg->k : tg->color.h;
    return 1;
}

int psp_vk_read_display(uint32_t *out, uint32_t base, uint32_t stride, int fmt) {
    const int t = display_target(base, stride, fmt);
    if (t < 0) return 0;
    const target *tg = &g.targets[t];
    const int w = 480 * tg->k, h = 272 * tg->k;
    size_t off;
    uint8_t *map = take(g.stage, (size_t)w * (size_t)h * 4, &off);
    if (!map) return 0;
    end_pass();
    VkBufferImageCopy c = { .bufferOffset = off, .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                            .imageExtent = { (uint32_t)w, (uint32_t)h, 1 } };
    vkCmdCopyImageToBuffer_(g.cmd[g.frame], tg->color.image, VK_IMAGE_LAYOUT_GENERAL, g.stage[g.frame].buf, 1, &c);
    submit(1);
    for (int i = 0; i < w * h; i++) out[i] = ((const uint32_t *)(const void *)map)[i] | 0xFF000000u;
    return 1;
}

/* ---- setup --------------------------------------------------------------- */

static int vk_backend_init(int w, int h) { (void)w; (void)h; return 0; }
static void vk_backend_shutdown(void) { }
static const psp_render_backend backend = { "vulkan", vk_backend_init, vk_backend_shutdown, vk_draw };

#define CHECK(x) do { if ((x) != VK_SUCCESS) { fprintf(stderr, "vulkan: gagal di baris %d\n", __LINE__); return -1; } } while (0)

void psp_vk_set_texture_scale(int scale) {
    g_texscale = scale >= 4 ? 4 : scale >= 2 ? 2 : 1;
    for (int i = 0; i < 256; i++) g.tex[i].gen = 0;      /* unggah ulang */
}

int psp_vk_init(const psp_vk_host *host, int scale) {
    memset(&g, 0, sizeof g);
    g.h = *host;
    g.dev = host->device;
    g.scale = scale < 1 ? 1 : scale > 4 ? 4 : scale;
#define LOADI(n) n##_ = (PFN_##n)host->gipa(host->instance, #n); if (!n##_) return -1;
    INSTANCE_FUNCS(LOADI)
#define LOADD(n) n##_ = (PFN_##n)vkGetDeviceProcAddr_(g.dev, #n); \
    if (!n##_) { fprintf(stderr, "vulkan: tidak ada %s\n", #n); return -1; }
    DEVICE_FUNCS(LOADD)
    vkGetPhysicalDeviceMemoryProperties_(host->physical_device, &g.memory);

    VkCommandPoolCreateInfo pi = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                   .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
                                   .queueFamilyIndex = host->queue_family };
    CHECK(vkCreateCommandPool_(g.dev, &pi, NULL, &g.pool));
    VkCommandBufferAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                                       .commandPool = g.pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
                                       .commandBufferCount = FRAMES };
    CHECK(vkAllocateCommandBuffers_(g.dev, &ai, g.cmd));
    for (int i = 0; i < FRAMES; i++) {
        VkFenceCreateInfo fi = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
        CHECK(vkCreateFence_(g.dev, &fi, NULL, &g.fence[i]));
        if (make_ring(&g.verts[i], VERT_BYTES, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT) ||
            make_ring(&g.stage[i], STAGE_BYTES, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT))
            return -1;
    }

    VkAttachmentDescription at[2] = {
        { .format = VK_FORMAT_R8G8B8A8_UNORM, .samples = VK_SAMPLE_COUNT_1_BIT,
          .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
          .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
          .initialLayout = VK_IMAGE_LAYOUT_GENERAL, .finalLayout = VK_IMAGE_LAYOUT_GENERAL },
        { .format = VK_FORMAT_D16_UNORM, .samples = VK_SAMPLE_COUNT_1_BIT,
          .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
          .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
          .initialLayout = VK_IMAGE_LAYOUT_GENERAL, .finalLayout = VK_IMAGE_LAYOUT_GENERAL } };
    VkAttachmentReference cr = { 0, VK_IMAGE_LAYOUT_GENERAL }, dr = { 1, VK_IMAGE_LAYOUT_GENERAL };
    VkSubpassDescription sub = { .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS, .colorAttachmentCount = 1,
                                 .pColorAttachments = &cr, .pDepthStencilAttachment = &dr };
    VkRenderPassCreateInfo rp = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, .attachmentCount = 2,
                                  .pAttachments = at, .subpassCount = 1, .pSubpasses = &sub };
    CHECK(vkCreateRenderPass_(g.dev, &rp, NULL, &g.pass));

    VkDescriptorSetLayoutBinding lb = { 0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1,
                                        VK_SHADER_STAGE_FRAGMENT_BIT, NULL };
    VkDescriptorSetLayoutCreateInfo dl = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                           .bindingCount = 1, .pBindings = &lb };
    CHECK(vkCreateDescriptorSetLayout_(g.dev, &dl, NULL, &g.set_layout));
    VkPushConstantRange pr = { VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(push) };
    const VkDescriptorSetLayout both[2] = { g.set_layout, g.set_layout };
    VkPipelineLayoutCreateInfo pl = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 2,
                                      .pSetLayouts = both, .pushConstantRangeCount = 1,
                                      .pPushConstantRanges = &pr };
    CHECK(vkCreatePipelineLayout_(g.dev, &pl, NULL, &g.layout));
    VkDescriptorPoolSize ps = { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 2500 };
    VkDescriptorPoolCreateInfo dp = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
                                      .flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT,
                                      .maxSets = 2500, .poolSizeCount = 1, .pPoolSizes = &ps };
    CHECK(vkCreateDescriptorPool_(g.dev, &dp, NULL, &g.desc_pool));
    VkShaderModuleCreateInfo sm = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                                    .codeSize = sizeof ge_vert_spv, .pCode = ge_vert_spv };
    CHECK(vkCreateShaderModule_(g.dev, &sm, NULL, &g.vert));
    sm.codeSize = sizeof ge_frag_spv; sm.pCode = ge_frag_spv;
    CHECK(vkCreateShaderModule_(g.dev, &sm, NULL, &g.frag));
    for (int i = 0; i < 8; i++) {
        const VkFilter f = i & 1 ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
        VkSamplerCreateInfo si = { .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .magFilter = f, .minFilter = f,
            .addressModeU = i & 2 ? VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE : VK_SAMPLER_ADDRESS_MODE_REPEAT,
            .addressModeV = i & 4 ? VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE : VK_SAMPLER_ADDRESS_MODE_REPEAT,
            .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE };
        CHECK(vkCreateSampler_(g.dev, &si, NULL, &g.sampler[i]));
    }
    for (int i = 0; i < 2; i++)       /* tanpa memori: tekstur tidak dibesarkan */
        if (!g_up[i]) g_up[i] = (uint32_t *)malloc(1024u * 1024u * 4u);
    if (!g_up[1]) { free(g_up[0]); g_up[0] = NULL; }
    if (make_image(&g.white, 1, 1, VK_FORMAT_R8G8B8A8_UNORM, TEX_USAGE)) return -1;
    const uint32_t white = 0xFFFFFFFFu;
    upload(&g.white, &white, 0, 0, 1, 1);
    VkDescriptorSet sets[8] = { 0 };
    g.white_set = descriptor(sets, &g.white, 0);
    g.frame_no = 1;
    g.ready = 1;
    psp_render_set_backend(&backend);
    psp_render_before_read = before_read;
    psp_render_after_write = after_write;
    fprintf(stderr, "render: Vulkan (GPU), resolusi %d\n", g.scale);
    return 0;
}

int psp_vk_pipelines(void) { return g.npipes; }

void psp_vk_shutdown(void) {
    for (int i = 0; i < CACHE_SLOTS; i++) if (g_cache[i].px) cache_drop(i);
    if (!g.ready) return;
    idle();
    g.ready = 0;
    psp_render_before_read = NULL;
    psp_render_after_write = NULL;
    psp_render_select("software");
    for (int i = 0; i < MAX_TARGETS; i++) drop_target(i);
    for (int i = 0; i < MAX_DEPTHS; i++) destroy_image(&g.depths[i].depth);
    for (int i = 0; i < 256; i++) destroy_image(&g.tex[i].im);
    destroy_image(&g.white);
    destroy_image(&g.copy);
    for (int f = 0; f < FRAMES; f++) {
        vkDestroyFence_(g.dev, g.fence[f], NULL);
        vkDestroyBuffer_(g.dev, g.verts[f].buf, NULL); vkFreeMemory_(g.dev, g.verts[f].mem, NULL);
        vkDestroyBuffer_(g.dev, g.stage[f].buf, NULL); vkFreeMemory_(g.dev, g.stage[f].mem, NULL);
    }
    for (int i = 0; i < g.npipes; i++) vkDestroyPipeline_(g.dev, g.pipes[i].pipe, NULL);
    for (int i = 0; i < 8; i++) vkDestroySampler_(g.dev, g.sampler[i], NULL);
    vkDestroyShaderModule_(g.dev, g.vert, NULL);
    vkDestroyShaderModule_(g.dev, g.frag, NULL);
    vkDestroyDescriptorPool_(g.dev, g.desc_pool, NULL);
    vkDestroyDescriptorSetLayout_(g.dev, g.set_layout, NULL);
    vkDestroyPipelineLayout_(g.dev, g.layout, NULL);
    vkDestroyRenderPass_(g.dev, g.pass, NULL);
    vkDestroyCommandPool_(g.dev, g.pool, NULL);
}

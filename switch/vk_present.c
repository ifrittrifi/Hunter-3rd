/* Adapted from the Danball-Senki port (GPL-3.0).
 * Tampilan ke layar. Mode GPU: gambar hasil render_vk.c langsung di-blit ke swapchain.
 * Mode CPU: framebuffer PSP (di VRAM tamu) -> buffer staging -> gambar RGBA8 -> blit. */
#include "vk_present.h"

#include <mesabo2/mesabo2.h>
#include <psprecomp/render.h>
#include <psprecomp/render_vk.h>
#include <stdio.h>
#include <string.h>

uint32_t psp_display_framebuffer(void);
uint32_t psp_display_stride(void);
int      psp_display_format(void);

#define DEVICE_FUNCS(X) \
    X(vkCreateBuffer) X(vkGetBufferMemoryRequirements) X(vkBindBufferMemory) X(vkMapMemory) \
    X(vkCreateImage) X(vkGetImageMemoryRequirements) X(vkBindImageMemory) X(vkAllocateMemory) \
    X(vkCmdPipelineBarrier) X(vkCmdCopyBufferToImage) X(vkCmdBlitImage) X(vkDeviceWaitIdle) \
    X(vkDestroyBuffer) X(vkDestroyImage) X(vkFreeMemory)
#define DECLARE(n) static PFN_##n p_##n;
DEVICE_FUNCS(DECLARE)

static MesaBo2Context ctx;
static VkPhysicalDeviceMemoryProperties memory_props;
static struct {
    VkBuffer buffer; VkDeviceMemory buffer_memory; uint8_t *mapped;
    VkImage image;   VkDeviceMemory image_memory;
} slot[MESABO2_FRAMES_IN_FLIGHT];

static int allocate(const VkMemoryRequirements *r, VkMemoryPropertyFlags want, VkDeviceMemory *out) {
    for (uint32_t i = 0; i < memory_props.memoryTypeCount; i++) {
        if (!(r->memoryTypeBits & (1u << i))) continue;
        if ((memory_props.memoryTypes[i].propertyFlags & want) != want) continue;
        VkMemoryAllocateInfo a = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                   .allocationSize = r->size, .memoryTypeIndex = i };
        return p_vkAllocateMemory(ctx.device, &a, NULL, out) == VK_SUCCESS ? 0 : -1;
    }
    return -1;
}

static int W = 480, H = 272;      /* ukuran gambar: 480x272 dikali resolusi */
static int IW, IH;                /* ukuran buffer: cukup untuk gambar maupun video */
static int gpu_on;
static VkPipelineCache cache;
static int saved_pipes;
#define CACHE_PATH "sdmc:/switch/Hunter-3rd/pipeline.bin"

int vkp_gpu(void) { return gpu_on; }

static void save_cache(void) {
    if (!gpu_on || !cache || psp_vk_pipelines() == saved_pipes) return;
    saved_pipes = psp_vk_pipelines();
    mesabo2_pipeline_cache_save(&ctx, cache, CACHE_PATH);
}

int vkp_init(int gpu, int vsync) {
    W = 480 * psp_render_scale();
    H = 272 * psp_render_scale();
    IW = W > 960 ? W : 960;
    IH = H > 544 ? H : 544;
    mesabo2_prepare();
    MesaBo2Config cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.app_name = "Hunter-3rd";
    /* Jam game 59,94 Hz sedangkan layar 60 Hz. Kalau tampilan menunggu vsync (FIFO), keduanya
     * saling tabrak berkala; tanpa menunggu, hanya jam game yang mengatur tempo. */
    cfg.vsync = vsync;
    cfg.immediate_ok = !vsync;
    cfg.fps_counter = 1;
    /* Bawaan libnx selalu 1280x720, juga saat di dock. Resolusi 3 dan 4 memakai keluaran
     * 1920x1080 di handheld maupun dock (di handheld sistem mengecilkannya ke layar 720p). */
    if (psp_render_scale() >= 3) {
        cfg.width = 1920;
        cfg.height = 1080;
    }
    static VkPhysicalDeviceFeatures features;
    features.dualSrcBlend = VK_TRUE;          /* faktor campur 2x alpha */
    cfg.features = &features;
    int rc = mesabo2_init(&cfg, &ctx);
    if (rc) { fprintf(stderr, "vulkan: mesabo2_init gagal (%d)\n", rc); return -1; }

#define LOAD(n) p_##n = (PFN_##n)ctx.gdpa(ctx.device, #n); if (!p_##n) return -1;
    DEVICE_FUNCS(LOAD)
    PFN_vkGetPhysicalDeviceMemoryProperties props =
        (PFN_vkGetPhysicalDeviceMemoryProperties)ctx.gipa(ctx.instance, "vkGetPhysicalDeviceMemoryProperties");
    if (!props) return -1;
    props(ctx.physical_device, &memory_props);

    for (int i = 0; i < MESABO2_FRAMES_IN_FLIGHT; i++) {
        VkBufferCreateInfo bi = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = IW * IH * 4,
                                  .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT };
        VkMemoryRequirements r;
        if (p_vkCreateBuffer(ctx.device, &bi, NULL, &slot[i].buffer) != VK_SUCCESS) return -1;
        p_vkGetBufferMemoryRequirements(ctx.device, slot[i].buffer, &r);
        if (allocate(&r, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                     &slot[i].buffer_memory)) return -1;
        if (p_vkBindBufferMemory(ctx.device, slot[i].buffer, slot[i].buffer_memory, 0) != VK_SUCCESS ||
            p_vkMapMemory(ctx.device, slot[i].buffer_memory, 0, VK_WHOLE_SIZE, 0,
                          (void **)&slot[i].mapped) != VK_SUCCESS) return -1;

        VkImageCreateInfo ii = { .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
                                 .format = VK_FORMAT_R8G8B8A8_UNORM, .extent = { IW, IH, 1 }, .mipLevels = 1,
                                 .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                                 .tiling = VK_IMAGE_TILING_OPTIMAL,
                                 .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT };
        if (p_vkCreateImage(ctx.device, &ii, NULL, &slot[i].image) != VK_SUCCESS) return -1;
        p_vkGetImageMemoryRequirements(ctx.device, slot[i].image, &r);
        if (allocate(&r, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &slot[i].image_memory)) return -1;
        if (p_vkBindImageMemory(ctx.device, slot[i].image, slot[i].image_memory, 0) != VK_SUCCESS) return -1;
    }
    fprintf(stderr, "vulkan: %s, %ux%u\n", ctx.gpu_name, ctx.extent.width, ctx.extent.height);
    if (gpu) {
        cache = mesabo2_pipeline_cache_load(&ctx, CACHE_PATH);
        const psp_vk_host host = { ctx.instance, ctx.physical_device, ctx.device, ctx.queue,
                                   ctx.queue_family, ctx.gipa, 1, cache };
        gpu_on = psp_vk_init(&host, psp_render_scale()) == 0;
        if (!gpu_on) fprintf(stderr, "vulkan: penggambar GPU gagal, pakai CPU\n");
    }
    return 0;
}

static void image_layout(VkCommandBuffer cmd, VkImage image, VkImageLayout from, VkImageLayout to,
                         VkAccessFlags src, VkAccessFlags dst) {
    VkImageMemoryBarrier b = { .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .srcAccessMask = src,
                               .dstAccessMask = dst, .oldLayout = from, .newLayout = to,
                               .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                               .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = image,
                               .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } };
    p_vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                           0, 0, NULL, 0, NULL, 1, &b);
}

/* Mode GPU: gambar sudah ada di memori GPU, tinggal di-blit. */
static void present_gpu(int stopped) {
    VkImage image = VK_NULL_HANDLE;
    int w = 0, h = 0;
    const int ok = !stopped && psp_vk_display(psp_display_framebuffer(), psp_display_stride(),
                                              psp_display_format(), &image, &w, &h);
    MesaBo2Frame f;
    if (mesabo2_begin_frame(&ctx, &f) != 0) return;
    mesabo2_transition(&ctx, &f, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    if (!ok) {
        mesabo2_clear(&ctx, &f, stopped ? 0.35f : 0.0f, 0.0f, 0.0f, 1.0f);
    } else {
        VkImageBlit blit = {
            .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .srcOffsets = { { 0, 0, 0 }, { w, h, 1 } },
            .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
            .dstOffsets = { { 0, 0, 0 }, { (int32_t)ctx.extent.width, (int32_t)ctx.extent.height, 1 } } };
        p_vkCmdBlitImage(f.cmd, image, VK_IMAGE_LAYOUT_GENERAL, f.image,
                         VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_LINEAR);
    }
    mesabo2_end_frame(&ctx, &f);
    static unsigned frames;
    if (++frames % 600 == 0) save_cache();
}

void vkp_present(int stopped) {
    if (gpu_on) { present_gpu(stopped); return; }
    MesaBo2Frame f;
    if (mesabo2_begin_frame(&ctx, &f) != 0) return;
    mesabo2_transition(&ctx, &f, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    const int s = (int)f.frame_slot;
    if (stopped || !psp_render_read_display((uint32_t *)(void *)slot[s].mapped, psp_display_framebuffer(),
                                            psp_display_stride(), psp_display_format())) {
        mesabo2_clear(&ctx, &f, stopped ? 0.35f : 0.0f, 0.0f, 0.0f, 1.0f);
    } else {
        image_layout(f.cmd, slot[s].image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                     0, VK_ACCESS_TRANSFER_WRITE_BIT);
        VkBufferImageCopy c = { .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                                .imageExtent = { W, H, 1 } };
        p_vkCmdCopyBufferToImage(f.cmd, slot[s].buffer, slot[s].image,
                                 VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
        image_layout(f.cmd, slot[s].image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                     VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                     VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        VkImageBlit blit = {
            .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .srcOffsets = { { 0, 0, 0 }, { W, H, 1 } },
            .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
            .dstOffsets = { { 0, 0, 0 }, { (int32_t)ctx.extent.width, (int32_t)ctx.extent.height, 1 } } };
        p_vkCmdBlitImage(f.cmd, slot[s].image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, f.image,
                         VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_LINEAR);
    }
    mesabo2_end_frame(&ctx, &f);
}

void vkp_shutdown(void) {
    if (!ctx.device) return;
    if (p_vkDeviceWaitIdle) p_vkDeviceWaitIdle(ctx.device);
    if (gpu_on) {
        save_cache();
        psp_vk_shutdown();
        gpu_on = 0;
    }
    for (int i = 0; i < MESABO2_FRAMES_IN_FLIGHT; i++) {
        if (slot[i].buffer) p_vkDestroyBuffer(ctx.device, slot[i].buffer, NULL);
        if (slot[i].buffer_memory) p_vkFreeMemory(ctx.device, slot[i].buffer_memory, NULL);
        if (slot[i].image) p_vkDestroyImage(ctx.device, slot[i].image, NULL);
        if (slot[i].image_memory) p_vkFreeMemory(ctx.device, slot[i].image_memory, NULL);
    }
    mesabo2_shutdown(&ctx);
}

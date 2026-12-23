/* psprecomp - the GE drawn by the GPU (Vulkan 1.0).
 *
 * The CPU still walks display lists, transforms vertices and decodes textures;
 * the GPU fills every pixel, at 1 to 4 times 480x272. Images stay in the
 * GENERAL layout. The host owns instance, device and queue. */
#ifndef PSPRECOMP_RENDER_VK_H
#define PSPRECOMP_RENDER_VK_H

#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#include <vulkan/vulkan.h>
#include <stdint.h>

typedef struct {
    VkInstance instance;
    VkPhysicalDevice physical_device;
    VkDevice device;              /* create it with dualSrcBlend if offered */
    VkQueue queue;
    uint32_t queue_family;
    PFN_vkGetInstanceProcAddr gipa;
    int dual_source;              /* dualSrcBlend was enabled */
    VkPipelineCache cache;        /* may be VK_NULL_HANDLE */
} psp_vk_host;

/* Create the renderer and make it the active backend. 0 on success. */
int  psp_vk_init(const psp_vk_host *host, int scale);
void psp_vk_shutdown(void);
/* Pembesaran tekstur dengan penjaga tepi: 1 (mati), 2 atau 4. */
void psp_vk_set_texture_scale(int scale);
/* Jumlah dan waktu filter tekstur sejak panggilan terakhir. */
void psp_vk_filter_stats(unsigned *count, unsigned *ms);
extern volatile int psp_vk_waiting;    /* 1 selagi menunggu GPU */
unsigned psp_vk_filter_hits(void);     /* tekstur yang diambil dari simpanan hasil filter */
unsigned psp_vk_wait_ms(void);         /* total waktu menunggu GPU sejak panggilan terakhir */
/* Pipelines compiled so far: when it grows, the cache is worth saving. */
int  psp_vk_pipelines(void);

/* Submit what has been drawn and return the image of the buffer on screen, to
 * be blitted by a command buffer submitted to the same queue afterwards.
 * 0 when there is nothing to show. */
int  psp_vk_display(uint32_t base, uint32_t stride, int fmt, VkImage *image, int *width, int *height);
/* The same picture read back as RGBA8, width*height words. For tests. */
int  psp_vk_read_display(uint32_t *out, uint32_t base, uint32_t stride, int fmt);

#endif

#ifndef VK_PRESENT_H
#define VK_PRESENT_H
#include <stdint.h>

/* Tampilkan framebuffer PSP lewat Vulkan (MesaBO2). Panggil dari satu alur saja. */
int  vkp_init(int gpu, int vsync);  /* 0 = berhasil. gpu: gambar dengan GPU */
int  vkp_gpu(void);               /* 1 bila GPU yang menggambar */
void vkp_present(int stopped);    /* stopped != 0: layar merah gelap (game berhenti) */
void vkp_shutdown(void);

#endif

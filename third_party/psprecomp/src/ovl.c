#include "psprecomp/overlay.h"
#include "psprecomp/dispatch.h"
#include "psprecomp/mem.h"

#include <stdio.h>

extern const psp_ovl_desc psp_ovl_table[] __attribute__((weak));

#define MAX_OVL 32
static unsigned char g_active[MAX_OVL];
static void (*g_fail)(uint32_t);

static uint32_t mem_hash(uint32_t at) {
    uint32_t h = 2166136261u;
    for (uint32_t i = 0; i < 256; i++) h = (h ^ psp_read8(at + i)) * 16777619u;
    return h;
}

void psp_ovl_scan(void) {
    if (!psp_ovl_table) return;
    for (int i = 0; i < MAX_OVL && psp_ovl_table[i].name; i++) {
        const psp_ovl_desc *o = &psp_ovl_table[i];
        if (g_active[i] || mem_hash(o->base) != o->hash) continue;
        /* yang tumpang tindih sudah tertimpa: cabut dulu */
        for (int j = 0; j < MAX_OVL && psp_ovl_table[j].name; j++) {
            const psp_ovl_desc *p = &psp_ovl_table[j];
            if (!g_active[j] || p->base >= o->base + o->size || o->base >= p->base + p->size) continue;
            psp_unregister_range(p->base, p->base + p->size);
            g_active[j] = 0;
        }
        psp_unregister_range(o->base, o->base + o->size);
        o->reg();
        g_active[i] = 1;
        fprintf(stderr, "overlay: %s aktif di 0x%08X\n", o->name, o->base);
    }
}

static void miss(uint32_t addr) {
    psp_ovl_scan();
    psp_fn_t fn = psp_lookup(addr);
    if (fn) { fn(); return; }
    if (g_fail) g_fail(addr);
}

void psp_ovl_init(void (*fail)(uint32_t)) {
    g_fail = fail;
    for (int i = 0; i < MAX_OVL; i++) g_active[i] = 0;
    psp_set_miss_handler(miss);
}

/* Instruksi `syscall` hanya muncul bila data di ekor overlay ikut terbaca sebagai kode. */
__attribute__((weak)) void psp_syscall(uint32_t id) {
    fprintf(stderr, "psprecomp: syscall 0x%X dari kode overlay diabaikan\n", id);
}

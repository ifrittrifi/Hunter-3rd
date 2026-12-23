#ifndef PSPRECOMP_OVERLAY_H
#define PSPRECOMP_OVERLAY_H
/* Overlay: kode yang dimuat game saat berjalan ke alamat tetap. Beberapa berbagi alamat.
 * Tabel psp_ovl_table dibuat tools/overlays.py; tanpa tabel itu semuanya tidak berbuat apa-apa. */
#include <stdint.h>

typedef struct {
    const char *name;
    uint32_t base, size;
    uint32_t hash;           /* FNV-1a 256 byte pertama */
    void (*reg)(void);       /* daftarkan fungsinya ke tabel dispatch */
} psp_ovl_desc;

/* Pasang penanganan panggilan ke alamat tak dikenal. `fail` dipanggil bila tetap tidak ada. */
void psp_ovl_init(void (*fail)(uint32_t addr));
/* Cocokkan isi memori dengan daftar overlay; aktifkan yang baru dimuat. */
void psp_ovl_scan(void);

#endif

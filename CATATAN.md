# Port MHP3rd (ULJM05800, English v6.3.0) - catatan per 2026-12-24

Repo harus PRIVATE. Jangan commit ISO, EBOOT, generated/, atau overlay.

## Teruji (PC saja, belum pernah di Switch, belum ada .nro)
Logo, judul, Game Menu, pembuatan karakter (nama, model 3D), dialog konfirmasi.

## Berhenti di
Layar hitam setelah "Begin game without saving? Yes": video PSMF pembuka
permainan baru. sceMpeg masih stub. Gameplay belum tercapai.

## Perbaikan yang dipakai
- psprecomp: vdiv = sub-opcode 7 (bukan 4).
- Loop tunggu vblank 0x0887549C: port/patch.py.
- ISO dibaca langsung: env PES6_DISC_ISO.
- Fungsi firmware tambahan: port/hle/ dan patch threadman.c.
- Overlay ditangkap dari memori (header MWo3), lalu port/overlays.py.
- Font pengganti DejaVu (sceFont).

## Sementara / belum benar
- Kotak UI digambar gelap (workaround di render.c). Penyebab: alamat tekstur
  hampir nol; dugaan terkait baca pointer kosong di awal boot (ra 0x088FBD34).
- Video, ATRAC (musik), jaringan: stub. Suara belum diuji.
- Save: memilih Yes pada "Save this character?" tidak berlanjut.

## Langkah berikut
1. sceMpeg: minimal agar video dianggap selesai.
2. Perbaiki save, lalu tekstur UI.
3. Masuk desa dan quest (overlay baru akan muncul).
4. Lapisan Switch dan build NRO.

## Cara build di PC
Perlu Linux, gcc, cmake, python3 (Pillow untuk port/drive.py).

1. Taruh `dump/EBOOT.elf` (EBOOT milik sendiri, didekripsi PPSSPP) dan `iso/game.iso`.
2. `sh port/build.sh`
3. `sh port/start.sh`, lalu `python3 port/drive.py "w300 start"` (hasil: work/now.png).

Overlay ditangkap ke `work/ovl/` saat game berjalan; jalankan ulang
`python3 -I port/overlays.py && sh port/build_host.sh` sesudah ada overlay baru.

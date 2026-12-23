# Port MHP3rd (ULJM05800, English v6.3.0) - catatan per 2026-12-24

Repo harus PRIVATE: generated/ berisi terjemahan kode game (dipakai GitHub Actions).
Jangan commit ISO atau EBOOT.

## Teruji (PC saja; build Switch dan konsol belum diuji)
Logo, judul, Game Menu, pembuatan karakter (nama, model 3D), dialog konfirmasi.

## Berhenti di
Video pembuka permainan baru sudah dilewati (sceMpeg minimal) dan overlay desa
(`lobby_task`, `game_sub`) termuat. Desa tidak pernah tampil: `lobby_task`
menjalankan pemeriksaan anti-pembajakan (scePauth + checksum). Bila gagal, game
berputar di pesan "Memory Stick dicabut". Pemeriksaan ini sengaja TIDAK dilewati
atau dipalsukan, jadi quest tidak tercapai.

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
- Video (tanpa gambar), ATRAC (musik), jaringan: stub. Suara belum diuji.
- Save: memilih Yes pada "Save this character?" tidak berlanjut.

## Cara build di PC
Perlu Linux, gcc, cmake, python3 (Pillow untuk port/drive.py).

1. Taruh `dump/EBOOT.elf` (EBOOT milik sendiri, didekripsi PPSSPP) dan `iso/game.iso`.
2. `sh port/build.sh`
3. `sh port/start.sh`, lalu `python3 port/drive.py "w300 start"` (hasil: work/now.png).

Overlay ditangkap ke `work/ovl/` saat game berjalan; jalankan ulang
`python3 -I port/overlays.py && sh port/build_host.sh` sesudah ada overlay baru.

## Switch
Actions > build > Run workflow, unduh artifact Hunter-3rd-nro. Di SD card, folder
`/switch/Hunter-3rd/`: `Hunter-3rd.nro`, `EBOOT.elf` (dump PPSSPP, ganti nama), `game.iso`.
Buka hbmenu lewat sebuah game (tahan R). Log: `debug.log`. Keluar: + dan -.
Tombol: A=lingkaran, B=silang, X=segitiga, Y=kotak, stik kanan=D-pad (kamera).
Musik ATRAC3 terbaca di uji PC; efek suara (SAS) masih hening: game belum pernah
memasang voice (__sceSasSetVoice tidak dipanggil), penyebabnya belum ditemukan. Video tanpa gambar. Perender GPU lewat Vulkan (MesaBO2-Switch), belum diuji.
config.ini (opsional): `resolusi=1..4` (bawaan 2), `gpu=0` untuk perender CPU.

Sesudah mengubah kode terjemahan di PC: `sh port/build.sh`, lalu salin `work/generated/*.[ch]` ke `generated/`.

## Status sampai pembuatan karakter
- Jendela dialog: gambarnya ada di paket tampilan bersama (DATA.BIN 0xf94) yang dienkripsi
  dengan proteksi PSP (scePauth). Dekripsi itu tidak dibuat; dipakai kotak gelap pengganti.
- Efek suara: belum berbunyi, sebab belum diketahui.
- Video pembuka: belum ada (sceMpeg tiruan, film langsung selesai).
- Keyboard nama: memakai swkbd di Switch (belum diuji).
- Cacat tampilan: garis kecil berlebih setelah huruf tertentu (mis. N, r); baris merah
  "Minimum of 6..." samar di atas kotak pengganti.

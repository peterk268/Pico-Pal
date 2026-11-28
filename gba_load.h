// ================================================================
// GBA loader (docs/gba-emerald.md §17, phase 2): everything a GBA session
// needs from the SD card before the machine runs. Shared by the games loop
// (a .gba picked in the ROM picker) and the bench (LEFT held at power-on).
//
//   gba_launch_check()  picker side, cheap (one small read): is this the one
//                       game we run?
//   gba_load_image()    the recompiled image in the flash slot: already there
//                       for this firmware, or translated from the ROM now
//   gba_load_rom()      the ROM's 1 MB chunks into PSRAM, then flash
//
// Supported: Pokemon Emerald (US), the clean dump only (SHA-1 f3ae0881...).
// The image is translated from exactly that ROM, so any other bytes would run
// code that doesn't match them. The picker checks the header; the translator
// and the first (full) ROM load each hash the whole file and refuse anything
// else. The image's header and the flash cache tag are written only after
// that check passed, so later launches -- which read only the PSRAM chunks --
// trust the tag: same file name, size and FAT date/time as the file that was
// checked.
//
// The image is made here, from the user's ROM and the recipe in the firmware
// (gba_translate, docs/gba-emerald.md §18): the same bytes as the PC's
// tools/gba_host --pp-out (tools/gba_host/run_tests.sh checks the device's
// way against it).
//
// Flash is written only while core1 is reset (shutdown_lcd(.., true)), with
// nothing else running from flash; the panel is dark meanwhile.
// ================================================================
#pragma once

#if ENABLE_GBA
#include "cores/gba/gba.h"
#include "cores/gba/gba_rt.h"
#include "cores/gba/gba_pp.h"
#include "cores/gba/gba_rec.h"
#include "cores/gba/gba_recipe.h"
#include "cores/gba/gba_emerald.h"
#include "hardware/flash.h"
#include "gba_recipe_data.h"   // build dir: the recipe, embedded by CMakeLists.txt (GBA_RECIPE_LEN 0 if missing)
#if GBA_RECIPE_LEN == 0
#error "ENABLE_GBA needs Emerald's recipe, cores/gba/emerald_usa.recipe (committed; tools/gba_recipe/run_gate.sh --no-run remakes it); then re-run cmake"
#endif
#ifndef GBA_RETRANSLATE   // (settings.h)
#define GBA_RETRANSLATE 0
#endif

#define GBA_SLOT_OFF  0x4C0000u                 // = the image's base - XIP_BASE (gba_rec_uc.c GBA_PP_BASE)
#define GBA_FLASH_END (16u << 20)
#define GBA_BLK       0x1000u                   // flash sector (4 KB): erased + programmed at once
// The last sector is never ours: every UF2 the build makes carries picotool's
// RP2350-E10 workaround block at 0x10FFFF00, so flashing firmware erases that
// sector. (The tag lived there until run 40: every firmware flash threw the
// flash cache away, and the next launch re-read and re-hashed the whole ROM.)
#define GBA_USE_END   (GBA_FLASH_END - GBA_BLK) // the image and the ROM chunks stop before it
#define GBA_TAG_OFF   (GBA_SLOT_OFF - GBA_BLK)  // the flash cache tag: the sector just below the slot
#define GBA_ROM_FILE  (16u << 20)               // Emerald is a 16 MB cart

extern const uint32_t gba_rt_table[];           // cores/gba/gba_rt_m33.S: the helper blob
extern const uint8_t gba_rt_end[];
extern char __flash_binary_end;                 // pico SDK linker script: end of the firmware

// The clean US Emerald (No-Intro): the ROM the recipe, and so the image, is for.
static const uint8_t gba_emerald_sha1[20] = {
	0xf3, 0xae, 0x08, 0x81, 0x81, 0xbf, 0x58, 0x3e, 0x55, 0xda,
	0xf9, 0x62, 0xa9, 0x2b, 0xb4, 0x6f, 0x4f, 0x1d, 0x07, 0xb7,
};

// Flash cache tag. The image and the ROM chunks that didn't fit in PSRAM stay
// in flash between launches; without this, every launch re-read all of them
// from the SD card (~11 MB) only to find each sector already matched. Written
// LAST, after every chunk it names is in flash and the whole file's SHA-1
// checked out, and erased before the full path rewrites anything, so a load
// cut short never leaves a tag that lies. Even so each chunk it names is
// CRC-checked in place before use (fast, from flash). Valid only for the exact
// image (its CRC + size) and the exact ROM file (name, size, FAT date + time)
// it was made with.
#define GBA_TAG_MAGIC   0x47415443u   // "CTAG"
#define GBA_TAG_VERSION 2u            // 2: written only after the SHA-1 check (v1 tags never had one)
typedef struct {
	uint32_t magic, version;
	uint32_t pp_crc, pp_size;     // the image in the slot the chunks sit behind
	uint32_t rom_size;
	uint16_t rom_date, rom_time;  // FILINFO fdate / ftime
	char rom_name[64];            // the file name, no folder
	uint32_t off[16];             // flash offset of ROM chunk c; 0 = not in flash
	uint32_t len[16];
	uint32_t crc[16];             // CRC-32 of the len bytes at off
	uint32_t flash_end;           // first free offset after the chunks
	uint32_t self_crc;            // CRC-32 of everything above
} gba_cache_tag_t;
_Static_assert(sizeof(gba_cache_tag_t) <= GBA_BLK, "tag must fit a sector");

// What the load said: gba_load_msg = the one-line result (or why it failed),
// gba_load_info = details (heap, image, ROM placement), printed by the bench.
static char gba_load_msg[200] = "starting";
static char gba_load_info[1024];
#define GBA_INFO(...) snprintf(gba_load_info + strlen(gba_load_info), sizeof gba_load_info - strlen(gba_load_info), __VA_ARGS__)
#define GBA_FAIL(...) snprintf(gba_load_msg, sizeof gba_load_msg, __VA_ARGS__)
// A failed setup's reason for the picker's bottom bar (the user's texts,
// 2026-11-27); NULL = "Setup failed". The log keeps gba_load_msg.
static const char *gba_fail_short;
#define GBA_WHY_DIRTY "Not a clean dump"
#define GBA_WHY_SD    "SD read failed"

// The setup screen (gba_core.h, docs/gba-emerald.md §18): the long steps of a
// first launch report how far they are, in thousandths of the step. NULL while
// no screen is up (a cached launch, the bench).
enum { GBA_STEP_READ, GBA_STEP_TRANSLATE, GBA_STEP_ROM, GBA_STEPS };
static void (*gba_progress)(int step, uint32_t permille);
static void gba_progress_at(int step, uint64_t done, uint64_t total)
{
	if (gba_progress && total) gba_progress(step, (uint32_t)(done >= total ? 1000 : done * 1000 / total));
}
// True while the setup screen is up: core1 runs render_loop, which is all
// SRAM (its feed IRQs too, on core1), and nothing rings its doorbell -- so
// core0 may write flash without resetting it (the panel stays lit).
static bool gba_setup_live;

// Where the ROM went (gba_load_rom), for the summary line
typedef struct {
	char rom_name[64];
	int n_psram, n_flash;
	uint32_t kb_psram, kb_flash;
} gba_load_stats_t;
static gba_load_stats_t gba_load_st;

// The flash staging buffer must be SRAM (flash is programmed while the QMI,
// which PSRAM also sits behind, is busy) and the heap can't be trusted to have
// it: a static. While the game runs (the card read) it is the audio queue's
// 4th chunk (gba_core.h gba_audio_start), so it is never idle in a session.
static uint8_t gba_stage[GBA_BLK] __attribute__((aligned(4)));

static const uint8_t *gba_slot(void) { return (const uint8_t *)(XIP_BASE + GBA_SLOT_OFF); }

// The file name without its folder ("GBA/x.gba" -> "x.gba")
static const char *gba_basename(const char *path)
{
	const char *b = path;
	for (const char *p = path; *p; p++)
		if (*p == '/') b = p + 1;
	return b;
}

// ---------------------------------------------------------------- CRC-32
// Same as gba_pp_crc32 (so it can check the image's crc), a table per byte
// instead of bit by bit: the bitwise one takes ~0.6 s for the image.
static uint32_t gba_crc_tab[256];
static uint32_t gba_load_crc32(uint32_t crc, const void *p, uint32_t len)
{
	if (!gba_crc_tab[1]) {
		for (uint32_t i = 0; i < 256; i++) {
			uint32_t c = i;
			for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1)));
			gba_crc_tab[i] = c;
		}
	}
	const uint8_t *b = p;
	crc = ~crc;
	while (len--) crc = (crc >> 8) ^ gba_crc_tab[(crc ^ *b++) & 0xFF];
	return ~crc;
}

// ---------------------------------------------------------------- SHA-1
// Plain FIPS 180-1, in-house. Only the first (full) load runs it: 16 MB, ~1 s.
typedef struct {
	uint32_t h[5];
	uint64_t len;          // bytes so far
	uint8_t buf[64];
	uint32_t n;            // bytes in buf
} gba_sha1_t;

#define GBA_ROL(x, n) (((x) << (n)) | ((x) >> (32 - (n))))
static void gba_sha1_block(uint32_t h[5], const uint8_t *p)
{
	uint32_t w[80];
	for (int i = 0; i < 16; i++)
		w[i] = (uint32_t)p[4 * i] << 24 | (uint32_t)p[4 * i + 1] << 16 | (uint32_t)p[4 * i + 2] << 8 | p[4 * i + 3];
	for (int i = 16; i < 80; i++) w[i] = GBA_ROL(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
	uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
	for (int i = 0; i < 80; i++) {
		uint32_t f, k;
		if (i < 20)      { f = (b & c) | (~b & d);          k = 0x5A827999u; }
		else if (i < 40) { f = b ^ c ^ d;                   k = 0x6ED9EBA1u; }
		else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDCu; }
		else             { f = b ^ c ^ d;                   k = 0xCA62C1D6u; }
		const uint32_t t = GBA_ROL(a, 5) + f + e + k + w[i];
		e = d;
		d = c;
		c = GBA_ROL(b, 30);
		b = a;
		a = t;
	}
	h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;
}

static void gba_sha1_init(gba_sha1_t *s)
{
	static const uint32_t iv[5] = { 0x67452301u, 0xEFCDAB89u, 0x98BADCFEu, 0x10325476u, 0xC3D2E1F0u };
	memcpy(s->h, iv, sizeof iv);
	s->len = 0;
	s->n = 0;
}

static void gba_sha1_update(gba_sha1_t *s, const void *data, uint32_t len)
{
	const uint8_t *p = data;
	s->len += len;
	if (s->n) {
		while (len && s->n < 64) { s->buf[s->n++] = *p++; len--; }
		if (s->n < 64) return;
		gba_sha1_block(s->h, s->buf);
		s->n = 0;
	}
	for (; len >= 64; p += 64, len -= 64) gba_sha1_block(s->h, p);
	memcpy(s->buf, p, len);
	s->n = len;
}

static void gba_sha1_final(gba_sha1_t *s, uint8_t out[20])
{
	const uint64_t bits = s->len * 8u;
	const uint8_t pad = 0x80, zero = 0;
	gba_sha1_update(s, &pad, 1);
	while (s->n != 56) gba_sha1_update(s, &zero, 1);
	uint8_t be[8];
	for (int i = 0; i < 8; i++) be[i] = (uint8_t)(bits >> (56 - 8 * i));
	gba_sha1_update(s, be, 8);
	for (int i = 0; i < 20; i++) out[i] = (uint8_t)(s->h[i / 4] >> (24 - 8 * (i % 4)));
}

// ---------------------------------------------------------------- flash
// Write one 4 KB sector of flash at off from the SRAM staging buffer, unless
// it already holds exactly that.
static bool gba_flash_block(uint32_t off, const uint8_t *stage, uint32_t len)
{
	if (memcmp((const void *)(XIP_BASE + off), stage, len) == 0) return false;
	uint32_t ints = save_and_disable_interrupts();
	flash_range_erase(off, GBA_BLK);   // 4 KB sector
	flash_range_program(off, stage, (len + FLASH_PAGE_SIZE - 1) & ~(FLASH_PAGE_SIZE - 1));
	restore_interrupts(ints);
	return true;
}

// A stream of sectors into flash, written 64 KB block by 64 KB block (run 44).
// The sectors of a block are gathered in a PSRAM buffer, compared with what
// flash holds, and then written either way that's faster:
//  - the whole block given and GBA_FW_WHOLE_MIN or more sectors changed: one
//    64 KB erase (~150 ms) and all 16 sectors programmed (the unchanged ones
//    with their own bytes);
//  - else each changed sector on its own (4 KB erase ~45 ms + program), as
//    gba_flash_block always did.
// A sector rewrote ~65 ms before (run 43); a whole block is ~4x faster. Every
// programmed sector is read back. Sectors must come in address order (a
// block is written when its last sector comes, or at gba_fw_end), each from
// gba_stage, the rest of the sector past its bytes 0xFF. No buffer (no
// PSRAM): sector by sector, as before.
#define GBA_FW_BLOCK     (64u * 1024)
#define GBA_FW_SECTORS   (GBA_FW_BLOCK / GBA_BLK)
#define GBA_FW_WHOLE_MIN 6
typedef struct {
	uint8_t *buf;          // GBA_FW_BLOCK + one sector (the incoming one, while a block is flushed); PSRAM
	bool tried;            // the buffer was asked for
	uint32_t block;        // flash offset of the block gathered; ~0u = none
	uint16_t have;         // bit per sector: given
	uint16_t len[GBA_FW_SECTORS];   // bytes given per sector (the rest of it reads 0xFF)
	int rewritten;         // sectors whose bytes changed
	int whole;             // blocks erased whole
	bool fail;             // a sector read back wrong
} gba_fw_t;

// Sector i of the gathered block from the buffer into flash (erased), checked
static void gba_fw_program(gba_fw_t *w, int i)
{
	const uint32_t off = w->block + (uint32_t)i * GBA_BLK;
	memcpy(gba_stage, w->buf + (uint32_t)i * GBA_BLK, GBA_BLK);   // (programmed from SRAM: the QMI is busy)
	uint32_t ints = save_and_disable_interrupts();
	flash_range_program(off, gba_stage, (w->len[i] + FLASH_PAGE_SIZE - 1) & ~(FLASH_PAGE_SIZE - 1));
	restore_interrupts(ints);
	if (memcmp((const void *)(XIP_BASE + off), gba_stage, w->len[i]) != 0) w->fail = true;
}

static void gba_fw_flush(gba_fw_t *w)
{
	if (w->block == ~0u) return;
	uint16_t changed = 0;
	for (int i = 0; i < (int)GBA_FW_SECTORS; i++) {
		if ((w->have >> i & 1) &&
		    memcmp((const void *)(XIP_BASE + w->block + (uint32_t)i * GBA_BLK), w->buf + (uint32_t)i * GBA_BLK, w->len[i]) != 0)
			changed |= (uint16_t)(1u << i);
	}
#if GBA_SETUP_TEST == 2   // (settings.h) every sector rewritten, as when the image's format changes
	changed = w->have;
#endif
	const int n = __builtin_popcount(changed);
	if (w->have == 0xFFFFu && n >= GBA_FW_WHOLE_MIN) {
		uint32_t ints = save_and_disable_interrupts();
		flash_range_erase(w->block, GBA_FW_BLOCK);   // (64 KB aligned: one block erase)
		restore_interrupts(ints);
		for (int i = 0; i < (int)GBA_FW_SECTORS; i++) gba_fw_program(w, i);
		w->whole++;
	} else {
		for (int i = 0; i < (int)GBA_FW_SECTORS; i++) {
			if (!(changed >> i & 1)) continue;
			uint32_t ints = save_and_disable_interrupts();
			flash_range_erase(w->block + (uint32_t)i * GBA_BLK, GBA_BLK);
			restore_interrupts(ints);
			gba_fw_program(w, i);
		}
	}
	w->rewritten += n;
	w->block = ~0u;
	w->have = 0;
}

static void gba_fw_begin(gba_fw_t *w)
{
	memset(w, 0, sizeof *w);
	w->block = ~0u;
}

// The sector at off (sector aligned): len bytes in gba_stage
static void gba_fw_sector(gba_fw_t *w, uint32_t off, uint32_t len)
{
	if (!w->tried) {   // (asked for at the first write: the ROM's placement has taken its PSRAM by then)
		w->tried = true;
		w->buf = psram_malloc(GBA_FW_BLOCK + GBA_BLK);
	}
	if (!w->buf) {
		w->rewritten += gba_flash_block(off, gba_stage, len);
		return;
	}
	const uint32_t block = off & ~(GBA_FW_BLOCK - 1);
	const int i = (int)((off - block) / GBA_BLK);
	if (block != w->block && w->block != ~0u) {   // out of order, or a block left unfinished: write it first
		uint8_t *in = w->buf + GBA_FW_BLOCK;
		memcpy(in, gba_stage, GBA_BLK);
		gba_fw_flush(w);   // (uses gba_stage)
		memcpy(gba_stage, in, GBA_BLK);
	}
	w->block = block;
	memcpy(w->buf + (uint32_t)i * GBA_BLK, gba_stage, GBA_BLK);   // (its tail past len is 0xFF: the callers' rule)
	w->len[i] = (uint16_t)len;
	w->have |= (uint16_t)(1u << i);
	if (i == (int)GBA_FW_SECTORS - 1) gba_fw_flush(w);   // the block's last sector: write it now
}

// Everything given written; false if a sector read back wrong
static bool gba_fw_end(gba_fw_t *w)
{
	gba_fw_flush(w);
	if (w->buf) psram_free(w->buf);
	w->buf = NULL;
	return !w->fail;
}

// Copy len bytes of the open file at pos into flash at off (sector aligned),
// through the block writer, hashing them on the way when sha is given. 0, or
// -1 on a read error.
static int gba_flash_from_file(FIL *fil, uint32_t pos, uint32_t off, uint32_t len, gba_sha1_t *sha, gba_fw_t *fw)
{
	if (f_lseek(fil, pos) != FR_OK) return -1;
	for (uint32_t done = 0; done < len; done += GBA_BLK) {
		uint32_t n = len - done < GBA_BLK ? len - done : GBA_BLK;
		UINT br = 0;
		memset(gba_stage, 0xFF, GBA_BLK);
		if (f_read(fil, gba_stage, n, &br) != FR_OK || br != n) return -1;
		if (sha) gba_sha1_update(sha, gba_stage, n);
		gba_fw_sector(fw, off + done, n);
		gba_progress_at(GBA_STEP_ROM, pos + done + n, GBA_ROM_FILE);   // (the ROM file's chunks, in order)
	}
	return 0;
}

// ---------------------------------------------------------------- the picker
// The cart header (0xA0-0xBF): title, game code, maker, version. Emerald (US)
// = "POKEMON EMER" / "BPEE" / "01" / version 0. Cheap, and it turns away
// every other GBA game with a clear message before anything heavy starts.
static bool gba_header_is_emerald(const uint8_t h[32])
{
	return memcmp(h, "POKEMON EMERBPEE01", 18) == 0 && h[0x1C] == 0x00;
}

// For load_cart_rom_file, with the card mounted and the ROM open: can this
// file be played? false + a short reason for the picker's bottom bar.
bool gba_launch_check(FIL *rom, const char **why)
{
	uint8_t h[32];
	UINT br = 0;
	if (f_size(rom) != GBA_ROM_FILE || f_lseek(rom, 0xA0) != FR_OK || f_read(rom, h, sizeof h, &br) != FR_OK ||
	    br != sizeof h || !gba_header_is_emerald(h)) {
		*why = "Emerald (US) only";
		return false;
	}
	if ((uintptr_t)&__flash_binary_end > XIP_BASE + GBA_TAG_OFF) {   // never write over the firmware
		*why = "Firmware too big for GBA";
		return false;
	}
	return true;   // (the image: in the slot already, or translated at the launch)
}

// ---------------------------------------------------------------- the image
// The recompiled image (cores/gba/gba_pp.h) runs from the flash slot. It is a
// function of: the translator (GBA_PP_VERSION), the slot's address, the helper
// blob in this firmware, the recipe in this firmware, the ROM (only the clean
// Emerald is ever translated) and the addresses the runtime's C takes over
// (gba_emerald.h). The header records each, so a slot image whose record
// matches -- and whose bytes still match its CRC -- is exactly what translating
// again would write: it's used as it is.

// What this firmware makes an image from (the ROM's fields come from the ROM)
static void gba_image_inputs(gba_pp_in_t *in)
{
	memset(in, 0, sizeof *in);
	in->base = XIP_BASE + GBA_SLOT_OFF;
	in->blob = (const uint8_t *)gba_rt_table;
	in->blob_len = (uint32_t)(gba_rt_end - (const uint8_t *)gba_rt_table);
	memcpy(in->rom_sha1, gba_emerald_sha1, sizeof in->rom_sha1);
	in->recipe_crc = gba_pp_crc32(0, gba_recipe_bin, GBA_RECIPE_LEN);
#if GBA_TALL_VIEW   // the taller picture's game patches are in the image: part of its key
	in->recipe_crc = gba_pp_crc32(in->recipe_crc, (const uint8_t *)gba_em_patches, sizeof gba_em_patches);
#endif
	in->idle_pc = GBA_EM_IDLE_PC;
	in->twait_pc = GBA_EM_TWAIT_PC;
	in->fprog_pc = GBA_EM_FPROG_PC;
	in->mix_pc = GBA_EM_MIX_PC;
	in->irq_pc = GBA_EM_IRQ_PC;
}

// The slot's image if it is this firmware's and intact, else NULL
static const gba_pp_hdr_t *gba_slot_image(const gba_pp_in_t *in)
{
	const uint8_t *slot = gba_slot();
	const gba_pp_hdr_t *h = (const gba_pp_hdr_t *)slot;
	if (h->magic != GBA_PP_MAGIC || h->version != GBA_PP_VERSION || h->base != in->base ||
	    h->total_size > GBA_USE_END - GBA_SLOT_OFF || h->blob_len != in->blob_len ||
	    h->blob_crc != gba_pp_crc32(0, in->blob, in->blob_len) || h->recipe_crc != in->recipe_crc ||
	    memcmp(h->rom_sha1, in->rom_sha1, sizeof h->rom_sha1) != 0 || h->idle_pc != in->idle_pc ||
	    h->twait_pc != in->twait_pc || h->fprog_pc != in->fprog_pc || h->mix_pc != in->mix_pc || h->irq_pc != in->irq_pc)
		return NULL;
	if (!gba_pp_check(slot, h->total_size, 0) ||
	    gba_load_crc32(0, slot + GBA_PP_HDR, h->total_size - GBA_PP_HDR) != h->crc)
		return NULL;
	return h;
}

// The image's bytes, in order, into the slot's sectors through gba_stage and
// the block writer. Sector 0 (the header + the blob's start) is kept aside
// and written last, by gba_translate, once everything after it is in flash
// (so the slot's first block goes sector by sector).
typedef struct {
	uint32_t sector;    // image offset of the sector being filled
	uint32_t fill;      // its bytes so far
	uint8_t *head;      // sector 0
	int sectors;
	uint32_t est;       // the image's expected size, for the setup screen's bar
	gba_fw_t fw;
} gba_slot_writer_t;

static void gba_slot_sector_out(gba_slot_writer_t *w)
{
	if (w->sector) {
		memset(gba_stage + w->fill, 0xFF, GBA_BLK - w->fill);   // (the last one's tail: as erased)
		gba_fw_sector(&w->fw, GBA_SLOT_OFF + w->sector, w->fill);
		w->sectors++;
	}
	w->sector += GBA_BLK;
	w->fill = 0;
	// the code streamed out is 80% of the step (the passes before it: 20%)
	if (gba_progress && w->est) gba_progress(GBA_STEP_TRANSLATE, 200 + (uint32_t)(800ull * (w->sector < w->est ? w->sector : w->est) / w->est));
}

// gba_pp_out_t.progress: the translator's first two passes write nothing, 10% each
static void gba_tr_progress(void *arg, int pass, uint32_t done, uint32_t total)
{
	(void)arg;
	if (pass < 2 && total) gba_progress_at(GBA_STEP_TRANSLATE, (uint64_t)pass * total + done, 10ull * total);
}

static int gba_slot_write(void *arg, uint32_t at, const uint8_t *p, uint32_t n)
{
	gba_slot_writer_t *w = arg;
	if (at != w->sector + w->fill || at + n > GBA_USE_END - GBA_SLOT_OFF) return -1;   // in order, inside the area
	while (n) {
		const uint32_t m = GBA_BLK - w->fill < n ? GBA_BLK - w->fill : n;
		memcpy((w->sector ? gba_stage : w->head) + w->fill, p, m);
		w->fill += m;
		p += m;
		n -= m;
		if (w->fill == GBA_BLK) gba_slot_sector_out(w);
	}
	return 0;
}

static void gba_free_arg(void *p) { free(p); }

// gba_setup_needed's slot check, kept for gba_load_image (the CRC takes ~0.4 s):
// 0 = none this launch, else the microseconds it took + 1
static uint32_t gba_slot_checked;
static const gba_pp_hdr_t *gba_slot_checked_pp;

// Translate the image from the ROM at rom_path into the slot. The ROM is read
// once, in order: its SHA-1 (nothing is written unless it's the clean
// Emerald), its chunk layout (for the header) and its code prefix (what the
// translator reads, ~2.9 MB) into PSRAM. Peak PSRAM ~5.7 MB: the prefix + the
// recipe + the translator's tables (a flag byte per code halfword, the block
// table); the prefix is freed before the 1 MB dispatch hash.
static const gba_pp_hdr_t *gba_translate(const char *rom_path, const gba_pp_in_t *in_base, bool had_image)
{
	const uint32_t t0 = time_us_32();
	// the big locals on the heap, not the 8 KB stack
	struct gba_tr_work {
		FIL fil;
		gba_sha1_t sha;
		gba_rt_layout_t lt;
		gba_pp_hdr_t h;
		gba_pp_in_t in;
		gba_recipe_t rc;
	} *tw = calloc(1, sizeof *tw);
	if (!tw) {
		GBA_FAIL("no memory for the translator");
		return NULL;
	}
	const gba_pp_hdr_t *pp = NULL;
	uint8_t *prefix = NULL, *piece = NULL;
	// (the image in the slot now is the size this one will be, nearly always)
	const gba_pp_hdr_t *prev = (const gba_pp_hdr_t *)gba_slot();
	gba_slot_writer_t w = { .sector = 0, .fill = GBA_PP_HDR,
	                        .est = prev->magic == GBA_PP_MAGIC && prev->total_size <= GBA_USE_END - GBA_SLOT_OFF
	                                   ? prev->total_size : 5756896u };
	gba_fw_begin(&w.fw);
	tw->in = *in_base;
	if (gba_recipe_parse(&tw->rc, gba_recipe_bin, GBA_RECIPE_LEN) ||
	    memcmp(tw->rc.sha1, gba_emerald_sha1, sizeof tw->rc.sha1) != 0) {
		GBA_FAIL("the recipe in this firmware is broken");
		goto out;
	}
	const uint32_t need = gba_rec_rom_need(&tw->rc);
	if (f_open(&tw->fil, rom_path, FA_READ) != FR_OK) {
		GBA_FAIL("%s: can't open it", rom_path);
		goto out;
	}
	const uint32_t size = (uint32_t)f_size(&tw->fil);
	if (size != GBA_ROM_FILE || !need || need > size) {
		GBA_FAIL("%s: not a 16 MB ROM", gba_basename(rom_path));
		f_close(&tw->fil);
		goto out;
	}
	enum { PIECE = 32 * 1024 };
	prefix = malloc(need);
	piece = prefix ? malloc(PIECE) : NULL;
	if (!piece) {
		GBA_FAIL("no PSRAM for the ROM's code (%lu KB; PSRAM %lu of %lu KB used)", (unsigned long)(need / 1024),
		         (unsigned long)(sfe_mem_psram_used() / 1024), (unsigned long)(sfe_mem_psram_size() / 1024));
		f_close(&tw->fil);
		goto out;
	}
	// the ROM, once, in order
	gba_sha1_init(&tw->sha);
	gba_rt_layout_init(&tw->lt);
	bool read_ok = true;
	for (uint32_t pos = 0; pos < size && read_ok;) {
		uint8_t *dst = pos < need ? prefix + pos : piece;
		const uint32_t lim = pos < need ? need - pos : size - pos;
		const uint32_t n = lim < PIECE ? lim : PIECE;
		UINT br = 0;
		read_ok = f_read(&tw->fil, dst, n, &br) == FR_OK && br == n;
		gba_sha1_update(&tw->sha, dst, n);
		gba_rt_layout_feed(&tw->lt, dst, n);
		pos += n;
		gba_progress_at(GBA_STEP_READ, pos, size);
	}
	f_close(&tw->fil);
	free(piece);
	piece = NULL;
	uint8_t d[20];
	gba_sha1_final(&tw->sha, d);
	tw->in.zero_len = gba_rt_layout_end(&tw->lt, tw->in.rom_len, tw->in.rom_fill);
	const uint32_t t_read = time_us_32() - t0;
	if (!read_ok) {
		gba_fail_short = GBA_WHY_SD;
		GBA_FAIL("ROM read failed");
		goto out;
	}
	if (memcmp(d, gba_emerald_sha1, sizeof d) != 0) {   // nothing written: the slot is as it was
		gba_fail_short = GBA_WHY_DIRTY;
		GBA_FAIL("%s is not a clean Pokemon Emerald (US) dump (SHA-1 %02x%02x%02x%02x...)", gba_basename(rom_path), d[0],
		         d[1], d[2], d[3]);
		goto out;
	}

#if GBA_TALL_VIEW
	// the taller picture's game patches, into the code before it's translated
	// (the SHA-1 above is the clean ROM's)
	if (gba_em_patch_apply(prefix, 0x08000000u, need) < 0) {
		GBA_FAIL("the taller picture's patches don't match this ROM");
		goto out;
	}
#endif

	// translate: everything after sector 0 goes into flash as it's made
	w.head = malloc(GBA_BLK);
	if (!w.head) {
		GBA_FAIL("no memory for the translator");
		goto out;
	}
	gba_pp_out_t o = { .write = gba_slot_write, .arg = &w, .progress = gba_tr_progress };
	const uint32_t t1 = time_us_32();
	const size_t psram0 = sfe_mem_psram_used();
	const int r = gba_pp_translate(&tw->rc, prefix, need, &tw->in, &o, gba_free_arg, prefix, &tw->h);
	prefix = NULL;   // (freed by gba_pp_translate once the code was out)
	gba_recipe_free(&tw->rc);
	if (!r && w.fill) gba_slot_sector_out(&w);   // the last, short sector
	const bool fw_ok = gba_fw_end(&w.fw);        // (the last block; the buffer back)
	const uint32_t t_tr = time_us_32() - t1;
	if (r || !fw_ok) {
		GBA_FAIL("translating the image failed (%s; PSRAM %lu of %lu KB used)",
		         !fw_ok ? "a sector read back wrong" : o.fail ? "flash write" : "out of memory?",
		         (unsigned long)(sfe_mem_psram_used() / 1024), (unsigned long)(sfe_mem_psram_size() / 1024));
		goto out;
	}
	// sector 0 last: the header, then the blob's start
	memcpy(gba_stage, w.head, GBA_BLK);
	memset(gba_stage, 0, GBA_PP_HDR);
	memcpy(gba_stage, &tw->h, sizeof tw->h);
	const int rewritten = w.fw.rewritten + gba_flash_block(GBA_SLOT_OFF, gba_stage, GBA_BLK);
	w.sectors++;
	const uint8_t *slot = gba_slot();
	pp = gba_pp_check(slot, tw->h.total_size, 0);
	if (pp && gba_load_crc32(0, slot + GBA_PP_HDR, tw->h.total_size - GBA_PP_HDR) != tw->h.crc) pp = NULL;
	if (!pp) {
		GBA_FAIL("writing the image failed (CRC)");
		goto out;
	}
	GBA_INFO("image translated (%s): %u KB, CRC %08lx, %d/%d sectors rewritten (%d blocks whole) | read+SHA-1 %lu ms, "
	         "translate+flash %lu ms | PSRAM %lu KB used before\n",
	         had_image ? "RETRANSLATE" : "new", (unsigned)(tw->h.total_size / 1024), (unsigned long)tw->h.crc, rewritten,
	         w.sectors, w.fw.whole, (unsigned long)(t_read / 1000), (unsigned long)(t_tr / 1000),
	         (unsigned long)(psram0 / 1024));
out:
	free(w.head);
	free(piece);
	free(prefix);
	gba_recipe_free(&tw->rc);
	free(tw);
	return pp;
}

// The image for this session into the flash slot (the card is mounted and
// core1 is reset): this firmware's image already there (CRC checked, nothing
// read off the card), else translated from the ROM. NULL + gba_load_msg on
// failure.
static const gba_pp_hdr_t *gba_load_image(const char *rom_path)
{
	if ((uintptr_t)&__flash_binary_end > XIP_BASE + GBA_TAG_OFF) {   // never write over the firmware
		GBA_FAIL("firmware (%lu KB) reaches the GBA area at %lu KB: move GBA_SLOT_OFF",
		         (unsigned long)(((uintptr_t)&__flash_binary_end - XIP_BASE) / 1024), (unsigned long)(GBA_TAG_OFF / 1024));
		return NULL;
	}
	gba_pp_in_t in;
	gba_image_inputs(&in);
	const uint32_t t0 = time_us_32();
	// (gba_setup_needed may have checked the slot already this launch)
	const uint32_t checked = gba_slot_checked;
	const gba_pp_hdr_t *pp = checked ? gba_slot_checked_pp : gba_slot_image(&in);
	gba_slot_checked = 0;
	if (pp && !GBA_RETRANSLATE) {
		GBA_INFO("image: %u KB in flash, this firmware's (CRC %08lx, checked in %lu ms)\n", (unsigned)(pp->total_size / 1024),
		         (unsigned long)pp->crc, (unsigned long)((checked ? checked - 1 : time_us_32() - t0) / 1000));
		return pp;
	}
	// core1 must be off flash: reset, or in the setup screen's render_loop
	if (!__atomic_load_n(&core1_needs_launch, __ATOMIC_ACQUIRE) && !gba_setup_live) {
		GBA_FAIL("core1 did not stop, so flash can't be written: power-cycle and retry");
		return NULL;
	}
	return gba_translate(rom_path, &in, pp != NULL);
}

// ---------------------------------------------------------------- the ROM
// The ROM at path ("GBA/<name>.gba"), chunk by chunk into map: PSRAM while it
// lasts, then flash after the image. Call it after the machine took its PSRAM
// (EWRAM pages, save chip, BIOS stub): the chunks take what is left. The card
// is mounted and core1 is reset.
//
// The quick path (the tag names this file and image, and every chunk it puts
// in flash still CRC-checks there): only the PSRAM chunks are read. The full
// path reads the whole file in order -- each chunk's stored bytes into PSRAM
// or flash, and its tail, which must be all fill (gba_rt_rom_layout) -- hashes
// it, and writes the tag only if the SHA-1 is the clean Emerald's.
// The ROM chunks gba_load_rom put in PSRAM, per chunk: P main pool (malloc),
// X explicit heap (psram_malloc), F flash written, C flash cache, . empty.
// Kept so the session can give them back (gba_rom_free), even after a load
// that failed part way.
static char gba_rom_where[17] = "................";
static uint8_t *gba_rom_buf[16];

static void gba_rom_free(void)
{
	for (int c = 0; c < 16; c++) {
		if (!gba_rom_buf[c]) continue;
		if (gba_rom_where[c] == 'X') psram_free(gba_rom_buf[c]);
		else free(gba_rom_buf[c]);
		gba_rom_buf[c] = NULL;
	}
}

// Where the ROM's flash chunks start: the first sector after the image
static uint32_t gba_rom_flash_start(const gba_pp_hdr_t *pp)
{
	return (GBA_SLOT_OFF + pp->total_size + GBA_BLK - 1) & ~(GBA_BLK - 1);
}

static const gba_cache_tag_t *gba_tag(void) { return (const gba_cache_tag_t *)(XIP_BASE + GBA_TAG_OFF); }

// The tag's own fields say it was made for this image and this ROM file (name,
// size, FAT date + time). gba_load_rom then CRC-checks each chunk it names.
static bool gba_tag_matches(const gba_pp_hdr_t *pp, const FILINFO *fno, const char *name)
{
	const gba_cache_tag_t *old = gba_tag();
	const uint32_t flash_at = gba_rom_flash_start(pp);
	return old->magic == GBA_TAG_MAGIC && old->version == GBA_TAG_VERSION &&
	       old->self_crc == gba_load_crc32(0, old, offsetof(gba_cache_tag_t, self_crc)) && old->pp_crc == pp->crc &&
	       old->pp_size == pp->total_size && old->rom_size == fno->fsize && old->rom_date == fno->fdate &&
	       old->rom_time == fno->ftime && strncmp(old->rom_name, name, sizeof old->rom_name) == 0 &&
	       old->flash_end >= flash_at && old->flash_end <= GBA_USE_END;
}

// Before the load (card mounted, nothing placed yet): will this launch do
// setup work -- translate the image, or copy the ROM into flash the full way
// (no tag for this file and image)? Then the setup screen goes up for it.
// *translate: the image is to be made (the slot has none for this firmware).
static bool gba_setup_needed(const char *rom_path, bool *translate)
{
#if GBA_SETUP_TEST == 1   // (settings.h) 64 of the image's sectors gone: it is translated again, they're rewritten
	if (__atomic_load_n(&core1_needs_launch, __ATOMIC_ACQUIRE)) {
		for (uint32_t s = 1; s <= 64; s++) {
			uint32_t ints = save_and_disable_interrupts();
			flash_range_erase(GBA_SLOT_OFF + s * GBA_BLK, GBA_BLK);
			restore_interrupts(ints);
		}
	}
#elif GBA_SETUP_TEST == 2   // a full rewrite: no header, no tag -- and gba_fw_flush rewrites every sector
	if (__atomic_load_n(&core1_needs_launch, __ATOMIC_ACQUIRE)) {
		uint32_t ints = save_and_disable_interrupts();
		flash_range_erase(GBA_TAG_OFF, GBA_BLK);
		flash_range_erase(GBA_SLOT_OFF, GBA_BLK);
		restore_interrupts(ints);
	}
#endif
	gba_pp_in_t in;
	gba_image_inputs(&in);
	const uint32_t t0 = time_us_32();
	const gba_pp_hdr_t *pp = gba_slot_image(&in);
	gba_slot_checked = time_us_32() - t0 + 1;
	gba_slot_checked_pp = pp;
	*translate = !pp || GBA_RETRANSLATE;
	if (*translate) return true;
	FILINFO fno;
	if (f_stat(rom_path, &fno) != FR_OK) return false;   // (the load itself says why)
	return !gba_tag_matches(pp, &fno, gba_basename(rom_path));
}

static bool gba_load_rom(const char *path, const gba_pp_hdr_t *pp, gba_rom_map_t *map)
{
	FIL fil;
	FILINFO fno;
	const char *name = gba_basename(path);
	snprintf(gba_load_st.rom_name, sizeof gba_load_st.rom_name, "%s", name);
	if (f_stat(path, &fno) != FR_OK || f_open(&fil, path, FA_READ) != FR_OK) {
		GBA_FAIL("%s: can't open it", path);
		return false;
	}
	if (f_size(&fil) != GBA_ROM_FILE) {
		GBA_FAIL("%s: not a 16 MB ROM", name);
		f_close(&fil);
		return false;
	}
	uint32_t flash_at = gba_rom_flash_start(pp);
	const uint32_t t0 = time_us_32();
	gba_fw_t fw;   // the flash chunks' sectors, 64 KB block by block
	gba_fw_begin(&fw);
	// The flash cache tag: if it was made for this image and this ROM file and
	// every chunk it names still checks out in flash, those chunks are used
	// where they are, unread. Else it is erased before anything is written.
	const gba_cache_tag_t *old = gba_tag();
	bool cached = gba_tag_matches(pp, &fno, name);
	int n_cached = 0;
	for (uint32_t c = 0; cached && c < 16; c++) {
		if (!old->off[c]) continue;
		if (c == 0 || old->len[c] != pp->rom_len[c] || old->off[c] < flash_at || old->off[c] + old->len[c] > old->flash_end ||
		    gba_load_crc32(0, (const void *)(XIP_BASE + old->off[c]), old->len[c]) != old->crc[c])
			cached = false;
		n_cached++;
	}
	gba_cache_tag_t tag;
	memset(&tag, 0, sizeof tag);
	if (cached) {
		memcpy(tag.off, old->off, sizeof tag.off);
		memcpy(tag.len, old->len, sizeof tag.len);
		memcpy(tag.crc, old->crc, sizeof tag.crc);
		flash_at = old->flash_end;
	} else {
		n_cached = 0;
		if (old->magic != 0xFFFFFFFFu) {   // not already erased
			uint32_t ints = save_and_disable_interrupts();
			flash_range_erase(GBA_TAG_OFF, GBA_BLK);
			restore_interrupts(ints);
		}
	}
	const uint32_t t_check = time_us_32() - t0;

	// Placement, before anything is read: chunk 0 first (it must be in PSRAM:
	// the cart GPIO bytes are patched into it live), then the rest largest
	// first, each into the main PSRAM pool, else the explicit heap, else flash
	// -- so the smaller chunks fill the gaps.
	uint8_t order[16], n_order = 0;
	// (where / buf: gba_rom_where / gba_rom_buf, kept for gba_rom_free)
	char *const where = gba_rom_where;
	uint8_t **const buf = gba_rom_buf;
	gba_rom_free();   // a load that failed before
	memcpy(where, "................", 17);
	for (uint32_t c = 0; c < 16; c++) {
		map->len[c] = pp->rom_len[c];
		map->fill[c] = pp->rom_fill[c];
		map->ptr[c] = NULL;
		if (map->len[c]) order[n_order++] = (uint8_t)c;
	}
	for (int i = 1; i < n_order; i++) {
		for (int j = i + 1; j < n_order; j++) {
			if (map->len[order[j]] > map->len[order[i]]) { uint8_t t = order[i]; order[i] = order[j]; order[j] = t; }
		}
	}
	gba_load_stats_t *st = &gba_load_st;
	st->n_psram = st->n_flash = 0;
	st->kb_psram = st->kb_flash = 0;
	for (int k = 0; k < n_order; k++) {
		const uint32_t c = order[k];
		if (tag.off[c]) {   // in the flash cache, checked above
			map->ptr[c] = (const uint8_t *)(XIP_BASE + tag.off[c]);
			where[c] = 'C';
			continue;
		}
		buf[c] = malloc(map->len[c]);
		where[c] = 'P';
		if (!buf[c]) { buf[c] = psram_malloc(map->len[c]); where[c] = 'X'; }
		if (!buf[c]) where[c] = 'F';
	}
	if (where[0] == 'F') {   // chunk 0 must be writable
		GBA_FAIL("no PSRAM for ROM chunk 0 (%lu KB)", (unsigned long)(map->len[0] / 1024));
		goto fail;
	}

	// The reads, in file order (the hash needs it)
	gba_sha1_t sha;
	gba_sha1_init(&sha);
	int rom_blocks = 0;
	for (uint32_t c = 0; c < 16; c++) {
		const uint32_t len = map->len[c];
		if (where[c] == 'C') {
			st->n_flash++;
			st->kb_flash += len / 1024;
			continue;
		}
		if (buf[c]) {
			UINT br = 0;
			if (f_lseek(&fil, c * GBA_ROM_CHUNK) != FR_OK || f_read(&fil, buf[c], len, &br) != FR_OK || br != len) {
				gba_fail_short = GBA_WHY_SD;
				GBA_FAIL("ROM read failed (chunk %lu)", (unsigned long)c);
				goto fail;
			}
			if (!cached) gba_sha1_update(&sha, buf[c], len);
			map->ptr[c] = buf[c];
			gba_progress_at(GBA_STEP_ROM, (uint64_t)c * GBA_ROM_CHUNK + len, GBA_ROM_FILE);
			st->n_psram++;
			st->kb_psram += len / 1024;
		} else if (len) {
			const uint32_t span = (len + GBA_BLK - 1) & ~(GBA_BLK - 1);
			if (flash_at + span > GBA_USE_END) {
				GBA_FAIL("no room for ROM chunk %lu (%lu KB; flash free %lu KB; chunks 0-F: %s)", (unsigned long)c,
				         (unsigned long)(len / 1024), (unsigned long)((GBA_USE_END - flash_at) / 1024), where);
				goto fail;
			}
			if (gba_flash_from_file(&fil, c * GBA_ROM_CHUNK, flash_at, len, cached ? NULL : &sha, &fw) < 0) {
				gba_fail_short = GBA_WHY_SD;
				GBA_FAIL("ROM read failed (chunk %lu, to flash)", (unsigned long)c);
				goto fail;
			}
			map->ptr[c] = (const uint8_t *)(XIP_BASE + flash_at);
			tag.off[c] = flash_at;
			tag.len[c] = len;   // (its CRC once every block is written, below)
			flash_at += span;
			st->n_flash++;
			st->kb_flash += len / 1024;
		}
		if (cached) continue;
		// the tail: never stored, read as the fill -- so it must be the fill
		for (uint32_t pos = len; pos < GBA_ROM_CHUNK; pos += GBA_BLK) {
			const uint32_t n = GBA_ROM_CHUNK - pos < GBA_BLK ? GBA_ROM_CHUNK - pos : GBA_BLK;
			UINT br = 0;
			if (f_lseek(&fil, c * GBA_ROM_CHUNK + pos) != FR_OK || f_read(&fil, gba_stage, n, &br) != FR_OK || br != n) {
				gba_fail_short = GBA_WHY_SD;
				GBA_FAIL("ROM read failed (chunk %lu tail)", (unsigned long)c);
				goto fail;
			}
			for (uint32_t i = 0; i < n; i++) {
				if (gba_stage[i] != map->fill[c]) {
					gba_fail_short = GBA_WHY_DIRTY;
					GBA_FAIL("%s is not a clean Pokemon Emerald (US) dump (chunk %lu)", name, (unsigned long)c);
					goto fail;
				}
			}
			gba_sha1_update(&sha, gba_stage, n);
			gba_progress_at(GBA_STEP_ROM, (uint64_t)c * GBA_ROM_CHUNK + pos + n, GBA_ROM_FILE);
		}
	}
	f_close(&fil);
	// the last block out, then each chunk written this time CRC'd from flash
	// (what the tag vouches for from now on)
	if (!gba_fw_end(&fw)) {
		GBA_FAIL("writing the ROM to flash failed (a sector read back wrong)");
		return false;   // (the tag was erased before anything was written)
	}
	rom_blocks = fw.rewritten;
	for (uint32_t c = 0; c < 16; c++) {
		if (where[c] == 'F' && tag.off[c]) tag.crc[c] = gba_load_crc32(0, (const void *)(XIP_BASE + tag.off[c]), tag.len[c]);
	}
	const bool hashed = !cached;
	if (hashed) {
		uint8_t d[20];
		gba_sha1_final(&sha, d);
		if (memcmp(d, gba_emerald_sha1, sizeof d) != 0) {
			gba_fail_short = GBA_WHY_DIRTY;
			GBA_FAIL("%s is not a clean Pokemon Emerald (US) dump (SHA-1 %02x%02x%02x%02x...)", name, d[0], d[1], d[2], d[3]);
			return false;   // (no tag: the next launch checks again)
		}
	}

	// Every chunk is in place and the file checked out: now the tag (skipped
	// if it already says this)
	tag.magic = GBA_TAG_MAGIC;
	tag.version = GBA_TAG_VERSION;
	tag.pp_crc = pp->crc;
	tag.pp_size = pp->total_size;
	tag.rom_size = fno.fsize;
	tag.rom_date = fno.fdate;
	tag.rom_time = fno.ftime;
	snprintf(tag.rom_name, sizeof tag.rom_name, "%s", name);
	tag.flash_end = flash_at;
	tag.self_crc = gba_load_crc32(0, &tag, offsetof(gba_cache_tag_t, self_crc));
	memset(gba_stage, 0xFF, GBA_BLK);
	memcpy(gba_stage, &tag, sizeof tag);
	const bool tag_written = gba_flash_block(GBA_TAG_OFF, gba_stage, GBA_BLK);
	GBA_INFO("ROM %s: %d chunks (%lu KB) in PSRAM, %d (%lu KB) in flash (%d from the flash cache, checked in %lu ms; "
	         "%d sectors rewritten, %d blocks whole; SHA-1 %s; tag %s), %lu ms\n"
	         "chunks 0-F: %s (P PSRAM, X explicit heap, F flash written, C flash cache) | PSRAM after: %lu of %lu KB, "
	         "explicit %lu of %lu KB, flash free %lu KB\n",
	         name, st->n_psram, (unsigned long)st->kb_psram, st->n_flash, (unsigned long)st->kb_flash, n_cached,
	         (unsigned long)(t_check / 1000), rom_blocks, fw.whole, hashed ? "checked: clean Emerald (US)" : "skipped (tag)",
	         tag_written ? "written" : "unchanged", (unsigned long)((time_us_32() - t0) / 1000), where,
	         (unsigned long)(sfe_mem_psram_used() / 1024), (unsigned long)(sfe_mem_psram_size() / 1024),
	         (unsigned long)(psram_explicit_used() / 1024), (unsigned long)(psram_explicit_size() / 1024),
	         (unsigned long)((GBA_USE_END - flash_at) / 1024));
	return true;

fail:
	f_close(&fil);
	gba_fw_end(&fw);   // (its buffer back; the tag was erased before anything was written)
	return false;
}

#endif // ENABLE_GBA

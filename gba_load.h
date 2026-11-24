// ================================================================
// GBA loader (docs/gba-emerald.md §17, phase 2): everything a GBA session
// needs from the SD card before the machine runs. Shared by the games loop
// (a .gba picked in the ROM picker) and the bench (LEFT held at power-on).
//
//   gba_launch_check()  picker side, cheap (two small reads): is this the one
//                       game we run, and is its recompiled image on the card?
//   gba_setup_cached()  no SD at all: will the launch take the quick path?
//   gba_load_image()    the image (GBA/emerald.pp) into the flash slot
//   gba_load_rom()      the ROM's 1 MB chunks into PSRAM, then flash
//
// Supported: Pokemon Emerald (US), the clean dump only (SHA-1 f3ae0881...).
// The image is translated from exactly that ROM, so any other bytes would run
// code that doesn't match them. The picker checks the header and the image;
// the first (full) load hashes the whole file and refuses anything else. The
// flash cache tag is written only after that check passed, so later launches
// -- which read only the PSRAM chunks -- trust the tag: same file name, size
// and FAT date/time as the file that was checked.
//
// The image comes from the PC for now (tools/gba_host --pp-out, see
// gba_bench.h) until the on-device translator exists.
//
// Flash is written only while core1 is reset (shutdown_lcd(.., true)), with
// nothing else running from flash; the panel is dark meanwhile.
// ================================================================
#pragma once

#if GBA_BENCH   // phase 4 (the adapter) gives GBA its own flag
#include "cores/gba/gba.h"
#include "cores/gba/gba_rt.h"
#include "cores/gba/gba_pp.h"
#include "hardware/flash.h"

#define GBA_SLOT_OFF  0x4C0000u                 // = the image's base - XIP_BASE (gba_rec_uc.c GBA_PP_BASE)
#define GBA_FLASH_END (16u << 20)
#define GBA_BLK       0x1000u                   // flash sector (4 KB): erased + programmed at once
#define GBA_TAG_OFF   (GBA_FLASH_END - GBA_BLK) // the flash cache tag: the last sector; ROM chunks stop before it
#define GBA_ROM_FILE  (16u << 20)               // Emerald is a 16 MB cart
#define GBA_PP_PATH   "GBA/emerald.pp"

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

// Where the ROM went (gba_load_rom), for the summary line
typedef struct {
	char rom_name[64];
	int n_psram, n_flash;
	uint32_t kb_psram, kb_flash;
} gba_load_stats_t;
static gba_load_stats_t gba_load_st;

// The flash staging buffer must be SRAM (flash is programmed while the QMI,
// which PSRAM also sits behind, is busy) and the heap can't be trusted to have
// it: a static. The bench reuses it as an audio chunk once the card is read.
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

// Copy len bytes of the open file at pos into flash at off (sector aligned),
// hashing them on the way when sha is given. Returns sectors rewritten, or -1
// on a read error.
static int gba_flash_from_file(FIL *fil, uint32_t pos, uint32_t off, uint32_t len, gba_sha1_t *sha)
{
	int written = 0;
	if (f_lseek(fil, pos) != FR_OK) return -1;
	for (uint32_t done = 0; done < len; done += GBA_BLK) {
		uint32_t n = len - done < GBA_BLK ? len - done : GBA_BLK;
		UINT br = 0;
		memset(gba_stage, 0xFF, GBA_BLK);
		if (f_read(fil, gba_stage, n, &br) != FR_OK || br != n) return -1;
		if (sha) gba_sha1_update(sha, gba_stage, n);
		written += gba_flash_block(off + done, gba_stage, n);
	}
	return written;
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
	if ((uintptr_t)&__flash_binary_end > XIP_BASE + GBA_SLOT_OFF) {   // never write over the firmware
		*why = "Firmware too big for GBA";
		return false;
	}
	FIL pf;
	if (f_open(&pf, GBA_PP_PATH, FA_READ) != FR_OK) {
		*why = "No GBA/emerald.pp";
		return false;
	}
	gba_pp_hdr_t p;
	br = 0;
	const bool read_ok = f_read(&pf, &p, sizeof p, &br) == FR_OK && br == sizeof p;
	const uint32_t size = (uint32_t)f_size(&pf);
	f_close(&pf);
	const uint32_t blob_crc = gba_pp_crc32(0, gba_rt_table, (uint32_t)(gba_rt_end - (const uint8_t *)gba_rt_table));
	if (!read_ok || p.magic != GBA_PP_MAGIC || p.version != GBA_PP_VERSION || p.base != XIP_BASE + GBA_SLOT_OFF ||
	    p.total_size != size || GBA_SLOT_OFF + p.total_size > GBA_TAG_OFF || p.blob_crc != blob_crc) {
		*why = "emerald.pp: rebuild it";
		return false;
	}
	if (memcmp(p.rom_sha1, gba_emerald_sha1, sizeof gba_emerald_sha1) != 0) {
		*why = "emerald.pp: other ROM";
		return false;
	}
	return true;
}

// No SD: does the flash cache tag name this file and the image in the slot?
// Then the launch takes seconds; else the full load (first launch, a new
// image or a new ROM file) rewrites flash and takes a minute or two.
bool gba_setup_cached(const char *path)
{
	const gba_cache_tag_t *t = (const gba_cache_tag_t *)(XIP_BASE + GBA_TAG_OFF);
	const gba_pp_hdr_t *p = (const gba_pp_hdr_t *)gba_slot();
	return t->magic == GBA_TAG_MAGIC && t->version == GBA_TAG_VERSION &&
	       t->self_crc == gba_load_crc32(0, t, offsetof(gba_cache_tag_t, self_crc)) &&
	       strncmp(t->rom_name, gba_basename(path), sizeof t->rom_name) == 0 && p->magic == GBA_PP_MAGIC &&
	       p->crc == t->pp_crc && p->total_size == t->pp_size;
}

// ---------------------------------------------------------------- the image
// GBA/emerald.pp into the flash slot. The card is mounted and core1 is reset.
// Already there (the same header -- it carries the CRC of the rest -- and the
// slot's bytes match that CRC): nothing is read off the card. Else read it all
// and rewrite the sectors that differ. NULL + gba_load_msg on failure.
static const gba_pp_hdr_t *gba_load_image(void)
{
	const uint8_t *slot = gba_slot();
	if ((uintptr_t)&__flash_binary_end > XIP_BASE + GBA_SLOT_OFF) {   // never write over the firmware
		GBA_FAIL("firmware (%lu KB) reaches the slot at %lu KB: move GBA_SLOT_OFF",
		         (unsigned long)(((uintptr_t)&__flash_binary_end - XIP_BASE) / 1024), (unsigned long)(GBA_SLOT_OFF / 1024));
		return NULL;
	}
	if (!__atomic_load_n(&core1_needs_launch, __ATOMIC_ACQUIRE)) {   // core1 never parked: still running from flash
		GBA_FAIL("core1 did not stop, so flash can't be written: power-cycle and retry");
		return NULL;
	}
	FIL fil;
	if (f_open(&fil, GBA_PP_PATH, FA_READ) != FR_OK) {
		GBA_FAIL("no %s on the SD card (see gba_bench.h)", GBA_PP_PATH);
		return NULL;
	}
	gba_pp_hdr_t h;
	UINT br = 0;
	const uint32_t blob_crc = gba_pp_crc32(0, gba_rt_table, (uint32_t)(gba_rt_end - (const uint8_t *)gba_rt_table));
	if (f_read(&fil, &h, sizeof h, &br) != FR_OK || br != sizeof h || h.magic != GBA_PP_MAGIC ||
	    h.version != GBA_PP_VERSION || h.base != XIP_BASE + GBA_SLOT_OFF || h.total_size != f_size(&fil) ||
	    GBA_SLOT_OFF + h.total_size > GBA_TAG_OFF) {
		GBA_FAIL("%s is not an image for this slot", GBA_PP_PATH);
		f_close(&fil);
		return NULL;
	}
	if (h.blob_crc != blob_crc) {
		GBA_FAIL("%s was made with other helpers: rebuild it", GBA_PP_PATH);
		f_close(&fil);
		return NULL;
	}
	if (memcmp(h.rom_sha1, gba_emerald_sha1, sizeof h.rom_sha1) != 0) {
		GBA_FAIL("%s was made from another ROM", GBA_PP_PATH);
		f_close(&fil);
		return NULL;
	}
	const uint32_t t0 = time_us_32();
	const bool cached = memcmp(slot, &h, sizeof h) == 0 && gba_pp_check(slot, h.total_size, 0) &&
	                    gba_load_crc32(0, slot + GBA_PP_HDR, h.total_size - GBA_PP_HDR) == h.crc;
	int blocks = 0;
	if (!cached) blocks = gba_flash_from_file(&fil, 0, GBA_SLOT_OFF, h.total_size, NULL);
	f_close(&fil);
	const gba_pp_hdr_t *pp = blocks < 0 ? NULL : gba_pp_check(slot, h.total_size, 0);
	if (pp && !cached && gba_load_crc32(0, slot + GBA_PP_HDR, h.total_size - GBA_PP_HDR) != pp->crc) pp = NULL;
	if (!pp) {
		GBA_FAIL("writing the image failed (%s)", blocks < 0 ? "SD read" : "CRC");
		return NULL;
	}
	if (cached)
		GBA_INFO("image: %u KB, cached in flash (CRC checked, no SD read) in %lu ms\n", (unsigned)(h.total_size / 1024),
		         (unsigned long)((time_us_32() - t0) / 1000));
	else
		GBA_INFO("image: %u KB, %d of %u sectors rewritten in %lu ms\n", (unsigned)(h.total_size / 1024), blocks,
		         (unsigned)((h.total_size + GBA_BLK - 1) / GBA_BLK), (unsigned long)((time_us_32() - t0) / 1000));
	return pp;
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
	uint32_t flash_at = (GBA_SLOT_OFF + pp->total_size + GBA_BLK - 1) & ~(GBA_BLK - 1);
	const uint32_t t0 = time_us_32();
	// The flash cache tag: if it was made for this image and this ROM file and
	// every chunk it names still checks out in flash, those chunks are used
	// where they are, unread. Else it is erased before anything is written.
	const gba_cache_tag_t *old = (const gba_cache_tag_t *)(XIP_BASE + GBA_TAG_OFF);
	bool cached = old->magic == GBA_TAG_MAGIC && old->version == GBA_TAG_VERSION &&
	              old->self_crc == gba_load_crc32(0, old, offsetof(gba_cache_tag_t, self_crc)) &&
	              old->pp_crc == pp->crc && old->pp_size == pp->total_size && old->rom_size == fno.fsize &&
	              old->rom_date == fno.fdate && old->rom_time == fno.ftime &&
	              strncmp(old->rom_name, name, sizeof old->rom_name) == 0 && old->flash_end >= flash_at &&
	              old->flash_end <= GBA_TAG_OFF;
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
	char where[17] = "................";   // per chunk: P main pool, X explicit heap, F flash, C flash cache, . empty
	uint8_t *buf[16] = { 0 };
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
				GBA_FAIL("ROM read failed (chunk %lu)", (unsigned long)c);
				goto fail;
			}
			if (!cached) gba_sha1_update(&sha, buf[c], len);
			map->ptr[c] = buf[c];
			st->n_psram++;
			st->kb_psram += len / 1024;
		} else if (len) {
			const uint32_t span = (len + GBA_BLK - 1) & ~(GBA_BLK - 1);
			const int w = flash_at + span > GBA_TAG_OFF ? -1
			            : gba_flash_from_file(&fil, c * GBA_ROM_CHUNK, flash_at, len, cached ? NULL : &sha);
			if (w < 0) {
				GBA_FAIL("no room for ROM chunk %lu (%lu KB; flash free %lu KB; chunks 0-F: %s)", (unsigned long)c,
				         (unsigned long)(len / 1024), (unsigned long)((GBA_TAG_OFF - flash_at) / 1024), where);
				goto fail;
			}
			rom_blocks += w;
			map->ptr[c] = (const uint8_t *)(XIP_BASE + flash_at);
			tag.off[c] = flash_at;
			tag.len[c] = len;
			tag.crc[c] = gba_load_crc32(0, map->ptr[c], len);   // from flash: also checks the write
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
				GBA_FAIL("ROM read failed (chunk %lu tail)", (unsigned long)c);
				goto fail;
			}
			for (uint32_t i = 0; i < n; i++) {
				if (gba_stage[i] != map->fill[c]) {
					GBA_FAIL("%s is not a clean Pokemon Emerald (US) dump (chunk %lu)", name, (unsigned long)c);
					goto fail;
				}
			}
			gba_sha1_update(&sha, gba_stage, n);
		}
	}
	f_close(&fil);
	const bool hashed = !cached;
	if (hashed) {
		uint8_t d[20];
		gba_sha1_final(&sha, d);
		if (memcmp(d, gba_emerald_sha1, sizeof d) != 0) {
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
	         "%d sectors rewritten; SHA-1 %s; tag %s), %lu ms\n"
	         "chunks 0-F: %s (P PSRAM, X explicit heap, F flash written, C flash cache) | PSRAM after: %lu of %lu KB, "
	         "explicit %lu of %lu KB, flash free %lu KB\n",
	         name, st->n_psram, (unsigned long)st->kb_psram, st->n_flash, (unsigned long)st->kb_flash, n_cached,
	         (unsigned long)(t_check / 1000), rom_blocks, hashed ? "checked: clean Emerald (US)" : "skipped (tag)",
	         tag_written ? "written" : "unchanged", (unsigned long)((time_us_32() - t0) / 1000), where,
	         (unsigned long)(sfe_mem_psram_used() / 1024), (unsigned long)(sfe_mem_psram_size() / 1024),
	         (unsigned long)(psram_explicit_used() / 1024), (unsigned long)(psram_explicit_size() / 1024),
	         (unsigned long)((GBA_TAG_OFF - flash_at) / 1024));
	return true;

fail:
	f_close(&fil);
	return false;
}

#endif // GBA_BENCH

/* Emerald ".pp" image: everything the device runtime needs to run the
 * recompiled game, in one blob that is written to a flash slot and runs from
 * there. In-house code (GPLv3). docs/gba-emerald.md section 11.
 *
 *   header (GBA_PP_HDR bytes)
 *   helper blob (gba_rt_m33.S, position independent; the code BLs into it)
 *   code (gba_rec.c output, linked for base + code_off)
 *   dispatch hash: slots x {key, host | 1}; key = guest pc | T, key 0 = empty.
 *     Allowed entries are dispatchable; checkpoint-only entries carry bit 31
 *     (never matches a guest address) and only serve "is there native code
 *     here" for the interpreter.
 *   per segment: the interpreter's checkpoint bitmap (1 bit per halfword)
 *
 * The image depends on its run address (base) only through the dispatch
 * hash's absolute host addresses and the code's link address, so it is
 * rebuilt when the slot moves, the recipe changes or the helper blob changes
 * (header fields), never because the firmware around it was rebuilt.
 * Made on the device from the user's own ROM (gba_pp_translate, streamed into
 * the flash slot: gba_load.h), and by the host tools (gba_host --pp-out, the
 * same bytes: run_tests.sh compares the two ways).
 */
#ifndef GBA_PP_H
#define GBA_PP_H

#include <stdint.h>
#include "gba_rec.h"

#define GBA_PP_MAGIC   0x4D455050u   /* "PPEM" */
#define GBA_PP_VERSION 8   /* 2: ROM chunks stored in whole 64 KB pages, zero_len = one zero page;
                            * 3: twait_pc (the timer wait, gba.h);
                            * 4: fprog_pc (the flash program loop, gba.h);
                            * 5: mix_pc (the music mixer, gba.h);
                            * 6: resume entries after INTERP stubs (gba.h gba_resume_pc);
                            * 7: MRS/MSR through the SYSREG helper (gba_rec.h);
                            * 8: irq_pc (the IRQ path in C, gba.h): IntrMain_RetAddr an interpreter stub */
#define GBA_PP_HDR     512u
#define GBA_PP_CKPT_ONLY 0x80000000u /* dispatch-hash key flag */

typedef struct {
	uint32_t lo, hi;        /* guest range */
	uint32_t ckpt_off;      /* bitmap, (hi - lo) / 2 bits */
} gba_pp_seg_t;

typedef struct {
	uint32_t magic, version, hdr_size, total_size;
	uint32_t base;          /* address the image runs at */
	uint32_t crc;           /* CRC-32 of bytes [hdr_size, total_size) */
	uint8_t  rom_sha1[20];  /* the ROM the code came from (the recipe's SHA1) */
	uint32_t recipe_crc;
	uint32_t blob_crc;      /* the helpers the code calls; must match the firmware's */
	uint32_t blob_off, blob_len;
	uint32_t code_off, code_len;
	uint32_t disp_off, disp_slots;
	uint32_t idle_pc;
	uint32_t twait_pc;      /* the timer wait's head (gba.h): an interpreter stub, 0 = none */
	uint32_t fprog_pc;      /* the flash program loop's head (gba.h): an interpreter stub, 0 = none */
	uint32_t mix_pc;        /* the music mixer's entry (gba.h): an interpreter stub, 0 = none */
	uint32_t nseg;
	gba_pp_seg_t seg[REC_MAX_SEG];
	uint32_t rom_len[16];   /* the ROM's stored chunks (gba_rom_map_t), whole 64 KB pages */
	uint8_t  rom_fill[16];
	uint32_t zero_len;      /* the zero page 0x00 tails read from: 64 KB, or 0 = none
	                         * (0xFF tails read from a page of 0xFF: gba_rt_rom_needs_fill) */
	uint32_t n_allowed, n_ckpt_only;
	uint32_t irq_pc;        /* IntrMain in IWRAM (gba.h): RetAddr (+ GBA_IRQ_RET_OFF) an interpreter stub, 0 = none */
} gba_pp_hdr_t;

uint32_t gba_pp_crc32(uint32_t crc, const void *p, uint32_t len);

/* where the code starts for a given blob size (the translator links the code
 * at base + this and the helpers at base + GBA_PP_HDR + table offsets) */
uint32_t gba_pp_code_off(uint32_t blob_len);

/* What an image is made from, besides the recipe and the ROM's code */
typedef struct {
	uint32_t base;                 /* the address it runs at */
	const uint8_t *blob;           /* the helpers (gba_rt_m33.S), starting with their table */
	uint32_t blob_len;
	uint8_t rom_sha1[20];
	uint32_t recipe_crc;           /* of the recipe file */
	uint32_t rom_len[16];          /* the ROM's chunks (gba_rt_rom_layout) */
	uint8_t rom_fill[16];
	uint32_t zero_len;
	/* the code the interpreter's C runs instead (gba.h), 0 = none */
	uint32_t idle_pc, twait_pc, fprog_pc, mix_pc, irq_pc;
} gba_pp_in_t;

/* An image written as a stream: every byte from GBA_PP_HDR on, in order, to
 * write(arg, image offset, bytes); the header (the first GBA_PP_HDR bytes:
 * gba_pp_hdr_t, then zeros) is the caller's to write last. The device writes
 * it straight into its flash slot. */
typedef struct {
	int (*write)(void *arg, uint32_t at, const uint8_t *p, uint32_t n);   /* nonzero: failed */
	void *arg;
	uint32_t at;    /* image offset of the next byte */
	uint32_t crc;   /* of everything written so far (the header's crc) */
	int fail;
	/* optional: the translator's passes (gba_rec_t.progress) */
	void (*progress)(void *arg, int pass, uint32_t done, uint32_t total);
	void *progress_arg;
} gba_pp_out_t;

/* The whole image from the user's ROM, streamed: the helper blob, the code
 * as it's translated (gba_rec.c, streamed), the dispatch hash, the
 * checkpoint bitmaps. rom = the ROM's first rom_len bytes (at least
 * gba_rec_rom_need). free_rom (may be NULL) runs once the code is out, before
 * the dispatch hash (slots x 8 bytes, 1 MB for Emerald) is allocated. Fills
 * *hdr for the caller to write at offset 0. 0 on success. */
int gba_pp_translate(const gba_recipe_t *rc, const uint8_t *rom, uint32_t rom_len, const gba_pp_in_t *in,
                     gba_pp_out_t *o, void (*free_rom)(void *arg), void *free_arg, gba_pp_hdr_t *hdr);

/* build an image from a finished translation (rec->host_base must be base +
 * gba_pp_code_off(blob_len)). Returns a malloc'd image, NULL on failure. */
uint8_t *gba_pp_build(const gba_rec_t *rec, const uint8_t *blob, uint32_t blob_len, uint32_t base,
                      const uint8_t rom_sha1[20], uint32_t recipe_crc, const uint32_t rom_len[16],
                      const uint8_t rom_fill[16], uint32_t zero_len, uint32_t *out_len);

/* the header if img is a complete, intact image (check_crc: also the CRC) */
const gba_pp_hdr_t *gba_pp_check(const uint8_t *img, uint32_t len, int check_crc);

/* guest pc|T -> host address | 1 from the image's hash (allowed and
 * checkpoint entries); 0 if none */
uint32_t gba_pp_lookup(const gba_pp_hdr_t *h, const uint8_t *img, uint32_t pc_t);

#endif

/* tools/gba_host: run the Emerald GBA runtime (cores/gba) natively, headless.
 *
 * usage: gba_host ROM SCRIPT [--sav FILE] [--log-pc N] [--hash N]
 *                 [--ckpt RECIPE | --rec RECIPE | --rt RECIPE]
 *
 *   --ckpt  interpreter in checkpoint mode: the recompiler's timing model
 *   --rec   recompiled Thumb-2 run in Unicorn's Cortex-M33, helpers as hooks
 *   --rt    the same with the device's assembly helpers (gba_rt_m33.S) and
 *           C runtime (gba_rt.c), run from a .pp image (gba_pp.h) at the
 *           device's flash-slot address: only the slow path's C call is a hook
 *   --pp-out FILE  (with --rt) save that image; --pp FILE runs a saved one
 *   --hash  print a hash of all guest state every N frames; --ckpt, --rec and
 *           --rt runs of the same script must print identical lines
 *
 * SCRIPT uses the same format as tools/gba_recipe/trace/pp_trace_run (hold /
 * tap / shot), so the same input can be replayed in the mGBA reference and
 * here and the screenshots compared frame for frame. "state" lines are skipped
 * (mGBA savestates are not ours). Extra, host only: "peek ADDR [BYTES]" dumps
 * guest memory (ADDR in hex).
 *
 * The clock is fixed (2026-11-17 12:00 UTC) unless GBA_HOST_TIME=<unix secs>
 * is set, so runs are reproducible.
 */
#include "../../cores/gba/gba.h"
#include "gba_rec_uc.h"
#include "../../cores/gba/gba_mp2k.h"

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static gba_t *g;
static unsigned long frames;
static int log_pc_every;
static unsigned log_lines;

uint32_t gba_host_unix_time(void) {
	const char *t = getenv("GBA_HOST_TIME");
	return t ? (uint32_t) strtoul(t, NULL, 10) : 1794916800u;
}

void gba_host_log(const char *fmt, ...) {
	if (++log_lines > 200) {
		return;
	}
	va_list ap;
	va_start(ap, fmt);
	fprintf(stderr, "[frame %lu] ", frames);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
}

static uint16_t parse_keys(const char *s) {
	static const struct { const char *n; uint16_t k; } names[] = {
		{ "A", GBA_KEY_A }, { "B", GBA_KEY_B }, { "SELECT", GBA_KEY_SELECT }, { "START", GBA_KEY_START },
		{ "RIGHT", GBA_KEY_RIGHT }, { "LEFT", GBA_KEY_LEFT }, { "UP", GBA_KEY_UP }, { "DOWN", GBA_KEY_DOWN },
		{ "R", GBA_KEY_R }, { "L", GBA_KEY_L },
	};
	uint16_t keys = 0;
	char buf[128];
	snprintf(buf, sizeof(buf), "%s", s);
	for (char *tok = strtok(buf, "+"); tok; tok = strtok(NULL, "+")) {
		if (!strcmp(tok, "-")) continue;
		size_t i;
		for (i = 0; i < sizeof(names) / sizeof(names[0]); ++i) {
			if (!strcmp(tok, names[i].n)) { keys |= names[i].k; break; }
		}
		if (i == sizeof(names) / sizeof(names[0])) {
			fprintf(stderr, "unknown key '%s'\n", tok);
			exit(2);
		}
	}
	return keys;
}

static uint64_t max_frame_instr;
static unsigned long max_frame_at;
static int hash_every;
static FILE *fbhash;          /* --fbhash FILE: one frame-buffer hash per frame (PPU A/B gate) */
static int ppu_time;          /* --ppu-time: host time spent in gba_ppu_render_line */
static int ppu_defer;         /* --ppu-defer: lines drawn later, as by core1 on the device */
/* --ppu-skip (with --ppu-defer): every second frame isn't drawn (gba.h, "Frame
 * skip"), and the last drawn frame's lines stay pending through it -- the
 * worker behind, as on the device -- unless a state hash is due. Each drawn
 * frame's picture is hashed once its lines are in. */
static int ppu_skip;
static unsigned long fb_pending;   /* --ppu-skip: a drawn frame not hashed yet */
static uint64_t ppu_ns;
static uint32_t host_ns(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint32_t) ((uint64_t) ts.tv_sec * 1000000000ull + (uint64_t) ts.tv_nsec);
}

/* FNV-1a over everything the game can observe: the bit-exactness check
 * between the reference (--ckpt) and the recompiler (--rec). */
static uint64_t fnv(uint64_t h, const void *p, size_t n) {
	const uint8_t *b = p;
	for (size_t i = 0; i < n; ++i) {
		h ^= b[i];
		h *= 0x100000001b3ull;
	}
	return h;
}

/* EWRAM in guest order (its pages live scrambled: see main) */
static uint64_t fnv_ewram(uint64_t h) {
	for (int i = 0; i < GBA_EWRAM_PAGES; ++i) h = fnv(h, g->ewram[i], GBA_EWRAM_PAGE);
	return h;
}

static uint64_t state_hash(void) {
	uint64_t h = 0xcbf29ce484222325ull;
	h = fnv_ewram(h);
	h = fnv(h, g->iwram, sizeof(g->iwram));
	h = fnv(h, g->io, sizeof(g->io));
	h = fnv(h, g->pal, sizeof(g->pal));
	h = fnv(h, g->vram, GBA_VRAM_SIZE);
	h = fnv(h, g->oam, sizeof(g->oam));
	h = fnv(h, g->flash, GBA_FLASH_SIZE);
	h = fnv(h, g->cpu.r, 15 * sizeof(uint32_t));  /* r15 is only the interpreter's PC+4/+8 scratch */
	h = fnv(h, &g->cpu.cpsr, sizeof(g->cpu.cpsr));
	h = fnv(h, &g->cpu.next_pc, sizeof(g->cpu.next_pc));
	h = fnv(h, &g->cycles, sizeof(g->cycles));
	h = fnv(h, &g->apu, sizeof(g->apu));  /* sound state + this frame's samples */
	return h;
}

/* ---- WAV output + the checks from docs/adding-a-core.md (RMS, peak, clip, DC) */
static FILE *wav;
static uint64_t wav_samples;
static double sec_sq, sec_sum;
static int32_t sec_peak;
static uint32_t sec_n, sec_clip, sec_index, silent_secs;
static double worst_dc;
static uint64_t total_clip;
static int32_t total_peak;

static void wav_header(FILE *f, uint32_t rate, uint64_t frames_n) {
	uint32_t data = (uint32_t) (frames_n * 4), riff = 36 + data;
	uint16_t fmt[] = { 1, 2 };
	uint32_t byte_rate = rate * 4;
	uint16_t align = 4, bits = 16;
	uint32_t sixteen = 16;
	fwrite("RIFF", 1, 4, f); fwrite(&riff, 4, 1, f); fwrite("WAVEfmt ", 1, 8, f);
	fwrite(&sixteen, 4, 1, f); fwrite(fmt, 2, 2, f); fwrite(&rate, 4, 1, f); fwrite(&byte_rate, 4, 1, f);
	fwrite(&align, 2, 1, f); fwrite(&bits, 2, 1, f); fwrite("data", 1, 4, f); fwrite(&data, 4, 1, f);
}

static uint32_t wav_rate(void) {
	return (uint32_t) ((uint64_t) g->apu.spf * 16777216u / GBA_FRAME_CYCLES);
}

/* --mp2k: Emerald's music from the MP2K HLE mixer (gba_mp2k.h) instead of the
 * game's 8-bit one. Output only: the machine and its hashes are unchanged. */
static int mp2k_on;
static gba_mp2k_t mp2k;

/* GBA_HOST_MP2K_CHECK=1: a second HLE at the game's own rate (224 a frame),
 * rendered right after each frame and compared with the pcmBuffer slot the
 * game just mixed: the HLE's channel tracking against the real thing. */
static gba_mp2k_t mp2k_chk;
static uint64_t chk_frames, chk_bad, chk_same, chk_n, chk_cmp, chk_rev;
static double chk_err, chk_sig;
static void mp2k_check(void) {
	const uint8_t *ptr = mp2k_ram(g, MP2K_INFO_PTR);
	const uint8_t *si = ptr ? mp2k_ram(g, mp2k_rd32(ptr)) : 0;
	if (!si || mp2k_rd32(si) != MP2K_ID) return;
	const uint32_t spv = mp2k_rd32(si + MP2K_SI_SPV), P = si[MP2K_SI_PERIOD], cnt = si[0x04];
	if (!mp2k_chk.rev) {
		mp2k_chk.out_spf = spv;
		mp2k_chk.rev = calloc(MP2K_REV_CAP, sizeof(int16_t));
	}
	const uint8_t ds_mute = g->apu.ds_mute;
	gba_mp2k_frame(&mp2k_chk, g);
	g->apu.ds_mute = ds_mute;
	/* the game's own arithmetic over the HLE's plan (m4a_1.s): linear
	 * interpolation in 2^23 units, floor(sample * vol / 256) per channel into
	 * a byte that wraps, after the reverb from the slot's old contents */
	static int8_t prev_buf[2 * 1584];
	static int have_prev;
	const uint32_t slot = cnt > 1 ? P - (cnt - 1) : 0, nslot = cnt == 2 ? 0 : slot + 1;
	const int8_t *pa = (const int8_t *) si + 0x350 + slot * spv, *pb = pa + 1584;
	const uint8_t rev = si[MP2K_SI_REVERB];
	double e = 0, sg = 0;
	uint32_t same = 0;
	static mp2k_live_t lv[MP2K_CHANS];   /* the HLE's own sample reader (compressed / reversed too) */
	for (int c = 0; c < MP2K_CHANS; ++c) {
		const gba_mp2k_seg_t *k = &mp2k_chk.plan[mp2k_chk.newest].ch[c];
		lv[c].k = k;
		lv[c].blk = -1;
		lv[c].p = k->play && !k->cmp ? mp2k_rom_span(g->rom_map, k->data, k->size) : 0;
	}
	{
		int any_cmp = 0, any_rev = 0;
		for (int c = 0; c < MP2K_CHANS; ++c) {
			const gba_mp2k_seg_t *k = &mp2k_chk.plan[mp2k_chk.newest].ch[c];
			any_cmp |= k->play && k->cmp;
			any_rev |= k->play && k->rev;
		}
		chk_cmp += any_cmp;
		chk_rev += any_rev;
	}
	for (uint32_t i = 0; i < spv; ++i) {
		int32_t a = 0;
		if (rev && have_prev) {
			const int8_t *o = prev_buf + slot * spv, *nx = (const int8_t *) si + 0x350 + nslot * spv;
			int32_t r = (o[i] + o[i + 1584] + nx[i] + nx[i + 1584]) * rev >> 9;
			if (r & 0x80) r += 1;
			a = (int8_t) r;
		}
		int32_t b = a;
		for (int c = 0; c < MP2K_CHANS; ++c) {
			const gba_mp2k_seg_t *k = &mp2k_chk.plan[mp2k_chk.newest].ch[c];
			if (!k->play) continue;
			uint64_t pos = k->start + k->step * i;
			if (pos >= (uint64_t) k->size << MP2K_FRAC) {
				if (!k->loop || k->loop_start >= k->size) continue;
				const uint64_t ls = (uint64_t) k->loop_start << MP2K_FRAC;
				pos = ls + (pos - ls) % (((uint64_t) k->size << MP2K_FRAC) - ls);
			}
			const int64_t s = (int64_t) (pos >> MP2K_FRAC);
			const int32_t s0 = (int32_t) mp2k_at(g->rom_map, &lv[c], s), s1 = (int32_t) mp2k_at(g->rom_map, &lv[c], s + 1);
			const int32_t fw = (int32_t) (pos & ((1u << MP2K_FRAC) - 1));
			const int32_t lr = s0 + (int32_t) (((int64_t) fw * (s1 - s0)) >> 23);
			a += (lr * (int32_t) k->v1r) >> 8;
			b += (lr * (int32_t) k->v1l) >> 8;
		}
		const int8_t ea = (int8_t) a, eb = (int8_t) b;
		same += (ea == pa[i]) + (eb == pb[i]);
		e += (double) (ea - pa[i]) * (ea - pa[i]) + (double) (eb - pb[i]) * (eb - pb[i]);
		sg += (double) pa[i] * pa[i] + (double) pb[i] * pb[i];
	}
	memcpy(prev_buf, si + 0x350, sizeof prev_buf);
	have_prev = 1;
	chk_frames++;
	chk_err += e;
	chk_sig += sg;
	chk_same += same;
	chk_n += 2 * spv;
	if (sg > 1000 && e > 0.05 * sg) {
		if (chk_bad++ < 12) {
			fprintf(stderr, "mp2k frame %llu: err %.1f%% (slot %u cnt %u)", (unsigned long long) g->frame, 100 * e / sg, slot, cnt);
			for (int c = 0; c < MP2K_CHANS; ++c) {
				const gba_mp2k_seg_t *k = &mp2k_chk.plan[mp2k_chk.newest].ch[c];
				if (k->play) fprintf(stderr, " [%d %s%x st%.2f v%.0f/%.0f]", c, k->loop ? "L" : "", k->data, (double) (k->start >> 23), k->v1r, k->v1l);
			}
			fprintf(stderr, "\n");
		}
	}
}

static void audio_frame(void) {
	if (getenv("GBA_HOST_MP2K_CHECK")) mp2k_check();
	if (mp2k_on) {
		if (!mp2k.rev) {
			mp2k.out_spf = g->apu.spf;
			mp2k.rev = calloc(MP2K_REV_CAP, sizeof(int16_t));
		}
		gba_mp2k_render(&mp2k, g, g->apu.buf, g->apu.spf);   /* last frame's mix: the hardware plays it now */
		gba_mp2k_frame(&mp2k, g);                             /* this frame's, for the next */
	}
	if (!wav) return;
	fwrite(g->apu.buf, 4, g->apu.spf, wav);
	wav_samples += g->apu.spf;
	for (uint32_t i = 0; i < 2 * g->apu.spf; ++i) {
		int32_t s = g->apu.buf[i];
		sec_sq += (double) s * s;
		sec_sum += s;
		if (s > sec_peak) sec_peak = s;
		if (-s > sec_peak) sec_peak = -s;
		if (s >= 32767 || s <= -32768) ++sec_clip;
		++sec_n;
	}
	if (sec_n >= 2 * wav_rate()) {
		double rms = sqrt(sec_sq / sec_n), dc = sec_sum / sec_n;
		if (rms < 30) ++silent_secs;
		if (fabs(dc) > fabs(worst_dc)) worst_dc = dc;
		if (sec_peak > total_peak) total_peak = sec_peak;
		total_clip += sec_clip;
		if (getenv("GBA_HOST_AUDIO_LOG"))
			printf("audio second %u: rms %.0f peak %d clipped %u dc %.1f\n", sec_index, rms, sec_peak, sec_clip, dc);
		++sec_index;
		sec_sq = sec_sum = 0;
		sec_peak = 0;
		sec_n = sec_clip = 0;
	}
}

static void fb_line(unsigned long n) {
	uint64_t hf = 0xcbf29ce484222325ull;   /* row by row: the frame is in bands */
	for (uint32_t y = 0; y < GBA_H; ++y) hf = fnv(hf, gba_frame_row(g, y), GBA_W * sizeof(uint16_t));
	fprintf(fbhash, "%lu %016llx\n", n, (unsigned long long) hf);
}

/* --ppu-skip: draw what's pending and hash the drawn frame that was waiting */
static void fb_flush(void) {
	gba_ppu_sync(g);
	if (fbhash && fb_pending) fb_line(fb_pending);
	fb_pending = 0;
}

static void run(uint16_t keys, long n) {
	g->keys = keys;
	for (long i = 0; i < n; ++i) {
		uint64_t before = g->instructions;
		const int skip = ppu_skip && (frames & 1);
		if (ppu_skip) g->ppu_defer->skip_frame = (uint8_t) skip;
		gba_run_frame(g);
		++frames;
		const int hash_now = hash_every && frames % (unsigned long) hash_every == 0;
		if (!ppu_skip) {
			gba_ppu_sync(g);   /* deferred PPU: the frame drawn before anything looks at it */
		} else if (skip || hash_now) {
			fb_flush();
		}
		audio_frame();
		ppu_ns += gba_prof_ppu;
		if (ppu_time > 1) {   /* --ppu-time N: also print each N-frame window */
			static uint64_t win_ns;
			win_ns += gba_prof_ppu;
			if (frames % (unsigned long) ppu_time == 0) {
				printf("ppu frames %lu-%lu: %.1f us/frame\n", frames - (unsigned long) ppu_time + 1, frames,
				       (double) win_ns / 1000.0 / ppu_time);
				win_ns = 0;
			}
		}
		gba_prof_ppu = 0;
		if (fbhash && !ppu_skip) fb_line(frames);
		if (ppu_skip && !skip) {   /* drawn: hashed now if its lines are in, else when they are */
			if (hash_now) {
				if (fbhash) fb_line(frames);
			} else {
				fb_pending = frames;
			}
		}
		if (g->instructions - before > max_frame_instr) {
			max_frame_instr = g->instructions - before;
			max_frame_at = frames;
		}
		if (hash_now) {
			uint64_t hm = 0xcbf29ce484222325ull;
			hm = fnv_ewram(hm);
			hm = fnv(hm, g->iwram, sizeof(g->iwram));
			uint64_t hv = fnv(0xcbf29ce484222325ull, g->vram, GBA_VRAM_SIZE);
			printf("frame %lu hash %016llx  (ram %08x vram %08x cycles %llu)\n", frames,
			       (unsigned long long) state_hash(), (uint32_t) hm, (uint32_t) hv, (unsigned long long) g->cycles);
		}
		if (log_pc_every && frames % (unsigned long) log_pc_every == 0) {
			fprintf(stderr, "frame %lu pc %08x %s cpsr %08x unknown_op %u\n", frames, g->cpu.next_pc,
			        (g->cpu.cpsr & PSR_T) ? "T" : "A", g->cpu.cpsr, g->unknown_op);
		}
	}
}

static void shot(const char *path) {
	FILE *f = fopen(path, "wb");
	if (!f) {
		fprintf(stderr, "cannot write %s\n", path);
		return;
	}
	fprintf(f, "P6\n%d %d\n255\n", GBA_W, GBA_H);
	for (int i = 0; i < GBA_W * GBA_H; ++i) {
		uint16_t c = gba_frame_row(g, (uint32_t) (i / GBA_W))[i % GBA_W];
		uint8_t r = c & 31, gg = (c >> 5) & 31, b = (c >> 10) & 31;
		uint8_t rgb[3] = { (uint8_t) ((r << 3) | (r >> 2)), (uint8_t) ((gg << 3) | (gg >> 2)), (uint8_t) ((b << 3) | (b >> 2)) };
		fwrite(rgb, 1, 3, f);
	}
	fclose(f);
	printf("frame %lu: wrote %s\n", frames, path);
}

static uint8_t *read_file(const char *path, uint32_t *size) {
	FILE *f = fopen(path, "rb");
	if (!f) return NULL;
	fseek(f, 0, SEEK_END);
	long n = ftell(f);
	fseek(f, 0, SEEK_SET);
	uint8_t *buf = malloc((size_t) n);
	if (fread(buf, 1, (size_t) n, f) != (size_t) n) { fclose(f); free(buf); return NULL; }
	fclose(f);
	*size = (uint32_t) n;
	return buf;
}

int main(int argc, char **argv) {
	if (argc < 3) {
		fprintf(stderr, "usage: %s ROM SCRIPT [--sav FILE] [--log-pc N]\n", argv[0]);
		return 2;
	}
	const char *sav = NULL, *recipe = NULL, *pp_in = NULL, *pp_out = NULL;
	int native = 0;
	for (int i = 3; i < argc; ++i) {
		if (!strcmp(argv[i], "--sav") && i + 1 < argc) sav = argv[++i];
		else if (!strcmp(argv[i], "--log-pc") && i + 1 < argc) log_pc_every = atoi(argv[++i]);
		else if (!strcmp(argv[i], "--hash") && i + 1 < argc) hash_every = atoi(argv[++i]);
		else if (!strcmp(argv[i], "--ckpt") && i + 1 < argc) { recipe = argv[++i]; native = 0; }
		else if (!strcmp(argv[i], "--rec") && i + 1 < argc) { recipe = argv[++i]; native = 1; }
		else if (!strcmp(argv[i], "--rt") && i + 1 < argc) { recipe = argv[++i]; native = 2; }
		else if (!strcmp(argv[i], "--pp") && i + 1 < argc) { pp_in = argv[++i]; native = 2; }
		else if (!strcmp(argv[i], "--pp-out") && i + 1 < argc) pp_out = argv[++i];
		else if (!strcmp(argv[i], "--fbhash") && i + 1 < argc) {
			fbhash = fopen(argv[++i], "w");
			if (!fbhash) { fprintf(stderr, "cannot write %s\n", argv[i]); return 1; }
		}
		else if (!strcmp(argv[i], "--ppu-time")) {
			ppu_time = 1;
			if (i + 1 < argc && argv[i + 1][0] >= '1' && argv[i + 1][0] <= '9') ppu_time = atoi(argv[++i]);
		}
		else if (!strcmp(argv[i], "--mp2k")) mp2k_on = 1;
		else if (!strcmp(argv[i], "--wav") && i + 1 < argc) {
			wav = fopen(argv[++i], "wb");
			if (!wav) { fprintf(stderr, "cannot write %s\n", argv[i]); return 1; }
		}
		/* deferred PPU (gba.h), as on the device with core1 drawing, but with
		 * the laziest possible worker: a line is drawn only when core0 has to
		 * wait for it, or at the end of the frame. Must not change a pixel or
		 * a state hash. */
		else if (!strcmp(argv[i], "--ppu-defer")) ppu_defer = 1;
		else if (!strcmp(argv[i], "--ppu-skip")) ppu_skip = 1;
	}
	uint32_t rom_size;
	uint8_t *rom = read_file(argv[1], &rom_size);
	if (!rom) {
		fprintf(stderr, "cannot read %s\n", argv[1]);
		return 1;
	}
	/* page aligned: --rt maps the gba_t into Unicorn by pointer */
	size_t gsz = (sizeof(*g) + 0x3FFF) & ~(size_t) 0x3FFF;
	if (posix_memalign((void **) &g, 0x4000, gsz)) return 1;
	memset(g, 0, gsz);
	uint8_t *ewram, *flash;   /* page aligned too: --rt maps EWRAM by pointer */
	/* the frame in bands of 27 rows, allocated apart (last band first), as the
	 * device packs them into SRAM holes: anything that assumes one contiguous
	 * frame breaks the picture checks here */
	enum { HOST_FB_BAND = 27 };
	static uint16_t *frame_rows[GBA_H];
	for (int b = (GBA_H - 1) / HOST_FB_BAND; b >= 0; --b) {
		int y0 = b * HOST_FB_BAND, n = GBA_H - y0 < HOST_FB_BAND ? GBA_H - y0 : HOST_FB_BAND;
		uint16_t *band = calloc((size_t) n * GBA_W, sizeof(uint16_t));
		if (!band) return 1;
		for (int r = 0; r < n; ++r) frame_rows[y0 + r] = band + r * GBA_W;
	}
	uint8_t *vram, *bios = calloc(1, GBA_BIOS_SIZE);   /* VRAM page aligned: --rt maps it */
	if (posix_memalign((void **) &ewram, 0x4000, GBA_EWRAM_SIZE) || posix_memalign((void **) &vram, 0x4000, 0x18000) ||
	    !(flash = malloc(GBA_FLASH_SIZE)) || !bios) return 1;
	gba_memory_t mem = { .flash = flash, .vram = vram, .bios = bios, .frame_rows = frame_rows };
	/* EWRAM pages scrambled inside the block (page i at slot (37 i + 11) mod 64),
	 * as the device scatters them over SRAM and PSRAM: anything that assumes
	 * EWRAM is contiguous breaks the bit-exactness checks here, not on the device */
	for (int i = 0; i < GBA_EWRAM_PAGES; ++i)
		mem.ewram[i] = ewram + (size_t) ((37 * i + 11) % GBA_EWRAM_PAGES) * GBA_EWRAM_PAGE;
	gba_set_memory(g, &mem);
	if (ppu_skip && !ppu_defer) {
		fprintf(stderr, "--ppu-skip needs --ppu-defer\n");
		return 2;
	}
	if (ppu_defer) {
		g->ppu_defer = calloc(1, sizeof(gba_ppu_defer_t));
		if (!g->ppu_defer) return 1;
	}
	gba_reset(g, rom, rom_size);
	/* WaitForVBlank's poll loop head (ldrh r1, [r2, #0x1c]) in US Emerald.
	 * Moves into the recipe (IDLE) with E3. GBA_HOST_NO_IDLE=1 disables it. */
	if (!getenv("GBA_HOST_NO_IDLE")) {
		g->idle_pc = 0x080008C6;
	}
	/* AgbRFU_checkID's timer wait (three instructions that branch back to themselves), gba.h
	 * twait_pc: exact, so GBA_HOST_NO_TWAIT=1 must give the same hashes and
	 * pictures (only slower) */
	if (!getenv("GBA_HOST_NO_TWAIT")) {
		g->twait_pc = 0x082E6DCC;
	}
	/* ProgramFlashSector_MX's byte loop head (ldrh r0, [r6]), gba.h fprog_pc:
	 * not exact like twait (gba_cpu.c says how), so run_tests.sh compares a
	 * save made with it against GBA_HOST_NO_FPROG=1 (the real loop) */
	if (!getenv("GBA_HOST_NO_FPROG")) {
		gba_set_fprog_pc(0x082E212E);
	}
	if ((recipe || pp_in) && gba_rec_uc_setup(g, rom, rom_size, recipe, native, pp_in, pp_out)) {
		return 1;
	}
	if (ppu_time) gba_prof_now = host_ns;
	if (wav) wav_header(wav, wav_rate(), 0);  /* rewritten with the length at the end */
	if (sav) {
		uint32_t n;
		uint8_t *s = read_file(sav, &n);
		if (!s) {
			fprintf(stderr, "cannot read save %s\n", sav);
			return 1;
		}
		memcpy(g->flash, s, n < GBA_FLASH_SIZE ? n : GBA_FLASH_SIZE);
		free(s);
	}

	FILE *script = fopen(argv[2], "r");
	if (!script) {
		fprintf(stderr, "cannot open %s\n", argv[2]);
		return 1;
	}
	char line[512];
	int lineno = 0;
	while (fgets(line, sizeof(line), script)) {
		++lineno;
		char *hash = strchr(line, '#');
		if (hash) *hash = 0;
		char cmd[32], a1[256] = "", a2[64] = "", a3[64] = "";
		int n = sscanf(line, "%31s %255s %63s %63s", cmd, a1, a2, a3);
		if (n <= 0) continue;
		if (!strcmp(cmd, "hold") && n >= 3) {
			run(parse_keys(a1), atol(a2));
		} else if (!strcmp(cmd, "tap") && n >= 3) {
			uint16_t keys = parse_keys(a1);
			long count = atol(a2), gap = n >= 4 ? atol(a3) : 20;
			for (long i = 0; i < count; ++i) {
				run(keys, 3);
				run(0, gap);
			}
		} else if (!strcmp(cmd, "shot") && n >= 2) {
			shot(a1);
		} else if (!strcmp(cmd, "save") && n >= 2) {
			/* save FILE: our save state (not mGBA's) */
			size_t sz = gba_state_size();
			uint8_t *buf = malloc(sz);
			gba_state_save(g, buf);
			FILE *sf = fopen(a1, "wb");
			if (!sf || fwrite(buf, 1, sz, sf) != sz) { fprintf(stderr, "cannot write state %s\n", a1); return 1; }
			fclose(sf);
			free(buf);
			printf("frame %lu: saved state %s\n", frames, a1);
		} else if (!strcmp(cmd, "load") && n >= 2) {
			uint32_t sz;
			uint8_t *buf = read_file(a1, &sz);
			if (!buf || gba_state_load(g, buf, sz)) { fprintf(stderr, "cannot load state %s\n", a1); return 1; }
			free(buf);
			frames = g->frame;
			printf("frame %lu: loaded state %s\n", frames, a1);
		} else if (!strcmp(cmd, "statetest") && n >= 2) {
			/* statetest N: save, play N frames, load, replay: hashes must match */
			long nf = atol(a1);
			size_t sz = gba_state_size();
			uint8_t *buf = malloc(sz);
			uint64_t *h1 = malloc((size_t) nf * sizeof(uint64_t));
			gba_state_save(g, buf);
			unsigned long f0 = frames;
			for (long i = 0; i < nf; ++i) { run((uint16_t) (i & 0x40 ? GBA_KEY_A : 0), 1); h1[i] = state_hash(); }
			if (gba_state_load(g, buf, sz)) { fprintf(stderr, "statetest: load refused\n"); return 1; }
			frames = f0;
			long bad = -1;
			for (long i = 0; i < nf; ++i) {
				run((uint16_t) (i & 0x40 ? GBA_KEY_A : 0), 1);
				if (bad < 0 && state_hash() != h1[i]) bad = i;
			}
			if (bad < 0) printf("statetest %ld frames from frame %lu: PASS (bit-identical replay)\n", nf, f0);
			else printf("statetest %ld frames from frame %lu: FAIL at replay frame %ld\n", nf, f0, bad);
			free(buf);
			free(h1);
		} else if (!strcmp(cmd, "dump") && n >= 2) {
			/* dump FILE: ewram|iwram|io|pal|vram|oam|r0-r15|cpsr|next_pc (diff two runs) */
			FILE *df = fopen(a1, "wb");
			if (df) {
				for (int i = 0; i < GBA_EWRAM_PAGES; ++i) fwrite(g->ewram[i], 1, GBA_EWRAM_PAGE, df);
				fwrite(g->iwram, 1, sizeof(g->iwram), df);
				fwrite(g->io, 1, sizeof(g->io), df);
				fwrite(g->pal, 1, sizeof(g->pal), df);
				fwrite(g->vram, 1, GBA_VRAM_SIZE, df);
				fwrite(g->oam, 1, sizeof(g->oam), df);
				fwrite(g->cpu.r, 4, 16, df);
				fwrite(&g->cpu.cpsr, 4, 1, df);
				fwrite(&g->cpu.next_pc, 4, 1, df);
				fclose(df);
			}
		} else if (!strcmp(cmd, "savout") && n >= 2) {
			/* savout FILE: the save chip (128 KB), as a .sav without the RTC footer */
			FILE *sf = fopen(a1, "wb");
			if (!sf || fwrite(g->flash, 1, GBA_FLASH_SIZE, sf) != GBA_FLASH_SIZE) {
				fprintf(stderr, "cannot write %s\n", a1);
				return 1;
			}
			fclose(sf);
			printf("frame %lu: save chip written to %s\n", frames, a1);
		} else if (!strcmp(cmd, "peek") && n >= 2) {
			/* peek ADDR [BYTES]: hex dump of guest memory (debugging) */
			uint32_t a = (uint32_t) strtoul(a1, NULL, 16);
			int len = n >= 3 ? atoi(a2) : 16;
			printf("frame %lu peek %08x:", frames, a);
			for (int i = 0; i < len; ++i) printf(" %02x", gba_read8(g, a + (uint32_t) i));
			printf("\n");
		} else if (!strcmp(cmd, "state")) {
			fprintf(stderr, "line %d: 'state' skipped (mGBA savestate)\n", lineno);
		} else {
			fprintf(stderr, "line %d: bad command\n", lineno);
			return 2;
		}
	}
	fclose(script);
	printf("ran %lu frames  pc %08x  unknown_op %u  guest instructions/frame %.0f  idle skips %llu  "
	       "timer-wait laps skipped %llu\n",
	       frames, g->cpu.next_pc, g->unknown_op, frames ? (double) g->instructions / (double) frames : 0.0,
	       (unsigned long long) g->idle_skips, (unsigned long long) g->twait_skipped);
	printf("busiest frame: %llu guest instructions (frame %lu)\n", (unsigned long long) max_frame_instr, max_frame_at);
	printf("flash bytes programmed by the stub (fprog): %llu\n", (unsigned long long) gba_fprog_bytes());
	printf("interpreted per frame: Thumb ROM %.0f, Thumb RAM %.0f, ARM ROM %.0f, ARM RAM/BIOS %.0f\n",
	       (double) g->instr_where[0] / frames, (double) g->instr_where[1] / frames,
	       (double) g->instr_where[2] / frames, (double) g->instr_where[3] / frames);
	gba_rec_uc_report();
	if (ppu_time && frames)
		printf("ppu: %.1f us/frame on this host (%lu frames)\n", (double) ppu_ns / 1000.0 / (double) frames, frames);
	if (ppu_skip) fb_flush();   /* the last drawn frame's picture */
	if (fbhash) fclose(fbhash);
	if (chk_frames)
		printf("mp2k check: %llu frames, %.2f%% of bytes exact, error %.1f dB, %llu frames over 5%% "
		       "(%llu with a compressed sample, %llu reversed)\n",
		       (unsigned long long) chk_frames, chk_n ? 100.0 * chk_same / chk_n : 0.0,
		       chk_sig > 0 ? 10 * log10(chk_err / chk_sig) : 0.0, (unsigned long long) chk_bad,
		       (unsigned long long) chk_cmp, (unsigned long long) chk_rev);
	if (wav) {
		fseek(wav, 0, SEEK_SET);
		wav_header(wav, wav_rate(), wav_samples);
		fclose(wav);
		printf("audio: %.1f s at %u Hz, peak %d, %llu clipped samples, worst per-second DC %.1f, %u silent seconds\n",
		       (double) wav_samples / wav_rate(), wav_rate(), total_peak, (unsigned long long) total_clip,
		       worst_dc, silent_secs);
	}
	printf("SWIs:");
	for (int i = 0; i < 64; ++i) {
		if (g->swi_count[i]) printf(" %02x:%u", i, g->swi_count[i]);
	}
	printf("\n");
	return 0;
}

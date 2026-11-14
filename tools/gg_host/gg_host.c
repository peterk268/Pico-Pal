/*
 * gg_host.c -- run the Game Gear core (cores/gg + ext/smsplus + ext/z80)
 * natively on a PC, headless. RP2350-GBC, GPLv3.
 *
 * For checking the core's behaviour without flashing: it plays a ROM for N
 * frames with a scripted button sequence, writes screenshots (PPM) at the
 * frames asked for, and records the audio to a WAV. Host timings are NOT the
 * device's -- use gg_bench.h on the device for that.
 *
 *   tools/gg_host/build.sh
 *   gg_host <rom.gg|rom.sms> <frames> <out_dir> [shot_frame ...]
 *       A .sms ROM runs as a Master System: screenshots are the native
 *       256x192/224 picture (frameNNNNN.ppm) plus the 320x288 game window as
 *       core1 scans it out (panelNNNNN.ppm: 5:4 nearest, centred).
 *       GG_HOST_FORCE_SMS=1 runs a .gg ROM in Master System mode.
 *   gg_host <rom.gg> --state-test <out_dir>
 *       save a state at frame 1500, play 300 frames, load it, replay the same
 *       300 frames with the same input: picture and audio must match exactly.
 *
 *
 * Test gate (GG/tests, see tools/gg_host/run_tests.sh):
 *   gg_host <rom> --test <frames> [shot.ppm] [script]
 *       run with no input (or the script's), save the last picture. If the
 *       ROM writes ASCII text to its cart RAM (zexdoc.sms / zexall.sms 0.17+)
 *       print it, stop at "Tests complete" and say PASS / FAIL; otherwise
 *       print NOPROTO (a screen-only test: the gate hashes the picture).
 *   gg_host <rom> --sweep <frames>
 *       hang check over the button script: longest run of identical pictures,
 *       and STUCK if the CPU ended parked in a loop of <= 8 bytes with the
 *       picture frozen for the last 300 frames.
 *   gg_host <rom> --fuzz <seed> [frames]
 *       stress: random buttons (incl. START / PAUSE), and at random moments a
 *       save state, a load of an earlier one, a console reset, turbo audio
 *       on/off, frame skip. Every save and load must succeed, and a load
 *       followed by the same input must give the same picture + audio twice.
 *       GG_HOST_HANG_WATCH=1: also fail on no frame interrupt for 300 frames
 *       or a HALT with interrupts off (games only; test ROMs run with DI).
 *       Built with GG_HOST_SANITIZE=1 (build.sh), memory errors abort it.
 *   gg_host <rom> --skip-test <frames>
 *       the button script twice from power-on: drawing every frame, then
 *       skipping frames at random (turbo / battery save). The whole machine
 *       (save-state payload, every 100 frames) and the audio must match.
 *   gg_host <rom> --script <file> <out_dir>
 *       scripted run. Lines: "F1 F2 BUTTONS" (1 2 S(tart) P(ause) U D L R,
 *       held for frames [F1,F2)), "shot F", "reset F", "end F",
 *       "poke F ADDR VAL" (hex, work RAM, before frame F), "dump F" (work RAM
 *       after frame F to ramFFFFF.bin). Reports a HANG? when no frame
 *       interrupt fires for 300 frames, or the CPU HALTs with interrupts off.
 *
 * Button script: START tapped for 6 frames every 60 frames from frame 150 to
 * 1000 (gets through logos, title and menus before the attract demo starts);
 * from frame 1000 RIGHT is held and button 2 (jump) tapped every 90 frames --
 * enough to get Sonic moving through a zone. GG_HOST_SCRIPT=0: no input.
 * GG_HOST_STATE=<stateN.sta>: start from a save state made ON THE DEVICE
 * (GG/Saves/<game>/), e.g. just before a hang, then run any mode from there.
 * GG_HOST_CYC_WRAP_IN=<n>: start with the Z80's cycle counter n T-states
 * short of wrapping, as the device's 32-bit one does after ~20 min of play
 * (a plain `cyc < end` there froze the CPU for the next 20 minutes).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include "../../cores/gg/gg_api.h"

static uint16_t fb[GG_SCREEN_H][GG_SCREEN_W];
static uint16_t sfb[SMS_SCREEN_MAX_H][SMS_SCREEN_W];   /* Master System picture */
static unsigned sfb_h;                                 /* its height this frame */
static int sms_mode;

void gg_line_out(unsigned line, const uint8_t *idx)
{
	const uint16_t *pal = gg_palette();
	for (unsigned x = 0; x < GG_SCREEN_W; x++)
		fb[line][x] = idx ? pal[idx[x] & 0x1F] : 0;
}

/* The palette as it is at this line: the device keeps the same per-line colours
   with its palette banks (gg_core.h sms_line_out). */
void sms_line_out(unsigned line, const uint8_t *idx, unsigned height)
{
	const uint16_t *pal = gg_palette();
	sfb_h = height;
	for (unsigned x = 0; x < SMS_SCREEN_W; x++)
		sfb[line][x] = idx ? pal[idx[x] & 0x1F] : pal[0];
}

static void write_ppm_buf(const char *path, const uint16_t *px, int w, int h)
{
	FILE *f = fopen(path, "wb");
	if (!f) return;
	fprintf(f, "P6\n%d %d\n255\n", w, h);
	for (int y = 0; y < h; y++)
		for (int x = 0; x < w; x++) {
			const uint16_t p = px[y * w + x];
			unsigned char rgb[3] = {
				(unsigned char)(((p >> 11) & 0x1F) * 255 / 31),
				(unsigned char)(((p >> 5) & 0x3F) * 255 / 63),
				(unsigned char)((p & 0x1F) * 255 / 31) };
			fwrite(rgb, 1, 3, f);
		}
	fclose(f);
}

static void write_ppm(const char *path)
{
	if (sms_mode) write_ppm_buf(path, &sfb[0][0], SMS_SCREEN_W, (int)sfb_h);
	else          write_ppm_buf(path, &fb[0][0], GG_SCREEN_W, GG_SCREEN_H);
}

/* The 320x288 game window as core1 draws an indexed frame (gpu.h render_loop +
   render_scanline_idx): 5:4 across (a b c d -> a b c d d), the same ratio down
   (capped at 288), centred; black around it. */
static void write_panel_ppm(const char *path)
{
	static uint16_t win[288][320];
	memset(win, 0, sizeof(win));
	const unsigned h = sfb_h, out_h = (h * 5u / 4u) > 288u ? 288u : h * 5u / 4u;
	const unsigned voff = (288u - out_h) / 2u;
	for (unsigned oy = 0; oy < out_h; oy++) {
		const unsigned r = oy * h / out_h;
		for (unsigned x = 0, o = 0; x < SMS_SCREEN_W; x += 4) {
			win[voff + oy][o++] = sfb[r][x + 0];
			win[voff + oy][o++] = sfb[r][x + 1];
			win[voff + oy][o++] = sfb[r][x + 2];
			win[voff + oy][o++] = sfb[r][x + 3];
			win[voff + oy][o++] = sfb[r][x + 3];
		}
	}
	/* GG_HOST_SCANLINE_DIM=<pct>: the device's scanline mask for indexed frames
	   (every other window line dimmed, gpu.h SMS_SCANLINE_DIM_PCT). */
	const char *dim = getenv("GG_HOST_SCANLINE_DIM");
	if (dim) {
		const unsigned k = (unsigned)atoi(dim) * 256u / 100u;
		for (unsigned oy = 1; oy < out_h; oy += 2)
			for (unsigned x = 0; x < 320; x++) {
				const unsigned p = win[voff + oy][x];
				win[voff + oy][x] = (uint16_t)(((((p >> 11) & 0x1F) * k >> 8) << 11) |
				                               ((((p >> 5) & 0x3F) * k >> 8) << 5) |
				                               (((p & 0x1F) * k) >> 8));
			}
	}
	write_ppm_buf(path, &win[0][0], 320, 288);
}

static int script_on = 1;

static void script_input(int f)
{
	uint8_t pad = 0;
	if (!script_on) { gg_set_input(0, false, false); return; }
	bool start = (f >= 150 && f < 1000 && (f % 60) < 6);
	if (f >= 1000) {
		pad |= GG_PAD_RIGHT;
		if ((f % 90) < 12) pad |= GG_PAD_2;
	}
	/* The Master System has no START (its PAUSE is an NMI): its title screens
	   wait for button 1, so tap that instead. */
	if (sms_mode && start) { pad |= GG_PAD_1; start = false; }
	gg_set_input(pad, start, false);
}

typedef struct { uint8_t *buf; size_t len, cap; } membuf_t;
static bool mem_write(void *ctx, const void *b, size_t n)
{
	membuf_t *m = ctx;
	if (m->len + n > m->cap) return false;
	memcpy(m->buf + m->len, b, n);
	m->len += n;
	return true;
}

static uint64_t fnv(const void *p, size_t n, uint64_t h)
{
	const uint8_t *b = p;
	for (size_t i = 0; i < n; i++) { h ^= b[i]; h *= 1099511628211ull; }
	return h;
}

/* Run frames [from, to) with the script; hash every frame's picture + audio. */
static uint64_t run_hashed(int from, int to, int16_t *audio, unsigned spf)
{
	uint64_t h = 1469598103934665603ull;
	for (int f = from; f < to; f++) {
		script_input(f);
		gg_run_frame(true);
		gg_audio_frame(audio);
		h = fnv(fb, sizeof(fb), h);
		h = fnv(sfb, sizeof(sfb[0]) * sfb_h, h);   /* only this frame's lines */
		h = fnv(audio, spf * 4, h);
	}
	return h;
}

static int state_test(const char *out)
{
	const unsigned spf = 738;
	int16_t *audio = malloc(spf * 4);
	run_hashed(0, 1500, audio, spf);
	membuf_t m = { malloc(gg_state_size()), 0, gg_state_size() };
	if (!gg_state_save(mem_write, &m) || m.len != gg_state_size()) { printf("state save FAILED\n"); return 1; }
	const uint64_t a = run_hashed(1500, 1800, audio, spf);
	char path[1024];
	snprintf(path, sizeof(path), "%s/state_a.ppm", out); write_ppm(path);
	if (!gg_state_load(m.buf, m.len)) { printf("state load FAILED\n"); return 1; }
	const uint64_t b = run_hashed(1500, 1800, audio, spf);
	snprintf(path, sizeof(path), "%s/state_b.ppm", out); write_ppm(path);
	printf("state %u bytes; 300 frames after save: %016llx, after load: %016llx -> %s\n",
	       (unsigned)m.len, (unsigned long long)a, (unsigned long long)b, a == b ? "IDENTICAL" : "DIFFERENT");
	return a == b ? 0 : 2;
}

/* Turbo: frames 1000..3000 with turbo audio, the buffer taken every OTHER
 * frame (as the device's turbo does) and written to turbo.wav. */
static int turbo_test(const char *out)
{
	const unsigned spf = 738;
	int16_t *audio = malloc(spf * 4);
	run_hashed(0, 1000, audio, spf);
	gg_set_audio_turbo(true);
	char path[1024];
	snprintf(path, sizeof(path), "%s/turbo.raw", out);
	FILE *w = fopen(path, "wb");
	for (int f = 1000; f < 3000; f++) {
		script_input(f);
		gg_run_frame((f & 1) != 0);   /* frame skip: draw every other frame */
		if (f & 1) { gg_audio_frame(audio); fwrite(audio, 4, spf, w); }
	}
	fclose(w);
	gg_set_audio_turbo(false);
	printf("turbo audio written: %s (1000 buffers)\n", path);
	return 0;
}

/* ---- Test gate ---------------------------------------------------------- */
/* zexdoc.sms / zexall.sms (0.17+) mirror their console to cart RAM as ASCII.
   Copy it out (printable + newline), NUL-terminated. */
static size_t sram_text(char *out, size_t cap)
{
	size_t n = 0, size = 0;
	const uint8_t *r = gg_sram(&size);
	for (size_t i = 0; i < size && n < cap - 1; i++) {
		const uint8_t c = r[i];
		if (c == 0) break;
		if (c == '\n' || c == '\r' || (c >= 0x20 && c < 0x7F)) out[n++] = (char)(c == '\r' ? '\n' : c);
		else break;
	}
	out[n] = 0;
	return n;
}

typedef struct { int f1, f2; uint8_t pad; bool start, pause; } hold_t;
static hold_t holds[4096];
static int nholds, resets[256], nresets, shots[4096], nshots, script_end = 1000;
typedef struct { int f; uint16_t a; uint8_t v; } poke_t;
static poke_t pokes[512];
static int npokes, dumps[256], ndumps;


static bool load_script(const char *path)
{
	FILE *sf = fopen(path, "r");
	if (!sf) { perror(path); return false; }
	char line[256];
	nholds = nresets = nshots = npokes = ndumps = 0;
	while (fgets(line, sizeof line, sf)) {
		int a, b;
		char t[64];
		if (line[0] == '#') continue;
		if (sscanf(line, "shot %d", &a) == 1) { if (nshots < 4096) shots[nshots++] = a; continue; }
		if (sscanf(line, "reset %d", &a) == 1) { if (nresets < 256) resets[nresets++] = a; continue; }
		if (sscanf(line, "end %d", &a) == 1) { script_end = a; continue; }
		{ unsigned ad, v;
		  if (sscanf(line, "poke %d %x %x", &a, &ad, &v) == 3) { if (npokes < 512) pokes[npokes++] = (poke_t){ a, (uint16_t)ad, (uint8_t)v }; continue; } }
		if (sscanf(line, "dump %d", &a) == 1) { if (ndumps < 256) dumps[ndumps++] = a; continue; }
		if (sscanf(line, "%d %d %63s", &a, &b, t) == 3 && nholds < 4096) {
			hold_t h = { a, b, 0, false, false };
			for (const char *c = t; *c; c++) switch (*c) {
			case '1': h.pad |= GG_PAD_1; break;     case '2': h.pad |= GG_PAD_2; break;
			case 'U': h.pad |= GG_PAD_UP; break;    case 'D': h.pad |= GG_PAD_DOWN; break;
			case 'L': h.pad |= GG_PAD_LEFT; break;  case 'R': h.pad |= GG_PAD_RIGHT; break;
			case 'S': h.start = true; break;        case 'P': h.pause = true; break;
			default: break;
			}
			holds[nholds++] = h;
		}
	}
	fclose(sf);
	return true;
}

static void script_file_input(int f)
{
	uint8_t pad = 0;
	bool start = false, pause = false;
	for (int i = 0; i < nholds; i++)
		if (f >= holds[i].f1 && f < holds[i].f2) {
			pad |= holds[i].pad; start |= holds[i].start; pause |= holds[i].pause;
		}
	for (int i = 0; i < nresets; i++) if (resets[i] == f) gg_reset();
	for (int i = 0; i < npokes; i++) if (pokes[i].f == f) gg_debug_ram()[pokes[i].a & 0x1FFF] = pokes[i].v;
	gg_set_input(pad, start, pause);
}

static int run_test(int frames, const char *shot, const char *script)
{
	int16_t audio[GG_MAX_AUDIO_SAMPLES * 2];
	static char text[0x8000];
	if (script && !load_script(script)) return 1;
	int f;
	for (f = 0; f < frames; f++) {
		if (script) script_file_input(f); else gg_set_input(0, false, false);
		/* Only the last frames are looked at; drawing the rest would only
		   slow the long CPU tests down. */
		gg_run_frame(f >= frames - 2);
		gg_audio_frame(audio);
		if ((f & 255) == 255 && sram_text(text, sizeof text) && strstr(text, "Tests complete")) {
			f++;
			gg_run_frame(true);   /* the final picture */
			break;
		}
	}
	if (shot) write_ppm(shot);
	if (sram_text(text, sizeof text)) {
		if (getenv("GG_HOST_VERBOSE")) fprintf(stderr, "%s\n", text);
		const bool done = strstr(text, "Tests complete") != NULL;
		const bool err = strstr(text, "ERROR") != NULL;
		/* One line: the verdict, then the failing tests. */
		printf("%s  frames=%d", err ? "FAIL" : done ? "PASS" : "TIMEOUT", f);
		for (char *l = strtok(text, "\n"); l; l = strtok(NULL, "\n"))
			if (strstr(l, "ERROR")) printf(" | %s", l);
		printf("\n");
		return err ? 2 : done ? 0 : 3;
	}
	printf("NOPROTO\n");
	return 0;
}

static int run_sweep(int frames)
{
	const unsigned spf = 738;
	int16_t *audio = malloc(spf * 4);
	uint64_t last = 0;
	int same = 0, worst = 0;
	uint16_t lo = 0xFFFF, hi = 0;
	for (int f = 0; f < frames; f++) {
		script_input(f);
		gg_run_frame(true);
		gg_audio_frame(audio);
		uint64_t h = fnv(fb, sizeof(fb), 1469598103934665603ull);
		h = fnv(sfb, sizeof(sfb[0]) * sfb_h, h);   /* only this frame's lines */
		same = (h == last) ? same + 1 : 0;
		if (same > worst) worst = same;
		last = h;
		if (f == frames - 300) { lo = 0xFFFF; hi = 0; }
		if (f >= frames - 300) {
			const uint16_t pc = (uint16_t)gg_debug_pc();
			if (pc < lo) lo = pc;
			if (pc > hi) hi = pc;
		}
	}
	const bool stuck = same >= 300 && hi - lo <= 8;
	printf("longest_static=%d end_static=%d pc=%04X-%04X cache_evictions=%u%s\n", worst, same, lo, hi,
	       (unsigned)gg_debug_cache_evictions(), stuck ? " STUCK" : "");
	free(audio);
	return stuck ? 2 : 0;
}

/* Fuzz: random input, random state save / load / reset / turbo / frame skip. */
static uint64_t rng_state;
static uint32_t rnd(void)
{
	rng_state = rng_state * 6364136223846793005ull + 1442695040888963407ull;
	return (uint32_t)(rng_state >> 33);
}

static uint64_t run_frames_hashed(int n, uint32_t salt, int16_t *audio, unsigned spf)
{
	uint64_t h = 1469598103934665603ull;
	for (int k = 0; k < n; k++) {
		gg_set_input((uint8_t)((k * 7u + salt) & 0x3F), false, false);
		gg_run_frame(true);
		gg_audio_frame(audio);
		h = fnv(fb, sizeof fb, h);
		h = fnv(sfb, sizeof(sfb[0]) * sfb_h, h);
		h = fnv(audio, spf * 4, h);
	}
	return h;
}

static int run_fuzz(uint64_t seed, int frames)
{
	const unsigned spf = 738;
	int16_t *audio = malloc(spf * 4);
	const size_t ss = gg_state_size();
	membuf_t saved = { malloc(ss), 0, ss }, here = { malloc(ss), 0, ss };
	bool have_save = false, turbo = false;
	int saves = 0, loads = 0, resets_n = 0, replays = 0, bad = 0;
	int no_vint = 0;
	uint8_t pad = 0;
	bool start = false, pause = false;
	rng_state = seed * 2654435761ull + 1;
	for (int f = 0; f < frames && bad < 5; f++) {
		/* Inputs change every few frames, like a person mashing. */
		if ((rnd() & 7) == 0) {
			pad = (uint8_t)(rnd() & 0x3F);
			start = (rnd() & 15) == 0;
			pause = (rnd() & 63) == 0;
		}
		gg_set_input(pad, start, pause);
		const uint32_t ev = rnd() % 1000;
		if (ev < 4) {                         /* save */
			saved.len = 0;
			if (!gg_state_save(mem_write, &saved) || saved.len != ss) { printf("  f%d: state save FAILED\n", f); bad++; }
			else { have_save = true; saves++; }
		} else if (ev < 7 && have_save) {     /* load an earlier save */
			if (!gg_state_load(saved.buf, saved.len)) { printf("  f%d: state load REFUSED\n", f); bad++; }
			else loads++;
		} else if (ev < 9) {                  /* save here, run, load, run again: identical */
			here.len = 0;
			if (turbo) { turbo = false; gg_set_audio_turbo(false); }
			gg_state_save(mem_write, &here);
			const uint32_t salt = rnd();
			const uint64_t h1 = run_frames_hashed(30, salt, audio, spf);
			gg_state_load(here.buf, here.len);
			const uint64_t h2 = run_frames_hashed(30, salt, audio, spf);
			replays++;
			if (h1 != h2) {
				printf("  f%d: replay after load DIFFERENT\n", f);
				bad++;
				/* Where: the state after each replayed frame, both runs. */
				membuf_t a = { malloc(ss), 0, ss }, b = { malloc(ss), 0, ss };
				for (int k = 1; k <= 30; k++) {
					gg_state_load(here.buf, here.len);
					run_frames_hashed(k, salt, audio, spf);
					a.len = 0; gg_state_save(mem_write, &a);
					gg_state_load(here.buf, here.len);
					run_frames_hashed(k, salt, audio, spf);
					b.len = 0; gg_state_save(mem_write, &b);
					if (memcmp(a.buf, b.buf, ss) != 0) {
						printf("    state differs after %d replayed frame(s), bytes:", k);
						for (size_t i = 0, shown = 0; i < ss && shown < 12; i++)
							if (a.buf[i] != b.buf[i]) { printf(" %zu(%02x/%02x)", i, a.buf[i], b.buf[i]); shown++; }
						printf("\n");
						break;
					}
				}
				free(a.buf); free(b.buf);
			}
		} else if (ev < 10) {                 /* console reset */
			gg_reset(); resets_n++;
		} else if (ev < 14) {                 /* turbo audio on/off */
			turbo = !turbo; gg_set_audio_turbo(turbo);
		}
		const bool render = turbo ? (f & 1) : (rnd() % 10) != 0;
		gg_run_frame(render);
		if (!turbo || (f & 1)) gg_audio_frame(audio);
		/* Hang watch: no frame interrupt for 300 frames, or HALT with DI.
		   Opt-in, GG_HOST_HANG_WATCH=1: test ROMs run with interrupts off. */
		no_vint = gg_debug_vint_pc() == 0xFFFFFFFFu ? no_vint + 1 : 0;
		if (getenv("GG_HOST_HANG_WATCH") && atoi(getenv("GG_HOST_HANG_WATCH")) && (no_vint == 300 || gg_debug_dead())) {
			printf("  f%d: HANG? pc=%04X (%s)\n", f, (unsigned)gg_debug_pc(),
			       gg_debug_dead() ? "HALT with interrupts off" : "no frame interrupt for 300 frames");
			bad++;
			break;
		}
	}
	gg_set_audio_turbo(false);
	printf("fuzz seed %llu: %d frames, %d saves, %d loads, %d replays, %d resets -> %s\n",
	       (unsigned long long)seed, frames, saves, loads, replays, resets_n, bad ? "FAIL" : "OK");
	free(saved.buf);
	free(here.buf);
	free(audio);
	return bad ? 2 : 0;
}

/* Load a state saved ON THE DEVICE (GG/Saves/<game>/stateN.sta: a 16-byte
 * header 'GGS1', version 1, payload size, crc; then the payload). The payload
 * starts with the size of each block; only the Z80's differs on a 64-bit host
 * (its two `unsigned long` cycle counters are 4 bytes on the RP2350, 8 here),
 * so that block is widened and the rest copied as is. */
static bool load_device_state(const char *path)
{
	FILE *f = fopen(path, "rb");
	if (!f) { perror(path); return false; }
	fseek(f, 0, SEEK_END);
	const long n = ftell(f);
	fseek(f, 0, SEEK_SET);
	uint8_t *dev = malloc((size_t)n);
	if (!dev || fread(dev, 1, (size_t)n, f) != (size_t)n) { fclose(f); return false; }
	fclose(f);
	uint32_t hdr[4];
	memcpy(hdr, dev, 16);
	if (hdr[0] != 0x31534747u || hdr[1] != 1u || hdr[2] + 16u != (uint32_t)n) {
		printf("%s: not a GG state (magic %08x version %u payload %u, file %ld)\n",
		       path, hdr[0], hdr[1], hdr[2], n);
		return false;
	}
	const uint8_t *p = dev + 16;
	struct { uint16_t z80, vdp, psg, regs; uint32_t ram, sram; } ds, hs;
	memcpy(&ds, p, sizeof ds);
	const size_t hsz = gg_state_size();
	membuf_t m = { malloc(hsz), 0, hsz };
	gg_state_save(mem_write, &m);
	memcpy(&hs, m.buf, sizeof hs);
	if (ds.vdp != hs.vdp || ds.psg != hs.psg || ds.regs != hs.regs || ds.ram != hs.ram ||
	    ds.sram != hs.sram || hs.z80 != ds.z80 + 8 || ds.z80 < 8) {
		printf("block sizes differ: device z80 %u vdp %u psg %u regs %u, host z80 %u vdp %u psg %u regs %u\n",
		       ds.z80, ds.vdp, ds.psg, ds.regs, hs.z80, hs.vdp, hs.psg, hs.regs);
		return false;
	}
	uint8_t *o = m.buf + sizeof hs;
	const uint8_t *s = p + sizeof ds;
	/* Z80: cyc, run_end (u32 -> u64); keep their difference AND the distance
	   to the device's 2^32 wrap (placed below 2^64 here), so a state saved
	   near the wrap wraps on the host at the same moment, as on the device. */
	uint32_t cyc32, end32;
	memcpy(&cyc32, s, 4);
	memcpy(&end32, s + 4, 4);
	const uint64_t cyc = 0xFFFFFFFF00000000ull | cyc32,
	               end = cyc + (uint64_t)(int64_t)(int32_t)(end32 - cyc32);
	memcpy(o, &cyc, 8);
	memcpy(o + 8, &end, 8);
	memcpy(o + 16, s + 8, ds.z80 - 8u);
	o += hs.z80;
	s += ds.z80;
	memcpy(o, s, (size_t)ds.vdp + ds.psg + ds.regs + ds.ram + ds.sram);
	const bool ok = gg_state_load(m.buf, hsz);
	printf("device state %s: %s\n", path, ok ? "loaded" : "REFUSED");
	free(m.buf);
	free(dev);
	return ok;
}

/* Drawing must not change the emulation: run the button script twice from
 * power-on, once drawing every frame and once skipping frames at random (as
 * turbo and battery save do), and compare the save-state payload -- the whole
 * machine -- every 100 frames, and the audio every frame. */
/* GG_HOST_CYC_WRAP_IN=n: start with the CPU's cycle counter n T-states short
   of wrapping (the device's is 32-bit and wraps after ~20 min of play). */
static void cycles_wrap_in(void)
{
	const char *e = getenv("GG_HOST_CYC_WRAP_IN");
	if (e) gg_debug_cycles_wrap_in(strtoull(e, NULL, 0));
}

static int run_skip_test(const uint8_t *rom, size_t size, bool gg, unsigned spf, int frames)
{
	const size_t ss = gg_state_size();
	const int checks = frames / 100;
	uint8_t *ref = malloc(ss * (size_t)checks);
	uint64_t *aref = malloc(sizeof(uint64_t) * (size_t)frames);
	int16_t *audio = malloc(spf * 4);
	membuf_t m = { malloc(ss), 0, ss };
	int bad_at = -1, bad_audio = -1;
	for (int pass = 0; pass < 2 && bad_at < 0; pass++) {
		if (!gg_load(rom, size, gg, spf)) { printf("reload failed\n"); return 1; }
		cycles_wrap_in();
		rng_state = 12345;
		for (int f = 0; f < frames; f++) {
			script_input(f);
			gg_run_frame(pass == 0 || (rnd() % 3) == 0);
			gg_audio_frame(audio);
			const uint64_t ah = fnv(audio, spf * 4, 1469598103934665603ull);
			if (pass == 0) aref[f] = ah;
			else if (ah != aref[f] && bad_audio < 0) bad_audio = f;
			if ((f + 1) % 100) continue;
			m.len = 0;
			gg_state_save(mem_write, &m);
			uint8_t *slot = ref + ss * (size_t)((f + 1) / 100 - 1);
			if (pass == 0) memcpy(slot, m.buf, ss);
			else if (memcmp(slot, m.buf, ss) != 0) { bad_at = f; break; }
		}
	}
	if (bad_at >= 0) printf("skip-test: machine state differs at frame %d -> DIFFERENT\n", bad_at);
	else if (bad_audio >= 0) printf("skip-test: audio differs at frame %d -> DIFFERENT\n", bad_audio);
	else printf("skip-test: %d frames, drawn vs skipped -> IDENTICAL\n", frames);
	free(ref); free(aref); free(audio); free(m.buf);
	return (bad_at >= 0 || bad_audio >= 0) ? 2 : 0;
}

static void put32(FILE *f, uint32_t v) { fputc(v, f); fputc(v >> 8, f); fputc(v >> 16, f); fputc(v >> 24, f); }
static void put16(FILE *f, uint16_t v) { fputc(v, f); fputc(v >> 8, f); }

int main(int argc, char **argv)
{
	if (argc < 4) {
		fprintf(stderr, "usage: %s rom.gg frames out_dir [shot_frame ...] | --test | --sweep | --fuzz | --script | --state-test | --turbo-test\n", argv[0]);
		return 1;
	}
	const int frames = atoi(argv[2]);
	const char *out = argv[3];

	FILE *rf = fopen(argv[1], "rb");
	if (!rf) { perror(argv[1]); return 1; }
	fseek(rf, 0, SEEK_END);
	const long size = ftell(rf);
	fseek(rf, 0, SEEK_SET);
	uint8_t *rom = malloc((size_t)size + 0x4000);
	if (!rom || fread(rom, 1, (size_t)size, rf) != (size_t)size) { fprintf(stderr, "read failed\n"); return 1; }
	fclose(rf);
	memset(rom + size, 0xFF, 0x4000);

	const unsigned spf = 738;   /* the device's audio frame (AUDIO_SAMPLES) */
	const size_t nlen = strlen(argv[1]);
	sms_mode = (nlen >= 4 && strcasecmp(argv[1] + nlen - 4, ".sms") == 0) ||
	           (getenv("GG_HOST_FORCE_SMS") && atoi(getenv("GG_HOST_FORCE_SMS")));
	if (!gg_load(rom, (size_t)size, !sms_mode, spf)) { fprintf(stderr, "gg_load failed\n"); return 1; }
	if (getenv("GG_HOST_SCRIPT")) script_on = atoi(getenv("GG_HOST_SCRIPT"));
	/* GG_HOST_STATE=stateN.sta: start from a state saved on the device. */
	if (getenv("GG_HOST_STATE") && !load_device_state(getenv("GG_HOST_STATE"))) return 1;
	cycles_wrap_in();
	if (strcmp(argv[2], "--state-test") == 0) return state_test(out);
	if (strcmp(argv[2], "--test") == 0)
		return run_test(atoi(argv[3]), argc > 4 ? argv[4] : NULL, argc > 5 ? argv[5] : NULL);
	if (strcmp(argv[2], "--sweep") == 0) return run_sweep(atoi(argv[3]));
	if (strcmp(argv[2], "--skip-test") == 0)
		return run_skip_test(rom, (size_t)size, !sms_mode, spf, atoi(argv[3]));
	if (strcmp(argv[2], "--fuzz") == 0)
		return run_fuzz(strtoull(argv[3], NULL, 10), argc > 4 ? atoi(argv[4]) : 20000);
	if (strcmp(argv[2], "--script") == 0 && argc > 4) {
		if (!load_script(argv[3])) return 1;
		int16_t *a = malloc(spf * 4);
		char p[1024];
		int no_vint = 0;
		for (int f = 0; f < script_end; f++) {
			script_file_input(f);
			gg_run_frame(true);
			gg_audio_frame(a);
			/* Hang watch: no frame interrupt for 5 s, or HALT with interrupts off. */
			no_vint = gg_debug_vint_pc() == 0xFFFFFFFFu ? no_vint + 1 : 0;
			if (no_vint == 300 || gg_debug_dead()) {
				printf("f%05d HANG? pc=%04X %s\n", f, (unsigned)gg_debug_pc(),
				       gg_debug_dead() ? "HALT with DI" : "no frame interrupt for 300 frames");
				snprintf(p, sizeof p, "%s/hang%05d.ppm", argv[4], f);
				write_ppm(p);
				if (gg_debug_dead()) break;
			}
			for (int i = 0; i < ndumps; i++) if (dumps[i] == f) {
				snprintf(p, sizeof p, "%s/ram%05d.bin", argv[4], f);
				FILE *d = fopen(p, "wb");
				if (d) { fwrite(gg_debug_ram(), 1, 0x2000, d); fclose(d); }
			}
			for (int i = 0; i < nshots; i++) if (shots[i] == f) {
				snprintf(p, sizeof p, "%s/f%05d.ppm", argv[4], f);
				write_ppm(p);
				printf("f%05d pc=%04X\n", f, (unsigned)gg_debug_pc());
			}
		}
		free(a);
		/* GG_HOST_WRITE_STATE=file: the end state in the DEVICE's format
		   (narrowed Z80 counters), the inverse of GG_HOST_STATE. */
		if (getenv("GG_HOST_WRITE_STATE")) {
			const size_t hsz = gg_state_size();
			membuf_t m = { malloc(hsz), 0, hsz };
			gg_state_save(mem_write, &m);
			uint16_t z80h;
			memcpy(&z80h, m.buf, 2);
			const uint16_t z80d = (uint16_t)(z80h - 8);
			memcpy(m.buf, &z80d, 2);
			uint64_t cyc, end;
			memcpy(&cyc, m.buf + 16, 8);
			memcpy(&end, m.buf + 24, 8);
			const uint32_t c32 = (uint32_t)cyc, e32 = (uint32_t)end;
			FILE *w = fopen(getenv("GG_HOST_WRITE_STATE"), "wb");
			const uint32_t hdr[4] = { 0x31534747u, 1u, (uint32_t)(hsz - 8), 0 };
			fwrite(hdr, 4, 4, w);
			fwrite(m.buf, 1, 16, w);
			fwrite(&c32, 4, 1, w);
			fwrite(&e32, 4, 1, w);
			fwrite(m.buf + 32, 1, hsz - 32, w);
			fclose(w);
			free(m.buf);
		}
		return 0;
	}
	if (strcmp(argv[2], "--turbo-test") == 0) return turbo_test(out);

	char path[1024];
	snprintf(path, sizeof(path), "%s/audio.wav", out);
	FILE *wav = fopen(path, "wb");
	const uint32_t data_bytes = (uint32_t)frames * spf * 4;
	fputs("RIFF", wav); put32(wav, 36 + data_bytes); fputs("WAVEfmt ", wav);
	put32(wav, 16); put16(wav, 1); put16(wav, 2); put32(wav, 44100); put32(wav, 44100 * 4);
	put16(wav, 4); put16(wav, 16); fputs("data", wav); put32(wav, data_bytes);

	int16_t *audio = malloc(spf * 4);
	double total_s = 0;
	snprintf(path, sizeof(path), "%s/vint_pc.txt", out);
	FILE *pcs = fopen(path, "w");   /* one line per frame: the PC at the frame interrupt */
	for (int f = 0; f < frames; f++) {
		script_input(f);

		const clock_t c0 = clock();
		gg_run_frame(true);
		total_s += (double)(clock() - c0) / CLOCKS_PER_SEC;
		fprintf(pcs, "%d %lx\n", f, (unsigned long)gg_debug_vint_pc());

		gg_audio_frame(audio);
		fwrite(audio, 4, spf, wav);

		for (int a = 4; a < argc; a++)
			if (atoi(argv[a]) == f) {
				snprintf(path, sizeof(path), "%s/frame%05d.ppm", out, f);
				write_ppm(path);
				if (sms_mode) {
					snprintf(path, sizeof(path), "%s/panel%05d.ppm", out, f);
					write_panel_ppm(path);
				}
			}
	}
	fclose(wav);
	fclose(pcs);
	printf("%d frames, host avg %.1f us/frame\n", frames, total_s * 1e6 / frames);
	gg_unload();
	return 0;
}

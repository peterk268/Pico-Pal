/*
 * nes_host.c -- run the NES core (cores/nes) natively on a PC, headless.
 * RP2350-GBC, GPLv3. The NES twin of tools/gg_host.
 *
 *   tools/nes_host/build.sh
 *   nes_host <rom.nes> <frames> <out_dir> [shot_frame ...]
 *       frameNNNNN.ppm: the 256x224 picture; panelNNNNN.ppm: the 320x288
 *       game window as core1 scans it (5:4 nearest, centred); audio.wav;
 *       host time per frame.
 *   nes_host <rom.nes> --state-test <out_dir>
 *       save at frame 1500, play 300, load, replay the same 300 with the same
 *       input: picture and audio must match exactly.
 *   nes_host <rom.nes> --turbo-test <out_dir>   (turbo.raw: half-frame audio)
 *
 * Test gate (NES/tests, see tools/nes_host/run_tests.sh):
 *   nes_host <rom.nes> --test [max_frames] [shot.ppm]
 *       blargg's protocol: $6001-$6003 = DE B0 61 once the test runs, $6000 =
 *       $80 running, $81 "press reset" (soft reset after 6 frames), else the
 *       result code (0 = pass); the message is the text at $6004. Prints one
 *       line: PASS / FAIL n / TIMEOUT / NOPROTO, and the message. NOPROTO
 *       (screen-only test) saves the final picture to shot.ppm.
 *   nes_host nestest.nes --nestest nestest.log
 *       the CPU instruction by instruction against Nintendulator's log (PC,
 *       A X Y P SP, cycle count) from the automation entry at $C000.
 *   nes_host <rom.nes> --sweep [frames]
 *       hang check: the button script, then reports unsupported opcodes, the
 *       longest run of identical pictures and whether the CPU ended parked in
 *       a loop of <= 8 bytes for the last 300 frames ("STUCK").
 *   nes_host <rom.nes> --script <file> <out_dir>
 *       scripted run. Lines: "F1 F2 BUTTONS" (letters A B s(elect) S(tart)
 *       U D L R, held for frames [F1,F2)), "poke F ADDR VAL" (hex, CPU RAM at
 *       the start of frame F), "shot F", "end F". Prints PC/SP at each shot.
 *
 * NES_HOST_SCRIPT=2: SMB3 -- title, map RIGHT / UP / A into 1-1, then run.
 * Button script: START tapped for 6 frames every 90 frames from frame 150 to
 * 1000 (title screens / menus); from 1000, RIGHT held and A tapped every 60.
 * NES_HOST_SCRIPT=0 disables input entirely (attract mode).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "nes_api.h"
#include "nes_internal.h"   /* host only: registers for --nestest, RAM for pokes */

static uint16_t fb[NES_SCREEN_H][NES_SCREEN_W];
static int script_on = 1;

void nes_line_out(unsigned line, const uint8_t *idx)
{
	const uint16_t *pal = nes_palette();
	for (unsigned x = 0; x < NES_SCREEN_W; x++) fb[line][x] = pal[idx[x] & 0x1F];
}

static void write_ppm_buf(const char *path, const uint16_t *px, int w, int h)
{
	FILE *f = fopen(path, "wb");
	if (!f) return;
	fprintf(f, "P6\n%d %d\n255\n", w, h);
	for (int i = 0; i < w * h; i++) {
		const uint16_t p = px[i];
		const unsigned char rgb[3] = {
			(unsigned char)(((p >> 11) & 0x1F) * 255 / 31),
			(unsigned char)(((p >> 5) & 0x3F) * 255 / 63),
			(unsigned char)((p & 0x1F) * 255 / 31) };
		fwrite(rgb, 1, 3, f);
	}
	fclose(f);
}

static void write_panel_ppm(const char *path)
{
	static uint16_t win[288][320];
	memset(win, 0, sizeof(win));
	const unsigned h = NES_SCREEN_H, out_h = (h * 5u / 4u) > 288u ? 288u : h * 5u / 4u;
	const unsigned voff = (288u - out_h) / 2u;
	for (unsigned oy = 0; oy < out_h; oy++) {
		const unsigned r = oy * h / out_h;
		for (unsigned x = 0, o = 0; x < NES_SCREEN_W; x += 4) {
			win[voff + oy][o++] = fb[r][x + 0];
			win[voff + oy][o++] = fb[r][x + 1];
			win[voff + oy][o++] = fb[r][x + 2];
			win[voff + oy][o++] = fb[r][x + 3];
			win[voff + oy][o++] = fb[r][x + 3];
		}
	}
	write_ppm_buf(path, &win[0][0], 320, 288);
}

static void script_input(int f)
{
	uint8_t pad = 0;
	if (script_on == 2) {
		/* Map games (SMB3): START through the title, tap RIGHT to the first
		   level, A to enter it, then run right and jump. */
		if (f >= 150 && f < 700 && (f % 90) < 6) pad |= NES_PAD_START;
		/* map: RIGHT to the first junction, UP to the 1-1 panel, A to enter */
		if (f >= 800 && f < 806) pad |= NES_PAD_RIGHT;
		if (f >= 900 && f < 906) pad |= NES_PAD_UP;
		if ((f >= 1000 && f < 1006) || (f >= 1060 && f < 1066)) pad |= NES_PAD_A;
		if (f >= 1300) {
			pad |= NES_PAD_RIGHT | NES_PAD_B;
			if ((f % 50) < 20) pad |= NES_PAD_A;
		}
	} else if (script_on) {
		if (f >= 150 && f < 1000 && (f % 90) < 6) pad |= NES_PAD_START;
		if (f >= 1000) {
			pad |= NES_PAD_RIGHT;
			if ((f % 60) < 15) pad |= NES_PAD_A;
		}
	}
	nes_set_input(pad);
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

static uint64_t run_hashed(int from, int to, int16_t *audio, unsigned spf)
{
	uint64_t h = 1469598103934665603ull;
	for (int f = from; f < to; f++) {
		script_input(f);
		nes_run_frame(true);
		nes_audio_frame(audio);
		h = fnv(fb, sizeof(fb), h);
		h = fnv(audio, spf * 4, h);
	}
	return h;
}

static void put32(FILE *f, uint32_t v) { fputc(v, f); fputc(v >> 8, f); fputc(v >> 16, f); fputc(v >> 24, f); }
static void put16(FILE *f, uint16_t v) { fputc(v, f); fputc(v >> 8, f); }

/* ---- Test gate ---------------------------------------------------------- */
static uint8_t cpu_peek(uint16_t a) { return nes_read(a); }

/* blargg's $6000 protocol. */
static int run_blargg(int max_frames, const char *shot)
{
	int16_t audio[NES_MAX_AUDIO_SAMPLES * 2];
	int reset_at = -1;
	bool seen = false, after_reset = false;
	nes_set_input(0);
	for (int f = 0; f < max_frames; f++) {
		nes_run_frame(true);
		nes_audio_frame(audio);
		const bool sig = cpu_peek(0x6001) == 0xDE && cpu_peek(0x6002) == 0xB0 && cpu_peek(0x6003) == 0x61;
		if (!sig) continue;
		seen = true;
		const uint8_t st = cpu_peek(0x6000);
		if (st == 0x81) {   /* wants the reset button: press it ~100 ms later */
			if (after_reset) continue;   /* still the old request: the test has not run yet */
			if (reset_at < 0) reset_at = f + 6;
			if (f >= reset_at) { nes_soft_reset(); reset_at = -1; after_reset = true; }
			continue;
		}
		after_reset = false;
		if (st == 0x80) continue;
		char msg[2048];
		int n = 0;
		for (uint16_t a = 0x6004; a < 0x7000 && n < (int)sizeof(msg) - 1; a++) {
			const char c = (char)cpu_peek(a);
			if (!c) break;
			msg[n++] = (c == '\n') ? '|' : c;
		}
		msg[n] = 0;
		if (st == 0) printf("PASS  %s\n", msg);
		else printf("FAIL %d  %s\n", st, msg);
		return st == 0 ? 0 : 2;
	}
	if (shot) write_ppm_buf(shot, &fb[0][0], NES_SCREEN_W, NES_SCREEN_H);
	printf(seen ? "TIMEOUT\n" : "NOPROTO\n");
	return 3;
}

/* nestest automation mode against Nintendulator's log. */
static int run_nestest(const char *log_path)
{
	FILE *lf = fopen(log_path, "r");
	if (!lf) { perror(log_path); return 1; }
	nes.pc = 0xC000;
	const int32_t c0 = nes.cyc3;
	char line[256];
	int n = 0;
	while (fgets(line, sizeof line, lf)) {
		unsigned pc, a, x, y, p, sp;
		long cyc;
		const char *r = strstr(line, "A:");
		const char *c = strstr(line, "CYC:");
		if (sscanf(line, "%4x", &pc) != 1 || !r || !c ||
		    sscanf(r, "A:%2x X:%2x Y:%2x P:%2x SP:%2x", &a, &x, &y, &p, &sp) != 5 ||
		    sscanf(c, "CYC:%ld", &cyc) != 1) continue;
		const uint8_t mp = (uint8_t)((nes.nv & 0x80) | (nes.fv << 6) | 0x20 | (nes.fd << 3) |
		                             (nes.fi << 2) | (nes.zv == 0 ? 2 : 0) | nes.fc);
		const long mc = 7 + (nes.cyc3 - c0) / 3;
		if (pc != nes.pc || a != nes.a || x != nes.x || y != nes.y || p != mp || sp != nes.sp || cyc != mc) {
			printf("MISMATCH at log line %d:\n  log: %s  us : %04X A:%02X X:%02X Y:%02X P:%02X SP:%02X CYC:%ld\n",
			       n + 1, line, nes.pc, nes.a, nes.x, nes.y, mp, nes.sp, mc);
			fclose(lf);
			return 2;
		}
		n++;
		nes_cpu_run(nes.cyc3 + 1);   /* exactly one instruction */
	}
	fclose(lf);
	printf("nestest: %d instructions match; result bytes $02=%02X $03=%02X -> %s\n",
	       n, nes.ram[2], nes.ram[3], (nes.ram[2] | nes.ram[3]) ? "FAIL" : "PASS");
	return (nes.ram[2] | nes.ram[3]) ? 2 : 0;
}

/* Hang check over the button script. */
static int run_sweep(int frames)
{
	int16_t audio[NES_MAX_AUDIO_SAMPLES * 2];
	uint64_t last = 0;
	int same = 0, worst = 0;
	uint16_t lo = 0xFFFF, hi = 0;
	for (int f = 0; f < frames; f++) {
		script_input(f);
		nes_run_frame(true);
		nes_audio_frame(audio);
		const uint64_t h = fnv(fb, sizeof(fb), 1469598103934665603ull);
		same = (h == last) ? same + 1 : 0;
		if (same > worst) worst = same;
		last = h;
		if (f == frames - 300) { lo = 0xFFFF; hi = 0; }
		if (f >= frames - 300) { if (nes.pc < lo) lo = nes.pc; if (nes.pc > hi) hi = nes.pc; }
	}
	const bool stuck = same >= 300 && hi - lo <= 8;
	printf("badops=%u longest_static=%d end_static=%d%s\n", (unsigned)nes_debug_bad_ops(),
	       worst, same, stuck ? " STUCK" : "");
	return stuck || nes_debug_bad_ops() ? 2 : 0;
}

typedef struct { int f1, f2; uint8_t pad; } hold_t;
typedef struct { int f; uint16_t a; uint8_t v; } poke_t;

static int run_script(const char *path, const char *out)
{
	static hold_t holds[4096];
	static poke_t pokes[512];
	static int shots[4096];
	int nh = 0, np = 0, ns = 0, end = 1000;
	FILE *sf = fopen(path, "r");
	if (!sf) { perror(path); return 1; }
	char line[256];
	while (fgets(line, sizeof line, sf)) {
		int a, b;
		unsigned ad, v;
		char s[64];
		if (sscanf(line, "poke %d %x %x", &a, &ad, &v) == 3) { if (np < 512) pokes[np++] = (poke_t){ a, (uint16_t)ad, (uint8_t)v }; continue; }
		if (sscanf(line, "shot %d", &a) == 1) { if (ns < 4096) shots[ns++] = a; continue; }
		if (sscanf(line, "end %d", &a) == 1) { end = a; continue; }
		if (sscanf(line, "%d %d %63s", &a, &b, s) == 3 && nh < 4096) {
			uint8_t p = 0;
			for (const char *c = s; *c; c++) switch (*c) {
			case 'A': p |= NES_PAD_A; break;      case 'B': p |= NES_PAD_B; break;
			case 's': p |= NES_PAD_SELECT; break; case 'S': p |= NES_PAD_START; break;
			case 'U': p |= NES_PAD_UP; break;     case 'D': p |= NES_PAD_DOWN; break;
			case 'L': p |= NES_PAD_LEFT; break;   case 'R': p |= NES_PAD_RIGHT; break;
			default: break;
			}
			holds[nh++] = (hold_t){ a, b, p };
		}
	}
	fclose(sf);
	int16_t audio[NES_MAX_AUDIO_SAMPLES * 2];
	char p[1024];
	for (int f = 0; f < end; f++) {
		uint8_t pad = 0;
		for (int i = 0; i < nh; i++) if (f >= holds[i].f1 && f < holds[i].f2) pad |= holds[i].pad;
		for (int i = 0; i < np; i++) if (pokes[i].f == f) nes.ram[pokes[i].a & 0x7FF] = pokes[i].v;
		nes_set_input(pad);
		nes_run_frame(true);
		nes_audio_frame(audio);
		for (int i = 0; i < ns; i++) if (shots[i] == f) {
			snprintf(p, sizeof p, "%s/f%05d.ppm", out, f);
			write_ppm_buf(p, &fb[0][0], NES_SCREEN_W, NES_SCREEN_H);
			printf("f%05d pc=%04X sp=%02X ctrl=%02X mask=%02X\n", f, nes.pc, nes.sp, nes.ctrl, nes.mask);
		}
	}
	printf("bad ops %u\n", (unsigned)nes_debug_bad_ops());
	return 0;
}

int main(int argc, char **argv)
{
	if (argc < 3) {
		fprintf(stderr, "usage: %s rom.nes frames|--state-test|--turbo-test|--test|--nestest|--sweep|--script ...\n", argv[0]);
		return 1;
	}
	if (getenv("NES_HOST_SCRIPT")) script_on = atoi(getenv("NES_HOST_SCRIPT"));
	FILE *rf = fopen(argv[1], "rb");
	if (!rf) { perror(argv[1]); return 1; }
	fseek(rf, 0, SEEK_END);
	const long size = ftell(rf);
	fseek(rf, 0, SEEK_SET);
	uint8_t *rom = malloc((size_t)size);
	if (!rom || fread(rom, 1, (size_t)size, rf) != (size_t)size) { fprintf(stderr, "read failed\n"); return 1; }
	fclose(rf);

	const unsigned spf = 738;
	if (!nes_load(rom, (size_t)size, spf)) { printf("LOADFAIL %s\n", nes_load_error()); return 4; }
	int16_t *audio = malloc(spf * 4);
	char path[1024];
	const char *mode = argv[2];

	if (strcmp(mode, "--test") == 0)
		return run_blargg(argc > 3 ? atoi(argv[3]) : 3600, argc > 4 ? argv[4] : NULL);
	if (strcmp(mode, "--nestest") == 0)
		return run_nestest(argv[3]);
	if (strcmp(mode, "--sweep") == 0)
		return run_sweep(argc > 3 ? atoi(argv[3]) : 4000);
	if (strcmp(mode, "--script") == 0 && argc > 4)
		return run_script(argv[3], argv[4]);
	if (argc < 4) { fprintf(stderr, "out_dir missing\n"); return 1; }
	const char *out = argv[3];

	if (strcmp(mode, "--state-test") == 0) {
		run_hashed(0, 1500, audio, spf);
		membuf_t m = { malloc(nes_state_size()), 0, nes_state_size() };
		if (!nes_state_save(mem_write, &m) || m.len != nes_state_size()) { printf("state save FAILED\n"); return 1; }
		const uint64_t a = run_hashed(1500, 1800, audio, spf);
		if (!nes_state_load(m.buf, m.len)) { printf("state load FAILED\n"); return 1; }
		const uint64_t b = run_hashed(1500, 1800, audio, spf);
		printf("state %u bytes; 300 frames after save: %016llx, after load: %016llx -> %s\n",
		       (unsigned)m.len, (unsigned long long)a, (unsigned long long)b, a == b ? "IDENTICAL" : "DIFFERENT");
		return a == b ? 0 : 2;
	}
	if (strcmp(mode, "--turbo-test") == 0) {
		run_hashed(0, 1000, audio, spf);
		nes_set_audio_turbo(true);
		snprintf(path, sizeof(path), "%s/turbo.raw", out);
		FILE *w = fopen(path, "wb");
		for (int f = 1000; f < 3000; f++) {
			script_input(f);
			nes_run_frame((f & 1) != 0);
			if (f & 1) { nes_audio_frame(audio); fwrite(audio, 4, spf, w); }
		}
		fclose(w);
		printf("turbo audio written: %s\n", path);
		return 0;
	}

	const int frames = atoi(mode);
	snprintf(path, sizeof(path), "%s/audio.wav", out);
	FILE *wav = fopen(path, "wb");
	const uint32_t data_bytes = (uint32_t)frames * spf * 4;
	fputs("RIFF", wav); put32(wav, 36 + data_bytes); fputs("WAVEfmt ", wav);
	put32(wav, 16); put16(wav, 1); put16(wav, 2); put32(wav, 44100); put32(wav, 44100 * 4);
	put16(wav, 4); put16(wav, 16); fputs("data", wav); put32(wav, data_bytes);
	double total_s = 0;
	for (int f = 0; f < frames; f++) {
		script_input(f);
		const clock_t c0 = clock();
		nes_run_frame(true);
		total_s += (double)(clock() - c0) / CLOCKS_PER_SEC;
		nes_audio_frame(audio);
		fwrite(audio, 4, spf, wav);
		for (int a = 4; a < argc; a++)
			if (atoi(argv[a]) == f) {
				snprintf(path, sizeof(path), "%s/frame%05d.ppm", out, f);
				write_ppm_buf(path, &fb[0][0], NES_SCREEN_W, NES_SCREEN_H);
				snprintf(path, sizeof(path), "%s/panel%05d.ppm", out, f);
				write_panel_ppm(path);
			}
	}
	fclose(wav);
	printf("%d frames, host avg %.1f us/frame, unsupported opcodes %u\n",
	       frames, total_s * 1e6 / frames, (unsigned)nes_debug_bad_ops());
	nes_unload();
	return 0;
}

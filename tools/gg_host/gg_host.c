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
 * Button script: START tapped for 6 frames every 60 frames from frame 150 to
 * 1000 (gets through logos, title and menus before the attract demo starts);
 * from frame 1000 RIGHT is held and button 2 (jump) tapped every 90 frames --
 * enough to get Sonic moving through a zone.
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

static void script_input(int f)
{
	uint8_t pad = 0;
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
		h = fnv(sfb, sizeof(sfb), h);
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

static void put32(FILE *f, uint32_t v) { fputc(v, f); fputc(v >> 8, f); fputc(v >> 16, f); fputc(v >> 24, f); }
static void put16(FILE *f, uint16_t v) { fputc(v, f); fputc(v >> 8, f); }

int main(int argc, char **argv)
{
	if (argc < 4) {
		fprintf(stderr, "usage: %s rom.gg frames out_dir [shot_frame ...]\n", argv[0]);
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
	if (strcmp(argv[2], "--state-test") == 0) return state_test(out);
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

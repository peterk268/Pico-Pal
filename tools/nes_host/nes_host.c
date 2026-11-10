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

int main(int argc, char **argv)
{
	if (argc < 4) {
		fprintf(stderr, "usage: %s rom.nes frames|--state-test|--turbo-test out_dir [shot ...]\n", argv[0]);
		return 1;
	}
	const char *out = argv[3];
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
	if (!nes_load(rom, (size_t)size, spf)) { fprintf(stderr, "nes_load: %s\n", nes_load_error()); return 1; }
	int16_t *audio = malloc(spf * 4);
	char path[1024];

	if (strcmp(argv[2], "--state-test") == 0) {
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
	if (strcmp(argv[2], "--turbo-test") == 0) {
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

	const int frames = atoi(argv[2]);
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

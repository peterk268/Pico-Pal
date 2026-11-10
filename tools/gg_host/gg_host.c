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
 *   gg_host <rom.gg> <frames> <out_dir> [shot_frame ...]
 *
 * Button script: START tapped for 6 frames every 60 frames from frame 150 to
 * 1000 (gets through logos, title and menus before the attract demo starts);
 * from frame 1000 RIGHT is held and button 2 (jump) tapped every 90 frames --
 * enough to get Sonic moving through a zone.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "../../cores/gg/gg_api.h"

static uint16_t fb[GG_SCREEN_H][GG_SCREEN_W];

void gg_line_out(unsigned line, const uint8_t *idx)
{
	const uint16_t *pal = gg_palette();
	for (unsigned x = 0; x < GG_SCREEN_W; x++)
		fb[line][x] = idx ? pal[idx[x] & 0x1F] : 0;
}

static void write_ppm(const char *path)
{
	FILE *f = fopen(path, "wb");
	if (!f) return;
	fprintf(f, "P6\n%d %d\n255\n", GG_SCREEN_W, GG_SCREEN_H);
	for (int y = 0; y < GG_SCREEN_H; y++)
		for (int x = 0; x < GG_SCREEN_W; x++) {
			const uint16_t p = fb[y][x];
			unsigned char rgb[3] = {
				(unsigned char)(((p >> 11) & 0x1F) * 255 / 31),
				(unsigned char)(((p >> 5) & 0x3F) * 255 / 63),
				(unsigned char)((p & 0x1F) * 255 / 31) };
			fwrite(rgb, 1, 3, f);
		}
	fclose(f);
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
	if (!gg_load(rom, (size_t)size, true, spf)) { fprintf(stderr, "gg_load failed\n"); return 1; }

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
		uint8_t pad = 0;
		bool start = false;
		if (f >= 150 && f < 1000 && (f % 60) < 6)
			start = true;
		if (f >= 1000) {
			pad |= GG_PAD_RIGHT;
			if ((f % 90) < 12) pad |= GG_PAD_2;
		}
		gg_set_input(pad, start, false);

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
			}
	}
	fclose(wav);
	fclose(pcs);
	printf("%d frames, host avg %.1f us/frame\n", frames, total_s * 1e6 / frames);
	gg_unload();
	return 0;
}

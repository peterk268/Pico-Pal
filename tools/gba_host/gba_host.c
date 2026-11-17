/* tools/gba_host: run the Emerald GBA runtime (cores/gba) natively, headless.
 *
 * usage: gba_host ROM SCRIPT [--sav FILE] [--log-pc N]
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

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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

static void run(uint16_t keys, long n) {
	g->keys = keys;
	for (long i = 0; i < n; ++i) {
		uint64_t before = g->instructions;
		gba_run_frame(g);
		++frames;
		if (g->instructions - before > max_frame_instr) {
			max_frame_instr = g->instructions - before;
			max_frame_at = frames;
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
		uint16_t c = g->frame_buf[i];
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
	const char *sav = NULL;
	for (int i = 3; i < argc; ++i) {
		if (!strcmp(argv[i], "--sav") && i + 1 < argc) sav = argv[++i];
		else if (!strcmp(argv[i], "--log-pc") && i + 1 < argc) log_pc_every = atoi(argv[++i]);
	}
	uint32_t rom_size;
	uint8_t *rom = read_file(argv[1], &rom_size);
	if (!rom) {
		fprintf(stderr, "cannot read %s\n", argv[1]);
		return 1;
	}
	g = calloc(1, sizeof(*g));
	gba_reset(g, rom, rom_size);
	/* WaitForVBlank's poll loop head (ldrh r1, [r2, #0x1c]) in US Emerald.
	 * Moves into the recipe (IDLE) with E3. GBA_HOST_NO_IDLE=1 disables it. */
	if (!getenv("GBA_HOST_NO_IDLE")) {
		g->idle_pc = 0x080008C6;
	}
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
	printf("ran %lu frames  pc %08x  unknown_op %u  guest instructions/frame %.0f  idle skips %llu\n",
	       frames, g->cpu.next_pc, g->unknown_op, frames ? (double) g->instructions / (double) frames : 0.0,
	       (unsigned long long) g->idle_skips);
	printf("busiest frame: %llu guest instructions (frame %lu)\n", (unsigned long long) max_frame_instr, max_frame_at);
	printf("SWIs:");
	for (int i = 0; i < 64; ++i) {
		if (g->swi_count[i]) printf(" %02x:%u", i, g->swi_count[i]);
	}
	printf("\n");
	return 0;
}

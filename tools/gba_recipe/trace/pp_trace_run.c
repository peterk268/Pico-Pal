/* Headless scripted runner for the Emerald recipe coverage gate.
 *
 * Runs a GBA ROM in the PP_TRACE-patched libmgba (see build_tracer.sh) with
 * input from a script, so coverage traces can be collected without a person at
 * the keyboard. Tracing itself is switched on by PP_TRACE_OUT=<dir>.
 *
 * usage: pp_trace_run ROM SCRIPT [SAVE]
 *   SAVE: optional battery save (.sav) to start from; it is read but never
 *         written back. Without one the game starts fresh.
 *
 * Script, one command per line ('#' starts a comment):
 *   hold KEYS FRAMES          hold KEYS (e.g. A, A+B, UP, - for none) for FRAMES
 *   tap KEYS COUNT [GAP]      press KEYS 3 frames then release GAP frames
 *                             (default 20), COUNT times
 *   state FILE                load an mGBA savestate (.ss0-.ss9)
 *   shot FILE                 write the current frame as a binary PPM
 */
#include <mgba/core/blip_buf.h>
#include <mgba/core/core.h>
#include <mgba/core/log.h>
#include <mgba/core/serialize.h>
#include <mgba/internal/gba/input.h>
#include <mgba-util/vfs.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* mGBA logs every DMA and BIOS call. Keep only copies out of the ROM's code area
 * (.text + lib_text end at 0x082E9530 in US Emerald) into RAM, once each: that
 * is how code-to-RAM copies the recipe's COPY table missed get found. Copies
 * made by plain CPU loops don't show here; the trace gate catches those. */
#define CODE_END 0x082E9530u
static void quiet_log(struct mLogger* logger, int category, enum mLogLevel level, const char* format, va_list args) {
	(void) logger;
	(void) category;
	(void) level;
	static char seen[64][96];
	static int nseen;
	char msg[256];
	vsnprintf(msg, sizeof(msg), format, args);
	unsigned src = 0, dst = 0;
	const char* p;
	if ((p = strstr(msg, "DMA ")) && sscanf(p, "DMA %*d 0x%x -> 0x%x", &src, &dst) == 2) {
	} else if ((p = strstr(msg, "SWI: 0")) && (p[6] == 'B' || p[6] == 'C') && sscanf(p, "SWI: %*x r0: %x r1: %x", &src, &dst) == 2) {
	} else {
		return;
	}
	if (src < 0x08000000 || src >= CODE_END || (dst >> 24) < 2 || (dst >> 24) > 3) {
		return;
	}
	for (int i = 0; i < nseen; ++i) {
		if (!strcmp(seen[i], msg)) {
			return;
		}
	}
	if (nseen < 64) {
		snprintf(seen[nseen++], sizeof(seen[0]), "%s", msg);
	}
	fprintf(stderr, "code copy? %s\n", msg);
}

static struct mLogger quiet_logger = { .log = quiet_log };

static struct mCore* core;
static color_t* video;
static unsigned width, height;
static unsigned long frames;

static uint32_t parse_keys(const char* s) {
	static const struct {
		const char* name;
		int bit;
	} names[] = {
		{ "A", GBA_KEY_A }, { "B", GBA_KEY_B }, { "SELECT", GBA_KEY_SELECT }, { "START", GBA_KEY_START },
		{ "RIGHT", GBA_KEY_RIGHT }, { "LEFT", GBA_KEY_LEFT }, { "UP", GBA_KEY_UP }, { "DOWN", GBA_KEY_DOWN },
		{ "R", GBA_KEY_R }, { "L", GBA_KEY_L },
	};
	uint32_t keys = 0;
	char buf[128];
	snprintf(buf, sizeof(buf), "%s", s);
	for (char* tok = strtok(buf, "+"); tok; tok = strtok(NULL, "+")) {
		if (!strcmp(tok, "-")) {
			continue;
		}
		size_t i;
		for (i = 0; i < sizeof(names) / sizeof(names[0]); ++i) {
			if (!strcmp(tok, names[i].name)) {
				keys |= 1u << names[i].bit;
				break;
			}
		}
		if (i == sizeof(names) / sizeof(names[0])) {
			fprintf(stderr, "unknown key '%s'\n", tok);
			exit(2);
		}
	}
	return keys;
}

/* PP_WAV=FILE: mGBA's audio at the gba_host rate, to compare against ours */
#define WAV_RATE 44079
static FILE *wav;
static uint32_t wav_frames_n;

static void wav_header(uint32_t n) {
	uint32_t data = n * 4, riff = 36 + data, sixteen = 16, rate = WAV_RATE, br = WAV_RATE * 4;
	uint16_t pcm = 1, ch = 2, align = 4, bits = 16;
	fseek(wav, 0, SEEK_SET);
	fwrite("RIFF", 1, 4, wav); fwrite(&riff, 4, 1, wav); fwrite("WAVEfmt ", 1, 8, wav);
	fwrite(&sixteen, 4, 1, wav); fwrite(&pcm, 2, 1, wav); fwrite(&ch, 2, 1, wav); fwrite(&rate, 4, 1, wav);
	fwrite(&br, 4, 1, wav); fwrite(&align, 2, 1, wav); fwrite(&bits, 2, 1, wav); fwrite("data", 1, 4, wav);
	fwrite(&data, 4, 1, wav);
	fseek(wav, 0, SEEK_END);
}

static void wav_drain(void) {
	struct blip_t *l = core->getAudioChannel(core, 0), *r = core->getAudioChannel(core, 1);
	short buf[2 * 4096];
	int n;
	while ((n = blip_samples_avail(l)) > 0) {
		if (n > 4096) n = 4096;
		blip_read_samples(l, buf, n, 1);
		blip_read_samples(r, buf + 1, n, 1);
		fwrite(buf, 4, (size_t) n, wav);
		wav_frames_n += (uint32_t) n;
	}
}

static void run(uint32_t keys, long n) {
	core->setKeys(core, keys);
	for (long i = 0; i < n; ++i) {
		core->runFrame(core);
		++frames;
		if (wav) wav_drain();
	}
}

static void shot(const char* path) {
	FILE* f = fopen(path, "wb");
	if (!f) {
		fprintf(stderr, "cannot write %s\n", path);
		return;
	}
	fprintf(f, "P6\n%u %u\n255\n", width, height);
	for (unsigned i = 0; i < width * height; ++i) {
		uint32_t p = video[i];
		uint8_t rgb[3] = { (uint8_t) p, (uint8_t) (p >> 8), (uint8_t) (p >> 16) };
		fwrite(rgb, 1, 3, f);
	}
	fclose(f);
	printf("frame %lu: wrote %s\n", frames, path);
}

int main(int argc, char** argv) {
	if (argc < 3) {
		fprintf(stderr, "usage: %s ROM SCRIPT [SAVE]\n", argv[0]);
		return 2;
	}
	mLogSetDefaultLogger(&quiet_logger);
	core = mCoreFind(argv[1]);
	if (!core || !core->init(core)) {
		fprintf(stderr, "no core for %s\n", argv[1]);
		return 1;
	}
	mCoreInitConfig(core, NULL);
	core->desiredVideoDimensions(core, &width, &height);
	video = calloc(width * height, sizeof(color_t));
	core->setVideoBuffer(core, video, width);
	if (!mCoreLoadFile(core, argv[1])) {
		fprintf(stderr, "cannot load %s\n", argv[1]);
		return 1;
	}
	if (argc > 3) {
		/* temporary: read the save but never write it back */
		if (!mCoreLoadSaveFile(core, argv[3], true)) {
			fprintf(stderr, "cannot load save %s\n", argv[3]);
			return 1;
		}
	} else {
		/* a fresh, in-memory save so nothing is written next to the ROM */
		struct VFile* vf = VFileMemChunk(NULL, 0);
		core->loadSave(core, vf);
	}
	core->reset(core);
	if (getenv("PP_WAV")) {
		wav = fopen(getenv("PP_WAV"), "wb");
		if (wav) {
			wav_header(0);
			blip_set_rates(core->getAudioChannel(core, 0), core->frequency(core), WAV_RATE);
			blip_set_rates(core->getAudioChannel(core, 1), core->frequency(core), WAV_RATE);
		}
	}

	FILE* script = fopen(argv[2], "r");
	if (!script) {
		fprintf(stderr, "cannot open %s\n", argv[2]);
		return 1;
	}
	char line[512];
	int lineno = 0;
	while (fgets(line, sizeof(line), script)) {
		++lineno;
		char* hash = strchr(line, '#');
		if (hash) {
			*hash = 0;
		}
		char cmd[32], a1[256] = "", a2[64] = "", a3[64] = "";
		int n = sscanf(line, "%31s %255s %63s %63s", cmd, a1, a2, a3);
		if (n <= 0) {
			continue;
		}
		if (!strcmp(cmd, "hold") && n >= 3) {
			run(parse_keys(a1), atol(a2));
		} else if (!strcmp(cmd, "tap") && n >= 3) {
			uint32_t keys = parse_keys(a1);
			long count = atol(a2), gap = n >= 4 ? atol(a3) : 20;
			for (long i = 0; i < count; ++i) {
				run(keys, 3);
				run(0, gap);
			}
		} else if (!strcmp(cmd, "state") && n >= 2) {
			struct VFile* vf = VFileOpen(a1, O_RDONLY);
			if (!vf || !mCoreLoadStateNamed(core, vf, SAVESTATE_SAVEDATA | SAVESTATE_RTC)) {
				fprintf(stderr, "line %d: cannot load state %s\n", lineno, a1);
				return 1;
			}
			vf->close(vf);
		} else if (!strcmp(cmd, "shot") && n >= 2) {
			shot(a1);
		} else if (!strcmp(cmd, "peek") && n >= 2) {
			/* same as tools/gba_host: hex dump of guest memory, for diffing the two */
			uint32_t a = (uint32_t) strtoul(a1, NULL, 16);
			int len = n >= 3 ? atoi(a2) : 16;
			printf("frame %lu peek %08x:", frames, a);
			for (int i = 0; i < len; ++i) {
				printf(" %02x", core->busRead8(core, a + (uint32_t) i));
			}
			printf("\n");
		} else {
			fprintf(stderr, "line %d: bad command\n", lineno);
			return 2;
		}
	}
	fclose(script);
	printf("ran %lu frames\n", frames);
	if (wav) {
		wav_header(wav_frames_n);
		fclose(wav);
		printf("wav: %u samples at %d Hz\n", wav_frames_n, WAV_RATE);
	}
	core->deinit(core);
	return 0;
}

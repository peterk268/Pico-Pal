/* Pico Pal Emerald recipe coverage tracer (tools/gba_recipe, docs/gba-emerald.md E1).
 *
 * Enabled only when the PP_TRACE_OUT environment variable names a directory.
 * Records:
 *   - one bit per executed instruction address, split by mode (ARM / Thumb),
 *     for address regions 0x0-0xF (1 MB bitmap per region+mode, lazily);
 *   - every non-sequential control transfer as a (src, dst) edge, with bit 0 of
 *     each address = Thumb. Interrupt entries/returns show up as edges too; the
 *     checker classifies them.
 * Dumped at process exit to $PP_TRACE_OUT/trace-<pid>-<time>.bin. Each run is a
 * separate file; tools/gba_recipe/check_trace.py merges them.
 *
 *   - for every distinct edge INTO RAM (0x02/0x03), the 16 bytes at the target:
 *     code the game copied to RAM at runtime (stack buffers etc.) is matched by
 *     content against the recipe's PIC list, as the device runtime will do.
 *
 * File format (little-endian):
 *   "PPTR" u32 version(2)
 *   repeated { u8 region, u8 thumb, u16 pad, 1 MB bitmap }   terminated by region 0xFF
 *   u32 edge_count, then edge_count x { u32 src, u32 dst }
 *   u32 ram_edge_count, then ram_edge_count x { u32 src, u32 dst, u8 bytes[16] }
 */
#ifndef PP_TRACE_H
#define PP_TRACE_H

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define PPT_REGIONS 16
#define PPT_MAP_BYTES (1u << 20)      /* 16 MB / 2 B per halfword / 8 bits */
#define PPT_EDGE_BITS 22              /* 4M-slot open-addressing set */

static uint8_t* ppt_map[PPT_REGIONS][2];
static uint64_t* ppt_edges;
static uint32_t ppt_edge_count;
#define PPT_RAM_EDGES 8192
static struct {
	uint32_t src, dst;
	uint8_t bytes[16];
} ppt_ram_edges[PPT_RAM_EDGES];
static uint32_t ppt_ram_edge_count;
static uint32_t ppt_last_pc = 0xFFFFFFF0u;
static int ppt_last_thumb;
static int ppt_state; /* 0 = unchecked, 1 = disabled, 2 = enabled */

static void ppt_dump(void) {
	const char* dir = getenv("PP_TRACE_OUT");
	char path[1024];
	snprintf(path, sizeof(path), "%s/trace-%d-%ld.bin", dir, (int) getpid(), (long) time(NULL));
	FILE* f = fopen(path, "wb");
	if (!f) {
		fprintf(stderr, "pp_trace: cannot write %s\n", path);
		return;
	}
	uint32_t version = 2;
	fwrite("PPTR", 1, 4, f);
	fwrite(&version, 4, 1, f);
	for (int r = 0; r < PPT_REGIONS; ++r) {
		for (int t = 0; t < 2; ++t) {
			if (!ppt_map[r][t]) {
				continue;
			}
			uint8_t hdr[4] = { (uint8_t) r, (uint8_t) t, 0, 0 };
			fwrite(hdr, 1, 4, f);
			fwrite(ppt_map[r][t], 1, PPT_MAP_BYTES, f);
		}
	}
	uint8_t end[4] = { 0xFF, 0, 0, 0 };
	fwrite(end, 1, 4, f);
	fwrite(&ppt_edge_count, 4, 1, f);
	for (uint32_t i = 0; i < (1u << PPT_EDGE_BITS); ++i) {
		uint64_t k = ppt_edges[i];
		if (k) {
			uint32_t pair[2] = { (uint32_t) (k >> 32), (uint32_t) k };
			fwrite(pair, 4, 2, f);
		}
	}
	fwrite(&ppt_ram_edge_count, 4, 1, f);
	fwrite(ppt_ram_edges, sizeof(ppt_ram_edges[0]), ppt_ram_edge_count, f);
	fclose(f);
	fprintf(stderr, "pp_trace: wrote %s (%u edges)\n", path, ppt_edge_count);
}

static void ppt_init(void) {
	const char* dir = getenv("PP_TRACE_OUT");
	if (!dir || !*dir) {
		ppt_state = 1;
		return;
	}
	ppt_edges = calloc(1u << PPT_EDGE_BITS, sizeof(uint64_t));
	ppt_state = ppt_edges ? 2 : 1;
	if (ppt_state == 2) {
		atexit(ppt_dump);
		fprintf(stderr, "pp_trace: tracing to %s\n", dir);
	}
}

/* Returns 1 if the edge is new. */
static int ppt_add_edge(uint32_t src, uint32_t dst) {
	uint64_t key = ((uint64_t) src << 32) | dst;
	uint32_t h = (uint32_t) ((key * 0x9E3779B97F4A7C15ull) >> (64 - PPT_EDGE_BITS));
	uint32_t mask = (1u << PPT_EDGE_BITS) - 1;
	while (ppt_edges[h]) {
		if (ppt_edges[h] == key) {
			return 0;
		}
		h = (h + 1) & mask;
	}
	if (ppt_edge_count < mask - (mask >> 3)) { /* keep the table under ~87% full */
		ppt_edges[h] = key;
		++ppt_edge_count;
	}
	return 1;
}

/* cpu->memory.activeRegion/activeMask describe the region the PC is in now. */
static void ppt_ram_edge(struct ARMCore* cpu, uint32_t src, uint32_t dst, uint32_t pc) {
	if (ppt_ram_edge_count >= PPT_RAM_EDGES || !cpu->memory.activeRegion) {
		return;
	}
	const uint8_t* base = (const uint8_t*) cpu->memory.activeRegion;
	/* activeMask is aligned to the instruction size (size-1 & ~1 or ~3): mask the
	 * PC first, then step through bytes within the region (mask | 3 = size - 1). */
	uint32_t mask = cpu->memory.activeMask;
	uint32_t off = pc & mask;
	ppt_ram_edges[ppt_ram_edge_count].src = src;
	ppt_ram_edges[ppt_ram_edge_count].dst = dst;
	for (int i = 0; i < 16; ++i) {
		ppt_ram_edges[ppt_ram_edge_count].bytes[i] = base[(off + i) & (mask | 3)];
	}
	++ppt_ram_edge_count;
}

static inline void ppt_mark(struct ARMCore* cpu, uint32_t pc, int thumb) {
	if (ppt_state != 2) {
		if (ppt_state) {
			return;
		}
		ppt_init();
		if (ppt_state != 2) {
			return;
		}
	}
	unsigned region = pc >> 24;
	if (region < PPT_REGIONS) {
		uint8_t* m = ppt_map[region][thumb];
		if (!m) {
			m = ppt_map[region][thumb] = calloc(PPT_MAP_BYTES, 1);
		}
		if (m) {
			uint32_t i = (pc & 0xFFFFFFu) >> 1;
			m[i >> 3] |= (uint8_t) (1u << (i & 7));
		}
	}
	if (pc != ppt_last_pc + (ppt_last_thumb ? 2u : 4u) || thumb != ppt_last_thumb) {
		uint32_t src = ppt_last_pc | (uint32_t) ppt_last_thumb, dst = pc | (uint32_t) thumb;
		if (ppt_add_edge(src, dst) && (region == 2 || region == 3)) {
			ppt_ram_edge(cpu, src, dst, pc);
		}
	}
	ppt_last_pc = pc;
	ppt_last_thumb = thumb;
}

#endif

/* tools/gba_host/state_conv: gba_t's layout, compiled for the device (ARM,
 * 32-bit pointers) and for the host (64-bit), so a device save state can be
 * loaded by gba_host. A state is the raw gba_t (gba_state.c): only top-level
 * members hold pointers, so each member is moved from its device offset to its
 * host offset; the pointer members belong to the running instance and the
 * loader keeps its own (gba_state_load_stream). The table: { offset, size,
 * is_pointer } per member, then a terminator { sizeof(gba_t), 0, 0 }.
 * Built with -I <repo root> (run.sh). */
#include "cores/gba/gba.h"
#include <stddef.h>
#include <stdint.h>

#define M(f, p) { (uint32_t) offsetof(gba_t, f), (uint32_t) sizeof(((gba_t *) 0)->f), p }
const uint32_t gba_t_layout[][3] __attribute__((used, section(LAYOUT_SECTION))) = {
	M(cpu, 0), M(iwram, 0), M(io, 0), M(pal, 0), M(oam, 0), M(rom, 1), M(rom_size, 0), M(rom_map, 1),
	M(ewram, 1), M(flash, 1), M(vram, 1), M(bios, 1), M(frame_rows, 1), M(dma, 0), M(timer, 0), M(dsound, 0),
	M(apu, 0), M(flash_ctl, 0), M(rtc, 0), M(cycles, 0), M(line_cycle, 0), M(vcount, 0), M(keys, 0), M(frame, 0),
	M(run_budget, 0), M(slice_len, 0), M(slice_synced, 0), M(dma_stall, 0), M(cycle_debt, 0), M(line_start, 0),
	M(bg_ref_x, 0), M(bg_ref_y, 0), M(swi_count, 0), M(unknown_op, 0), M(instructions, 0), M(instr_where, 0),
	M(idle_skips, 0), M(idle_pc, 0), M(idle_waited, 0), M(twait_pc, 0), M(twait_t, 0), M(twait_slice, 0),
	M(twait_v, 0), M(twait_skipped, 0), M(ckpt_seg, 1), M(n_ckpt_seg, 1), M(native_ready, 1), M(want_native, 0),
	M(native_skip_pc, 0), M(cpu_run, 1), M(insn_hook, 1), M(ppu_defer, 1),
	{ (uint32_t) sizeof(gba_t), 0, 0 },
};

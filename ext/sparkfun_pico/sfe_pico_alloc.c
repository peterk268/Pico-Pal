/**
 * @file sfe_pico_alloc.c
 *
 * @brief Implementation the pico allocator - enables an allocator to use with PSRAM
 */

/*
The MIT License (MIT)

Copyright (c) 2024 SparkFun Electronics

Permission is hereby granted, free of charge, to any person obtaining a
copy of this software and associated documentation files (the "Software"),
to deal in the Software without restriction, including without limitation
the rights to use, copy, modify, merge, publish, distribute, sublicense,
and/or sell copies of the Software, and to permit persons to whom the
Software is furnished to do so, subject to the following conditions: The
above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software. THE SOFTWARE IS PROVIDED
"AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING BUT
NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR
PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT
HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN
ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN
CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.

*/
// #include "hardware/flash.h"
#include "hardware/address_mapped.h"
#include "hardware/flash.h"
#include "hardware/gpio.h"
#include "hardware/regs/addressmap.h"
#include "hardware/spi.h"
#include "hardware/structs/qmi.h"
#include "hardware/structs/xip_ctrl.h"
#include "hardware/sync.h"
#include "pico/binary_info.h"
#include "pico/flash.h"
#include "pico/stdlib.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// the psram setup routine
#include "sfe_pico_boards.h"
#include "sfe_psram.h"

// our allocator - tlsf
#include "tlsf/tlsf.h"

#include "sfe_pico_alloc.h"

static tlsf_t _mem_heap = NULL;
static pool_t _mem_sram_pool = NULL;
static pool_t _mem_psram_pool = NULL;

// LOCAL CHANGE RP2350-GBC -- the main PSRAM pool is its own TLSF instance, NOT a
// second pool added to _mem_heap. Re-apply on any re-vendor of sparkfun_pico.
//
// Upstream did `tlsf_create_with_pool(SRAM)` + `tlsf_add_pool(PSRAM)`, i.e. one
// allocator owning both. That is NOT "SRAM first" -- TLSF is good-fit, and it is
// pool-blind. mapping_search() maps a request to a (fl, sl) size-class bucket and
// search_suitable_block() takes the FIRST non-empty bucket at or above it, so
// whichever pool happens to own a block in that bucket wins.
//
// Measured on hardware 2026-07-31, with sl_index_count_log2 = 5:
//   the launcher's malloc(46080) (the 160x144x2 homescreen image) legitimately
//   spilled to PSRAM -- only 40 KB of SRAM was free at that moment -- and was
//   then freed. It could not coalesce (the two 1 MB prefetch buffers were
//   allocated after it and pinned it against the pool start), so it sat as a
//   46080-byte free block in bucket fl=9/sl=13 for the WHOLE session. Every
//   later request landing in fl=9 at sl<=13 therefore got PSRAM while SRAM had
//   125 KB free and an 87 KB hole -- because that 87 KB hole lives in fl=10 and
//   the search never got that far:
//        malloc(32280)  s_mp3_state   -> fl=9  sl=0   -> PSRAM
//        malloc(37672)  drflac state  -> fl=9  sl=5   -> PSRAM
//        malloc(42536)  drflac state  -> fl=9  sl=10  -> PSRAM
//        calloc(16384)  ALAC x2       -> fl=8, escalates to fl=9 -> PSRAM
//        malloc(49152)  pcmA/pcmB     -> fl=9  sl=16  -> SRAM (past sl=13)
//        malloc(65536)  drmp3 pData   -> fl=10 sl=0   -> SRAM
//   i.e. one orphaned 45 KB PSRAM block silently put the working state of THREE
//   codecs into PSRAM. No amount of freeing SRAM fixes that; the bucket is the
//   bug, not the headroom.
//
// Two independent instances make "SRAM first, PSRAM only on genuine exhaustion"
// an actual guarantee: sfe_mem_malloc() asks the SRAM heap and only falls back
// once it truly returns NULL. free()/realloc() dispatch on the address.
static tlsf_t _mem_psram_heap = NULL;

// Dedicated, independent TLSF instance carved off the TOP of PSRAM, served by
// psram_malloc()/psram_free(). Lets callers force a small allocation into PSRAM
// (the main wrapped malloc serves small blocks from SRAM and only spills big
// ones to PSRAM, so it can't be used to target PSRAM for a small buffer).
static tlsf_t _psram_heap = NULL;
static pool_t _psram_explicit_pool = NULL;

static size_t _psram_size = 0;

static bool _bInitalized = false;

// LOCAL CHANGE RP2350-GBC -- extra on-chip SRAM pools added to _mem_heap at run
// time (sfe_mem_sram_add_region). Used to hand a non-game app the emulator's
// static state, which the game path keeps at its fixed address and never
// mallocs. The SRAM stats below walk these too, so [MEM] and the spill trace
// stay honest. Re-apply on any re-vendor of sparkfun_pico.
#define SFE_SRAM_EXTRA_POOLS_MAX 4
static pool_t _mem_sram_extra[SFE_SRAM_EXTRA_POOLS_MAX];
static int _mem_sram_extra_count = 0;

static void sfe_walk_sram(tlsf_walker walker, void *user)
{
    if (_mem_sram_pool)
        tlsf_walk_pool(_mem_sram_pool, walker, user);
    for (int i = 0; i < _mem_sram_extra_count; i++)
        tlsf_walk_pool(_mem_sram_extra[i], walker, user);
}

// Bytes carved off the top of PSRAM for the explicit psram_malloc() heap. The
// remainder stays in the main (auto) pool so large ROM allocations still spill
// into PSRAM. Originally 384 KB, for the 32-bit stereo PCM double-buffer
// (~96 KB) with headroom; only carved when PSRAM is at least twice this size.
//
// Carve ONLY when 32-bit audio is on — that's the sole consumer (the PSRAM-
// resident PCM buffers, see PCM_ALLOC). With 16-bit audio the PCM buffers stay
// in SRAM and psram_malloc is unused, so leave ALL of PSRAM in the main pool
// (full ROM headroom). USE_I2S_32BIT reaches this file because sfe_pico_alloc.c
// is an INTERFACE source compiled into the RP2350_GBC target (which -D's it).
//
// LOCAL CHANGE RP2350-GBC: 384 KB -> 1.75 MB for the 20000-track music cap
// (MP3_MAX_TRACKS). Worst case at the cap, all psram_malloc():
//   resident  ~790 KB  crt/mod stamps + shuffle order (3 x 80 KB), music_lib
//                      entries 160 KB, rows 80 KB, name pool 192 KB, group
//                      tables/maps/order ~114 KB, tag scratch 16 KB
//   + PCM      96 KB   only with PCM_FORCE_PSRAM=1
//   + transient 597 KB music_db.bin load: 24 B/track records + 128 KB hash map
//   = ~1.48 MB peak, ~270 KB spare. The main pool keeps ~6.25 MB: the 20k
//   playlist's 256 B rows (5 MB, trimmed to the real count after the scan), or
//   a 4 MB ROM -- the biggest GBC ROM -- with room to spare.
#ifndef SFE_PSRAM_EXPLICIT_BYTES
#  if defined(USE_I2S_32BIT) && (USE_I2S_32BIT)
#    define SFE_PSRAM_EXPLICIT_BYTES (1792u * 1024u)
#  else
#    define SFE_PSRAM_EXPLICIT_BYTES 0u
#  endif
#endif

#if defined(SFE_PICO_ALLOC_WRAP)
static bool _bUseHeapPool = true;
#else
static bool _bUseHeapPool = false;
#endif

//-------------------------------------------------------------------------------
// Allocator Routines
//-------------------------------------------------------------------------------

// Location /address where PSRAM starts on the RP2350
// TODO - is there a define in the pico sdk for this?
#define PSRAM_LOCATION _u(0x11000000)

// Internal function that init's the allocator

// TODO: Make this configurable - heap or not via a parameter. Default will have this key off the #define

bool sfe_pico_alloc_init(void)
{
    if (_bInitalized)
        return true;

    _mem_heap = NULL;
    _mem_psram_heap = NULL;
    _mem_sram_pool = NULL;
    _mem_psram_pool = NULL;

#ifndef SFE_RP2350_XIP_CSI_PIN
    printf("PSRAM CS pin not defined - check board file or specify board on build. unable to use PSRAM\n");
    _psram_size = 0;
#else
    // Setup PSRAM if we have it.
    _psram_size = sfe_setup_psram(SFE_RP2350_XIP_CSI_PIN);
#endif
    // printf("PSRAM size: %u\n", _psram_size);
    if (!_bUseHeapPool)
    {
        if (_psram_size > 0)
        {
            _mem_heap = tlsf_create_with_pool((void *)PSRAM_LOCATION, _psram_size, 64 * 1024 * 1024);
            _mem_psram_pool = tlsf_get_pool(_mem_heap);
        }
    }
    else
    {
        // First, our sram pool. External heap symbols from rpi pico-sdk
        extern uint32_t __heap_start;
        extern uint32_t __heap_end;
        // size
        size_t sram_size = (size_t)(&__heap_end - &__heap_start) * sizeof(uint32_t);
        // printf("point 2 start: %x, end %x, size %X %u\n", &__heap_start, &__heap_end, sram_size, sram_size);

        _mem_heap = tlsf_create_with_pool((void *)&__heap_start, sram_size, 64 * 1024 * 1024);
        _mem_sram_pool = tlsf_get_pool(_mem_heap);

        if (_psram_size > 0)
        {
            size_t psram_main = _psram_size;
#if SFE_PSRAM_EXPLICIT_BYTES > 0
            // Carve a dedicated slice off the TOP of PSRAM for the explicit
            // psram_malloc() heap; give the rest to the main (auto) pool so big
            // ROM allocations still spill into PSRAM as before. (32-bit audio only.)
            if (_psram_size > (size_t)SFE_PSRAM_EXPLICIT_BYTES * 2)
            {
                psram_main = _psram_size - (size_t)SFE_PSRAM_EXPLICIT_BYTES;
                _psram_heap = tlsf_create_with_pool(
                    (void *)(PSRAM_LOCATION + psram_main),
                    (size_t)SFE_PSRAM_EXPLICIT_BYTES, 64 * 1024 * 1024);
                _psram_explicit_pool = tlsf_get_pool(_psram_heap);
            }
#endif
            // LOCAL CHANGE RP2350-GBC: own TLSF instance, not tlsf_add_pool() on
            // _mem_heap -- see the _mem_psram_heap comment at the top of the file.
            _mem_psram_heap = tlsf_create_with_pool((void *)PSRAM_LOCATION, psram_main, 64 * 1024 * 1024);
            _mem_psram_pool = _mem_psram_heap ? tlsf_get_pool(_mem_psram_heap) : NULL;
        }
    }
    _bInitalized = true;
    return true;
}

// Our allocator interface -- same signature as the stdlib malloc/free/realloc/calloc

// LOCAL CHANGE RP2350-GBC: which instance owns a pointer. On-chip SRAM is
// 0x20xxxxxx; PSRAM (QMI XIP window) is 0x11xxxxxx. When _bUseHeapPool is false
// there is no SRAM pool at all -- _mem_heap IS the PSRAM heap and
// _mem_psram_heap stays NULL -- so the fallthrough is correct there too.
// Blocks from the separate explicit psram_malloc() heap are freed with
// psram_free() and never reach here, exactly as before this change.
static inline tlsf_t sfe_owning_heap(void *ptr)
{
    if (_mem_psram_heap && (((uintptr_t)ptr) & 0xFF000000u) != 0x20000000u)
        return _mem_psram_heap;
    return _mem_heap;
}

// LOCAL CHANGE RP2350-GBC: SRAM bytes in use (block sizes, what
// sfe_mem_sram_used() sums with its O(blocks) walk), kept as blocks come and
// go, and the most since sfe_mem_sram_peak_reset(): how far a session really
// dips into the SRAM it leaves free (the GBA core's GBA_SRAM_RESERVE). Only
// what goes through sfe_mem_malloc/realloc/free. Same thread rules as TLSF.
static size_t _sram_in_use, _sram_peak;
static inline bool sfe_is_sram(const void *p)
{
    return p && (((uintptr_t)p) & 0xFF000000u) == 0x20000000u;
}
static inline void sfe_sram_count_in(void *p)
{
    if (!sfe_is_sram(p))
        return;
    _sram_in_use += tlsf_block_size(p);
    if (_sram_in_use > _sram_peak)
        _sram_peak = _sram_in_use;
}
static inline void sfe_sram_count_out(void *p)
{
    if (sfe_is_sram(p))
        _sram_in_use -= tlsf_block_size(p);
}
size_t sfe_mem_sram_in_use(void) { return _sram_in_use; }
size_t sfe_mem_sram_peak(void) { return _sram_peak; }
void sfe_mem_sram_peak_reset(void) { _sram_peak = _sram_in_use; }

// SRAM first, PSRAM only once SRAM genuinely cannot satisfy the request. With
// one shared TLSF this was NOT what happened -- see the _mem_psram_heap comment.
void *sfe_mem_malloc(size_t size)
{
    if (!sfe_pico_alloc_init() || !_mem_heap)
        return NULL;
    void *ptr = tlsf_malloc(_mem_heap, size);
    if (ptr)
        sfe_sram_count_in(ptr);
    else if (_mem_psram_heap)
        ptr = tlsf_malloc(_mem_psram_heap, size);
    return ptr;
}

// LOCAL CHANGE RP2350-GBC: the main PSRAM pool only -- never SRAM, never the
// explicit psram_malloc() heap. For data touched rarely that must not take SRAM
// from hot data (the Emerald core's cold EWRAM pages, fill pages, save chip).
// NULL when there is no PSRAM pool. sfe_mem_free() frees it (sfe_owning_heap).
void *sfe_mem_psram_malloc(size_t size)
{
    if (!sfe_pico_alloc_init() || !_mem_psram_heap)
        return NULL;
    return tlsf_malloc(_mem_psram_heap, size);
}

void sfe_mem_free(void *ptr)
{
    if (!sfe_pico_alloc_init() || !_mem_heap || !ptr)
        return;
    sfe_sram_count_out(ptr);
    tlsf_free(sfe_owning_heap(ptr), ptr);
}

void *sfe_mem_realloc(void *ptr, size_t size)
{
    if (!sfe_pico_alloc_init() || !_mem_heap)
        return NULL;
    if (!ptr)
        return sfe_mem_malloc(size);
    if (size == 0)
    {
        sfe_mem_free(ptr);
        return NULL;
    }

    tlsf_t owner = sfe_owning_heap(ptr);
    const size_t was = sfe_is_sram(ptr) ? tlsf_block_size(ptr) : 0;
    void *p = tlsf_realloc(owner, ptr, size);
    if (p)
    {
        _sram_in_use -= was;   // (the block as it was, then as it is: in place or moved within SRAM)
        sfe_sram_count_in(p);
        return p;
    }

    // The owning instance can't grow it in place and has no block big enough.
    // Fall back to the OTHER instance by hand -- tlsf_realloc() cannot move a
    // block across TLSF instances. Copy the smaller of old/new size, then
    // release the original. Only on failure, so the common path stays in-place.
    size_t old_size = tlsf_block_size(ptr);
    void *fresh = sfe_mem_malloc(size);
    if (!fresh)
        return NULL; // caller keeps its original block, per realloc() contract
    memcpy(fresh, ptr, old_size < size ? old_size : size);
    sfe_mem_free(ptr);
    return fresh;
}

void *sfe_mem_calloc(size_t num, size_t size)
{
    if (!sfe_pico_alloc_init() || !_mem_heap)
        return NULL;
    void *ptr = sfe_mem_malloc(num * size);
    if (ptr)
        memset(ptr, 0, num * size);
    return ptr;
}

// LOCAL CHANGE RP2350-GBC -- give the SRAM heap an extra region (see
// _mem_sram_extra). On-chip SRAM only: free() routes 0x20xxxxxx pointers to
// _mem_heap, so a PSRAM region here would be freed into the wrong instance.
// The region is never handed back; the caller must not touch it again.
bool sfe_mem_sram_add_region(void *mem, size_t bytes)
{
    if (!sfe_pico_alloc_init() || !_mem_heap || !_mem_sram_pool || !mem)
        return false;
    if ((((uintptr_t)mem) & 0xFF000000u) != 0x20000000u)
        return false;
    if (_mem_sram_extra_count >= SFE_SRAM_EXTRA_POOLS_MAX)
        return false;
    const uintptr_t align = (uintptr_t)tlsf_align_size();
    const uintptr_t start = ((uintptr_t)mem + align - 1) & ~(align - 1);
    const uintptr_t end = (uintptr_t)mem + bytes;
    if (end <= start)
        return false;
    pool_t pool = tlsf_add_pool(_mem_heap, (void *)start, end - start);
    if (!pool)
        return false;
    _mem_sram_extra[_mem_sram_extra_count++] = pool;
    return true;
}

static bool max_free_walker(void *ptr, size_t size, int used, void *user)
{
    size_t *max_size = (size_t *)user;
    if (!used && *max_size < size)
    {
        *max_size = size;
    }
    return true;
}
size_t sfe_mem_max_free_size(void)
{
    if (!sfe_pico_alloc_init() || !_mem_heap)
        return 0;
    size_t max_free = 0;

    // walk our pools
    sfe_walk_sram(max_free_walker, &max_free);

    if (_mem_psram_pool)
        tlsf_walk_pool(_mem_psram_pool, max_free_walker, &max_free);

    return max_free;
}

// Largest contiguous FREE block in the on-chip SRAM pool only (ignores PSRAM).
// This is what decides whether an SRAM-first allocation (e.g. the MP3 decoder's
// 64 KB pData) lands in fast SRAM or spills to slow PSRAM -- SRAM free *total*
// can be ample yet fragmented into holes too small for the request.
size_t sfe_mem_sram_max_free_size(void)
{
    if (!sfe_pico_alloc_init() || !_mem_heap || !_mem_sram_pool)
        return 0;
    size_t max_free = 0;
    sfe_walk_sram(max_free_walker, &max_free);
    return max_free;
}

static bool memory_size_walker(void *ptr, size_t size, int used, void *user)
{
    *((size_t *)user) += size;
    return true;
}

size_t sfe_mem_size(void)
{
    if (!sfe_pico_alloc_init() || !_mem_heap)
        return 0;
    size_t total_size = 0;

    // walk our pools
    sfe_walk_sram(memory_size_walker, &total_size);

    if (_mem_psram_pool)
        tlsf_walk_pool(_mem_psram_pool, memory_size_walker, &total_size);

    return total_size;
}

static bool memory_used_walker(void *ptr, size_t size, int used, void *user)
{
    if (used)
        *((size_t *)user) += size;
    return true;
}

size_t sfe_mem_used(void)
{
    if (!sfe_pico_alloc_init() || !_mem_heap)
        return 0;
    size_t total_size = 0;

    // walk our pools
    sfe_walk_sram(memory_used_walker, &total_size);

    if (_mem_psram_pool)
        tlsf_walk_pool(_mem_psram_pool, memory_used_walker, &total_size);

    return total_size;
}

// Per-pool stats — same walkers as above, but each pool individually so callers
// can distinguish on-chip SRAM from external PSRAM. Return 0 if the pool is
// absent (e.g. PSRAM not detected, or SRAM pool only when wrapped).
size_t sfe_mem_sram_size(void)
{
    if (!sfe_pico_alloc_init() || !_mem_sram_pool)
        return 0;
    size_t total = 0;
    sfe_walk_sram(memory_size_walker, &total);
    return total;
}

size_t sfe_mem_sram_used(void)
{
    if (!sfe_pico_alloc_init() || !_mem_sram_pool)
        return 0;
    size_t total = 0;
    sfe_walk_sram(memory_used_walker, &total);
    return total;
}

size_t sfe_mem_psram_size(void)
{
    if (!sfe_pico_alloc_init() || !_mem_psram_pool)
        return 0;
    size_t total = 0;
    tlsf_walk_pool(_mem_psram_pool, memory_size_walker, &total);
    return total;
}

size_t sfe_mem_psram_used(void)
{
    if (!sfe_pico_alloc_init() || !_mem_psram_pool)
        return 0;
    size_t total = 0;
    tlsf_walk_pool(_mem_psram_pool, memory_used_walker, &total);
    return total;
}

//-------------------------------------------------------------------------------
// Explicit PSRAM allocator — same malloc/free signature, served from the carved
// PSRAM-only heap. Falls back to the wrapped allocator only when no dedicated
// PSRAM heap exists (PSRAM absent or too small), so callers never get NULL just
// because the device lacks PSRAM. A FULL explicit heap returns NULL (a real
// error), preserving the caller's existing out-of-memory handling.
//-------------------------------------------------------------------------------
void *psram_malloc(size_t size)
{
    if (!sfe_pico_alloc_init())
        return NULL;
    if (_psram_heap)
        return tlsf_malloc(_psram_heap, size);
    return sfe_mem_malloc(size);
}

void psram_free(void *ptr)
{
    if (!ptr)
        return;
    if (_psram_heap)
        tlsf_free(_psram_heap, ptr);
    else
        sfe_mem_free(ptr);
}

void *psram_calloc(size_t num, size_t size)
{
    void *ptr = psram_malloc(num * size);
    if (ptr)
        memset(ptr, 0, num * size);
    return ptr;
}

size_t psram_explicit_size(void)
{
    if (!sfe_pico_alloc_init() || !_psram_explicit_pool)
        return 0;
    size_t total = 0;
    tlsf_walk_pool(_psram_explicit_pool, memory_size_walker, &total);
    return total;
}

size_t psram_explicit_used(void)
{
    if (!sfe_pico_alloc_init() || !_psram_explicit_pool)
        return 0;
    size_t total = 0;
    tlsf_walk_pool(_psram_explicit_pool, memory_used_walker, &total);
    return total;
}

// LOCAL CHANGE RP2350-GBC -- allocation tracing. Re-apply on any re-vendor of
// sparkfun_pico.
//
// Every malloc/calloc/realloc in the firmware funnels through the wrappers
// below, so this is the ONE place that can see a silent degradation. Two things
// go wrong here and neither used to say anything:
//   - a buffer meant for SRAM quietly lands in PSRAM. This allocator is
//     SRAM-first and spills on its own, so the caller gets a valid pointer and
//     carries on. For the 32-bit audio path that puts the I2S DMA back on the
//     QMI bus (white scanlines) and slows every decode into that buffer.
//   - an allocation fails outright and the caller falls back to a slower path.
//     The screenshot palette (sd.h) and the PNG staging sink both do exactly
//     this, so a fragmented heap silently costs 3x file size and 10x write time.
// Enabled with -DSFE_ALLOC_TRACE=1, mirrored from CMakeLists.txt.
#ifndef SFE_ALLOC_TRACE
#define SFE_ALLOC_TRACE 0
#endif

#if SFE_ALLOC_TRACE
// Report spills only at/above this size. Sub-KB allocations landing in PSRAM
// are noise, and the ROM loader deliberately puts a whole MB there.
#ifndef SFE_ALLOC_TRACE_SPILL_MIN
#define SFE_ALLOC_TRACE_SPILL_MIN (16u * 1024u)
#endif

static void sfe_alloc_trace(const char *what, size_t size, void *p)
{
    // printf() allocates (stdio buffers), so a report must never be able to
    // re-enter the allocator's own trace. Deliberately not atomic: dropping a
    // rare line under a core1 race beats a deadlock inside malloc.
    static bool in_trace = false;
    if (in_trace)
        return;

    // RP2350 SRAM heap is 0x20xxxxxx; PSRAM (QMI XIP) is 0x11xxxxxx.
    bool failed = (p == NULL && size > 0);
    bool spilled = (p != NULL && size >= SFE_ALLOC_TRACE_SPILL_MIN &&
                    ((uintptr_t)p & 0xFF000000u) != 0x20000000u);
    if (!failed && !spilled)
        return;

    in_trace = true;
    // tlsf_walk_pool() is O(blocks), so it runs ONLY on this rare reporting
    // path -- never per allocation.
    size_t hole = sfe_mem_sram_max_free_size();
    size_t sram_free = sfe_mem_sram_size() - sfe_mem_sram_used();
    if (failed)
        printf("E [ALLOC] %s(%u) FAILED -- SRAM free %u KB, largest hole %u KB\n", what, (unsigned)size,
               (unsigned)(sram_free / 1024), (unsigned)(hole / 1024));
    else
        printf("W [ALLOC] %s(%u) spilled to PSRAM @%p -- SRAM free %u KB, largest hole %u KB\n", what,
               (unsigned)size, p, (unsigned)(sram_free / 1024), (unsigned)(hole / 1024));
    in_trace = false;
}
#define SFE_ALLOC_REPORT(what, size, p) sfe_alloc_trace((what), (size), (p))
#else
#define SFE_ALLOC_REPORT(what, size, p) ((void)0)
#endif

// Wrappers for the standard malloc/free/realloc/calloc routines - set the wrapper functions
// in the cmake file ...
#if defined(SFE_PICO_ALLOC_WRAP)
void *__wrap_malloc(size_t size)
{
    void *p = sfe_mem_malloc(size);
    SFE_ALLOC_REPORT("malloc", size, p);
    return p;
}
void __wrap_free(void *ptr)
{
    sfe_mem_free(ptr);
}
void *__wrap_realloc(void *ptr, size_t size)
{
    void *p = sfe_mem_realloc(ptr, size);
    SFE_ALLOC_REPORT("realloc", size, p);
    return p;
}
void *__wrap_calloc(size_t num, size_t size)
{
    void *p = sfe_mem_calloc(num, size);
    SFE_ALLOC_REPORT("calloc", num * size, p);
    return p;
}
#endif
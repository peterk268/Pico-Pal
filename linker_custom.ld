/* Custom linker script based on memmap_default.ld
 *
 * Both cores get dedicated 8KB stack regions carved from the top of main RAM.
 * SCRATCH_X is fully available for pico_hdmi time-critical DMA ISR code
 * (which uses .scratch_x.* sections). SCRATCH_Y holds scratch data only.
 *
 * Memory layout:
 *   RAM          0x20000000 - 0x2007BFFF  (496 KB) data + BSS + heap
 *   CORE1_STACK  0x2007C000 - 0x2007DFFF  (  8 KB) Core1 stack (grows down)
 *   CORE0_STACK  0x2007E000 - 0x2007FFFF  (  8 KB) Core0 stack (grows down)
 *   SCRATCH_X    0x20080000 - 0x20080FFF  (  4 KB) scratch_x data (pico_hdmi ISR)
 *   SCRATCH_Y    0x20081000 - 0x20081FFF  (  4 KB) scratch_y data
 *
 * Core0 stack grows down from 0x20080000 (end of CORE0_STACK).
 * Core1 stack grows down from 0x2007E000 (end of CORE1_STACK).
 */

MEMORY
{
    INCLUDE "pico_flash_region.ld"
    RAM(rwx)         : ORIGIN = 0x20000000, LENGTH = 0x7C000  /* 496 KB */
    CORE1_STACK(rwx) : ORIGIN = 0x2007C000, LENGTH = 0x2000   /*   8 KB Core1 stack */
    CORE0_STACK(rwx) : ORIGIN = 0x2007E000, LENGTH = 0x2000   /*   8 KB Core0 stack */
    SCRATCH_X(rwx)   : ORIGIN = 0x20080000, LENGTH = 4k
    SCRATCH_Y(rwx)   : ORIGIN = 0x20081000, LENGTH = 4k
}

ENTRY(_entry_point)

SECTIONS
{
    .flash_begin : {
        __flash_binary_start = .;
    } > FLASH

    /* The boot header stays at the very start of flash: the bootrom looks for
     * the IMAGE_DEF (.embedded_block) in the first 4 KB. */
    .flash_head : {
        __logical_binary_start = .;
        KEEP (*(.vectors))
        KEEP (*(.binary_info_header))
        __binary_info_header_end = .;
        KEEP (*(.embedded_block))
        __embedded_block_end = .;
        KEEP (*(.reset))
    } > FLASH

    /* Big, rarely-changing const data pinned right after the boot header, BEFORE
     * the code. Sizes of everything above are fixed, so these land at the same
     * 4 KB-aligned flash address every build, and `picotool load -u` skips their
     * sectors instead of rewriting ~3.5 MB whenever the code grows or shrinks.
     * Match by exact array name only -- a broad pattern like .rodata.launcher_*
     * would also catch per-function string sections (.rodata.<fn>.str1.4) that
     * change with the code. Most-stable first; ESP images last because they are
     * the ones that change when esp32/esp-link is rebuilt. */
    .flash_assets : {
        . = ALIGN(4096);
        __flash_assets_start = .;
        *lv_font_*.c.o(.rodata.glyph_* .rodata.cmaps .rodata.unicode_list_* .rodata.kern_*)
        /* SORT_BY_NAME: these come out of LTO's ltrans partitions, whose order
         * can shift when the code changes; sorted, the addresses don't. Every
         * name also matches its .lto_priv.N form: LTO gives a static that
         * partitions share that suffix, and which ones do can change too. */
        *(SORT_BY_NAME(.rodata.cart_name_blob) SORT_BY_NAME(.rodata.cart_name_blob.lto_priv.*) SORT_BY_NAME(.rodata.cart_name_crc) SORT_BY_NAME(.rodata.cart_name_crc.lto_priv.*) SORT_BY_NAME(.rodata.cart_name_off) SORT_BY_NAME(.rodata.cart_name_off.lto_priv.*) SORT_BY_NAME(.rodata.cart_name_bpe) SORT_BY_NAME(.rodata.cart_name_bpe.lto_priv.*) SORT_BY_NAME(.rodata.cart_code_index) SORT_BY_NAME(.rodata.cart_code_index.lto_priv.*) SORT_BY_NAME(.rodata.cart_title_list) SORT_BY_NAME(.rodata.cart_title_list.lto_priv.*))
        *(SORT_BY_NAME(.rodata.vinyl_disc_*) SORT_BY_NAME(.rodata.vinyl_disc_*.lto_priv.*) SORT_BY_NAME(.rodata.cd_disc_*) SORT_BY_NAME(.rodata.cd_disc_*.lto_priv.*) SORT_BY_NAME(.rodata.cassette_cog_*) SORT_BY_NAME(.rodata.cassette_cog_*.lto_priv.*) SORT_BY_NAME(.rodata.cassette_shell_img*) SORT_BY_NAME(.rodata.cassette_shell_img*.lto_priv.*))
        *(SORT_BY_NAME(.rodata.launcher_*_png) SORT_BY_NAME(.rodata.launcher_*_png.lto_priv.*))
        *(.rodata.startup_chime_pcm .rodata.startup_chime_pcm.lto_priv.*)
        *(.rodata.alarm_chime_mp3 .rodata.alarm_chime_mp3.lto_priv.*)
        *(SORT_BY_NAME(.rodata.esp_link_*_bin) SORT_BY_NAME(.rodata.esp_link_*_bin.lto_priv.*))
        . = ALIGN(4096);
        __flash_assets_end = .;
    } > FLASH

    .text : {
        *(.init)
        *libgcc.a:cmse_nonsecure_call.o
        *(EXCLUDE_FILE(*libgcc.a: *libc.a:*lib_a-mem*.o *libm.a:) .text*)
        *(.fini)
        *crtbegin.o(.ctors)
        *crtbegin?.o(.ctors)
        *(EXCLUDE_FILE(*crtend?.o *crtend.o) .ctors)
        *(SORT(.ctors.*))
        *(.ctors)
        *crtbegin.o(.dtors)
        *crtbegin?.o(.dtors)
        *(EXCLUDE_FILE(*crtend?.o *crtend.o) .dtors)
        *(SORT(.dtors.*))
        *(.dtors)

        . = ALIGN(4);
        PROVIDE_HIDDEN (__preinit_array_start = .);
        KEEP(*(SORT(.preinit_array.*)))
        KEEP(*(.preinit_array))
        PROVIDE_HIDDEN (__preinit_array_end = .);

        . = ALIGN(4);
        PROVIDE_HIDDEN (__init_array_start = .);
        KEEP(*(SORT(.init_array.*)))
        KEEP(*(.init_array))
        PROVIDE_HIDDEN (__init_array_end = .);

        . = ALIGN(4);
        PROVIDE_HIDDEN (__fini_array_start = .);
        *(SORT(.fini_array.*))
        *(.fini_array)
        PROVIDE_HIDDEN (__fini_array_end = .);

        *(.eh_frame*)
        . = ALIGN(4);
    } > FLASH

    .boot2 : {
        __boot2_start__ = .;
        *(.boot2)
        __boot2_end__ = .;
    } > FLASH

    ASSERT(__boot2_end__ - __boot2_start__ <= 256,
        "ERROR: Pico second stage bootloader must be no more than 256 bytes in size")

    .rodata : {
        *(EXCLUDE_FILE(*libgcc.a: *libc.a:*lib_a-mem*.o *libm.a:) .rodata*)
        *(.srodata*)
        . = ALIGN(4);
        *(SORT_BY_ALIGNMENT(SORT_BY_NAME(.flashdata*)))
        . = ALIGN(4);
    } > FLASH

    .ARM.extab :
    {
        *(.ARM.extab* .gnu.linkonce.armextab.*)
    } > FLASH

    __exidx_start = .;
    .ARM.exidx :
    {
        *(.ARM.exidx* .gnu.linkonce.armexidx.*)
    } > FLASH
    __exidx_end = .;

    . = ALIGN(4);
    __binary_info_start = .;
    .binary_info :
    {
        KEEP(*(.binary_info.keep.*))
        *(.binary_info.*)
    } > FLASH
    __binary_info_end = .;
    . = ALIGN(4);

    .ram_vector_table (NOLOAD): {
        *(.ram_vector_table)
    } > RAM

    .uninitialized_data (NOLOAD): {
        . = ALIGN(4);
        *(.uninitialized_data*)
    } > RAM

    .data : {
        __data_start__ = .;
        *(vtable)

        *(.time_critical*)

        *(.text*)
        . = ALIGN(4);
        *(.rodata*)
        . = ALIGN(4);

        *(.data*)
        *(.sdata*)

        . = ALIGN(4);
        *(.after_data.*)
        . = ALIGN(4);
        PROVIDE_HIDDEN (__mutex_array_start = .);
        KEEP(*(SORT(.mutex_array.*)))
        KEEP(*(.mutex_array))
        PROVIDE_HIDDEN (__mutex_array_end = .);

        *(.jcr)
        . = ALIGN(4);
    } > RAM AT> FLASH

    .tdata : {
        . = ALIGN(4);
        *(.tdata .tdata.* .gnu.linkonce.td.*)
        __tdata_end = .;
    } > RAM AT> FLASH
    PROVIDE(__data_end__ = .);

    __etext = LOADADDR(.data);

    /* Game-only RAM: one contiguous block, __game_ram_start__..__game_ram_end__.
     * It sits OUTSIDE __data_start__..__data_end__ and __bss_start__..__bss_end__,
     * so crt0 neither copies nor zeroes it. The games path fills it
     * (load_game_ram in main.c) before the first emulator call; every other app
     * hands the whole block to the SRAM heap instead (donate_game_ram_to_heap).
     *
     * Three parts, in this order (docs/multi-core-roadmap.md §7):
     *   .game_code      SHARED games-path code (GAME_RAM_FUNC, settings.h): the
     *                   ROM loader. Every system's games go through it, and it
     *                   runs in the ROM picker, before the system is known.
     *   .game_core_<c>  one core's hot code (GB: PGB_HOT). Every core's slice is
     *                   linked at the SAME address, __game_core_start__, and only
     *                   the running core's is copied in -- so the region costs
     *                   the LARGEST core, not the sum.
     *   .game_bss_<c>   that core's static state (GB: gb, the APU write queue),
     *                   overlaid the same way.
     * Adding a core: give it .game_core_<c> / .game_bss_<c> sections at
     * __game_core_start__ / __game_bss_start__ like GB's and GG's below, add
     * its sizes to the MAX()es and its section to NOCROSSREFS. */
    .game_code : {
        . = ALIGN(8);
        __game_ram_start__ = .;
        __game_code_start__ = .;
        *(.game_code*)
        . = ALIGN(4);
        __game_code_end__ = .;
    } > RAM AT> FLASH
    __game_code_source__ = LOADADDR(.game_code);

    __game_core_start__ = .;
    .game_core_gb __game_core_start__ : {
        /* not .game_core_gb*: that would take GBA's .game_core_gba.* too */
        *(.game_core_gb .game_core_gb.*)
        . = ALIGN(4);
    } > RAM AT> FLASH
    __game_core_gb_start__  = ADDR(.game_core_gb);
    __game_core_gb_end__    = ADDR(.game_core_gb) + SIZEOF(.game_core_gb);
    __game_core_gb_source__ = LOADADDR(.game_core_gb);

    /* Game Gear / Master System core (ext/smsplus, ext/z80, cores/gg):
     * same address as GB's slice, next in flash. */
    .game_core_gg __game_core_start__ : {
        *(.game_core_gg*)
        . = ALIGN(4);
    } > RAM AT> FLASH
    __game_core_gg_start__  = ADDR(.game_core_gg);
    __game_core_gg_end__    = ADDR(.game_core_gg) + SIZEOF(.game_core_gg);
    __game_core_gg_source__ = LOADADDR(.game_core_gg);

    /* NES core (cores/nes, derived from agnes): same address again. */
    .game_core_nes __game_core_start__ : {
        *(.game_core_nes*)
        . = ALIGN(4);
    } > RAM AT> FLASH
    __game_core_nes_start__  = ADDR(.game_core_nes);
    __game_core_nes_end__    = ADDR(.game_core_nes) + SIZEOF(.game_core_nes);
    __game_core_nes_source__ = LOADADDR(.game_core_nes);

    /* GBA core (cores/gba, GBA_HOT): same address again. Its VRAM, frames
     * and deferred-PPU buffers are heap, not region (docs/gba-emerald.md §17). */
    .game_core_gba __game_core_start__ : {
        *(.game_core_gba*)
        . = ALIGN(4);
    } > RAM AT> FLASH
    __game_core_gba_start__  = ADDR(.game_core_gba);
    __game_core_gba_end__    = ADDR(.game_core_gba) + SIZEOF(.game_core_gba);
    __game_core_gba_source__ = LOADADDR(.game_core_gba);

    __game_core_end__ = __game_core_start__ +
                        MAX(MAX(MAX(SIZEOF(.game_core_gb), SIZEOF(.game_core_gg)), SIZEOF(.game_core_nes)),
                            SIZEOF(.game_core_gba));
    . = __game_core_end__;

    __game_bss_start__ = ALIGN(8);
    .game_bss_gb __game_bss_start__ (NOLOAD) : {
        *(.game_bss_gb .game_bss_gb.*)   /* not .game_bss_gb*: GBA's .game_bss_gba.* */
        . = ALIGN(8);
    } > RAM
    __game_bss_gb_start__ = ADDR(.game_bss_gb);
    __game_bss_gb_end__   = ADDR(.game_bss_gb) + SIZEOF(.game_bss_gb);

    .game_bss_gg __game_bss_start__ (NOLOAD) : {
        *(.game_bss_gg*)
        . = ALIGN(8);
    } > RAM
    __game_bss_gg_start__ = ADDR(.game_bss_gg);
    __game_bss_gg_end__   = ADDR(.game_bss_gg) + SIZEOF(.game_bss_gg);

    .game_bss_nes __game_bss_start__ (NOLOAD) : {
        *(.game_bss_nes*)
        . = ALIGN(8);
    } > RAM
    __game_bss_nes_start__ = ADDR(.game_bss_nes);
    __game_bss_nes_end__   = ADDR(.game_bss_nes) + SIZEOF(.game_bss_nes);

    .game_bss_gba __game_bss_start__ (NOLOAD) : {
        *(.game_bss_gba*)
        . = ALIGN(8);
    } > RAM
    __game_bss_gba_start__ = ADDR(.game_bss_gba);
    __game_bss_gba_end__   = ADDR(.game_bss_gba) + SIZEOF(.game_bss_gba);

    __game_bss_end__ = __game_bss_start__ +
                       MAX(MAX(MAX(SIZEOF(.game_bss_gb), SIZEOF(.game_bss_gg)), SIZEOF(.game_bss_nes)),
                           SIZEOF(.game_bss_gba));
    . = __game_bss_end__;
    __game_ram_end__ = .;

    /* NOCROSSREFS for the core slices is at the end of this file (it is a
     * top-level command, not allowed inside SECTIONS). */

    /* Explicit address: the RAM region's own cursor continues from the LAST
     * section placed in it -- the last core's state slice -- which is not the
     * largest one, so without this .bss would start inside the region. */
    .tbss __game_ram_end__ (NOLOAD) : {
        . = ALIGN(4);
        __bss_start__ = .;
        __tls_base = .;
        *(.tbss .tbss.* .gnu.linkonce.tb.*)
        *(.tcommon)
        __tls_end = .;
    } > RAM

    /* Explicit too: .tbss is normally empty, and an empty section does not
     * move the RAM region's cursor (see the note on .tbss). */
    .bss ALIGN(ADDR(.tbss) + SIZEOF(.tbss), 4) (NOLOAD) : {
        . = ALIGN(4);
        __tbss_end = .;
        *(SORT_BY_ALIGNMENT(SORT_BY_NAME(.bss*)))
        *(COMMON)
        PROVIDE(__global_pointer$ = . + 2K);
        *(.sbss*)
        . = ALIGN(4);
        __bss_end__ = .;
    } > RAM

    .heap (NOLOAD):
    {
        __end__ = .;
        end = __end__;
        KEEP(*(.heap*))
    } > RAM

    /* Heap may grow from __end__ up to ORIGIN(CORE1_STACK) */
    __HeapLimit = ORIGIN(CORE1_STACK);

    .scratch_x : {
        __scratch_x_start__ = .;
        *(.scratch_x.*)
        . = ALIGN(4);
        __scratch_x_end__ = .;
    } > SCRATCH_X AT > FLASH
    __scratch_x_source__ = LOADADDR(.scratch_x);

    .scratch_y : {
        __scratch_y_start__ = .;
        *(.scratch_y.*)
        . = ALIGN(4);
        __scratch_y_end__ = .;
    } > SCRATCH_Y AT > FLASH
    __scratch_y_source__ = LOADADDR(.scratch_y);

    /* Core1 stack: dedicated 8KB region in main RAM, grows down from top */
    .stack1_dummy (NOLOAD):
    {
        *(.stack1*)
    } > CORE1_STACK

    /* Core0 stack: dedicated 8KB region in main RAM, grows down from top */
    .stack_dummy (NOLOAD):
    {
        KEEP(*(.stack*))
    } > CORE0_STACK

    .flash_end : {
        KEEP(*(.embedded_end_block*))
        PROVIDE(__flash_binary_end = .);
    } > FLASH =0xaa

    __StackLimit    = ORIGIN(CORE1_STACK);
    __StackOneTop   = ORIGIN(CORE1_STACK) + LENGTH(CORE1_STACK);
    __StackTop      = ORIGIN(CORE0_STACK) + LENGTH(CORE0_STACK);
    __StackOneBottom = __StackOneTop - SIZEOF(.stack1_dummy);
    __StackBottom   = __StackTop - SIZEOF(.stack_dummy);
    PROVIDE(__stack = __StackTop);

    PROVIDE (__heap_start = __end__);
    PROVIDE (__heap_end = __HeapLimit);
    PROVIDE( __tls_align = MAX(ALIGNOF(.tdata), ALIGNOF(.tbss)) );
    PROVIDE( __tls_size_align = (__tls_size + __tls_align - 1) & ~(__tls_align - 1));
    PROVIDE( __arm32_tls_tcb_offset = MAX(8, __tls_align) );

    PROVIDE (_end = __end__);
    PROVIDE (__llvm_libc_heap_limit = __HeapLimit);

    ASSERT(__StackLimit >= __end__, "region RAM overflowed")

    ASSERT( __binary_info_header_end - __logical_binary_start <= 1024, "Binary info must be in first 1024 bytes of the binary")
    ASSERT( __embedded_block_end - __logical_binary_start <= 4096, "Embedded block must be in first 4096 bytes of the binary")
}

/* Game-only RAM region: only one core's slice is ever resident, so neither may
 * call into the other's code -- such a reference would link, then jump into
 * whatever the OTHER core's bytes are at that address. */
NOCROSSREFS(.game_core_gb .game_core_gg .game_core_nes .game_core_gba)

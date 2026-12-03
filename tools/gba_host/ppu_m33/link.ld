/* everything in "SRAM", like the firmware's .time_critical PPU */
ENTRY(harness_frame)
SECTIONS {
	. = 0x20000000;
	.text : { *(.text*) *(.time_critical*) *(.rodata*) *(.data*) }
	.bss (NOLOAD) : { *(.bss*) *(COMMON) }
	_end = .;
}

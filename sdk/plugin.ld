/* Plugins link with text at 0 and data at 0x10000000; sdk/emp.py turns
 * the R_MN10300_32 relocations left by -q into the loader's fixup list, and
 * the loader rebases each address by which of the two ranges it falls in. */
ENTRY(_em_main)
SECTIONS
{
	.text 0 : {
		. += 3552;      /* EM_INFO_SIZE: struct em_info, written by emp.py */
		*(.text.em_main) *(.text .text.*)
		*(.rodata .rodata.*)
		. = ALIGN(32);
	}
	.data 0x10000000 : {
		*(.data .data.* .sdata .sdata.*)
		. = ALIGN(4);
	}
	.bss : {
		*(.bss .bss.* .sbss .sbss.* COMMON)
		. = ALIGN(4);
	}
	/DISCARD/ : { *(.comment) *(.note*) *(.eh_frame*) }
}

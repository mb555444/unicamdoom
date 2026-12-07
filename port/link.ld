/*
 * UniCam bare-metal Doom memory map (8 MiB SDRAM: 0x00000000..0x007FFFFF):
 *   0x00080000 .. 0x0017FFFF  Doom image (.text, .rodata, .data, .bss)
 *   0x00180000 .. 0x0037FFFF  Z_Init Zone heap (2.0 MiB)
 *   0x00380000 .. 0x003BFFFF  Newlib malloc heap (_sbrk, 256 KiB)
 *   0x003C0000 .. 0x003CFFF0  SVC Stack (64 KiB growing down from 0x003CFFF0)
 *   0x003D0000 .. 0x007EFFFF  IWAD resident in RAM (up to 4.125 MiB: doom1.wad or mini_doom1.wad)
 *   0x007FF000 .. 0x007FFFFF  Resident stage2_loader (for warm reload without power cycle)
 */
ENTRY(_start)
MEMORY
{
	RAM   (rwx) : ORIGIN = 0x00080000, LENGTH = 0x00100000
	SRAM0 (rwx) : ORIGIN = 0x0F000000, LENGTH = 512
	SRAM1 (rwx) : ORIGIN = 0x0F000400, LENGTH = 768
}
SECTIONS
{
	. = 0x00080000;
	__image_start = .;

	.text : {
		*(.text._start)
		*(.text*) *(.rodata*) *(.glue_7) *(.glue_7t)
	} > RAM

	.ARM.exidx : { *(.ARM.exidx*) } > RAM

	.data : ALIGN(4) {
		*(.data*)
		. = ALIGN(4);
	} > RAM

	.sram0_fast : ALIGN(4) {
		__sram0_vma_start = .;
		*(.sram0.text*)
		*(.sram0.rodata*)
		. = ALIGN(4);
		__sram0_vma_end = .;
	} > SRAM0 AT > RAM
	__sram0_lma_start = LOADADDR(.sram0_fast);

	.sram1_fast : ALIGN(4) {
		__sram1_vma_start = .;
		*(.sram1.text*)
		*(.sram1.rodata*)
		. = ALIGN(4);
		__sram1_vma_end = .;
	} > SRAM1 AT > RAM
	__sram1_lma_start = LOADADDR(.sram1_fast);

	.bss (NOLOAD) : ALIGN(4) {
		__bss_start = .;
		*(.bss*) *(COMMON)
		. = ALIGN(4);
		__bss_end = .;
	} > RAM

	__image_end = .;
	ASSERT(__image_end < 0x00180000, "doom image overflows into Z_Zone")

	__heap_start = 0x00380000;
	__heap_end   = 0x003C0000;

	/DISCARD/ : { *(.comment) *(.ARM.attributes) *(.note*) }
}

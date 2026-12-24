/*
 * GoOS IA-32 kernel linker script.
 *
 * The image is linked at 1 MiB.  A 32-bit kernel is loaded at its link
 * address by bootloaders that honour ELF p_paddr/p_vaddr (e.g. the Multiboot
 * path).  See README.md ("IA-32 profile") for the boot-path caveat.
 */

OUTPUT_FORMAT(elf32-i386)
ENTRY(_start)

PHDRS
{
    limine_requests PT_LOAD FLAGS(0x06);
    text PT_LOAD FLAGS(0x05);
    rodata PT_LOAD FLAGS(0x04);
    data PT_LOAD FLAGS(0x06);
}

SECTIONS
{
    . = 0x100000;
    _kernel_start = .;

    .limine_requests : {
        KEEP(*(.limine_requests_start))
        KEEP(*(.limine_requests))
        KEEP(*(.limine_requests_end))
    } :limine_requests

    . = ALIGN(CONSTANT(MAXPAGESIZE));

    .text : {
        /* Multiboot2 header must be near the start of the file. */
        KEEP(*(.mb2header))
        *(.text .text.*)
    } :text

    . = ALIGN(CONSTANT(MAXPAGESIZE));

    .rodata : {
        *(.rodata .rodata.*)
        *(.srodata .srodata.*)
    } :rodata

    . = ALIGN(CONSTANT(MAXPAGESIZE));

    .got : { *(.got) } :data
    .got.plt : { *(.got.plt) } :data

    .data : {
        *(.data .data.*)
        *(.sdata .sdata.*)
    } :data

    .bss : {
        *(.bss .bss.*)
        *(.sbss .sbss.*)
        *(COMMON)
    } :data

    _kernel_end = .;

    /DISCARD/ : {
        *(.eh_frame*)
        *(.note .note.*)
        *(.comment)
    }
}

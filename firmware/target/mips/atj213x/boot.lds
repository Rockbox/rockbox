#include "config.h"

OUTPUT_FORMAT("elf32-littlemips")
OUTPUT_ARCH(MIPS)
ENTRY(start)
STARTUP(target/mips/atj213x/crt0.o)

/* the MMU mapping set up by crt0.S, as in app.lds: SDRAM and IRAM in one
 * 256 MiB segment, so jal reaches from .icode into .text. The bootloader
 * runs in the last MiB: Rockbox is loaded to the start of SDRAM, where it
 * is linked, and the OF kernel and BREC's NAND driver stay untouched below
 * 0x1e500 until the OF is started. */
#define DRAMSIZE 0x100000
#define DRAMORIG (0xc0000000 + MEMORYSIZE * 0x100000 - DRAMSIZE)
#define IRAMORIG 0xc1000000
#define IRAMSIZE 96k

MEMORY
{
   DRAM : ORIGIN = DRAMORIG, LENGTH = DRAMSIZE
   IRAM : ORIGIN = IRAMORIG, LENGTH = IRAMSIZE
}

SECTIONS
{
    .text :
    {
        _relocstart = .;
        *(.init.text);
        *(.text*);
    } > DRAM

    .data :
    {
        . = ALIGN(16);
        *(.rodata*);
        *(.data*);
        *(.sdata*);
        *(.rel.dyn);
    } > DRAM

    .iram IRAMORIG:
    {
        _iramstart = .;
        _irqbase = .;
        KEEP(*(.vectors.tlb_refill));
        . = 0x100;
        KEEP(*(.vectors.cache_error));
        . = 0x180;
        KEEP(*(.vectors.exception));
        . = 0x200;
        KEEP(*(.vectors.interrupt));
        KEEP(*(.vectors));

        . = ALIGN(16);
        *(.icode*);
        *(.irodata*);
        *(.idata*);

        _iramend = .;
    } > IRAM AT> DRAM
    _iramcopy = LOADADDR(.iram);

    .bss (NOLOAD):
    {
         . = ALIGN(16);
         _relocend = .;
         _bss_start = .;
         *(.sbss*);
         *(.bss*);
         *(COMMON);
         *(.scommon*);
         _bss_end = .;
    } > DRAM

    /* the rest of the last MiB: buflib (USB storage buffers) */
    .audiobuf (NOLOAD):
    {
        . = ALIGN(16);
        audiobuffer = .;
    } > DRAM
    audiobufend = ORIGIN(DRAM) + LENGTH(DRAM);

    .ibss (NOLOAD):
    {
        . = ALIGN(16);
        _ibss_start = .;
        *(.ibss*);
        _ibss_end = .;
    } > IRAM

    .stack (NOLOAD):
    {
         . = ALIGN(16);
         *(.stack)
         stackbegin = .;
         . += 0x2000;
         stackend = .;
         irqstackbegin = .;
         . += 0x2000;
         irqstackend = .;
    } > IRAM
}

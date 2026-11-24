#define __ASSEMBLER__
#include "config.h"
#include "cpu.h"

ENTRY(_vectors)

OUTPUT_FORMAT(elf32-littlearm)
OUTPUT_ARCH(arm)
STARTUP(target/arm/tms320dm320/crt0.o)

/* Bootloader only uses/knows about the upper 32 M */
#define DRAMSIZE    (MEMORYSIZE * 0x100000 / 2)
#define DRAMORIG    CONFIG_SDRAM_START+DRAMSIZE

#define LCD_BEGIN   (DRAMORIG + DRAMSIZE - LCD_TTB_AREA)

#define IRAMORIG    0x00000000
#define IRAMSIZE    0x4000

#ifdef CREATIVE_ZVx
/* Everything that would live in IRAM except the vectors goes to a second
 * window, so that crt0.S does not clobber the low IRAM that the original
 * firmware's own start-up expects to find intact. */
#define IRAM_RUN    IRAM2
#else
#define IRAM_RUN    IRAM
#endif

#define FLASHORIG   0x00100000

#ifdef SANSA_CONNECT
/* Offset in flash from beginning, we don't want overwrite OF bootloader
 * due to recovery mode and more importantly - hardware block protection.
 * Rockbox bootloader is flashed into kernel partition and chainloaded
 * from OF bootloader via Arbitrary Code Execution exploit. The first
 * instruction must be position independent as Rockbox bootloader will be
 * copied to RAM at 0x01000000 and executed from RAM.
 */
#define FLASHSIZE     0x00400000
#define FLASHMEMORIG  0x00120010
/* Kernel partition is 2 M, srr header is 16 bytes, sig is 2048 bytes */
#define FLASHMEMSIZE  0x001FF7F0
#elif defined(CREATIVE_ZVx)
/*
 * The Zen Vision:M / Zen Vision bootloader is not flashed. It is stored in
 * the minifs partition as Hjukebox2.jrm, and the original firmware's FRESC
 * loader copies each ELF section to the address the section declares (see
 * elf_convert() in tools/creative.c) and then jumps to 0x0. Linking code into
 * the flash-mapped region, as the mrobe-500 and sansa-connect do, would ask
 * FRESC to write into flash, which it cannot do, so everything is linked
 * into RAM:
 *
 * - the code and read-only data at ZVM_LOAD_BASE, above the buffer
 *   (0x00A00000) that main() reads the firmware images into;
 * - .vectors at 0x0; crt0.S uses LONG_VECTORS (absolute `.word _start`
 *   entries rather than relative branches), so they reach _start wherever it
 *   is linked;
 * - .data/.bss in their own region at ZVM_DRAM_BASE, away from those
 *   buffers: the full bootloader main() needs about 640KB of .bss.
 */
#define FLASHSIZE      0x00800000
#define ZVM_LOAD_BASE  0x01000000
#define ZVM_CODESIZE   0x00080000            /* 512 KB; the image is ~30 KB */
#define FLASHMEMORIG   ZVM_LOAD_BASE
#define FLASHMEMSIZE   ZVM_CODESIZE
#define ZVM_DRAM_BASE  0x02000000
#define ZVM_DRAM_SIZE  0x00400000            /* 4MB: about 640KB needed */
/* the LCD buffer and page table go at the tail of that DRAM region */
#undef LCD_BEGIN
#define LCD_BEGIN      (ZVM_DRAM_BASE + ZVM_DRAM_SIZE - LCD_TTB_AREA)
#else
/* On targets other than Sansa Connect use whole flash for bootloader */
#define FLASHSIZE     0x00800000
#define FLASHMEMORIG   FLASHORIG
#define FLASHMEMSIZE   FLASHSIZE
#endif

#ifdef CREATIVE_ZVx
#define BL_DRAMORIG   ZVM_DRAM_BASE
#define BL_DRAMSIZE   ZVM_DRAM_SIZE
#else
#define BL_DRAMORIG   DRAMORIG
#define BL_DRAMSIZE   DRAMSIZE
#endif

/*
 * Load address (LMA) handling.
 *
 * Normally .vectors/.data/.iram are stored in flash (AT> FLASH) and copied to
 * their run addresses by crt0.S (_vectorscopy -> _vectorsstart, _dramcopy ->
 * _dramstart, _iramcopy -> _iramstart). That works when the whole image is
 * burned to flash, because the LMA bytes physically exist.
 *
 * On the Zen Vision:M the image is not flashed: tools/creative.c's
 * elf_convert() walks the ELF section headers and emits each section at its
 * sh_addr (the VMA). The LMA copies are never emitted, so crt0.S would copy
 * uninitialised memory over the vector table, .data and .iram right after
 * FRESC had loaded them correctly. Keeping LMA == VMA makes those copies
 * harmless self-copies.
 */
#ifdef CREATIVE_ZVx
#define LOAD_AT_FLASH   /* LMA == VMA; see above */
#else
#define LOAD_AT_FLASH   AT> FLASH
#endif

PRO_STACK_SIZE =  0x2000;
IRQ_STACK_SIZE =  0x400;
FIQ_STACK_SIZE =  0x400;

MEMORY
{
   DRAM : ORIGIN = BL_DRAMORIG, LENGTH = BL_DRAMSIZE
   IRAM : ORIGIN = IRAMORIG, LENGTH = IRAMSIZE
#ifdef CREATIVE_ZVx
   IRAM2 : ORIGIN = 0x01100000, LENGTH = 0x4000
#endif
   FLASH : ORIGIN = FLASHMEMORIG, LENGTH = FLASHMEMSIZE
}

SECTIONS
{
    /* Set up variables needed for memory initialization */
    _sdram_start    = DRAMORIG;
    _sdram_sizem    = (DRAMSIZE / 0x100000);

    _flash_start    = FLASHORIG;
    _flash_sizem    = (FLASHSIZE / 0x100000);

    .vectors :
    {
        _vectorsstart = .;
        KEEP(*(.vectors))
        _vectorsend = .;
    } > IRAM LOAD_AT_FLASH
    _vectorscopy = LOADADDR(.vectors);

    /* crt0.S initialization */
    .init :
    {
        . = ALIGN(0x4);
        _loadaddress = .;
        *(.init)
    } > FLASH

    /* Program code */
    .text :
    {
        . = ALIGN(0x4);
        *(.text*)
    } > FLASH

    /* Thumb interworking sections - for some reason LD dies even if these
     * sections are empty.
     */
    .glue :
    {
       . = ALIGN(0x4);
       *(.glue_7)  /* ARM calling Thumb */
       *(.glue_7t) /* Thumb calling ARM */
    } > FLASH

    /* Read-only data */
    .rodata :
    {
        . = ALIGN(0x4);
        *(.rodata*)
    } > FLASH

    /* Dynamic data - this needs to be copied out of flash before it is used. */
    .data :
    {
        . = ALIGN(0x4);
        _dramstart = .;
        *(.data*)
        _dramend = .;
    } > DRAM LOAD_AT_FLASH
    _dramcopy = LOADADDR(.data);

 	.bss (NOLOAD) :
    {
        . = ALIGN(0x4);
       	_bss_start = .;
        *(.bss*)
        *(COMMON)
       	_bss_end = .;
    } > DRAM

    .iram :
    {
        . = ALIGN(0x4);
        _iramstart = .;
        *(.icode*)
        *(.irodata*)
        *(.idata*)
        _iramend = .;
    } > IRAM_RUN LOAD_AT_FLASH

    _iramcopy = LOADADDR(.iram);

    .ibss (NOLOAD) :
    {
        . = ALIGN(0x4);
        _ibss_start = .;
        *(.ibss*)
        _ibss_end = .;
    } > IRAM_RUN

    /* Program stack space */
    .pro_stack (NOLOAD):
    {
        . = ALIGN(0x4);
        *(.stack)
        stackbegin = .;        /* Variable for thread.c */
        _pro_stack_end = .;
        . += PRO_STACK_SIZE;
        _pro_stack_start = .;
        stackend = .;          /* Variable for tread.c */
    } > IRAM_RUN

    /* IRQ stack space */
    .irq_stack (NOLOAD):
    {
        . = ALIGN(0x4);
        _irq_stack_end = .;
        . += IRQ_STACK_SIZE;
        _irq_stack_start = .;
    } > IRAM_RUN

    /* FIQ stack space */
    .fiq_stack (NOLOAD):
    {
        . = ALIGN(0x4);
        _fiq_stack_end = .;
        . += FIQ_STACK_SIZE;
        _fiq_stack_start = .;
    } > IRAM_RUN

#ifdef MROBE_500
    .ttbtable LCD_BEGIN (NOLOAD) :
    {
        . = ALIGN (0x4000);
        _ttbstart = .;
        . += TTB_SIZE;
    } > DRAM

    /* The LCD buffer should be at the end of memory to protect against
     * overflowing something else when the YUV blitter is fudging the screen
     * size.
     */

    .lcdbuffer (NOLOAD) :
    {
        _lcdbuf = .;
        . += LCD_BUFFER_SIZE;
    } > DRAM

    .lcdbuffer2 (NOLOAD) :
    {
        _lcdbuf2 = .;
        . += LCD_BUFFER_SIZE;
    } > DRAM
#else
    .lcdbuffer LCD_BEGIN (NOLOAD) :
    {
        . = ALIGN(32);
        _lcdbuf = .;
        . += LCD_BUFFER_SIZE;
    } > DRAM

    /* Place TTB at the end of RAM to minimize alignment losses */
    .ttbtable (NOLOAD) :
    {
        . = ALIGN (0x4000);
        _ttbstart = .;
        . += TTB_SIZE;
    } > DRAM
#endif
}

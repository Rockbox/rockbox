#include "config.h"

OUTPUT_FORMAT("elf32-littlemips")
OUTPUT_ARCH(MIPS)
ENTRY(start)
STARTUP(target/mips/atj213x/crt0.o)

#define DRAMORIG    0xc0000000 //0x80000000
#define DRAMSIZE          (MEMORYSIZE * 0x100000)

#define IRAMORIG    0xc1000000
#define IRAMSIZE          40K

/* End of the audio buffer, where the codec buffer starts */
#define ENDAUDIOADDR  (DRAMORIG + DRAMSIZE - PLUGIN_BUFFER_SIZE - CODEC_SIZE)

/* Where the codec buffer ends, and the plugin buffer starts */
#define ENDCODECADDR  (ENDAUDIOADDR + CODEC_SIZE)

/* INIT_ATTR code and data run from the codec buffer, copied there by
 * crt0.S: no codec is loaded before main() is done with them */
#define INITORIG    ENDAUDIOADDR
#define INITSIZE    CODEC_SIZE

MEMORY
{
   DRAM : ORIGIN = DRAMORIG, LENGTH = DRAMSIZE
   IRAM : ORIGIN = IRAMORIG, LENGTH = IRAMSIZE
   INIT : ORIGIN = INITORIG, LENGTH = INITSIZE
}

SECTIONS
{
    /* crt0.S, it also starts main() in .init */
    .startup :
    {
        _relocstart = .;
        loadaddress = .;
        *(.init.text);
    } > DRAM

    .text :
    {
        *(.text*);
    } > DRAM

    .data :
    {
        . = ALIGN(16);
        *(.rodata*);
        *(.data*);
        *(.sdata*);
        /* small data may end on any byte. The load images that follow are
         * copied by crt0.S with lw, so they need word alignment; 16 is the
         * block size of code_copy */
        . = ALIGN(16);
    } > DRAM

    /* the load images of .iram and .init: copied by crt0.S, then .bss */
    _noloaddram = ALIGN(16);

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

        *(.icode*);
        *(.irodata*);
        *(.idata*);
        . = ALIGN(16);
        _iramend = .;
    } > IRAM AT> DRAM
    _iramcopy = LOADADDR(.iram);

    .init :
    {
        _initstart = .;
        *(.init);
        *(.initdata);
        . = ALIGN(16);
        _initend = .;
    } > INIT AT> DRAM
    _initcopy = LOADADDR(.init);
    _relocend = LOADADDR(.init) + SIZEOF(.init);

    .bss _noloaddram (NOLOAD):
    {
         _bss_start = .;
         /* $gp (crt0.S): small data ends .data just below, small bss
          * follows, all within its +-32k reach (-G in configure) */
         _gp = .;
         *(.sbss*);
         *(.scommon*);
         *(.bss*);
         *(COMMON);
         _bss_end = .;
    } > DRAM

    .ibss (NOLOAD) :
    {
        . = ALIGN(16);
        _ibss_start = .;
        *(.ibss*);
        _ibss_end = .;
    } > IRAM

    .stack (NOLOAD):
    {
         . = ALIGN(16);
         *(.stack);
         stackbegin = .;
         . += 0x2000;
         stackend = .;
         irqstackbegin = .;
         . += 0x400;
         irqstackend = .;
    } > IRAM

    .audiobuf :
    {
        . = ALIGN(16);
        audiobuffer = .;
    } > DRAM

    audiobufend = ENDAUDIOADDR;
    codecbuf = ENDAUDIOADDR;
    pluginbuf = ENDCODECADDR;

    /DISCARD/ :
    {
        *(.MIPS.abiflags);
        *(.eh_frame);
        *(.rel.dyn);
    }
}

#ifdef HAVE_NOCROSSREFS_TO
/* nothing that stays may refer to the init code and data */
NOCROSSREFS_TO(.init .text .data .iram);
#endif

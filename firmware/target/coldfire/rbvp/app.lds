/*
 * Rockbox virtual platform (RBVP): ColdFire layout. RAM starts at
 * RBVP_COLDFIRE_RAM_BASE, and the vector table comes first, because VBR must
 * be 1 MiB aligned.
 */
#include "config.h"
#include "cpu.h"

ENTRY(start)
OUTPUT_FORMAT(elf32-m68k)
OUTPUT_ARCH(m68k)
STARTUP(target/coldfire/rbvp/crt0.o)

#ifdef BOOTLOADER
# undef PLUGIN_BUFFER_SIZE
# undef CODEC_SIZE
# define PLUGIN_BUFFER_SIZE 0
# define CODEC_SIZE 0
#endif

/* End of the audio buffer, where the codec buffer starts */
#define ENDAUDIOADDR (RBVP_DRAM_END - PLUGIN_BUFFER_SIZE - CODEC_SIZE)

/* Where the codec buffer ends, and the plugin buffer starts */
#define ENDCODECADDR (ENDAUDIOADDR + CODEC_SIZE)

#define INIT_BASE   ENDAUDIOADDR
#define INIT_SIZE   CODEC_SIZE

MEMORY
{
    DRAM : ORIGIN = RBVP_DRAM_BASE, LENGTH = RBVP_DRAM_SIZE
    INIT : ORIGIN = INIT_BASE, LENGTH = INIT_SIZE
}

SECTIONS
{
    .text :
    {
        loadaddress = .;
        _loadaddress = .;
        KEEP(*(.vectors))
        KEEP(*(.init.text))
        *(.text*)
        *(.icode*)
#ifndef HAVE_INIT_ATTR
        *(.init*)
#endif
        . = ALIGN(4);
    } > DRAM

    .rodata :
    {
        *(.rodata*)
        *(.irodata*)
        . = ALIGN(4);
    } > DRAM

    .data :
    {
        *(.data*)
        *(.idata*)
        . = ALIGN(4);
    } > DRAM

    /DISCARD/ :
    {
        *(.eh_frame)
    }

    /* RAM from here on is free once crt0 has copied .init out of it. */
    _noloaddram = ALIGN(16);

#ifdef HAVE_INIT_ATTR
    .init :
    {
        _initstart = .;
        *(.init*)
        _initend = .;
    } > INIT AT> DRAM
    _initcopy = LOADADDR(.init);
#endif

    .stack _noloaddram (NOLOAD) :
    {
        *(.stack)
        stackbegin = .;
        . += 0x2000;
        stackend = .;
    } > DRAM

    .bss (NOLOAD) :
    {
        _edata = .;
        *(.bss*)
        *(.ibss*)
        *(COMMON)
        . = ALIGN(4);
        _end = .;
    } > DRAM

    .audiobuf (NOLOAD) :
    {
        . = ALIGN(4);
        audiobuffer = .;
    } > DRAM

    audiobufend = ENDAUDIOADDR;
    codecbuf = ENDAUDIOADDR;
    pluginbuf = ENDCODECADDR;
}

/* DRAM spans all of RAM, so the linker does not see the core run into the
 * codec buffer. An overlap with .init catches it only while .init sits at
 * the start of the codec buffer; check it directly. */
ASSERT(_end <= ENDAUDIOADDR, "core does not fit below the codec buffer")

/*
 * Linker script for the QEMU MVE parity test (worklist P1.7).
 *
 * Target: QEMU's mps3-an547 (Cortex-M55, Helium/MVE), booting the ELF with
 * -kernel. The vector table must be the first thing at address 0: QEMU's
 * M-profile reset reads the initial SP and reset vector from there.
 *
 * ITCM 0x00000000 512 KiB — code, vectors, .data LMA
 * DTCM 0x20000000 512 KiB — .data, .bss, stack (top of DTCM)
 *
 * The image is freestanding (-nostdlib): the test brings its own vector
 * table, reset handler, memcpy/memset and semihosting output, so nothing
 * here depends on newlib.
 */

ENTRY(Reset_Handler)

MEMORY
{
    ITCM (rx) : ORIGIN = 0x00000000, LENGTH = 512K
    DTCM (rw) : ORIGIN = 0x20000000, LENGTH = 512K
}

SECTIONS
{
    .vectors 0x00000000 : { KEEP(*(.vectors)) } > ITCM
    .text   : { *(.text*) }   > ITCM
    .rodata : { *(.rodata*) } > ITCM
    . = ALIGN(4);
    __etext = .;

    .data : {
        __data_start__ = .;
        *(.data*)
        . = ALIGN(4);
        __data_end__ = .;
    } > DTCM AT> ITCM

    .bss (NOLOAD) : {
        __bss_start__ = .;
        *(.bss*) *(COMMON)
        . = ALIGN(4);
        __bss_end__ = .;
    } > DTCM

    . = ALIGN(8);
    __end__ = .;
    end = .;
    _end = .;
    _estack = ORIGIN(DTCM) + LENGTH(DTCM);
}

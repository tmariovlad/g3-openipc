/* SPDX-License-Identifier: MIT
 * Copied from fw/hook/cp_hook.ld of https://github.com/OpenOFDM/openofdm at commit d744b93 (v0.2.4), without its section for
 * the Goggles N3's stack.
 *
 * Code and constants: free instruction RAM of the second core after its firmware, 6912 bytes. Data: boot loader RAM.
 * The page after it is the one both cores talk through (cp_offload.h). */
ENTRY(cp_hook_idle)

MEMORY
{
    CP_ITCM (rx) : ORIGIN = 0x0006e500, LENGTH = 0x1b00
    CP_RAM  (rw) : ORIGIN = 0x611fe000, LENGTH = 4K
}

SECTIONS
{
    .text : {
        KEEP(*(.text.entry))
        *(.text .text.*)
        *(.rodata .rodata.*)
    } > CP_ITCM

    .bss (NOLOAD) : {
        *(.bss .bss.*)
        *(COMMON)
    } > CP_RAM

    /DISCARD/ : {
        *(.ARM.exidx*)
        *(.ARM.extab*)
        *(.comment)
        *(.note*)
    }
}

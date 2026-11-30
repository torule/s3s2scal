ENTRY(_start)

SECTIONS
{
    . = 0x0100;

    .text : {
        KEEP(*(.text.start))
        *(.text*)
    }

    .rodata : {
        KEEP(*(.rodata.ver_ident))
        *(.rodata*)
    }

    .data : {
        *(.data*)
    }

    .bss (NOLOAD) : {
        __bss_start = .;
        *(.bss*)
        *(COMMON)
        __bss_end = .;
    }

    /DISCARD/ : {
        *(.note*)
        *(.comment*)
        *(.eh_frame*)
    }
}

ASSERT(__bss_end <= 0xF800, "COM image + BSS exceeds safe 64 KB segment stack headroom")

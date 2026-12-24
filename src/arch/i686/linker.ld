ENTRY(_start)
SECTIONS
{
    . = 16M;                    /* above the 4..16 MiB window used for Win32 program images */
    kernel_start = .;
    .text BLOCK(4K) : ALIGN(4K)
    {
        *(.multiboot)
        *(.multiboot2)
        *(.text*)
    }
    kernel_text_end = .;
    .rodata BLOCK(4K) : ALIGN(4K)
    {
        *(.rodata*)
        . = ALIGN(8);
        drivers_start = .;          /* the kernel's driver list (devmgr.h) */
        KEEP(*(drivers))
        drivers_end = .;
    }
    .data BLOCK(4K) : ALIGN(4K) { *(.data*) }
    .bss BLOCK(4K) : ALIGN(4K)
    {
        *(COMMON)
        *(.bss*)
    }
    kernel_end = .;
    /DISCARD/ : { *(.comment) *(.note*) *(.eh_frame*) }
}

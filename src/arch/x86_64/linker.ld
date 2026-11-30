ENTRY(_start)
SECTIONS
{
    . = 16M;                    /* identity-mapped; below it: 4..16 MiB for program images */
    kernel_start = .;
    .text BLOCK(4K) : ALIGN(4K)
    {
        *(.multiboot)
        *(.multiboot2)
        *(.text*)
    }
    kernel_text_end = .;        /* WoW64: callbacks below this are the kernel's own 64-bit code */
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

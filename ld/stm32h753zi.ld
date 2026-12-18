/*
 * STM32H753ZI memory layout
 *
 *   FLASH  code and constants (cached through AXI)
 *   ITCM   audio interrupt path, deterministic
 *   DTCM   all CPU-only data, stacks and FreeRTOS heap: zero wait state
 *   D2     everything touched by a DMA, not cacheable (MPU region 1)
 *   AXI    large CPU-only buffers (web server), cacheable
 */
ENTRY(Reset_Handler)

MEMORY
{
    FLASH (rx)  : ORIGIN = 0x08000000, LENGTH = 2048K
    ITCM  (rwx) : ORIGIN = 0x00000000, LENGTH = 64K
    DTCM  (rw)  : ORIGIN = 0x20000000, LENGTH = 128K
    AXI   (rw)  : ORIGIN = 0x24000000, LENGTH = 512K
    D2    (rw)  : ORIGIN = 0x30000000, LENGTH = 288K
}

_main_stack_size = 2K; /* startup, then interrupts */
_estack = ORIGIN(DTCM) + LENGTH(DTCM);

SECTIONS
{
    .isr_vector :
    {
        KEEP(*(.isr_vector))
    } > FLASH

    .text :
    {
        . = ALIGN(4);
        *(.text .text.*)
        *(.glue_7 .glue_7t .eh_frame)
        KEEP(*(.init))
        KEEP(*(.fini))
        . = ALIGN(4);
    } > FLASH

    .rodata :
    {
        . = ALIGN(4);
        *(.rodata .rodata.*)
        . = ALIGN(4);
    } > FLASH

    .ARM.exidx :
    {
        *(.ARM.extab* .gnu.linkonce.armextab.*)
        __exidx_start = .;
        *(.ARM.exidx*)
        __exidx_end = .;
    } > FLASH

    .init_arrays :
    {
        . = ALIGN(4);
        PROVIDE_HIDDEN(__preinit_array_start = .);
        KEEP(*(.preinit_array*))
        PROVIDE_HIDDEN(__preinit_array_end = .);
        PROVIDE_HIDDEN(__init_array_start = .);
        KEEP(*(SORT(.init_array.*)))
        KEEP(*(.init_array*))
        PROVIDE_HIDDEN(__init_array_end = .);
        PROVIDE_HIDDEN(__fini_array_start = .);
        KEEP(*(SORT(.fini_array.*)))
        KEEP(*(.fini_array*))
        PROVIDE_HIDDEN(__fini_array_end = .);
        . = ALIGN(4);
    } > FLASH

    /* Offset 0x40: a null function pointer must not land on valid code */
    .itcm 0x00000040 :
    {
        _sitcm = .;
        *(.itcm_text .itcm_text.*)
        . = ALIGN(4);
        _eitcm = .;
    } > ITCM AT > FLASH
    _siitcm = LOADADDR(.itcm);

    .data :
    {
        . = ALIGN(4);
        _sdata = .;
        *(.data .data.*)
        . = ALIGN(4);
        _edata = .;
    } > DTCM AT > FLASH
    _sidata = LOADADDR(.data);

    .bss (NOLOAD) :
    {
        . = ALIGN(4);
        _sbss = .;
        __bss_start__ = .;
        *(.bss .bss.* COMMON)
        . = ALIGN(4);
        _ebss = .;
        __bss_end__ = .;
    } > DTCM

    .main_stack (NOLOAD) :
    {
        . = ALIGN(8);
        end = .;
        . += _main_stack_size;
    } > DTCM

    /* Cleared by board_init() once the D2 SRAM clocks are on */
    .dma_d2 (NOLOAD) :
    {
        . = ALIGN(32);
        _sdma = .;
        *(.dma_d2 .dma_d2.*)
        . = ALIGN(32);
        _edma = .;
    } > D2

    /* Not cleared at startup */
    .axi (NOLOAD) :
    {
        . = ALIGN(32);
        *(.axi .axi.*)
        . = ALIGN(32);
    } > AXI

    /DISCARD/ :
    {
        libc.a(*)
        libm.a(*)
        libgcc.a(*)
    }

    .ARM.attributes 0 : { *(.ARM.attributes) }
}

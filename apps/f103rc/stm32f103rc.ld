/*
 * stm32f103rc.ld - STM32F103RCT6（256KB Flash / 48KB SRAM）App 链接脚本
 *
 * App 区：FLASH 0x08006000 起 116KB；SRAM 48KB @ 0x20000000。
 * Bootloader 占 0x08000000..0x08001FFF（8KB），KV 双区 8KB×2 紧随其后，
 * 升级包区在 0x08023000（116KB）。App 启动时把 SCB->VTOR 指向 App 区基址。
 */

ENTRY(Reset_Handler)

MEMORY
{
    FLASH (rx)  : ORIGIN = 0x08006000, LENGTH = 116K
    RAM   (rwx) : ORIGIN = 0x20000000, LENGTH = 48K
}

/* 主栈（MSP）从 SRAM 顶端向下增长 */
_estack = ORIGIN(RAM) + LENGTH(RAM);

/* 给 newlib 的 _sbrk 留堆空间（固件不使用 newlib malloc），栈顶预留 768B 主栈
 * （任务上下文在 PSP，MSP 仅中断使用；F1 SRAM 紧张，压到 768B） */
_Min_Heap_Size  = 0x200;
_Min_Stack_Size = 0x300;

/* newlib 堆上限：主栈预留区之下，_sbrk 不再越过栈 */
PROVIDE ( __heap_limit = _estack - _Min_Stack_Size );

SECTIONS
{
    .isr_vector :
    {
        . = ALIGN(4);
        KEEP(*(.isr_vector))
        . = ALIGN(4);
    } > FLASH

    .text :
    {
        . = ALIGN(4);
        *(.text .text.*)
        *(.rodata .rodata.*)
        *(.glue_7 .glue_7t)
        *(.eh_frame)
        . = ALIGN(4);
        _etext  = .;
        _sidata = _etext;          /* .data 的 LMA */
    } > FLASH

    .data : AT (_sidata)
    {
        . = ALIGN(4);
        _sdata = .;
        *(.data .data.*)
        . = ALIGN(4);
        _edata = .;
    } > RAM

    .bss (NOLOAD) :
    {
        . = ALIGN(4);
        _sbss = .;
        *(.bss .bss.*)
        *(COMMON)
        . = ALIGN(4);
        _ebss = .;
    } > RAM

    /*
     * 复位不清零段：崩溃现场记录（ros_crash）放在这里，
     * HardFault/断言后复位，下次启动仍能读到现场并上报。
     * 必须位于 .bss 之后、堆栈保留区之前，且不能被 _sbrk 覆盖。
     */
    .noinit (NOLOAD) :
    {
        . = ALIGN(4);
        *(.noinit .noinit.*)
        . = ALIGN(4);
    } > RAM

    ._user_heap_stack (NOLOAD) :
    {
        . = ALIGN(8);
        PROVIDE ( end   = . );
        PROVIDE ( _end  = . );
        . = . + _Min_Heap_Size;
        . = . + _Min_Stack_Size;
        . = ALIGN(8);
    } > RAM

    /* 未使用的 newlib 元数据，避免把 C++ 异常表塞进 Flash */
    /DISCARD/ :
    {
        *(.ARM.exidx*)
        *(.ARM.extab*)
        *(.note*)
        *(.comment*)
    }

    .ARM.attributes 0 : { *(.ARM.attributes) }
}

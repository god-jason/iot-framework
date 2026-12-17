/*
 * startup_stm32f10x_hd.S - STM32F103RCT6 (High Density) GCC 启动文件
 *
 * Keil STM32F1xx_DFP 只提供 ARMASM 格式的启动文件，本文件为等价的
 * GNU as 版本，供 arm-none-eabi-gcc 使用：
 *   - 向量表位于 .isr_vector（链接脚本把它放在 App 区基址）；
 *   - Reset_Handler 完成 .data 复制、.bss 清零后调用 SystemInit() / main()；
 *   - PendSV_Handler / SysTick_Handler 由 libros-stm32-f1.a 提供弱定义，
 *     向量表引用它们会把 RTOS 移植层对象从静态库中拉入链接。
 */

.syntax unified
.cpu cortex-m3
.thumb

.global g_pfnVectors
.global Default_Handler

/* ---------------------------------------------------------------- 向量表 */
.section .isr_vector, "a", %progbits
.type g_pfnVectors, %object
g_pfnVectors:
    .word _estack                       /* 0: 主栈指针初值 */
    .word Reset_Handler                 /* 1: Reset */
    .word NMI_Handler                   /* 2: NMI */
    .word HardFault_Handler             /* 3: HardFault */
    .word MemManage_Handler             /* 4: MemManage */
    .word BusFault_Handler              /* 5: BusFault */
    .word UsageFault_Handler            /* 6: UsageFault */
    .word 0                             /* 7..10: 保留 */
    .word 0
    .word 0
    .word 0
    .word SVC_Handler                   /* 11: SVCall */
    .word DebugMon_Handler              /* 12: DebugMonitor */
    .word 0                             /* 13: 保留 */
    .word PendSV_Handler                /* 14: PendSV（RTOS 切换） */
    .word SysTick_Handler               /* 15: SysTick（RTOS tick） */
    /* STM32F10x HD 共 60 个外部中断。凡是 HAL 里已有强定义处理函数的位置
     * 都必须在这里占位，否则该中断触发后会跳进 Default_Handler 死循环，
     * 整机停摆（UART4 / USART3 / EXTI 都踩过这个坑）。 */
    .rept 6                             /* 0..5: WWDG..RCC */
    .word Default_Handler
    .endr
    .word EXTI0_IRQHandler              /* 6 */
    .word EXTI1_IRQHandler              /* 7 */
    .word EXTI2_IRQHandler              /* 8 */
    .word EXTI3_IRQHandler              /* 9 */
    .word EXTI4_IRQHandler              /* 10 */
    .rept 7                             /* 11..17: DMA1_Channel1..7 */
    .word Default_Handler
    .endr
    .word ADC1_2_IRQHandler             /* 18 */
    .rept 4                             /* 19..22: USB/CAN */
    .word Default_Handler
    .endr
    .word EXTI9_5_IRQHandler            /* 23 */
    .rept 13                            /* 24..36: TIM1..TIM4 / I2C / SPI */
    .word Default_Handler
    .endr
    .word USART1_IRQHandler             /* 37: USART1（日志/Modbus 控制台） */
    .word USART2_IRQHandler             /* 38: USART2（ML307 AT 通道） */
    .word USART3_IRQHandler             /* 39: USART3（Modbus 默认口） */
    .word EXTI15_10_IRQHandler          /* 40 */
    .rept 11                            /* 41..51 */
    .word Default_Handler
    .endr
    .word UART4_IRQHandler              /* 52: UART4（RS485） */
    .word UART5_IRQHandler              /* 53 */
    .rept 6                             /* 54..59: TIM6/7 / DMA2 */
    .word Default_Handler
    .endr
    .size g_pfnVectors, . - g_pfnVectors

/* ------------------------------------------------------------ Reset_Handler */
.section .text.Reset_Handler, "ax", %progbits
.weak Reset_Handler
.type Reset_Handler, %function
Reset_Handler:
    /* .data: FLASH(_sidata) -> RAM(_sdata.._edata) */
    ldr   r0, =_sidata
    ldr   r1, =_sdata
    ldr   r2, =_edata
    subs  r2, r2, r1
    ble   2f
1:
    ldrb  r3, [r0]
    adds  r0, #1
    strb  r3, [r1]
    adds  r1, #1
    subs  r2, #1
    bgt   1b
2:
    /* .bss 清零 */
    ldr   r0, =_sbss
    ldr   r1, =_ebss
    movs  r2, #0
3:
    cmp   r0, r1
    bge   4f
    str   r2, [r0]
    adds  r0, #4
    b     3b
4:
    bl    SystemInit
    bl    main
    b     .                             /* main 返回则停机 */
    .ltorg
    .size Reset_Handler, . - Reset_Handler

/* --------------------------------------------------------- 默认中断处理 */
.section .text.Default_Handler, "ax", %progbits
.type Default_Handler, %function
Default_Handler:
    b     .
    .size Default_Handler, . - Default_Handler

/* 只给不由 RTOS 提供的系统异常建立弱别名 */
    .weak      NMI_Handler
    .thumb_set NMI_Handler, Default_Handler
    .weak      HardFault_Handler
    .thumb_set HardFault_Handler, Default_Handler
    .weak      MemManage_Handler
    .thumb_set MemManage_Handler, Default_Handler
    .weak      BusFault_Handler
    .thumb_set BusFault_Handler, Default_Handler
    .weak      UsageFault_Handler
    .thumb_set UsageFault_Handler, Default_Handler
    .weak      DebugMon_Handler
    .thumb_set DebugMon_Handler, Default_Handler
    /* 板级可选的 USART1 接收中断（board_uart.c 提供强定义时覆盖） */
    .weak      USART1_IRQHandler
    .thumb_set USART1_IRQHandler, Default_Handler
    /* 板级可选的 USART2 接收中断（ML307 AT 通道） */
    .weak      USART2_IRQHandler
    .thumb_set USART2_IRQHandler, Default_Handler
    /* USART3 / UART4 / UART5：平台 HAL 已有强定义，这里只做兜底 */
    .weak      USART3_IRQHandler
    .thumb_set USART3_IRQHandler, Default_Handler
    .weak      UART4_IRQHandler
    .thumb_set UART4_IRQHandler, Default_Handler
    .weak      UART5_IRQHandler
    .thumb_set UART5_IRQHandler, Default_Handler
    /* 外部中断与 ADC：同样只做兜底，强定义优先 */
    .weak      EXTI0_IRQHandler
    .thumb_set EXTI0_IRQHandler, Default_Handler
    .weak      EXTI1_IRQHandler
    .thumb_set EXTI1_IRQHandler, Default_Handler
    .weak      EXTI2_IRQHandler
    .thumb_set EXTI2_IRQHandler, Default_Handler
    .weak      EXTI3_IRQHandler
    .thumb_set EXTI3_IRQHandler, Default_Handler
    .weak      EXTI4_IRQHandler
    .thumb_set EXTI4_IRQHandler, Default_Handler
    .weak      EXTI9_5_IRQHandler
    .thumb_set EXTI9_5_IRQHandler, Default_Handler
    .weak      EXTI15_10_IRQHandler
    .thumb_set EXTI15_10_IRQHandler, Default_Handler
    .weak      ADC1_2_IRQHandler
    .thumb_set ADC1_2_IRQHandler, Default_Handler
    /* SVC / PendSV / SysTick 刻意不在此定义：让向量表的未定义引用
     * 把 libros-stm32-f1.a 中的 RTOS 移植层对象拉入链接。 */

.end

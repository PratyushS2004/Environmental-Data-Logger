/*
 * HardFault handler that reports where the fault happened.
 *
 * MemManage, BusFault and UsageFault are left disabled in SHCSR, so
 * every fault escalates to HardFault and lands here. CFSR still
 * records the original cause, and HFSR.FORCED says it escalated.
 *
 * CubeMX must not generate HardFault_Handler (NVIC > Code generation,
 * "Generate IRQ handler" unchecked for Hard fault), or this file and
 * stm32f4xx_it.c both define it and the link fails.
 */
#include "stm32f4xx.h"
#include "FreeRTOS.h"
#include "task.h"

/* Word offsets in the frame the hardware pushes on exception entry.
 * With the FPU, an extended frame adds S0-S15 and FPSCR above these
 * eight words, so the offsets are the same either way. */
enum
{
    FRAME_R0 = 0, FRAME_R1, FRAME_R2, FRAME_R3,
    FRAME_R12, FRAME_LR, FRAME_PC, FRAME_XPSR
};

void HardFault_Report(const uint32_t *frame, uint32_t exc_return);

/*
 * Naked: the compiler emits no prologue, so MSP is exactly where the
 * hardware left it and LR still holds EXC_RETURN. Bit 2 of EXC_RETURN
 * says which stack the frame went to: 0 = MSP (handler code, or main()
 * before the scheduler starts), 1 = PSP (a FreeRTOS task).
 */
__attribute__((naked)) void HardFault_Handler(void)
{
    __asm volatile(
        "tst   lr, #4              \n"
        "ite   eq                  \n"
        "mrseq r0, msp             \n"
        "mrsne r0, psp             \n"
        "mov   r1, lr              \n"
        "b     HardFault_Report    \n");
}

/*
 * Output goes straight to the USART2 registers, not through HAL.
 * If a task faulted in the middle of HAL_UART_Transmit, huart2 is
 * still locked and BUSY_TX, and HAL would print nothing. No snprintf
 * either: it needs a lot of stack, and the stack may be the problem.
 */
static void fault_putc(char c)
{
    while ((USART2->SR & USART_SR_TXE) == 0U)
    {
    }
    USART2->DR = (uint8_t)c;
}

static void fault_puts(const char *s)
{
    while (*s != '\0')
    {
        fault_putc(*s++);
    }
}

static void fault_hex(const char *label, uint32_t value)
{
    static const char digits[] = "0123456789ABCDEF";

    fault_puts(label);
    fault_puts("0x");
    for (int shift = 28; shift >= 0; shift -= 4)
    {
        fault_putc(digits[(value >> shift) & 0xFU]);
    }
}

__attribute__((used)) void HardFault_Report(const uint32_t *frame,
                                            uint32_t exc_return)
{
    /* Copy the fault registers first, before anything else can fault
     * and overwrite them. */
    uint32_t cfsr  = SCB->CFSR;
    uint32_t hfsr  = SCB->HFSR;
    uint32_t mmfar = SCB->MMFAR;
    uint32_t bfar  = SCB->BFAR;

    fault_puts("\r\nHARDFAULT");
    fault_hex(" pc=", frame[FRAME_PC]);
    fault_hex(" lr=", frame[FRAME_LR]);
    fault_hex(" psr=", frame[FRAME_XPSR]);
    fault_hex(" exc=", exc_return);
    fault_puts("\r\n");
    fault_hex("cfsr=", cfsr);
    fault_hex(" hfsr=", hfsr);
    fault_hex(" mmfar=", mmfar);
    fault_hex(" bfar=", bfar);
    fault_puts("\r\n");

    /* PSP is only in use once the scheduler runs, so a PSP frame means
     * a task faulted. The name is printed last: it reads the current
     * TCB, and if that is corrupt the registers are already out. */
    if ((exc_return & 0x4U) != 0U)
    {
        fault_puts("task=");
        fault_puts(pcTaskGetName(NULL));
        fault_puts("\r\n");
    }

    for (;;)
    {
    }
}

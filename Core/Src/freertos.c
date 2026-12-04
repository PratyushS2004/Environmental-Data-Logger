/* USER CODE BEGIN Header */
/**
  ******************************************************************************
  * File Name          : freertos.c
  * Description        : Code for freertos applications
  ******************************************************************************
  * @attention
  *
  * Copyright (c) 2026 STMicroelectronics.
  * All rights reserved.
  *
  * This software is licensed under terms that can be found in the LICENSE file
  * in the root directory of this software component.
  * If no LICENSE file comes with this software, it is provided AS-IS.
  *
  ******************************************************************************
  */
/* USER CODE END Header */

/* Includes ------------------------------------------------------------------*/
#include "FreeRTOS.h"
#include "task.h"
#include "main.h"

/* Private includes ----------------------------------------------------------*/
/* USER CODE BEGIN Includes */
#include <string.h>
/* USER CODE END Includes */

/* Private typedef -----------------------------------------------------------*/
/* USER CODE BEGIN PTD */

/* USER CODE END PTD */

/* Private define ------------------------------------------------------------*/
/* USER CODE BEGIN PD */

/* USER CODE END PD */

/* Private macro -------------------------------------------------------------*/
/* USER CODE BEGIN PM */

/* USER CODE END PM */

/* Private variables ---------------------------------------------------------*/
/* USER CODE BEGIN Variables */
extern UART_HandleTypeDef huart2;
/* USER CODE END Variables */

/* Private function prototypes -----------------------------------------------*/
/* USER CODE BEGIN FunctionPrototypes */

/* USER CODE END FunctionPrototypes */

/* Hook prototypes */
void vApplicationTickHook(void);
void vApplicationStackOverflowHook(xTaskHandle xTask, signed char *pcTaskName);

/* USER CODE BEGIN 3 */
/*
 * Idle time, sampled once per tick. The hook runs inside the tick
 * interrupt before the scheduler switches, so the current task is
 * the one the tick interrupted. If that was Idle, count the tick.
 * Units are ticks (1 ms). It is a sample, not a measurement: a task
 * that runs briefly and then blocks before the next tick is never
 * seen, so short bursts of work read as idle.
 * Only this ISR writes the counter. A 32-bit aligned read is atomic
 * on the Cortex-M4, so tasks read it without a lock.
 */
volatile uint32_t idle_ticks = 0U;

void vApplicationTickHook( void )
{
    if (xTaskGetCurrentTaskHandle() == xTaskGetIdleTaskHandle())
    {
        idle_ticks++;
    }
}
/* USER CODE END 3 */

/* USER CODE BEGIN 4 */
void vApplicationStackOverflowHook(xTaskHandle xTask, signed char *pcTaskName)
{
   /* Run time stack overflow checking is performed if
   configCHECK_FOR_STACK_OVERFLOW is defined to 1 or 2. This hook function is
   called if a stack overflow is detected. */
   __disable_irq();
   const char *message = "\r\nSTACK OVERFLOW task=";
   HAL_UART_Transmit(&huart2,
                 (uint8_t *)message,
                 (uint16_t)strlen(message),
                 HAL_MAX_DELAY);
  
  HAL_UART_Transmit(&huart2,
                 (uint8_t *)pcTaskName,
                 (uint16_t)strlen((const char *)pcTaskName),
                 HAL_MAX_DELAY);
  
  const char *line = "\r\n";
  HAL_UART_Transmit(&huart2,
                 (uint8_t *)line,
                 (uint16_t)strlen(line),
                 HAL_MAX_DELAY);
  while(1){ }
}
/* USER CODE END 4 */

/* Private application code --------------------------------------------------*/
/* USER CODE BEGIN Application */

/* USER CODE END Application */


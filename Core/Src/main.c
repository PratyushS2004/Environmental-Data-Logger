/* USER CODE BEGIN Header */
/**
  ******************************************************************************
  * @file           : main.c
  * @brief          : Main program body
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
#include "main.h"
#include "cmsis_os.h"
/* Private includes ----------------------------------------------------------*/
/* USER CODE BEGIN Includes */
#include "cmsis_os2.h"
#include "flash_layout.h"
#include "portmacro.h"
#include "recovery_scan.h"
#include "sensor_record.h"
#include "stream_buffer.h"
#include <stddef.h>
#include <stdint.h>
/* USER CODE END Includes */

/* Private typedef -----------------------------------------------------------*/
/* USER CODE BEGIN PTD */

/* USER CODE END PTD */

/* Private define ------------------------------------------------------------*/
/* USER CODE BEGIN PD */
#define PROVISION_LOG 0
/* USER CODE END PD */

/* Private macro -------------------------------------------------------------*/

/* USER CODE BEGIN PM */

/* USER CODE END PM */

/* Private variables ---------------------------------------------------------*/

CRC_HandleTypeDef hcrc;

I2C_HandleTypeDef hi2c1;

SPI_HandleTypeDef hspi1;
DMA_HandleTypeDef hdma_spi1_tx;

UART_HandleTypeDef huart2;

/* Definitions for SensorTask */
osThreadId_t SensorTaskHandle;
const osThreadAttr_t SensorTask_attributes = {
  .name = "SensorTask",
  .stack_size = 512 * 4,
  .priority = (osPriority_t) osPriorityAboveNormal,
};
/* Definitions for StorageTask */
osThreadId_t StorageTaskHandle;
const osThreadAttr_t StorageTask_attributes = {
  .name = "StorageTask",
  .stack_size = 256 * 4,
  .priority = (osPriority_t) osPriorityNormal,
};
/* Definitions for CommandTask */
osThreadId_t CommandTaskHandle;
const osThreadAttr_t CommandTask_attributes = {
  .name = "CommandTask",
  .stack_size = 512 * 4,
  .priority = (osPriority_t) osPriorityBelowNormal,
};
/* Definitions for recordQueue */
osMessageQueueId_t recordQueueHandle;
const osMessageQueueAttr_t recordQueue_attributes = {
  .name = "recordQueue"
};
/* Definitions for uartMutex */
osMutexId_t uartMutexHandle;
const osMutexAttr_t uartMutex_attributes = {
  .name = "uartMutex"
};
/* Definitions for spiMutex */
osMutexId_t spiMutexHandle;
const osMutexAttr_t spiMutex_attributes = {
  .name = "spiMutex"
};
/* USER CODE BEGIN PV */
static ScanResult recovery_result;
static BME280_Calibration calibration;
static uint32_t append_slot;
/* UART RX stream: ISR writes rx_byte into streambuf; CommandTask drains it.
 * Counters are monotonic (written only by the USART2 ISR) so tasks can read
 * them without a read-modify-write race. */
StreamBufferHandle_t streambuf;
static uint8_t rx_byte;
static volatile uint32_t overrun_count;
static volatile uint32_t drop_count;
static volatile uint32_t next_seq;
static volatile uint32_t dropped = 0; 
/* USER CODE END PV */

/* Private function prototypes -----------------------------------------------*/
void SystemClock_Config(void);
static void MX_GPIO_Init(void);
static void MX_DMA_Init(void);
static void MX_I2C1_Init(void);
static void MX_SPI1_Init(void);
static void MX_USART2_UART_Init(void);
static void MX_CRC_Init(void);
void StartSensorTask(void *argument);
void StartStorageTask(void *argument);
void StartCommandTask(void *argument);

/* USER CODE BEGIN PFP */

/* USER CODE END PFP */

/* Private user code ---------------------------------------------------------*/
/* USER CODE BEGIN 0 */
static void Test_Print(const char *message)
{
    if(uartMutexHandle != NULL){
        osMutexAcquire(uartMutexHandle, osWaitForever);
        HAL_UART_Transmit(&huart2,
                 (uint8_t *)message,
                 (uint16_t)strlen(message),
                 HAL_MAX_DELAY);
        osMutexRelease(uartMutexHandle);         
    }else{
        HAL_UART_Transmit(&huart2,
                 (uint8_t *)message,
                 (uint16_t)strlen(message),
                 HAL_MAX_DELAY);
    }

}

#define PROVISION_LOG_BASE          FLASH_LOG_BASE_ADDRESS
#define PROVISION_LOG_SIZE          FLASH_LOG_SIZE_BYTES
#define PROVISION_SECTOR_SIZE       W25Q64_SECTOR_SIZE
#define PROVISION_SECTOR_COUNT      \
    (PROVISION_LOG_SIZE / PROVISION_SECTOR_SIZE)

#define PROVISION_VERIFY_CHUNK_SIZE 256U

_Static_assert(
    (PROVISION_LOG_SIZE % W25Q64_SECTOR_SIZE) == 0U,
    "Log size must contain whole flash sectors"
);

_Static_assert(
    PROVISION_LOG_BASE % W25Q64_SECTOR_SIZE == 0U,
    "Log base must be sector-aligned"
);

_Static_assert(
    PROVISION_LOG_BASE + PROVISION_LOG_SIZE ==
        FLASH_LOG_END_ADDRESS,
    "Provisioning region must match the approved log layout"
);

static void Test_PrintHex32(uint32_t value)
{
    static const char hex[] = "0123456789ABCDEF";
    char output[8];

    for (uint32_t i = 0; i < 8U; i++)
    {
        uint32_t shift = 28U - (i * 4U);
        output[i] = hex[(value >> shift) & 0x0FU];
    }

    HAL_UART_Transmit(&huart2,
                      (uint8_t *)output,
                      sizeof(output),
                      HAL_MAX_DELAY);
}

#if PROVISION_LOG
static void Test_PrintHexByte(uint8_t value)
{
    const char hex[] = "0123456789ABCDEF";
    char text[3];

    text[0] = hex[(value >> 4) & 0x0F];
    text[1] = hex[value & 0x0F];
    text[2] = '\0';

    Test_Print(text);
}

static HAL_StatusTypeDef ProvisionLog(void)
{
    uint8_t buffer[PROVISION_VERIFY_CHUNK_SIZE];

    Test_Print("PROVISION START base=0x");
    Test_PrintHex32(PROVISION_LOG_BASE);
    Test_Print(" size=0x");
    Test_PrintHex32(PROVISION_LOG_SIZE);
    Test_Print(" sectors=0x");
    Test_PrintHex32(PROVISION_SECTOR_COUNT);
    Test_Print("\r\n");

    for (uint32_t sector = 0;
         sector < PROVISION_SECTOR_COUNT;
         sector++)
    {
        uint32_t sector_address =
            PROVISION_LOG_BASE + (sector * PROVISION_SECTOR_SIZE);

        /* Erase this sector. */
        HAL_StatusTypeDef status =
            Flash_SectorErase(sector_address, &hspi1);

        if (status != HAL_OK)
        {
            Test_Print("PROVISION ERASE FAIL sector=0x");
            Test_PrintHex32(sector);
            Test_Print(" addr=0x");
            Test_PrintHex32(sector_address);
            Test_Print(" status=0x");
            Test_PrintHexByte((uint8_t)status);
            Test_Print("\r\n");

            return status;
        }

        Test_Print("PROVISION ERASE sector=0x");
        Test_PrintHex32(sector);
        Test_Print(" addr=0x");
        Test_PrintHex32(sector_address);
        Test_Print(" OK\r\n");

        /* Verify every byte in the sector. */
        for (uint32_t offset = 0;
             offset < PROVISION_SECTOR_SIZE;
             offset += PROVISION_VERIFY_CHUNK_SIZE)
        {
            uint32_t address = sector_address + offset;

            status = Flash_Read(address,
                                buffer,
                                (uint16_t)sizeof(buffer),
                                &hspi1);

            if (status != HAL_OK)
            {
                Test_Print("PROVISION READ FAIL sector=0x");
                Test_PrintHex32(sector);
                Test_Print(" addr=0x");
                Test_PrintHex32(address);
                Test_Print(" status=0x");
                Test_PrintHexByte((uint8_t)status);
                Test_Print("\r\n");

                return status;
            }

            for (uint32_t i = 0; i < sizeof(buffer); i++)
            {
                if (buffer[i] != 0xFFU)
                {
                    Test_Print("PROVISION VERIFY FAIL sector=0x");
                    Test_PrintHex32(sector);
                    Test_Print(" addr=0x");
                    Test_PrintHex32(address + i);
                    Test_Print(" expected=0xFF actual=0x");
                    Test_PrintHexByte(buffer[i]);
                    Test_Print("\r\n");

                    return HAL_ERROR;
                }
            }
        }

        Test_Print("PROVISION VERIFY sector=0x");
        Test_PrintHex32(sector);
        Test_Print(" addr=0x");
        Test_PrintHex32(sector_address);
        Test_Print(" OK\r\n");
    }

    Test_Print("PROVISION COMPLETE bytes_verified=16384\r\n");

    return HAL_OK;
}
#endif

static const char *RecoveryStatusName(ScanStatus status)
{
    switch (status)
    {
        case SCAN_OK:
            return "SCAN_OK";

        case SCAN_NO_BLANK:
            return "SCAN_NO_BLANK";

        case SCAN_IO_ERROR:
            return "SCAN_IO_ERROR";

        case SCAN_BAD_ARGUMENT:
            return "SCAN_BAD_ARGUMENT";

        default:
            return "UNKNOWN";
    }
}

static ScanReadStatus Recovery_FlashRead(
    void *context,
    uint32_t address,
    uint8_t *buffer,
    uint32_t length)
{
    SPI_HandleTypeDef *hspi = (SPI_HandleTypeDef *)context;

    if (hspi == NULL ||
        buffer == NULL ||
        length == 0U ||
        length > UINT16_MAX)
    {
        return SCAN_READ_FAILED;
    }

    if (Flash_Read(address,
                   buffer,
                   (uint16_t)length,
                   hspi) != HAL_OK)
    {
        return SCAN_READ_FAILED;
    }

    return SCAN_READ_OK;
}

static HAL_StatusTypeDef Logger_AppendRecord(
    uint32_t slot,
    const SensorRecord *record,
    SPI_HandleTypeDef *hspi
  );


static HAL_StatusTypeDef Logger_AppendRecord(
    uint32_t slot,
    const SensorRecord *record,
    SPI_HandleTypeDef *hspi)
{
    uint8_t existing[SENSOR_RECORD_SIZE_BYTES];
    uint8_t readback[SENSOR_RECORD_SIZE_BYTES];
    const uint8_t *record_bytes;
    uint32_t address;
    HAL_StatusTypeDef status;

    if (record == NULL || hspi == NULL ||
        slot >= FLASH_LOG_SLOT_COUNT)
    {
        return HAL_ERROR;
    }

    address = FLASH_LOG_BASE_ADDRESS +
              slot * SENSOR_RECORD_SIZE_BYTES;

    /*
     * Never program a slot unless the entire destination is erased.
     */
    status = Flash_Read(
        address,
        existing,
        SENSOR_RECORD_SIZE_BYTES,
        hspi);

    if (status != HAL_OK)
    {
        Test_Print("APPEND ERROR: DESTINATION READ\r\n");
        return status;
    }

    for (uint32_t i = 0U; i < SENSOR_RECORD_SIZE_BYTES; i++)
    {
        if (existing[i] != 0xFFU)
        {
            Test_Print("APPEND ERROR: DESTINATION NOT BLANK\r\n");
            return HAL_ERROR;
        }
    }

    /*
     * SensorRecord is statically checked to be exactly 16 bytes.
     * Program once only; an error can leave the slot uncertain.
     */
    record_bytes = (const uint8_t *)record;

    status = Flash_PageProgram(
        address,
        record_bytes,
        SENSOR_RECORD_SIZE_BYTES,
        hspi);

    if (status != HAL_OK)
    {
        Test_Print("APPEND ERROR: PAGE PROGRAM\r\n");
        return status;
    }

    /*
     * Verify using a separate buffer. Do not trust a successful
     * PageProgram return as proof that the record is valid.
     */
    status = Flash_Read(
        address,
        readback,
        SENSOR_RECORD_SIZE_BYTES,
        hspi);

    if (status != HAL_OK)
    {
        Test_Print("APPEND ERROR: READBACK\r\n");
        return status;
    }

    /*
     * The record arrived with a CRC computed by SensorRecord_Build,
     * so a byte-exact readback implies a valid CRC. No CRC is
     * recomputed here; this keeps the CRC peripheral used by a
     * single task once the scheduler runs.
     */
    if (memcmp(readback, record_bytes, SENSOR_RECORD_SIZE_BYTES) != 0)
    {
        Test_Print("APPEND ERROR: READBACK MISMATCH\r\n");
        return HAL_ERROR;
    }

    Test_Print("APPEND VERIFIED slot=0x");
    Test_PrintHex32(slot);
    Test_Print(" seq=0x");
    Test_PrintHex32(record->seq);
    Test_Print("\r\n");

    return HAL_OK;
}

/* USER CODE END 0 */

/**
  * @brief  The application entry point.
  * @retval int
  */
int main(void)
{

  /* USER CODE BEGIN 1 */

  /* USER CODE END 1 */

  /* MCU Configuration--------------------------------------------------------*/

  /* Reset of all peripherals, Initializes the Flash interface and the Systick. */
  HAL_Init();

  /* USER CODE BEGIN Init */

  /* USER CODE END Init */

  /* Configure the system clock */
  SystemClock_Config();

  /* USER CODE BEGIN SysInit */

  /* USER CODE END SysInit */

  /* Initialize all configured peripherals */
  MX_GPIO_Init();
  MX_DMA_Init();
  MX_I2C1_Init();
  MX_SPI1_Init();
  MX_USART2_UART_Init();
  MX_CRC_Init();
  /* USER CODE BEGIN 2 */
  __HAL_SPI_ENABLE(&hspi1);   /* drive SCK to Mode 0 idle low before CS is ever asserted */
  
    #if PROVISION_LOG

    if (ProvisionLog() == HAL_OK)
    {
        Test_Print(
            "PROVISION HALTED. FLASH NORMAL BUILD.\r\n");
    }
    else
    {
        Test_Print(
            "PROVISION HALTED. FAILURE REPORTED ABOVE.\r\n");
    }

    while (1)
    {
    }

  #endif

    /* RECOVERY_SCAN */

  ScanConfig recovery_config = {
      .read = Recovery_FlashRead,
      .classify = SensorRecord_Classify,
      .context = &hspi1,
      .base_address = FLASH_LOG_BASE_ADDRESS,
      .slot_count = FLASH_LOG_SLOT_COUNT,
      .slots_per_sector = FLASH_LOG_SLOTS_PER_SECTOR
  };

  uint32_t recovery_start = HAL_GetTick();

  ScanStatus recovery_status =
      RecoveryScan(&recovery_config, &recovery_result);

  uint32_t recovery_elapsed =
      HAL_GetTick() - recovery_start;

  Test_Print("RECOVERY status=");
  Test_Print(RecoveryStatusName(recovery_status));

  Test_Print(" append_slot=0x");
  Test_PrintHex32(recovery_result.append_slot);

  Test_Print(" next_seq=0x");
  Test_PrintHex32(recovery_result.next_seq);

  Test_Print(" erase_sector=0x");
  Test_PrintHex32(recovery_result.erase_sector);

  Test_Print(" elapsed_ticks=0x");
  Test_PrintHex32(recovery_elapsed);

  Test_Print("\r\n");

  switch (recovery_status)
  {
      case SCAN_OK:
          if (recovery_result.append_slot < FLASH_LOG_SLOT_COUNT)
          {
              Test_Print(
                  "RECOVERY READY. LOGGER STARTING.\r\n");
          }
          else
          {
              Test_Print(
                  "RECOVERY FAULT. INVALID APPEND SLOT.\r\n");
          }
          break;

      case SCAN_NO_BLANK:
          Test_Print(
              "RECOVERY NO BLANK SLOT. WRITES DISABLED.\r\n");
          break;

      case SCAN_IO_ERROR:
          Test_Print(
              "RECOVERY IO FAULT. WRITES DISABLED.\r\n");
          break;

      case SCAN_BAD_ARGUMENT:
      default:
          Test_Print(
              "RECOVERY CONFIG FAULT. WRITES DISABLED.\r\n");
          break;
  }


/*
 * Continuous logger.
 * Recovery must succeed before any sensor or storage activity.
 */
if ((recovery_status == SCAN_OK) &&
    (recovery_result.append_slot < FLASH_LOG_SLOT_COUNT))
{
    uint8_t calib_1[Block_1_Length];
    uint8_t calib_2[Block_2_Length];

    HAL_StatusTypeDef sensor_status;
    append_slot = recovery_result.append_slot;

    /*
     * Boot erase. A reset can land in the middle of an erase-ahead,
     * leaving that sector half erased. The scan cannot tell a half
     * erased sector from a good one, so erase it again every boot.
     * This runs before osKernelInitialize: HAL_GetTick (TIM6) still
     * works here, and Flash_WaitBusy depends on it.
     */
    if (recovery_result.erase_sector >=
        (FLASH_LOG_SLOT_COUNT / FLASH_LOG_SLOTS_PER_SECTOR))
    {
        Test_Print("BOOT ERASE FAULT. INVALID SECTOR. LOGGER STOPPED.\r\n");
        while (1) { HAL_Delay(1000); }
    }

    uint32_t erase_address = FLASH_LOG_BASE_ADDRESS +
        (recovery_result.erase_sector * W25Q64_SECTOR_SIZE);

    uint32_t erase_start = HAL_GetTick();

    HAL_StatusTypeDef erase_status =
        Flash_SectorErase(erase_address, &hspi1);

    uint32_t erase_elapsed = HAL_GetTick() - erase_start;

    Test_Print("BOOT ERASE address=0x");
    Test_PrintHex32(erase_address);
    Test_Print(" status=0x");
    Test_PrintHex32((uint32_t)erase_status);
    Test_Print(" elapsed_ticks=0x");
    Test_PrintHex32(erase_elapsed);
    Test_Print("\r\n");

    if (erase_status != HAL_OK)
    {
        Test_Print("BOOT ERASE FAULT. LOGGER STOPPED.\r\n");
        while (1) { HAL_Delay(1000); }
    }

    sensor_status = BME280_Configure(&hi2c1);

    if (sensor_status != HAL_OK)
    {
        Test_Print("SENSOR ERROR: CONFIGURE. LOGGER STOPPED.\r\n");
        while (1) { HAL_Delay(1000); }
    }

    sensor_status = BME280_ReadCalibration(
        &hi2c1, calib_1, calib_2);

    if (sensor_status != HAL_OK)
    {
        Test_Print("SENSOR ERROR: CALIBRATION. LOGGER STOPPED.\r\n");
        while (1) { HAL_Delay(1000); }
    }

    BME280_ParseCalibration(
        calib_1, calib_2, &calibration);

    Test_Print("LOGGER STARTED period_ms=0x000000FA\r\n");
}else{
    while(1){}; //Recovery failed. Don't continue.
}
  /* USER CODE END 2 */

  /* Init scheduler */
  osKernelInitialize();
  /* Create the mutex(es) */
  /* creation of uartMutex */
  uartMutexHandle = osMutexNew(&uartMutex_attributes);

  /* creation of spiMutex */
  spiMutexHandle = osMutexNew(&spiMutex_attributes);

  /* USER CODE BEGIN RTOS_MUTEX */
  /* add mutexes, ... */
  /* USER CODE END RTOS_MUTEX */

  /* USER CODE BEGIN RTOS_SEMAPHORES */
  /* add semaphores, ... */
  /* USER CODE END RTOS_SEMAPHORES */

  /* USER CODE BEGIN RTOS_TIMERS */
  /* start timers, add new ones, ... */
  /* USER CODE END RTOS_TIMERS */

  /* Create the queue(s) */
  /* creation of recordQueue */
  recordQueueHandle = osMessageQueueNew (4, sizeof(SensorRecord), &recordQueue_attributes);

  /* USER CODE BEGIN RTOS_QUEUES */
  /* 140 B covers ~12 ms at 115200 baud (~11.5 B/ms); trigger level 1 wakes
   * CommandTask as soon as a single byte arrives. */
  streambuf = xStreamBufferCreate(140, 1);
  /* add queues, ... */
  /* USER CODE END RTOS_QUEUES */

  /* Create the thread(s) */
  /* creation of SensorTask */
  SensorTaskHandle = osThreadNew(StartSensorTask, NULL, &SensorTask_attributes);

  /* creation of StorageTask */
  StorageTaskHandle = osThreadNew(StartStorageTask, NULL, &StorageTask_attributes);

  /* creation of CommandTask */
  CommandTaskHandle = osThreadNew(StartCommandTask, NULL, &CommandTask_attributes);

  /* USER CODE BEGIN RTOS_THREADS */
  /*
   * Every object above comes from the FreeRTOS heap. If the heap
   * runs out, osMutexNew / osMessageQueueNew / osThreadNew return
   * NULL and nothing else reports it: a missing task simply never
   * runs. Check them all before starting the scheduler.
   */
  if (uartMutexHandle == NULL || spiMutexHandle == NULL ||
      recordQueueHandle == NULL || SensorTaskHandle == NULL ||
      StorageTaskHandle == NULL || CommandTaskHandle == NULL ||  
      streambuf == NULL) 
  {
      Test_Print("RTOS CREATE FAILED. HEAP TOO SMALL? HALTED.\r\n");
      while (1) { }
  }
  /* USER CODE END RTOS_THREADS */

  /* USER CODE BEGIN RTOS_EVENTS */
  /* add events, ... */
  /* USER CODE END RTOS_EVENTS */

  /* Initialize USER push-button, will be used to trigger an interrupt each time it's pressed.*/
  BSP_PB_Init(BUTTON_USER, BUTTON_MODE_EXTI);

  /* Start scheduler */
  osKernelStart();

  /* We should never get here as control is now taken by the scheduler */

  /* Infinite loop */
  /* USER CODE BEGIN WHILE */
  while (1)
  {

    /* USER CODE END WHILE */

    /* USER CODE BEGIN 3 */
  }
  /* USER CODE END 3 */
}

/**
  * @brief System Clock Configuration
  * @retval None
  */
void SystemClock_Config(void)
{
  RCC_OscInitTypeDef RCC_OscInitStruct = {0};
  RCC_ClkInitTypeDef RCC_ClkInitStruct = {0};

  /** Configure the main internal regulator output voltage
  */
  __HAL_RCC_PWR_CLK_ENABLE();
  __HAL_PWR_VOLTAGESCALING_CONFIG(PWR_REGULATOR_VOLTAGE_SCALE3);

  /** Initializes the RCC Oscillators according to the specified parameters
  * in the RCC_OscInitTypeDef structure.
  */
  RCC_OscInitStruct.OscillatorType = RCC_OSCILLATORTYPE_HSI;
  RCC_OscInitStruct.HSIState = RCC_HSI_ON;
  RCC_OscInitStruct.HSICalibrationValue = RCC_HSICALIBRATION_DEFAULT;
  RCC_OscInitStruct.PLL.PLLState = RCC_PLL_ON;
  RCC_OscInitStruct.PLL.PLLSource = RCC_PLLSOURCE_HSI;
  RCC_OscInitStruct.PLL.PLLM = 16;
  RCC_OscInitStruct.PLL.PLLN = 336;
  RCC_OscInitStruct.PLL.PLLP = RCC_PLLP_DIV4;
  RCC_OscInitStruct.PLL.PLLQ = 2;
  RCC_OscInitStruct.PLL.PLLR = 2;
  if (HAL_RCC_OscConfig(&RCC_OscInitStruct) != HAL_OK)
  {
    Error_Handler();
  }

  /** Initializes the CPU, AHB and APB buses clocks
  */
  RCC_ClkInitStruct.ClockType = RCC_CLOCKTYPE_HCLK|RCC_CLOCKTYPE_SYSCLK
                              |RCC_CLOCKTYPE_PCLK1|RCC_CLOCKTYPE_PCLK2;
  RCC_ClkInitStruct.SYSCLKSource = RCC_SYSCLKSOURCE_PLLCLK;
  RCC_ClkInitStruct.AHBCLKDivider = RCC_SYSCLK_DIV1;
  RCC_ClkInitStruct.APB1CLKDivider = RCC_HCLK_DIV2;
  RCC_ClkInitStruct.APB2CLKDivider = RCC_HCLK_DIV1;

  if (HAL_RCC_ClockConfig(&RCC_ClkInitStruct, FLASH_LATENCY_2) != HAL_OK)
  {
    Error_Handler();
  }
}

/**
  * @brief CRC Initialization Function
  * @param None
  * @retval None
  */
static void MX_CRC_Init(void)
{

  /* USER CODE BEGIN CRC_Init 0 */

  /* USER CODE END CRC_Init 0 */

  /* USER CODE BEGIN CRC_Init 1 */

  /* USER CODE END CRC_Init 1 */
  hcrc.Instance = CRC;
  if (HAL_CRC_Init(&hcrc) != HAL_OK)
  {
    Error_Handler();
  }
  /* USER CODE BEGIN CRC_Init 2 */

  /* USER CODE END CRC_Init 2 */

}

/**
  * @brief I2C1 Initialization Function
  * @param None
  * @retval None
  */
static void MX_I2C1_Init(void)
{

  /* USER CODE BEGIN I2C1_Init 0 */

  /* USER CODE END I2C1_Init 0 */

  /* USER CODE BEGIN I2C1_Init 1 */

  /* USER CODE END I2C1_Init 1 */
  hi2c1.Instance = I2C1;
  hi2c1.Init.ClockSpeed = 100000;
  hi2c1.Init.DutyCycle = I2C_DUTYCYCLE_2;
  hi2c1.Init.OwnAddress1 = 0;
  hi2c1.Init.AddressingMode = I2C_ADDRESSINGMODE_7BIT;
  hi2c1.Init.DualAddressMode = I2C_DUALADDRESS_DISABLE;
  hi2c1.Init.OwnAddress2 = 0;
  hi2c1.Init.GeneralCallMode = I2C_GENERALCALL_DISABLE;
  hi2c1.Init.NoStretchMode = I2C_NOSTRETCH_DISABLE;
  if (HAL_I2C_Init(&hi2c1) != HAL_OK)
  {
    Error_Handler();
  }
  /* USER CODE BEGIN I2C1_Init 2 */

  /* USER CODE END I2C1_Init 2 */

}

/**
  * @brief SPI1 Initialization Function
  * @param None
  * @retval None
  */
static void MX_SPI1_Init(void)
{

  /* USER CODE BEGIN SPI1_Init 0 */

  /* USER CODE END SPI1_Init 0 */

  /* USER CODE BEGIN SPI1_Init 1 */

  /* USER CODE END SPI1_Init 1 */
  /* SPI1 parameter configuration*/
  hspi1.Instance = SPI1;
  hspi1.Init.Mode = SPI_MODE_MASTER;
  hspi1.Init.Direction = SPI_DIRECTION_2LINES;
  hspi1.Init.DataSize = SPI_DATASIZE_8BIT;
  hspi1.Init.CLKPolarity = SPI_POLARITY_LOW;
  hspi1.Init.CLKPhase = SPI_PHASE_1EDGE;
  hspi1.Init.NSS = SPI_NSS_SOFT;
  hspi1.Init.BaudRatePrescaler = SPI_BAUDRATEPRESCALER_32;
  hspi1.Init.FirstBit = SPI_FIRSTBIT_MSB;
  hspi1.Init.TIMode = SPI_TIMODE_DISABLE;
  hspi1.Init.CRCCalculation = SPI_CRCCALCULATION_DISABLE;
  hspi1.Init.CRCPolynomial = 10;
  if (HAL_SPI_Init(&hspi1) != HAL_OK)
  {
    Error_Handler();
  }
  /* USER CODE BEGIN SPI1_Init 2 */

  /* USER CODE END SPI1_Init 2 */

}

/**
  * @brief USART2 Initialization Function
  * @param None
  * @retval None
  */
static void MX_USART2_UART_Init(void)
{

  /* USER CODE BEGIN USART2_Init 0 */

  /* USER CODE END USART2_Init 0 */

  /* USER CODE BEGIN USART2_Init 1 */

  /* USER CODE END USART2_Init 1 */
  huart2.Instance = USART2;
  huart2.Init.BaudRate = 115200;
  huart2.Init.WordLength = UART_WORDLENGTH_8B;
  huart2.Init.StopBits = UART_STOPBITS_1;
  huart2.Init.Parity = UART_PARITY_NONE;
  huart2.Init.Mode = UART_MODE_TX_RX;
  huart2.Init.HwFlowCtl = UART_HWCONTROL_NONE;
  huart2.Init.OverSampling = UART_OVERSAMPLING_16;
  if (HAL_UART_Init(&huart2) != HAL_OK)
  {
    Error_Handler();
  }
  /* USER CODE BEGIN USART2_Init 2 */

  /* USER CODE END USART2_Init 2 */

}

/**
  * Enable DMA controller clock
  */
static void MX_DMA_Init(void)
{

  /* DMA controller clock enable */
  __HAL_RCC_DMA2_CLK_ENABLE();

  /* DMA interrupt init */
  /* DMA2_Stream3_IRQn interrupt configuration */
  HAL_NVIC_SetPriority(DMA2_Stream3_IRQn, 6, 0);
  HAL_NVIC_EnableIRQ(DMA2_Stream3_IRQn);

}

/**
  * @brief GPIO Initialization Function
  * @param None
  * @retval None
  */
static void MX_GPIO_Init(void)
{
  GPIO_InitTypeDef GPIO_InitStruct = {0};
  /* USER CODE BEGIN MX_GPIO_Init_1 */

  /* USER CODE END MX_GPIO_Init_1 */

  /* GPIO Ports Clock Enable */
  __HAL_RCC_GPIOC_CLK_ENABLE();
  __HAL_RCC_GPIOH_CLK_ENABLE();
  __HAL_RCC_GPIOA_CLK_ENABLE();
  __HAL_RCC_GPIOB_CLK_ENABLE();

  /*Configure GPIO pin Output Level */
  HAL_GPIO_WritePin(GPIOB, GPIO_PIN_6, GPIO_PIN_SET);

  /*Configure GPIO pin : PB6 */
  GPIO_InitStruct.Pin = GPIO_PIN_6;
  GPIO_InitStruct.Mode = GPIO_MODE_OUTPUT_PP;
  GPIO_InitStruct.Pull = GPIO_NOPULL;
  GPIO_InitStruct.Speed = GPIO_SPEED_FREQ_LOW;
  HAL_GPIO_Init(GPIOB, &GPIO_InitStruct);

  /* USER CODE BEGIN MX_GPIO_Init_2 */

  /* USER CODE END MX_GPIO_Init_2 */
}

/* USER CODE BEGIN 4 */
/*
 * Overrides the driver's weak Flash_Yield. While a task waits on
 * the flash (erase ~50 ms), sleep one tick between status polls
 * so lower-priority tasks and Idle get the CPU. Before
 * osKernelStart (boot erase in main) there is no task to block,
 * so fall back to plain polling.
 */
void Flash_Yield(void)
{
    if (xTaskGetSchedulerState() == taskSCHEDULER_RUNNING)
    {
        vTaskDelay(1);
    }
}

/*
 * Overrides the BME280 driver's weak BME280_Yield. While SensorTask
 * waits for a forced measurement (up to 9.3 ms), sleep one tick
 * between status polls instead of HAL_Delay's busy-wait, so Idle
 * and StorageTask get the CPU. Before osKernelStart, keep the
 * driver's ~1 ms delay.
 */
void BME280_Yield(void)
{
    if (xTaskGetSchedulerState() == taskSCHEDULER_RUNNING)
    {
        vTaskDelay(1);
    }
    else
    {
        HAL_Delay(1);
    }
}

/*
 * Overrides sensor_record.c's weak CRC_Lock/CRC_Unlock hooks.
 * Once the scheduler runs, SensorTask and CommandTask (during dump)
 * can both call HAL_CRC_Calculate, which resets CRC->DR without
 * locking. A short critical section prevents preemption during the
 * 3-word calculation without adding a mutex. Before osKernelStart
 * there is no preemption and taskENTER_CRITICAL would mask TIM6.
 */
void CRC_Lock(void)
{
    if (xTaskGetSchedulerState() == taskSCHEDULER_RUNNING)
    {
        taskENTER_CRITICAL();
    }
}

void CRC_Unlock(void)
{
    if (xTaskGetSchedulerState() == taskSCHEDULER_RUNNING)
    {
        taskEXIT_CRITICAL();
    }
}

static TaskHandle_t volatile flash_dma_waiter = NULL;

void Flash_TxBegin(void)
{
    if (xTaskGetSchedulerState() == taskSCHEDULER_RUNNING)
    {
        ulTaskNotifyTake(pdTRUE, 0);

        flash_dma_waiter = xTaskGetCurrentTaskHandle();
    }
    
}

HAL_StatusTypeDef Flash_TxWait(SPI_HandleTypeDef *handler, uint32_t timeout_ms)
{
    if(flash_dma_waiter == NULL){
        return Flash_TxPoll(handler, timeout_ms);
    }

    uint32_t notified = ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(timeout_ms));
    flash_dma_waiter = NULL;
 
    if(notified == 0){
        return HAL_TIMEOUT;
    }

    return HAL_OK;

}

void HAL_SPI_TxCpltCallback(SPI_HandleTypeDef *hspi){
    if(hspi->Instance == SPI1 && flash_dma_waiter != NULL){
        BaseType_t woken = pdFALSE;
        vTaskNotifyGiveFromISR(flash_dma_waiter, &woken);
        flash_dma_waiter = NULL;
        portYIELD_FROM_ISR(woken);
    }
}

void HAL_SPI_ErrorCallback(SPI_HandleTypeDef *hspi){
    if(hspi->Instance == SPI1 && flash_dma_waiter != NULL){
        BaseType_t woken = pdFALSE;
        vTaskNotifyGiveFromISR(flash_dma_waiter, &woken);
        flash_dma_waiter = NULL;
        portYIELD_FROM_ISR(woken);
    }
}

void HAL_UART_RxCpltCallback(UART_HandleTypeDef *huart){
    if(huart->Instance == USART2){
        BaseType_t woken = pdFALSE;
        /* Queue rx_byte before re-arming so the next byte cannot overwrite it. */
        if(xStreamBufferSendFromISR(streambuf, &rx_byte, 1, &woken) == 0){
            drop_count++;
        }
        /* Skip re-arming when an error is pending: UART_Start_Receive_IT resets
         * ErrorCode to NONE, which would hide ORE from HAL_UART_ErrorCallback. */
        if (huart->ErrorCode == HAL_UART_ERROR_NONE) {
            HAL_UART_Receive_IT(&huart2, &rx_byte, 1);
        }
        portYIELD_FROM_ISR(woken); 
    }
}

void HAL_UART_ErrorCallback(UART_HandleTypeDef *huart){
    if(huart->Instance == USART2){
        /* Inspect ErrorCode before re-arming clears it; always re-arm so RX
         * does not stay disabled after any UART error. */
        if (huart->ErrorCode & HAL_UART_ERROR_ORE){
            overrun_count++;
        }
        HAL_UART_Receive_IT(&huart2, &rx_byte, 1);
    }
}
/* USER CODE END 4 */

/* USER CODE BEGIN Header_StartSensorTask */
/**
  * @brief  Function implementing the SensorTask thread.
  * @param  argument: Not used
  * @retval None
  */
/* USER CODE END Header_StartSensorTask */
void StartSensorTask(void *argument)
{
  /* USER CODE BEGIN 5 */
  next_seq = recovery_result.next_seq;
  uint32_t stack_report_count = 0;
  TickType_t last_wake = xTaskGetTickCount();
  TickType_t report_tick = last_wake;
  uint32_t report_idle = idle_ticks;
  const TickType_t period = pdMS_TO_TICKS(250);

  /* Infinite loop */
  for(;;)
  {
    vTaskDelayUntil(&last_wake, period);
    uint32_t now = xTaskGetTickCount();
    if (now - last_wake >= period)
        {
            uint32_t late_ms = now - last_wake;
            uint32_t missed = (late_ms / period) + 1U;
            uint32_t first_skipped_seq = next_seq;
            uint32_t last_skipped_seq;

            /*
             * Never permit sequence-number wraparound.
             */
            if ((next_seq == UINT32_MAX) ||
                (missed > (UINT32_MAX - next_seq)))
            {
                Test_Print(
                    "LOGGER FAULT: SEQUENCE EXHAUSTED. WRITES STOPPED.\r\n");
                while (1) { vTaskSuspend(NULL); }
            }

            last_skipped_seq = next_seq + missed - 1U;
            next_seq += missed;
            last_wake += (missed - 1U) * period;

            Test_Print("SAMPLES SKIPPED first_seq=0x");
            Test_PrintHex32(first_skipped_seq);
            Test_Print(" last_seq=0x");
            Test_PrintHex32(last_skipped_seq);
            Test_Print("\r\n");

            /*
             * Return to the top to recheck the deadline.
             * Printing may itself have taken time.
             */
            continue;
        }

        /*
         * A sequence of UINT32_MAX is reserved as the
         * exhausted state, preventing increment wraparound.
         */
        if (next_seq == UINT32_MAX)
        {
            Test_Print(
                "LOGGER FAULT: SEQUENCE EXHAUSTED. WRITES STOPPED.\r\n");
            while (1) { vTaskSuspend(NULL); }
        }

        int32_t temperature_centi_c;
        uint32_t pressure_q24_8;
        uint32_t humidity_q22_10;

        SensorRecord record;
        SensorRecordStatus record_status;
        HAL_StatusTypeDef sensor_status;

        sensor_status = BME280_ReadMeasurement(
            &hi2c1,
            &calibration,
            &temperature_centi_c,
            &pressure_q24_8,
            &humidity_q22_10);

        if (sensor_status != HAL_OK)
        {
            Test_Print("LOGGER FAULT: SENSOR READ FAILED. WRITES STOPPED.\r\n");
            while (1) { vTaskSuspend(NULL); }
        }

        record_status = SensorRecord_Build(
            &record,
            next_seq,
            temperature_centi_c,
            pressure_q24_8,
            humidity_q22_10);

        if (record_status != SENSOR_RECORD_OK)
        {
            Test_Print("LOGGER FAULT: RECORD BUILD FAILED. WRITES STOPPED.\r\n");
            while (1) { vTaskSuspend(NULL); }
        }

        osStatus_t queue_status = osMessageQueuePut(recordQueueHandle, &record, 0, 0);

        if(queue_status != osOK){
            dropped++;
            Test_Print("DROP seq=0x");
            Test_PrintHex32(record.seq);
            Test_Print(" total=0x");
            Test_PrintHex32(dropped);
            Test_Print("\r\n");
        }

        next_seq++;
        /*
         * Print the stored engineering units, not raw sensor
         * fixed-point values. No floating-point formatting.
         */
        {
            char line[128];
            int32_t temp = record.temperature_centi_c;
            uint32_t temp_magnitude =
                (temp < 0) ? (uint32_t)(-temp) : (uint32_t)temp;

            if (temp < 0)
            {
                (void)snprintf(
                    line, sizeof(line),
                    "SAMPLE tick=0x%08lX seq=0x%08lX temp=-%lu.%02luC pressure=%luPa humidity=%lu.%02lu%%RH\r\n",
                    (unsigned long)now,
                    (unsigned long)record.seq,
                    (unsigned long)(temp_magnitude / 100U),
                    (unsigned long)(temp_magnitude % 100U),
                    (unsigned long)record.pressure_pa,
                    (unsigned long)(record.humidity_centi_pct / 100U),
                    (unsigned long)(record.humidity_centi_pct % 100U));
            }
            else
            {
                (void)snprintf(
                    line, sizeof(line),
                    "SAMPLE tick=0x%08lX seq=0x%08lX temp=%lu.%02luC pressure=%luPa humidity=%lu.%02lu%%RH\r\n",
                    (unsigned long)now,
                    (unsigned long)record.seq,
                    (unsigned long)(temp_magnitude / 100U),
                    (unsigned long)(temp_magnitude % 100U),
                    (unsigned long)record.pressure_pa,
                    (unsigned long)(record.humidity_centi_pct / 100U),
                    (unsigned long)(record.humidity_centi_pct % 100U));
            }

            Test_Print(line);
        }

        /*
         * Every 40 cycles (10 s), report the minimum free stack each
         * task has ever had, in bytes. Measured after the SAMPLE print
         * so this cycle's snprintf is already included.
         */
        stack_report_count++;
        if (stack_report_count >= 40U)
        {
            stack_report_count = 0;

            Test_Print("STACK sensor_free=0x");
            Test_PrintHex32(osThreadGetStackSpace(SensorTaskHandle));
            Test_Print(" storage_free=0x");
            Test_PrintHex32(osThreadGetStackSpace(StorageTaskHandle));
            Test_Print(" command_free=0x");
            Test_PrintHex32(osThreadGetStackSpace(CommandTaskHandle));
            /*
             * All heap allocation happens before the scheduler starts,
             * so this value should never change while running.
             */
            Test_Print(" heap_free=0x");
            Test_PrintHex32((uint32_t)xPortGetFreeHeapSize());
            Test_Print("\r\n");

            /*
             * Idle ticks over the same 10 s window, next to the
             * window length, so the ratio is the free CPU share.
             * Read both counters together, then print.
             */
            TickType_t now_tick = xTaskGetTickCount();
            uint32_t now_idle = idle_ticks;

            Test_Print("IDLE idle_ticks=0x");
            Test_PrintHex32(now_idle - report_idle);
            Test_Print(" window_ticks=0x");
            Test_PrintHex32((uint32_t)(now_tick - report_tick));
            Test_Print("\r\n");

            Test_Print("OVERRUN COUNT=0x");
            Test_PrintHex32(overrun_count);
            Test_Print(" DROPPED COUNT=0x");
            Test_PrintHex32(drop_count);
            Test_Print("\r\n");

            report_tick = now_tick;
            report_idle = now_idle;
        }
  }
  /* USER CODE END 5 */
}

/* USER CODE BEGIN Header_StartStorageTask */
/**
* @brief Function implementing the StorageTask thread.
* @param argument: Not used
* @retval None
*/
/* USER CODE END Header_StartStorageTask */
void StartStorageTask(void *argument)
{
  /* USER CODE BEGIN StartStorageTask */
  SensorRecord record;
  /* Infinite loop */
  for(;;)
  {
    osMessageQueueGet(recordQueueHandle, &record, NULL, osWaitForever);
    /*
     * spiMutex covers the append, the slot advance and the
     * erase-ahead together. Whoever holds it sees append_slot and
     * the blank sector ahead of it agree. Released before every
     * suspend, so a dump still works after a logger fault.
     * Lock order: SPI then UART (the prints below take uartMutex).
     * Never take SPI while holding UART.
     */
    osMutexAcquire(spiMutexHandle, osWaitForever);
     /*
         * Logger_AppendRecord performs the destination blank
         * check, one program attempt, a readback, and an exact
         * byte comparison with the record it programmed.
         */
        if (Logger_AppendRecord(
            append_slot, &record, &hspi1) != HAL_OK)
        {
            Test_Print(
                "LOGGER FAULT: APPEND FAILED, WRITES STOPPED.\r\n");
            osMutexRelease(spiMutexHandle);
            while (1) { vTaskSuspend(NULL); }
        }
        
        append_slot++;
        if (append_slot >= FLASH_LOG_SLOT_COUNT)
        {
            append_slot = 0U;
        }

        /*
         * Erase-ahead. When the append slot crosses into a new
         * sector, erase the sector after it, so one blank sector
         * always sits ahead of the newest record. The new sector
         * itself is already blank: it was erased one sector ago,
         * or at boot. The erase takes ~50 ms (400 ms max); the
         * 4-deep queue holds 1 s of samples, so none are lost.
         */
        if ((append_slot % FLASH_LOG_SLOTS_PER_SECTOR) == 0U)
        {
            uint32_t ahead_sector =
                ((append_slot / FLASH_LOG_SLOTS_PER_SECTOR) + 1U) %
                (FLASH_LOG_SLOT_COUNT / FLASH_LOG_SLOTS_PER_SECTOR);

            uint32_t ahead_address = FLASH_LOG_BASE_ADDRESS +
                (ahead_sector * W25Q64_SECTOR_SIZE);

            uint32_t erase_start = HAL_GetTick();
            uint32_t idle_start = idle_ticks;

            HAL_StatusTypeDef erase_status =
                Flash_SectorErase(ahead_address, &hspi1);

            uint32_t erase_elapsed = HAL_GetTick() - erase_start;
            uint32_t erase_idle = idle_ticks - idle_start;

            Test_Print("ERASE AHEAD address=0x");
            Test_PrintHex32(ahead_address);
            Test_Print(" status=0x");
            Test_PrintHex32((uint32_t)erase_status);
            Test_Print(" elapsed_ticks=0x");
            Test_PrintHex32(erase_elapsed);
            Test_Print(" idle_ticks=0x");
            Test_PrintHex32(erase_idle);
            Test_Print("\r\n");

            if (erase_status != HAL_OK)
            {
                Test_Print(
                    "LOGGER FAULT: ERASE AHEAD FAILED, WRITES STOPPED.\r\n");
                osMutexRelease(spiMutexHandle);
                while (1) { vTaskSuspend(NULL); }
            }
        }
        osMutexRelease(spiMutexHandle);
  }
  /* USER CODE END StartStorageTask */
}

/* USER CODE BEGIN Header_StartCommandTask */
/**
* @brief Function implementing the CommandTask thread.
* @param argument: Not used
* @retval None
*/
/* USER CODE END Header_StartCommandTask */
void StartCommandTask(void *argument)
{
  /* USER CODE BEGIN StartCommandTask */
  HAL_UART_Receive_IT(&huart2, &rx_byte, 1);
  char word[64];
  size_t len = 0;
  uint8_t data;
  for(;;)
  {
    if (xStreamBufferReceive(streambuf, &data, 1, portMAX_DELAY) == 1)
    {
      if (data != '\r' && data != '\n')
      {
        if (len < sizeof(word) - 1)
        {
          word[len++] = data;
        }
        else
        {
          Test_Print("ERROR: TOO MANY CHARACTERS\r\n");
          len = 0;
        }
      }
      else
      {
        if (len > 0)
        {
          word[len] = '\0';
          /* Format into one buffer so Test_Print holds uartMutex for the
           * entire line and other tasks cannot interleave mid-print. */
          char line[128];
          (void)snprintf(line, sizeof(line), "COMPLETED LINE: %s\r\n", word);
          Test_Print(line);
          len = 0;

          if (strcmp(word, "status") == 0)
          {
            osMutexAcquire(spiMutexHandle, osWaitForever);
            uint32_t slot = append_slot;
            osMutexRelease(spiMutexHandle);

            (void)snprintf(
                line, sizeof(line),
                "STATUS append_slot=0x%08lX next_seq=0x%08lX queue_dropped=0x%08lX\r\n",
                (unsigned long)slot,
                (unsigned long)next_seq,
                (unsigned long)dropped);
            Test_Print(line);

            /*
             * All heap allocation happens before the scheduler starts,
             * so heap_free should never change while running.
             */
            (void)snprintf(
                line, sizeof(line),
                "STACK sensor_free=0x%08lX storage_free=0x%08lX command_free=0x%08lX heap_free=0x%08lX\r\n",
                (unsigned long)osThreadGetStackSpace(SensorTaskHandle),
                (unsigned long)osThreadGetStackSpace(StorageTaskHandle),
                (unsigned long)osThreadGetStackSpace(CommandTaskHandle),
                (unsigned long)xPortGetFreeHeapSize());
            Test_Print(line);

            /*
             * Print cumulative counters so status does not disturb
             * SensorTask's 10 s idle window.
             */
            TickType_t now_tick = xTaskGetTickCount();
            uint32_t now_idle = idle_ticks;

            (void)snprintf(
                line, sizeof(line),
                "IDLE idle_ticks=0x%08lX uptime_ticks=0x%08lX\r\n",
                (unsigned long)now_idle,
                (unsigned long)now_tick);
            Test_Print(line);

            (void)snprintf(
                line, sizeof(line),
                "OVERRUN COUNT=0x%08lX DROPPED COUNT=0x%08lX\r\n",
                (unsigned long)overrun_count,
                (unsigned long)drop_count);
            Test_Print(line);
          }
          else if (strcmp(word, "dump") == 0)
          {
            uint32_t valid_count = 0;
            uint32_t blank_count = 0;
            uint32_t corrupt_count = 0;
            uint32_t read_err_count = 0;
            uint32_t slot = 0;

            while (slot < FLASH_LOG_SLOT_COUNT)
            {
              uint32_t address = FLASH_LOG_BASE_ADDRESS +
                  (slot * SENSOR_RECORD_SIZE_BYTES);
              uint8_t buffer[SENSOR_RECORD_SIZE_BYTES];

              osMutexAcquire(spiMutexHandle, osWaitForever);
              HAL_StatusTypeDef status =
                  Flash_Read(address, buffer, sizeof(buffer), &hspi1);
              osMutexRelease(spiMutexHandle);

              if (status != HAL_OK)
              {
                read_err_count++;
                (void)snprintf(
                    line, sizeof(line),
                    "DUMP ERROR slot=0x%08lX status=0x%02lX\r\n",
                    (unsigned long)slot,
                    (unsigned long)status);
                Test_Print(line);
                break;
              }

              SensorRecordClassification classification =
                  SensorRecord_Classify(buffer);
              if (classification == SENSOR_RECORD_VALID)
              {
                SensorRecord record;
                memcpy(&record, buffer, sizeof(record));
                int32_t temp = record.temperature_centi_c;
                uint32_t temp_mag =
                    (temp < 0) ? (uint32_t)(-temp) : (uint32_t)temp;

                (void)snprintf(
                    line, sizeof(line),
                    "DUMP slot=0x%08lX seq=0x%08lX temp=%s%lu.%02luC pressure=%luPa humidity=%lu.%02lu%%RH\r\n",
                    (unsigned long)slot,
                    (unsigned long)record.seq,
                    (temp < 0) ? "-" : "",
                    (unsigned long)(temp_mag / 100U),
                    (unsigned long)(temp_mag % 100U),
                    (unsigned long)record.pressure_pa,
                    (unsigned long)(record.humidity_centi_pct / 100U),
                    (unsigned long)(record.humidity_centi_pct % 100U));
                Test_Print(line);
                valid_count++;
              }
              else if (classification == SENSOR_RECORD_BLANK)
              {
                blank_count++;
              }
              else
              {
                corrupt_count++;
              }

              slot++;
            }

            (void)snprintf(
                line, sizeof(line),
                "DUMP SUMMARY valid=%lu blank=%lu corrupt=%lu read_err=%lu\r\n",
                (unsigned long)valid_count,
                (unsigned long)blank_count,
                (unsigned long)corrupt_count,
                (unsigned long)read_err_count);
            Test_Print(line);
          }
          else
          {
            Test_Print("UNKNOWN COMMAND\r\n");
          }
        }
      }
    }
  }
  /* USER CODE END StartCommandTask */
}

/**
  * @brief  Period elapsed callback in non blocking mode
  * @note   This function is called  when TIM6 interrupt took place, inside
  * HAL_TIM_IRQHandler(). It makes a direct call to HAL_IncTick() to increment
  * a global variable "uwTick" used as application time base.
  * @param  htim : TIM handle
  * @retval None
  */
void HAL_TIM_PeriodElapsedCallback(TIM_HandleTypeDef *htim)
{
  /* USER CODE BEGIN Callback 0 */

  /* USER CODE END Callback 0 */
  if (htim->Instance == TIM6)
  {
    HAL_IncTick();
  }
  /* USER CODE BEGIN Callback 1 */

  /* USER CODE END Callback 1 */
}

/**
  * @brief  This function is executed in case of error occurrence.
  * @retval None
  */
void Error_Handler(void)
{
  /* USER CODE BEGIN Error_Handler_Debug */
  /* User can add his own implementation to report the HAL error return state */
  __disable_irq();
  while (1)
  {
  }
  /* USER CODE END Error_Handler_Debug */
}
#ifdef USE_FULL_ASSERT
/**
  * @brief  Reports the name of the source file and the source line number
  *         where the assert_param error has occurred.
  * @param  file: pointer to the source file name
  * @param  line: assert_param error line source number
  * @retval None
  */
void assert_failed(uint8_t *file, uint32_t line)
{
  /* USER CODE BEGIN 6 */
  /* User can add his own implementation to report the file name and line number,
     ex: printf("Wrong parameters value: file %s on line %d\r\n", file, line) */
  /* USER CODE END 6 */
}
#endif /* USE_FULL_ASSERT */

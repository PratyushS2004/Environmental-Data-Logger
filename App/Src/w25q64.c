#include "w25q64.h"
#include "flash_config.h"

#define FLASH_PROGRAM_TIMEOUT_MS  (10)
#define FLASH_ERASE_TIMEOUT_MS    (500)
#define FLASH_CMD_READ_DATA       (0x03)
#define FLASH_CMD_PAGE_PROGRAM    (0x02)

static inline void Flash_CS_Low(void)
{
    HAL_GPIO_WritePin(FLASH_CS_GPIO_Port, FLASH_CS_Pin, GPIO_PIN_RESET);
}

static inline void Flash_CS_High(void)
{
    HAL_GPIO_WritePin(FLASH_CS_GPIO_Port, FLASH_CS_Pin, GPIO_PIN_SET);
}

HAL_StatusTypeDef Flash_ReadJEDECID(uint8_t jedec_id[3], SPI_HandleTypeDef *handler){
    if (jedec_id == NULL || handler == NULL){
        return HAL_ERROR;
    }

    uint8_t cmd = 0x9F;
    uint8_t id[3];

    Flash_CS_Low();

    HAL_StatusTypeDef result = HAL_SPI_Transmit(handler, &cmd, 1, FLASH_SPI_TIMEOUT_MS);

    if (result == HAL_OK){
        result = HAL_SPI_Receive(handler, id, sizeof(id), FLASH_SPI_TIMEOUT_MS);
    }

    Flash_CS_High();

    if (result != HAL_OK){
        return result;
    }

    jedec_id[0] = id[0];
    jedec_id[1] = id[1];
    jedec_id[2] = id[2];

    return HAL_OK;
}

HAL_StatusTypeDef Flash_ReadStatus(uint8_t *status, SPI_HandleTypeDef *handler){
    uint8_t cmd = FLASH_CMD_READ_STATUS;
    HAL_StatusTypeDef result;

    Flash_CS_Low();

    result = HAL_SPI_Transmit(handler, &cmd, 1, FLASH_SPI_TIMEOUT_MS);
    
    if(result == HAL_OK){
        result = HAL_SPI_Receive(handler, status, 1, FLASH_SPI_TIMEOUT_MS);
    }

    Flash_CS_High();

    return result;
}

/* Default: keep polling. A strong Flash_Yield elsewhere replaces this. */
__attribute__((weak)) void Flash_Yield(void)
{
}

/* Default: nothing to record before a DMA transfer starts. */
__attribute__((weak)) void Flash_TxBegin(void)
{
}

/*
 * Wait for a DMA transmit by polling the SPI handle. HAL sets the
 * state back to READY in its DMA completion path, after the SPI BSY
 * flag clears, so the last bit has left the pin by then.
 */
HAL_StatusTypeDef Flash_TxPoll(SPI_HandleTypeDef *handler, uint32_t timeout_ms)
{
    uint32_t start = HAL_GetTick();

    while (HAL_SPI_GetState(handler) != HAL_SPI_STATE_READY)
    {
        if ((HAL_GetTick() - start) >= timeout_ms)
        {
            return HAL_TIMEOUT;
        }
    }

    return HAL_OK;
}

/* Default: poll. A strong Flash_TxWait elsewhere replaces this. */
__attribute__((weak)) HAL_StatusTypeDef Flash_TxWait(SPI_HandleTypeDef *handler, uint32_t timeout_ms)
{
    return Flash_TxPoll(handler, timeout_ms);
}

HAL_StatusTypeDef Flash_WaitBusy(uint32_t timeout_ms, SPI_HandleTypeDef *handler){
    uint32_t start = HAL_GetTick();
    uint8_t status;

    while (1){
        HAL_StatusTypeDef result = Flash_ReadStatus(&status, handler);

        if (result != HAL_OK)
        {
            return result;
        }

        if ((status & FLASH_STATUS_BUSY) == 0)
        {
            return HAL_OK;
        }

        if ((HAL_GetTick() - start) >= timeout_ms)
        {
            return HAL_TIMEOUT;
        }

        Flash_Yield();
    }
}

HAL_StatusTypeDef Flash_WriteEnable(SPI_HandleTypeDef *handler){
    uint8_t cmd = FLASH_CMD_WRITE_ENABLE;

    Flash_CS_Low();

    HAL_StatusTypeDef result = HAL_SPI_Transmit(handler, &cmd, 1, FLASH_SPI_TIMEOUT_MS);

    Flash_CS_High();

    if(result == HAL_OK){
        uint8_t status;
        result = Flash_ReadStatus(&status, handler);

        if (result != HAL_OK){
        return result;
        }

        if ((status & FLASH_STATUS_WEL) == 0) {
        return HAL_ERROR;
        }
    }

    return result;
}

HAL_StatusTypeDef Flash_SectorErase(uint32_t address, SPI_HandleTypeDef *handler){

    if (handler == NULL || address > (W25Q64_CAPACITY_BYTES - 1U) || (address % 0x1000U) != 0U) {
        return HAL_ERROR;
    }

    HAL_StatusTypeDef status;

    status = Flash_WriteEnable(handler);
    if (status != HAL_OK){
        return status;
    }
    uint8_t cmd[4];

    cmd[0] = FLASH_CMD_SECTOR_ERASE;
    cmd[1] = (address >> 16) & 0xFF;
    cmd[2] = (address >> 8) & 0xFF;
    cmd[3] = address & 0xFF;

    Flash_CS_Low();

    status = HAL_SPI_Transmit(handler, cmd, 4, FLASH_SPI_TIMEOUT_MS);

    Flash_CS_High();

    if (status != HAL_OK){
        return status;
    }
    return Flash_WaitBusy(FLASH_ERASE_TIMEOUT_MS, handler);
}

HAL_StatusTypeDef Flash_Read(uint32_t address, uint8_t *data, uint16_t length,  SPI_HandleTypeDef *handler){

    /* Validate the request before communicating with the flash. */
    if (data == NULL || handler == NULL || length == 0U || address > (W25Q64_CAPACITY_BYTES - 1U) ||
        (uint32_t)length > (W25Q64_CAPACITY_BYTES - address)){
        return HAL_ERROR;
    }
    
    uint8_t cmd[4];

    cmd[0] = FLASH_CMD_READ_DATA;
    cmd[1] = (address >> 16) & 0xFF;
    cmd[2] = (address >> 8) & 0xFF;
    cmd[3] = address & 0xFF;

    Flash_CS_Low();

    HAL_StatusTypeDef result = HAL_SPI_Transmit(handler, cmd, 4, FLASH_SPI_TIMEOUT_MS);

    if (result == HAL_OK){
        result = HAL_SPI_Receive(handler, data, length, FLASH_SPI_TIMEOUT_MS);
    }

    Flash_CS_High();

    return result;
}


HAL_StatusTypeDef Flash_PageProgram(uint32_t address, const uint8_t *data, uint32_t length, SPI_HandleTypeDef *handler){
    HAL_StatusTypeDef result;
    uint8_t status;
    uint8_t cmd[4];

    /* Validate the request before communicating with the flash. */
    if (data == NULL || handler == NULL || length == 0 || length > 256 || address > (W25Q64_CAPACITY_BYTES - 1U) ||
        (address % 256) + length > 256 || length > (W25Q64_CAPACITY_BYTES - address)){
        return HAL_ERROR;
    }

    /* Enable flash writes. */
    result = Flash_WriteEnable(handler);

    if (result != HAL_OK){
        return result;
    }

    /* Confirm that the Write Enable Latch is set. */
    result = Flash_ReadStatus(&status, handler);

    if (result != HAL_OK){
        return result;
    }

    if ((status & FLASH_STATUS_WEL) == 0){
        return HAL_ERROR;
    }

    /* Build Page Program command and 24-bit address. */
    cmd[0] = FLASH_CMD_PAGE_PROGRAM;
    cmd[1] = (address >> 16) & 0xFF;
    cmd[2] = (address >> 8) & 0xFF;
    cmd[3] = address & 0xFF;

    /* Keep CS low for the command, address, and entire payload. */
    Flash_CS_Low();

    result = HAL_SPI_Transmit(handler, cmd, sizeof(cmd), FLASH_SPI_TIMEOUT_MS);

    /*
     * Send the payload over DMA. Flash_TxBegin runs before the start
     * because the completion interrupt can fire before the start call
     * even returns. The buffer must stay valid until the wait ends.
     */
    if (result == HAL_OK){
        Flash_TxBegin();
        result = HAL_SPI_Transmit_DMA(handler, data, (uint16_t)length);

        if (result == HAL_OK){
            result = Flash_TxWait(handler, FLASH_SPI_TIMEOUT_MS);

            if (result != HAL_OK){
                /* Stop the stream so it cannot finish after CS rises. */
                (void)HAL_SPI_Abort(handler);
            }
            else if (HAL_SPI_GetError(handler) != HAL_SPI_ERROR_NONE){
                /* HAL ended the transfer through its error path. */
                result = HAL_ERROR;
            }
        }
    }

    Flash_CS_High();

    if (result != HAL_OK){
        return result;
    }

    /* Wait for the internal page-program operation to finish. */
    return Flash_WaitBusy(FLASH_PROGRAM_TIMEOUT_MS, handler);
}
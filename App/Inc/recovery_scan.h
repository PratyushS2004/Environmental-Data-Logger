#ifndef RECOVERY_SCAN_H
#define RECOVERY_SCAN_H

#include <stdint.h>
#include "sensor_record.h"
#include "flash_config.h"

#define RECOVERY_SCAN_NO_SLOT   UINT32_MAX
#define RECOVERY_SCAN_NO_SECTOR UINT32_MAX

typedef enum {
    SCAN_OK = 0,
    SCAN_NO_BLANK,      /* no BLANK slot anywhere: damaged chip or wiring */
    SCAN_IO_ERROR,
    SCAN_BAD_ARGUMENT
} ScanStatus;

typedef enum {
    SCAN_READ_OK,
    SCAN_READ_FAILED
} ScanReadStatus;

typedef ScanReadStatus (*ScanReadFn)(
    void *context,
    uint32_t address,
    uint8_t *buffer,
    uint32_t length
);

typedef SensorRecordClassification (*ScanClassifyFn)(
    const uint8_t data[SENSOR_RECORD_SIZE_BYTES]
);

/*
 * append_slot:  first BLANK slot after the newest VALID record
 *               (highest seq), skipping CORRUPT slots, wrapping from
 *               the last slot to slot 0. With no VALID record, the
 *               first BLANK slot from slot 0.
 * next_seq:     newest VALID seq + 1, or 0 if there is no VALID record.
 * erase_sector: the sector after append_slot's sector (wrapping). The
 *               caller erases it at boot, unconditionally, because an
 *               erase-ahead of that sector may have been interrupted.
 *
 * On any status other than SCAN_OK: append_slot = RECOVERY_SCAN_NO_SLOT,
 * erase_sector = RECOVERY_SCAN_NO_SECTOR, next_seq = 0, and the caller
 * must not write or erase.
 */
typedef struct {
    uint32_t append_slot;
    uint32_t next_seq;
    uint32_t erase_sector;
} ScanResult;

/*
 * slot_count must be a whole number of sectors, with at least two
 * sectors (one being written, one blank ahead of it).
 */
typedef struct {
    ScanReadFn read;
    ScanClassifyFn classify;
    void *context;
    uint32_t base_address;
    uint32_t slot_count;
    uint32_t slots_per_sector;
} ScanConfig;

ScanStatus RecoveryScan(const ScanConfig *config, ScanResult *result);

#endif

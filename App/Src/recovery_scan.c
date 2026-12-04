#include "recovery_scan.h"
#include "sensor_record.h"
#include <string.h>

/*
 * Wraparound recovery scan. The contract is in recovery_scan.h.
 *
 * Pass 1 reads every slot and finds the newest VALID record, meaning the
 * one with the highest seq. Slot order is not time order after a wrap,
 * so the position of a record says nothing about its age.
 *
 * Pass 2 starts at the slot after the newest record (slot 0 if there is
 * none) and walks forward, wrapping, to the first BLANK slot. It reads
 * the flash again: on a healthy chip the first slot it reads is the
 * blank one, so this costs one slot read, and the scan needs no buffer
 * sized to slot_count. If no BLANK slot turns up in slot_count steps,
 * the result is SCAN_NO_BLANK. That also covers a slot that reads
 * differently the second time, so a flaky read can never produce a bad
 * append slot.
 *
 * SensorRecord_Classify (passed in as config->classify) is the single
 * authority for BLANK, VALID and CORRUPT. A CORRUPT record's seq is never
 * read, because its bytes cannot be trusted.
 *
 * result is written only once, at the end, on SCAN_OK. Every early
 * return leaves the NO_SLOT / 0 / NO_SECTOR values set at the top.
 */

static ScanStatus ReadAndClassify(const ScanConfig *config, uint32_t slot,
                                  uint8_t bytes[SENSOR_RECORD_SIZE_BYTES],
                                  SensorRecordClassification *classification) {
    uint32_t address = config->base_address + slot * SENSOR_RECORD_SIZE_BYTES;

    if (config->read(config->context, address, bytes, SENSOR_RECORD_SIZE_BYTES) != SCAN_READ_OK) {
        return SCAN_IO_ERROR;
    }

    *classification = config->classify(bytes);
    return SCAN_OK;
}

ScanStatus RecoveryScan(const ScanConfig *config, ScanResult *result) {
    uint8_t bytes[SENSOR_RECORD_SIZE_BYTES];
    SensorRecordClassification classification;

    if (result != NULL) {
        result->append_slot = RECOVERY_SCAN_NO_SLOT;
        result->next_seq = 0U;
        result->erase_sector = RECOVERY_SCAN_NO_SECTOR;
    }

    if (config == NULL || result == NULL || config->read == NULL || config->classify == NULL ||
        config->slot_count == 0U || config->base_address >= W25Q64_CAPACITY_BYTES ||
        config->slot_count > (W25Q64_CAPACITY_BYTES - config->base_address) / SENSOR_RECORD_SIZE_BYTES) {
        return SCAN_BAD_ARGUMENT;
    }

    /* A whole number of sectors, at least two: one being written, one blank ahead. */
    if (config->slots_per_sector == 0U || config->slot_count % config->slots_per_sector != 0U ||
        config->slot_count / config->slots_per_sector < 2U) {
        return SCAN_BAD_ARGUMENT;
    }

    const uint32_t slot_count = config->slot_count;
    const uint32_t sector_count = slot_count / config->slots_per_sector;

    /* Pass 1: newest VALID record by highest seq. */
    uint8_t have_valid = 0U;
    uint32_t newest_seq = 0U;
    uint32_t newest_slot = 0U;

    for (uint32_t slot = 0U; slot < slot_count; ++slot) {
        if (ReadAndClassify(config, slot, bytes, &classification) != SCAN_OK) {
            return SCAN_IO_ERROR;
        }

        if (classification == SENSOR_RECORD_VALID) {
            SensorRecord record;
            memcpy(&record, bytes, sizeof(record));

            if (!have_valid || record.seq > newest_seq) {
                newest_seq = record.seq;
                newest_slot = slot;
                have_valid = 1U;
            }
        }
    }

    /* Pass 2: first BLANK slot after the newest record, wrapping. */
    uint32_t start = have_valid ? (newest_slot + 1U) % slot_count : 0U;
    uint32_t append_slot = RECOVERY_SCAN_NO_SLOT;

    for (uint32_t step = 0U; step < slot_count; ++step) {
        uint32_t slot = (start + step) % slot_count;

        if (ReadAndClassify(config, slot, bytes, &classification) != SCAN_OK) {
            return SCAN_IO_ERROR;
        }

        if (classification == SENSOR_RECORD_BLANK) {
            append_slot = slot;
            break;
        }
    }

    if (append_slot == RECOVERY_SCAN_NO_SLOT) {
        return SCAN_NO_BLANK;
    }

    result->append_slot = append_slot;
    result->next_seq = have_valid ? newest_seq + 1U : 0U;
    result->erase_sector = (append_slot / config->slots_per_sector + 1U) % sector_count;

    return SCAN_OK;
}

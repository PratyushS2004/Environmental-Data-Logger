/*
 * Host tests for the wraparound recovery scan (App/Src/recovery_scan.c).
 * The scan reads flash through a callback, so these run on a PC against
 * a RAM image of the log. No hardware needed.
 *
 * Build and run, from tests/scan_host/:
 *
 *   gcc -std=c11 -Wall -Wextra -Werror -I ../../App/Inc \
 *       test_recovery_scan.c ../../App/Src/recovery_scan.c -o test.exe
 *   ./test.exe
 *
 * Exit code 0 means every test passed.
 *
 * Every test checks all four outputs: status, append_slot, next_seq and
 * erase_sector. Tests 1-7 use chip states the firmware can actually
 * reach, traced from the erase-one-sector-ahead rule. Tests 8-14 cover
 * the error paths: a chip with no blank slot, a read failure, a
 * classifier that disagrees with the bytes, and bad arguments.
 */

#include <stdio.h>
#include <stdint.h>
#include <string.h>

#include "recovery_scan.h"
#include "sensor_record.h"

/* 4 sectors of 2 slots: S0 = 0-1, S1 = 2-3, S2 = 4-5, S3 = 6-7. */
#define TEST_SLOTS            8U
#define TEST_SLOTS_PER_SECTOR 2U
#define TEST_BASE             0U

/* Slot codes for Load(). Any value >= 0 is a VALID record with that seq. */
#define B (-1L)   /* BLANK */
#define C (-2L)   /* CORRUPT */

static uint8_t flash_image[
    TEST_SLOTS * SENSOR_RECORD_SIZE_BYTES];

static int fail_read_slot = -1;
static int test_failures = 0;

/* Fake read callback backed by a RAM array. */
static ScanReadStatus Fake_Read(
    void *context,
    uint32_t address,
    uint8_t *buffer,
    uint32_t length)
{
    (void)context;

    if ((buffer == NULL) ||
    (length != SENSOR_RECORD_SIZE_BYTES) ||
    (address > sizeof(flash_image)) ||
    (length > sizeof(flash_image) - address)){
        return SCAN_READ_FAILED;
    }

    uint32_t slot =
        (address - TEST_BASE) / SENSOR_RECORD_SIZE_BYTES;

    if ((int)slot == fail_read_slot)
    {
        return SCAN_READ_FAILED;
    }

    memcpy(&buffer[0], &flash_image[address], length);
    return SCAN_READ_OK;
}

/*
 * Fake classifier for PC-only tests:
 * - all 0xFF bytes -> BLANK
 * - byte 15 == 0xA5 -> VALID
 * - otherwise -> CORRUPT
 */
static SensorRecordClassification Fake_Classify(
    const uint8_t data[SENSOR_RECORD_SIZE_BYTES])
{
    int all_ff = 1;

    for (uint32_t i = 0U;
         i < SENSOR_RECORD_SIZE_BYTES;
         ++i)
    {
        if (data[i] != 0xFFU)
        {
            all_ff = 0;
            break;
        }
    }

    if (all_ff)
    {
        return SENSOR_RECORD_BLANK;
    }

    if (data[15] == 0xA5U)
    {
        return SENSOR_RECORD_VALID;
    }

    return SENSOR_RECORD_CORRUPT;
}

/* Used only to test classifier/scan disagreement. */
static SensorRecordClassification Fake_ClassifyAlwaysBlank(
    const uint8_t data[SENSOR_RECORD_SIZE_BYTES])
{
    (void)data;
    return SENSOR_RECORD_BLANK;
}

static SensorRecordClassification Fake_ClassifyAlwaysCorrupt(
    const uint8_t data[SENSOR_RECORD_SIZE_BYTES])
{
    (void)data;
    return SENSOR_RECORD_CORRUPT;
}

static void FillBlank(void)
{
    memset(flash_image, 0xFF, sizeof(flash_image));
}

static void PutFakeValid(uint32_t slot, uint32_t seq)
{
    uint8_t *p =
        &flash_image[slot * SENSOR_RECORD_SIZE_BYTES];

    memset(p, 0, SENSOR_RECORD_SIZE_BYTES);
    memcpy(p, &seq, sizeof(seq));
    p[15] = 0xA5U;
}

static void PutFakeCorrupt(uint32_t slot)
{
    uint8_t *p =
        &flash_image[slot * SENSOR_RECORD_SIZE_BYTES];

    memset(p, 0x00, SENSOR_RECORD_SIZE_BYTES);
}

/*
 * Lays out the whole chip from one row of the test table, so each test
 * reads the same as tests/NOTES.md. Example: { 9, 10, B, B, 5, 6, 7, 8 }.
 */
static void Load(const long slots[TEST_SLOTS])
{
    FillBlank();

    for (uint32_t i = 0U; i < TEST_SLOTS; ++i)
    {
        if (slots[i] == C)
        {
            PutFakeCorrupt(i);
        }
        else if (slots[i] >= 0L)
        {
            PutFakeValid(i, (uint32_t)slots[i]);
        }
    }
}

static ScanStatus RunScanWith(
    ScanClassifyFn classifier,
    uint32_t slots_per_sector,
    ScanResult *result)
{
    ScanConfig config = {
        .read = Fake_Read,
        .classify = classifier,
        .context = NULL,
        .base_address = TEST_BASE,
        .slot_count = TEST_SLOTS,
        .slots_per_sector = slots_per_sector
    };

    return RecoveryScan(&config, result);
}

static ScanStatus RunScan(
    ScanClassifyFn classifier,
    ScanResult *result)
{
    return RunScanWith(classifier, TEST_SLOTS_PER_SECTOR, result);
}

/* Prints a slot or sector, with -1 meaning NO_SLOT / NO_SECTOR. */
static long Show(uint32_t value)
{
    return (value == UINT32_MAX) ? -1L : (long)value;
}

/* Checks all four outputs of one scan against the expected values. */
static void Expect(
    const char *name,
    ScanStatus status,
    const ScanResult *result,
    ScanStatus want_status,
    uint32_t want_slot,
    uint32_t want_seq,
    uint32_t want_sector)
{
    int pass = (status == want_status) &&
               (result->append_slot == want_slot) &&
               (result->next_seq == want_seq) &&
               (result->erase_sector == want_sector);

    printf("%s: %s (status=%d slot=%ld next_seq=%lu erase_sector=%ld)\n",
           name,
           pass ? "PASS" : "FAIL",
           (int)status,
           Show(result->append_slot),
           (unsigned long)result->next_seq,
           Show(result->erase_sector));

    if (!pass)
    {
        printf("    expected  (status=%d slot=%ld next_seq=%lu erase_sector=%ld)\n",
               (int)want_status,
               Show(want_slot),
               (unsigned long)want_seq,
               Show(want_sector));
        ++test_failures;
    }
}

int main(void)
{
    ScanResult result;
    ScanStatus status;

    /*
     * 1. Fresh chip. No VALID record, so append at the first BLANK from
     * slot 0. S1 is still erased at boot: the scan cannot tell a fresh
     * chip from an interrupted erase of S1 that reads back as 0xFF.
     */
    {
        const long slots[TEST_SLOTS] = { B, B, B, B, B, B, B, B };
        Load(slots);
        status = RunScan(Fake_Classify, &result);
        Expect("1 all blank", status, &result,
               SCAN_OK, 0U, 0U, 1U);
    }

    /*
     * 2. First pass, nothing torn. Slot 5 is the second slot of S2, so
     * erase_sector must be (5 / 2) + 1 = S3, not append_slot + 1.
     */
    {
        const long slots[TEST_SLOTS] = { 0, 1, 2, 3, 4, B, B, B };
        Load(slots);
        status = RunScan(Fake_Classify, &result);
        Expect("2 first pass", status, &result,
               SCAN_OK, 5U, 5U, 3U);
    }

    /*
     * 3a. Wrapped, newest record (seq 10) in S0. Catches a scan that takes
     * the last VALID record in slot order (seq 8) instead of the highest.
     */
    {
        const long slots[TEST_SLOTS] = { 9, 10, B, B, 5, 6, 7, 8 };
        Load(slots);
        status = RunScan(Fake_Classify, &result);
        Expect("3a wrap, newest in S0", status, &result,
               SCAN_OK, 2U, 11U, 2U);
    }

    /*
     * 3b. Second pass with the newest record in slot 7, so the append slot
     * wraps to 0. S0 was erased on entering S3. Seqs differ from slots so
     * a slot/seq mix-up cannot pass.
     */
    {
        const long slots[TEST_SLOTS] = { B, B, 10, 11, 12, 13, 14, 15 };
        Load(slots);
        status = RunScan(Fake_Classify, &result);
        Expect("3b wrap, append 7 to 0", status, &result,
               SCAN_OK, 0U, 16U, 1U);
    }

    /*
     * 4. Torn write of seq 4 in slot 4. Skip it and append at 5. Seq 4 is
     * reused, because a CORRUPT record's seq is never trusted.
     */
    {
        const long slots[TEST_SLOTS] = { 0, 1, 2, 3, C, B, B, B };
        Load(slots);
        status = RunScan(Fake_Classify, &result);
        Expect("4 torn write", status, &result,
               SCAN_OK, 5U, 4U, 3U);
    }

    /*
     * 5. Power lost while erasing S0 on entering S3: slot 0 erased, seq 1
     * survives in slot 1. Finish the erase of S0, which holds the oldest
     * data and was already being thrown away.
     */
    {
        const long slots[TEST_SLOTS] = { B, 1, 2, 3, 4, 5, B, B };
        Load(slots);
        status = RunScan(Fake_Classify, &result);
        Expect("5 half-erase", status, &result,
               SCAN_OK, 6U, 6U, 0U);
    }

    /*
     * 6. Torn at 6, torn at 7 (boot erased S1), torn at 0. The search skips
     * 6 and 7, wraps, and must keep skipping CORRUPT at slot 0.
     */
    {
        const long slots[TEST_SLOTS] = { C, B, B, B, 4, 5, C, C };
        Load(slots);
        status = RunScan(Fake_Classify, &result);
        Expect("6 corrupt run across wrap", status, &result,
               SCAN_OK, 1U, 6U, 1U);
    }

    /*
     * 7. Fresh chip with torn writes at 0 and 1, no VALID record. Catches
     * a scan with no have-valid flag, which would give next_seq 1.
     */
    {
        const long slots[TEST_SLOTS] = { C, C, B, B, B, B, B, B };
        Load(slots);
        status = RunScan(Fake_Classify, &result);
        Expect("7 no valid", status, &result,
               SCAN_OK, 2U, 0U, 2U);
    }

    /*
     * 8. No BLANK slot anywhere: bad wiring or chip. Report the error and
     * no usable values, even though VALID records exist.
     */
    {
        const long slots[TEST_SLOTS] = { 10, 11, C, 13, 6, 7, 8, 9 };
        Load(slots);
        status = RunScan(Fake_Classify, &result);
        Expect("8 no blank", status, &result,
               SCAN_NO_BLANK, RECOVERY_SCAN_NO_SLOT, 0U,
               RECOVERY_SCAN_NO_SECTOR);
    }

    /*
     * 9. Read fails at slot 3, after seqs 0-2 have been seen. Catches a
     * scan that fills result as it goes and then returns early.
     */
    {
        const long slots[TEST_SLOTS] = { 0, 1, 2, 3, 4, B, B, B };
        Load(slots);
        fail_read_slot = 3;
        status = RunScan(Fake_Classify, &result);
        fail_read_slot = -1;
        Expect("9 read failure", status, &result,
               SCAN_IO_ERROR, RECOVERY_SCAN_NO_SLOT, 0U,
               RECOVERY_SCAN_NO_SECTOR);
    }

    /*
     * 10. Slot 0 holds non-FF bytes, but the classifier says BLANK.
     * The scan must trust the classifier.
     */
    {
        const long slots[TEST_SLOTS] = { C, B, B, B, B, B, B, B };
        Load(slots);
        status = RunScan(Fake_ClassifyAlwaysBlank, &result);
        Expect("10 classifier says blank for nonblank bytes",
               status, &result,
               SCAN_OK, 0U, 0U, 1U);
    }

    /*
     * 11. Every slot is all 0xFF, but the classifier says CORRUPT. The scan
     * must trust the classifier, so there is no BLANK slot.
     */
    {
        const long slots[TEST_SLOTS] = { B, B, B, B, B, B, B, B };
        Load(slots);
        status = RunScan(Fake_ClassifyAlwaysCorrupt, &result);
        Expect("11 classifier says corrupt for blank bytes",
               status, &result,
               SCAN_NO_BLANK, RECOVERY_SCAN_NO_SLOT, 0U,
               RECOVERY_SCAN_NO_SECTOR);
    }

    /*
     * 12-14. slots_per_sector must be nonzero, divide slot_count, and
     * give at least 2 sectors. The chip is a normal first-pass log, so
     * only the argument can make the scan fail.
     */
    {
        const long slots[TEST_SLOTS] = { 0, 1, 2, 3, 4, B, B, B };
        Load(slots);

        status = RunScanWith(Fake_Classify, 0U, &result);
        Expect("12 slots_per_sector zero", status, &result,
               SCAN_BAD_ARGUMENT, RECOVERY_SCAN_NO_SLOT, 0U,
               RECOVERY_SCAN_NO_SECTOR);

        status = RunScanWith(Fake_Classify, 3U, &result);
        Expect("13 slots_per_sector does not divide 8", status, &result,
               SCAN_BAD_ARGUMENT, RECOVERY_SCAN_NO_SLOT, 0U,
               RECOVERY_SCAN_NO_SECTOR);

        status = RunScanWith(Fake_Classify, TEST_SLOTS, &result);
        Expect("14 only one sector", status, &result,
               SCAN_BAD_ARGUMENT, RECOVERY_SCAN_NO_SLOT, 0U,
               RECOVERY_SCAN_NO_SECTOR);
    }

    printf("Overall: %s\n",
           test_failures == 0 ? "PASS" : "FAIL");

    return (test_failures == 0) ? 0 : 1;
}

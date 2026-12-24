# STM32 Environmental Data Logger

A bare-board data logger on an STM32 Nucleo-F446RE. Every 250 ms it reads temperature, pressure and humidity from a BME280, packs the reading into a 16 byte CRC-protected record, and appends it to a W25Q64 SPI flash with readback verification. The record is sent to the flash by DMA, and the writing task sleeps until the DMA completion interrupt wakes it with a task notification. Sampling and storage run as two FreeRTOS tasks joined by a queue. The log is circular: before the writer enters a new flash sector, it erases the sector after it, so one blank sector always sits ahead of the newest record and the oldest records are overwritten. On every boot a recovery scan finds the newest record by sequence number, skips corrupt records, and resumes at the correct slot and sequence number.

The behavior listed under Evidence ran on hardware, and a boot of the earlier fill-once firmware was also checked at the SPI bus level with a USB logic analyzer. Some paths described in the design are covered only by host tests or have not fired yet. The limits section lists them.

## Hardware

| Part | Interface | Notes |
|---|---|---|
| STM32 Nucleo-F446RE | | HAL with FreeRTOS 10.3.1 (CMSIS-RTOS2 API) |
| Bosch BME280 | I2C, address 0x76 | Chip ID 0x60 confirmed |
| Winbond W25Q64 (8 MB) | SPI1, Mode 0, 2.625 MHz | JEDEC ID `EF 40 17` confirmed. Page program data on DMA2 Stream 3 |
| UART console | USART2, 115200 8-N-1 | Through the Nucleo ST-LINK |

## Building

Toolchain: arm-none-eabi-gcc 14.3.1 (the one bundled with STM32CubeIDE 2.2.0), CMake presets, OpenOCD for flashing.

```
cmake --preset Debug
cmake --build --preset Debug
```

A clean checkout builds without any local files. This was verified with a fresh `git worktree` build at ebd9595, at 36be819, at 87eb760 after the move to FreeRTOS, at 46e9126 after wraparound, at 360f329 after the idle counter, at e245398 after DMA, and at 8d52ffe after the HardFault report. The normal image and the provisioning image both compile with zero warnings. At 8d52ffe the normal Debug image uses 51,376 bytes of flash and 21,264 bytes of RAM. DMA added about 3.7 KB of HAL code at e245398 (50,772 bytes), and the HardFault report about 0.6 KB. Most of that RAM is the 15,360 byte FreeRTOS heap, which holds the task stacks, the queue and the mutex. The provisioning image halts before the scheduler starts, so the scheduler code is unreachable and the linker drops it. At 8d52ffe that image uses 26,084 bytes of flash and 3,224 bytes of RAM.

### Provisioning a new chip

The normal firmware erases one sector at a time as the log wraps, but it never erases a log it cannot make sense of. A log with no blank slot anywhere, such as a chip filled by the older fill-once firmware, stops the boot with `SCAN_NO_BLANK` and nothing is erased. To prepare a chip, set `PROVISION_LOG` to 1 near the top of `Core/Src/main.c`, build, and flash. That image erases the four log sectors, reads back all 16,384 bytes to confirm they are 0xFF, prints the result, and halts. Then set the flag back to 0 and flash the normal build.

A provisioning image left on the board erases the log on every reset. The only protection is that the flag defaults to 0. A normal boot always prints a `RECOVERY` line and a provisioning image never does, so the two are easy to tell apart on the console.

## Architecture

```
                 boot
                   │
       HAL, clock and peripheral init
                   │
       recovery scan of log region ──► SCAN_NO_BLANK, SCAN_IO_ERROR ──► print reason, halt
                   │                                                    (scheduler never starts)
                SCAN_OK
                   │
       boot erase of the sector ahead ──► failure ──► halt
                   │
       BME280 configure + calibration ──► failure ──► halt
                   │
       create mutexes, queue, stream buffer, tasks; start scheduler
                   │
   ┌───────────────┼─────────────────────────────┐
   │               │                             │
SensorTask     StorageTask                 CommandTask
(above normal) (normal)                    (below normal)
   │               │                             │
wait 250 ms    wait for a record (blocks)  wait for UART RX byte (stream buffer)
   │               │                             │
BME280 read    lock spiMutex               `status`: snapshot append_slot under
   │           append + readback compare      spiMutex, print health/counters
build 16 B     advance slot (1023 -> 0)    `dump`: lock spiMutex per slot,
(hw CRC)       new sector? erase next         Flash_Read, unlock, classify, print
   │           unlock spiMutex                   │
queue send         │                       unknown command -> UNKNOWN COMMAND
no wait ──4──► append or erase failed?
queue full ►   └── yes ──► print reason,
DROP line          unlock, suspend task
   │
advance seq, print SAMPLE line
```

The sensor driver, flash driver, record builder and recovery scan are separate modules, and the scan reads flash through a callback so it can be tested on a PC without hardware. Until 80083d8 the firmware was a single superloop. The modules under `App/` did not change when it was split into tasks. Only `main.c` did.

## Tasks

**Setup runs before the scheduler.** Provisioning, the recovery scan and BME280 setup all run in `main()` before the first FreeRTOS call. In this port the critical section nesting counter starts at `0xAAAAAAAA` and is only cleared when the scheduler starts, so any FreeRTOS call before that leaves BASEPRI raised. That masks the TIM6 interrupt that drives the HAL tick, and every `HAL_Delay` and HAL timeout after it would hang. This was found by reading the port source, not by hitting it. Setup results go into file-scope statics, because `main()`'s stack is reused once the scheduler starts. Each task copies what it needs into its own locals at startup and never touches the statics again.

**SensorTask** runs above normal priority, because it is the one with a deadline. It wakes with `vTaskDelayUntil`, which schedules from the previous wake time rather than from when the loop finished, so the period does not drift. It reads the sensor, builds the record, and sends it to the queue with a zero timeout. It owns `seq`.

**StorageTask** runs at normal priority. It has no deadline and only reacts to the queue. It blocks until a record arrives, takes `spiMutex`, appends the record, advances `append_slot`, runs the erase-ahead, and releases `spiMutex`.

**CommandTask** runs at below normal priority with a 2048 byte stack. It reads commands from the UART console using a 140 byte FreeRTOS stream buffer (`streambuf`, trigger level 1):

- **UART RX and ORE recovery.** `StartCommandTask` arms `HAL_UART_Receive_IT` for one byte at a time. `HAL_UART_RxCpltCallback` pushes `rx_byte` into `streambuf` with `xStreamBufferSendFromISR` before re-arming, so the next byte cannot overwrite it, and increments `drop_count` if the buffer is full. It skips re-arming when `huart->ErrorCode != HAL_UART_ERROR_NONE`, because `UART_Start_Receive_IT` clears `ErrorCode` and would hide an overrun from `HAL_UART_ErrorCallback`. The error callback checks `HAL_UART_ERROR_ORE`, increments `overrun_count`, and always re-arms RX so receiving stays alive after a UART error.
- **Line handling.** Bytes are collected into a line buffer; lines that exceed it print `ERROR: TOO MANY CHARACTERS` and reset. Completed lines are formatted into a single 128 byte buffer and printed in one `Test_Print` call so tasks cannot interleave mid-line.
- **`status`** takes `spiMutex` only to copy `append_slot`, releases it, and prints `STATUS` (`append_slot`, `next_seq`, `queue_dropped`), `STACK` (including `command_free` and `heap_free`), cumulative `IDLE` (`idle_ticks` and `uptime_ticks`, so it does not disturb SensorTask's 10 s window), and `OVERRUN COUNT`/`DROPPED COUNT`.
- **`dump`** walks slots `0` to `1023` in slot order. For each slot it locks `spiMutex`, calls polled `Flash_Read`, unlocks `spiMutex`, checks `HAL_OK` (printing `DUMP ERROR` and stopping the dump on error), classifies with `SensorRecord_Classify`, and prints valid records plus a final `DUMP SUMMARY` of `valid`, `blank`, `corrupt`, and `read_err`.
- Any other non-empty line prints `UNKNOWN COMMAND`.

**Queue and drops.** The queue holds 4 finished records. If it is full, SensorTask does not wait. It prints `DROP seq=... total=...`, counts the drop, and still advances `seq`, so a dropped sample leaves a gap in `seq`. The depth covers 1 s of samples, so a sector erase fits with room to spare: about 50 ms measured, 400 ms worst case by the datasheet figure used in the design.

**Waiting on the flash.** The flash driver polls the status register until the chip is no longer busy. Between polls it calls `Flash_Yield`. The driver's own version is an empty weak function, so the driver has no RTOS code and its host tests build without FreeRTOS. `main.c` replaces it with one that calls `vTaskDelay(1)` once the scheduler is running, so StorageTask sleeps through an erase instead of spinning. The boot erase runs before the scheduler starts, so it still polls.

**Flash write over DMA.** A page program sends a 4-byte command and address, then the record. The command and address still go out by polling, and the 16-byte record goes out on DMA2 Stream 3. The driver calls two weak hooks around the transfer. `Flash_TxBegin` runs before the DMA starts, and `Flash_TxWait` waits for it to finish. Their defaults record nothing and poll the SPI handle's state, so provisioning and the host tests work without FreeRTOS. Once the scheduler is running, `main.c` replaces them:

1. `Flash_TxBegin` clears any notification left over from an earlier write, then stores the calling task's handle. It must run before the start, because a 16-byte transfer takes about 50 µs and the completion interrupt can fire before the start call returns.
2. `Flash_TxWait` blocks in `ulTaskNotifyTake` with a 100 ms timeout. A notification given before the task blocks is not lost: the count stays pending, and the take returns at once.
3. The DMA interrupt runs HAL's completion path, which waits for the SPI busy flag to clear before it calls `HAL_SPI_TxCpltCallback`. So the last bit has left the pin before the task raises chip select. The callback gives the notification with `vTaskNotifyGiveFromISR` and calls `portYIELD_FROM_ISR`, which switches tasks on the way out of the interrupt only if the woken task outranks the one that was interrupted. `HAL_SPI_ErrorCallback` does the same, so a DMA error wakes the task at once instead of after the timeout, and the driver then reads the HAL error code.
4. On a timeout the driver aborts the transfer before raising chip select, so the DMA cannot keep clocking bytes into a deselected chip.

Before the scheduler starts, no handle is stored, the callbacks see none and do nothing, and the wait polls. This also keeps the callback from passing a task that does not exist yet to `vTaskNotifyGiveFromISR`. With `configASSERT` on, that would hang the board inside the interrupt.

DMA saves very little here. At 84 MHz the polled transfer kept the CPU for about 50 µs per record, and DMA trades that for the cost of starting the transfer, the interrupt and two context switches. StorageTask usually waits while nothing else is ready, so the freed time mostly goes to Idle. The idle count did not change (see Evidence). The pattern is the point: larger transfers, such as reading the whole log for a dump command, would gain far more.

**Waiting on the sensor.** A forced BME280 measurement takes up to 9.3 ms at x1 oversampling on all three channels. The driver polls the sensor's status register and calls `BME280_Yield` between polls. Its weak default is `HAL_Delay(1)`, which busy-waits, and `main.c` replaces it with `vTaskDelay(1)` once the scheduler is running. Before 9c489dc the wait was a plain `HAL_Delay(1)`, and SensorTask held the CPU for the whole measurement.

**Idle time.** A tick hook counts every 1 ms tick that interrupts the Idle task (`idle_ticks` in `freertos.c`). This is a sample, not a measurement: a task that runs for part of a tick and then blocks before the next one reads as idle. In normal running, 9,470 of every 10,000 ticks are idle (94.7%). Before the sensor wait yielded it was 9,150. The busy time that remains is mostly the polled UART prints: about 11.7 ms per sample for the SAMPLE and APPEND VERIFIED lines at 115200 baud. During an erase-ahead nearly every tick is idle, so the flash yield does hand the CPU over.

**Shared resources.**
- **SPI flash.** `spiMutex` protects the SPI1 bus and `append_slot` between StorageTask and CommandTask. StorageTask holds it across append, slot advance, and erase-ahead; CommandTask holds it only to copy `append_slot` (`status`) or for a single `Flash_Read` (`dump`), releasing it before printing.
- **UART.** `Test_Print` takes `uartMutex` once the scheduler objects exist, and prints directly before that. Both mutexes use priority inheritance.
- **Lock order.** Always take `spiMutex` before `uartMutex`, never the reverse, so the two tasks cannot deadlock.
- **CRC unit.** `HAL_CRC_Calculate` resets `CRC->DR` and then accumulates without locking. SensorTask uses it in `SensorRecord_Build`, the recovery scan uses it before the scheduler starts, and CommandTask uses it via `SensorRecord_Classify` during `dump`. `SensorRecord_CalculateCRC` wraps the 3-word calculation in weak `CRC_Lock()` / `CRC_Unlock()` hooks, which `main.c` overrides with `taskENTER_CRITICAL()` / `taskEXIT_CRITICAL()` once the scheduler is running.

FreeRTOS owns SysTick, so the HAL tick runs on TIM6. SysTick, PendSV and TIM6 are all at priority 15, the lowest. The DMA2 Stream 3 and USART2 interrupts are at 6. An interrupt that calls a `FromISR` function must be at `configLIBRARY_MAX_SYSCALL_INTERRUPT_PRIORITY` (5) or numerically above it, so that FreeRTOS critical sections can mask it.

**Stack.** SensorTask prints a `STACK` line every 10 s with the minimum free stack each task has had (the FreeRTOS high-water mark). At 1024 bytes, SensorTask used 728 bytes (29% free), mostly in `snprintf`. Its stack was raised to 2048 bytes, which left 1320 bytes free, and 1304 after the idle counter added locals. StorageTask used 372 of its 1024 bytes before wraparound, 388 with the erase-ahead, 416 with the flash yield, 396 at 9c489dc, and 408 with DMA at 5d63ab5 (see Limits for why these marks move).

**Stack overflow checking** is on (`configCHECK_FOR_STACK_OVERFLOW` 2). At every context switch FreeRTOS checks that the last 16 bytes of the outgoing task's stack still hold their fill pattern. If not, the hook disables interrupts, prints `STACK OVERFLOW task=<name>` with polling UART calls (no mutex, no `snprintf`, since it runs inside the context switch), and halts.

**HardFault report.** MemManage, BusFault and UsageFault are left disabled, so every fault escalates to HardFault. `HardFault_Handler` in [`fault_handler.c`](App/Src/fault_handler.c) is a naked assembly stub. It tests bit 2 of EXC_RETURN to pick the stack the exception frame went to (MSP before the scheduler or in an interrupt, PSP in a task) and passes the frame to C. The report prints the stacked PC, LR and xPSR, EXC_RETURN, CFSR, HFSR, MMFAR and BFAR, then `task=<name>` when the frame is on PSP, and halts:

```
HARDFAULT pc=0x080097C4 lr=0x080068EF psr=0x61000000 exc=0xFFFFFFFD
cfsr=0x00008200 hfsr=0x40000000 mmfar=0x08100000 bfar=0x08100000
task=SensorTask
```

It writes the USART2 registers directly instead of calling HAL, because a task that faults inside `HAL_UART_Transmit` leaves the UART handle locked and HAL would print nothing. CubeMX is set not to generate `HardFault_Handler`, since its C version would push registers before user code and move MSP off the frame.

## Record format

Each record is 16 bytes, stored little endian.

| Offset | Field | Type | Meaning |
|---|---|---|---|
| 0 | `seq` | u32 | Scheduled sample index |
| 4 | `pressure_pa` | u32 | Pressure in Pa |
| 8 | `temperature_centi_c` | i16 | Temperature in 0.01 °C |
| 10 | `humidity_centi_pct` | u16 | Relative humidity in 0.01 % |
| 12 | `crc` | u32 | CRC-32/MPEG-2 over bytes 0 to 11 |

The CRC is computed by the F446 hardware CRC unit. `HAL_CRC_Calculate` resets the unit before each call, so every record starts from the reset value. The stored CRCs of two records read back from flash (slot 0 and slot 0x3FF) were recomputed independently in software and matched.

The BME280 values come from Bosch's integer compensation formulas, including the 64 bit pressure path, checked against hand calculations. `SensorRecord_Build` range-checks the values before narrowing them and writes its output only on success.

Each slot is classified in this order:

1. **BLANK**: all 16 bytes are 0xFF.
2. **VALID**: the stored CRC matches the computed one.
3. **CORRUPT**: anything else, such as a write that was cut short.

## Flash layout

| Region | Address range | Size |
|---|---|---|
| Log | 0x7F9000 to 0x7FCFFF | 4 sectors, 16 KB, 1024 slots |
| Guard sector | 0x7FD000 to 0x7FDFFF | 4 KB, never written |
| Test sector A | 0x7FE000 to 0x7FEFFF | 4 KB, used by bring-up tests |
| Test sector B | 0x7FF000 to 0x7FFFFF | 4 KB, used by bring-up tests |

Slot `n` lives at `0x7F9000 + 16 × n`. The log base is derived from the top of the chip, and compile-time checks confirm that the log is a whole number of sectors, starts on a sector boundary, and ends where the layout says it does.

## Scan and append policy

**Recovery scan.** The scan runs once at boot, before the scheduler starts, in two passes. After a wrap, slot order is not time order, so the position of a record says nothing about its age. Pass 1 reads all 1024 slots and finds the newest valid record, meaning the one with the highest `seq`. Pass 2 starts at the slot after it and walks forward, wrapping from slot 1023 to slot 0, to the first blank slot, which becomes the append slot. Corrupt slots are skipped and never reused, and a corrupt record's `seq` is never read. The next sequence number is the newest `seq` plus one, or 0 when there is no valid record. The scan also returns the sector after the append slot's sector, for the boot erase. Pass 2 reads the flash again instead of keeping a copy of the log. On a healthy chip the first slot it reads is the blank one, so it costs one read.

If no slot is blank, the scan reports `SCAN_NO_BLANK`. With erase-ahead a healthy chip always has a blank sector, so this means bad wiring, a bad chip, or a log written by other firmware. A HAL read failure reports `SCAN_IO_ERROR`. In both cases the firmware prints the reason and halts without writing or erasing anything. Because pass 1 always reads every slot, every boot takes about 125 ms to scan, even on an empty log.

**Erase-ahead.** When the append slot crosses into a new sector, StorageTask erases the sector after it before writing anything more. The sector it just entered is already blank, because it was erased one sector earlier, or at boot. So one blank sector always separates the newest record from the oldest. With 4 sectors, one blank and one filling, the log holds 512 to 768 records, about 2 to 3 minutes at 250 ms.

**Boot erase.** A reset can land in the middle of an erase-ahead and leave that sector half erased. The scan cannot tell a half-erased sector from a good one, so every boot erases the sector after the append slot's sector again before the logger starts. If that erase fails, the boot halts.

**Append.** Before programming, the firmware reads the destination slot and requires all 16 bytes to be 0xFF. It programs the record once, reads it back into a separate buffer, and compares it byte for byte with what was programmed. Only then does it advance the slot counter. Before 3794807 the append also classified the readback, which recomputes the CRC. That step was removed so the CRC unit has one user at runtime. The record's CRC was computed by `SensorRecord_Build` before it was queued, so a byte-exact readback already implies a valid CRC.

**Failures are terminal.** Any append or erase-ahead failure prints the specific reason and suspends StorageTask for the rest of that boot. SensorTask keeps sampling, the queue fills, and every later sample prints a DROP line. Nothing retries or reprograms. A failed program leaves the slot in an uncertain state, and the next boot's scan is the right place to judge it, not a retry that might program over half-written bits.

**Sequence numbers are a schedule.** Samples are taken every 250 ms, start to start, with `vTaskDelayUntil`. If SensorTask falls a full period or more behind, it skips the missed samples instead of firing them back to back, advances `seq` past them, and prints one `SAMPLES SKIPPED` line. A sample the queue refuses also advances `seq`. So `seq` is the scheduled sample index, not a count of records. A failed append never leaves a gap, because StorageTask stops and the next boot reuses that `seq` at the next slot. That case shows up as the slot number and the sequence number drifting apart. A gap with no CORRUPT slot at that position means samples were skipped or dropped. A gap with a CORRUPT slot there means a record that was verified at write time went bad later. A record still in the queue when the board resets never reaches flash, and the next boot reuses its `seq`. Flash never holds the same `seq` twice, but the UART log can.

**From fill-once to circular.** Until 027fbc8 the log was erased only at provisioning and stopped writing when full, and the scan reported `SCAN_FULL` on a full log. The evidence rows before b96ff38 below come from that firmware.

**Console output.** Each boot prints `RECOVERY status=... append_slot=... next_seq=... erase_sector=... elapsed_ticks=...`, then `BOOT ERASE address=... status=... elapsed_ticks=...`. Each cycle prints `SAMPLE tick=... seq=...` with the readings, then `APPEND VERIFIED slot=... seq=...`. The tick is the RTOS tick when SensorTask woke. SensorTask sends the record before printing, but StorageTask has the lower priority, so it only runs once the SAMPLE line is out. The order is always SAMPLE, then APPEND VERIFIED, and a failed append appears as a SAMPLE line with no APPEND VERIFIED after it. A dropped sample prints its DROP line before its SAMPLE line, because SensorTask reports the failed queue send first. Every 10 s a `STACK sensor_free=... storage_free=...` line reports the stack high-water marks in bytes, followed by `IDLE idle_ticks=... window_ticks=...`, the idle ticks counted since the previous IDLE line and the window's length in ticks. Each erase-ahead prints `ERASE AHEAD address=... status=... elapsed_ticks=... idle_ticks=...` right after the APPEND VERIFIED line for the last slot of a sector.

## Evidence

Console excerpts from the earlier hardware runs are in [`tests/689b536/evidence-excerpts.txt`](tests/689b536/evidence-excerpts.txt). They were pasted from the serial console during the runs, and the original log files and the 689b536 analyzer capture were lost. The capture for the SPI startup fix is kept in full in [`tests/3fa350d/`](tests/3fa350d/). Since the move to FreeRTOS, every run's full PuTTY log is committed in `tests/<hash>/`, named for the commit it ran on, with a `NOTES.txt` that says what the log shows and what it does not. Each was captured on a build of source that was then committed unchanged as that hash.

| Commit | What was shown on hardware |
|---|---|
| b49b12e | Provisioning erased and verified four sectors that held programmed records. Boots before it resumed at slots 2 and 3, and boots after it started from slot 0. |
| 169358e | 179 verified appends in one continuous run. A reset between cycles, then resume at slot 0xB5 with matching seq. Scan time 22 ms for 182 reads. |
| 689b536 | A reset at slot 0x2C0 (scan 86 ms for 705 reads). A fill to slot and seq 0x3FF ending in `LOG FULL. WRITES STOPPED.` No samples were skipped across the fill. A boot on the full log printed `RECOVERY status=SCAN_FULL append_slot=0xFFFFFFFF next_seq=0x00000400 elapsed_ticks=0x0000007D`, then `RECOVERY FULL. WRITES DISABLED.`, and never started the logger. |
| 80083d8 | First FreeRTOS run, from a freshly provisioned log until well past full ([log](tests/80083d8/)). 1024 appends with slot equal to seq on every one. Then `LOGGER FULL`, StorageTask suspended, the next 4 samples went into the queue, and every sample after that printed a DROP line. The totals add up: 1548 samples = 1024 appended + 4 left in the queue + 520 dropped. |
| b24d44a | Every consecutive SAMPLE tick difference was exactly 250 (145 differences across two boots) ([log](tests/b24d44a/)). A reset button press after slot 0x40, then resume at slot and seq 0x41 with an 8 ms scan. This was the first time recovery read records written by the task firmware. |
| 6f4e9db, 3cc2ba9 | Stack high-water marks ([1024 B log](tests/6f4e9db/), [2048 B log](tests/3cc2ba9/)). SensorTask used 728 bytes with both stack sizes, as predicted from the same code path. StorageTask used 372 bytes. |
| 6ffee3f | Forced stack overflow ([log](tests/6ffee3f/)). A temporary 1760 byte buffer in SensorTask, sized from the `-fstack-usage` output to reach the bottom of its 2048 byte stack. The hook printed `STACK OVERFLOW task=SensorTask` before the first sample, and the board stayed halted for about 3 minutes. |
| f2ba10c | StorageTask stalled for 5 s on purpose, as a stand-in for a sector erase ([logs](tests/f2ba10c/)). The 20 samples during the stall gave 4 queued and 16 DROP lines. On waking, StorageTask wrote the 4 queued records back to back, and after that seq = slot + 16. Every tick delta stayed exactly 250, through the stall and the drain, and the stack marks did not change. A separate 52 s normal run: 209 appends with slot equal to seq, every delta 250. |
| b96ff38 | Boot erase ([log](tests/b96ff38/)). On a chip filled by the fill-once firmware, the new scan returned `SCAN_NO_BLANK` in 251 ms (two passes over 1024 slots), and the boot halted with no erase. After provisioning: `SCAN_OK` at slot 0, `BOOT ERASE` of sector 1 in 50 ms, then 47 appends with slot equal to seq. |
| 027fbc8 | A full wrap ([log](tests/027fbc8/)). 1038 appends from a blank log, with slot equal to seq mod 1024 on every one, no seq gaps, no DROP, and every tick delta 250. Four erase-aheads, each 50 ms with status 0. The third and fourth erased sectors 0 and 1, which held seqs 0 to 511, and seq 0x400 then went to slot 0. A reset after slot 0xD, then resume at slot 0xE with seq 0x40E, which the scan found by highest seq after the wrap. |
| 46e9126 | Flash yield ([log](tests/46e9126/)). 496 appends with slot equal to seq, no DROP, every tick delta 250, and one erase-ahead in 50 ms while StorageTask slept between status polls. |
| a543a07 | Idle tick counter ([log](tests/a543a07/)). Two erase-aheads of 49 and 52 ms counted 50 and 53 idle ticks. The extra tick is because the elapsed time comes from TIM6 and the idle count from SysTick. Steady state: 9,150 idle ticks per 10,000, against a prediction of 9,530 from the UART time alone. The missing 9.3 ms per sample matched the BME280 wait busy-waiting in `HAL_Delay`. 753 appends with slot equal to seq, every tick delta 250. |
| 9c489dc | BME280 wait yields ([log](tests/9c489dc/)). 9,470 idle ticks per 10,000, up 320 (8 ms per sample), against a prediction of 9,520. Both erase-aheads were 53 ms, all idle. 599 appends with slot equal to seq, every tick delta 250, so the period held although SensorTask now blocks in the middle of its cycle. |
| 412ac74 | Page program data over DMA, with the wait still polling ([log](tests/412ac74/)). 198 appends, each read back and compared, with seq and slot in step, and every tick delta 250. Idle ticks and stack marks were identical to 9c489dc. |
| 5d63ab5 | DMA with the task notification wait ([logs](tests/5d63ab5/)). 205 appends from a blank log with slot equal to seq, and every tick delta 250. A missing notification would have timed out the wait and failed the append, so each verified append also shows the callback woke StorageTask. Idle was unchanged at 9,470 to 9,471 per 10,000. StorageTask's mark went 12 bytes deeper after 20 s (see Limits). Mutation check: with `HAL_SPI_TxCpltCallback` misspelled, the empty weak HAL callback ran instead, and the first append timed out. StorageTask stopped, seq 1 to 4 filled the queue, and every later sample dropped. Idle rose to 9,510. |
| 259c843 | HardFault report ([logs](tests/259c843/)). Three forced faults from a temporary trigger, never committed, at `0x08100000` in the reserved gap above flash. A read in SensorTask reported a precise bus fault (CFSR `0x8200`) with BFAR `0x08100000` and the PC on the load instruction. A write in the same place reported an imprecise bus fault (CFSR `0x400`) with no valid BFAR and the PC one instruction past the store, because the store had gone into the write buffer. A read in `main()` before the scheduler gave EXC_RETURN `0xFFFFFFF9` (MSP) and no task line. Each PC and LR was looked up in the flashed ELF. |
| 650b497 | UART RX stream buffer, echo, and drop/ORE counters ([log](tests/650b497/)). Clean single-line echo (`COMPLETED LINE: hello`) with zero interleaving, burst paste returned `ERROR: TOO MANY CHARACTERS`, and a debugger-forced ORE (CPU paused while typing `ab`) incremented `OVERRUN COUNT` to `0x01` and re-armed RX cleanly. |
| 4c4ec10 | `status` and unknown command handling in CommandTask ([log](tests/4c4ec10/)). Two `status` calls ~11 s apart matched `append_slot` and `next_seq` (+44 samples), cumulative `idle_ticks` and `uptime_ticks` advanced without disturbing SensorTask's 10 s `window_ticks=0x2710` reports, and `he;llo` printed `UNKNOWN COMMAND`. Zero interleaving, drops, or overruns. |
| 8055b82 | `dump` and `spiMutex` verification ([logs](tests/8055b82/)). Short dump printed `valid=75 blank=949 corrupt=0 read_err=0` with StorageTask appending slots `0x48..0x4A` cleanly between dump lines. Post-wrap dump on an already-wrapped log printed all `seq=0xA00..0xCB8` with zero gaps (`valid=697 blank=327 corrupt=0 read_err=0`), `command_free=0x4D4`, `heap_free=0x2498`, and zero drops or overruns. Mutation check: removing `spiMutex` around `Flash_Read` in `dump` collided with StorageTask on slot `0x0D` and produced `APPEND ERROR: READBACK MISMATCH`, `LOGGER FAULT`, and `DUMP ERROR slot=0x00000004 status=0x02` (`HAL_BUSY`), then `DROP` lines once `recordQueue` filled. |
| f75366a | `CRC_Lock` / `CRC_Unlock` smoke test ([log](tests/f75366a/)). Boot completed `SCAN_OK` in 126 ms and `BOOT ERASE` in 57 ms (confirming TIM6 stayed unmasked before the scheduler). `stattus` printed `UNKNOWN COMMAND`, `status` matched `append_slot`/`next_seq` (`0x62`), and `dump` printed `valid=115 blank=909 corrupt=0 read_err=0` with zero interleaving, drops, or overruns. |

Readings during the runs were about 21.7 °C, 99,260 Pa and 47 to 50 %RH, which is plausible for an indoor room in Columbus, Ohio.

**Logic analyzer check of the full-log boot.** This and the next two paragraphs describe the fill-once firmware, whose scan stopped at the first blank slot and reported `SCAN_FULL` on a full log. The decoded capture holds 1024 read transactions. 1023 of them decode cleanly as a `03` read command, and none of them carries a write enable (`06`), sector erase (`20`) or page program (`02`) command. So the full-log boot only read flash. The last transaction addresses `0x7FCFF0` (slot 0x3FF), and its payload decodes to the same seq and readings as the last SAMPLE line. The first transaction addresses slot 0. The addresses in between were not checked one by one. The span from the first chip select fall to the last chip select rise is about 125.3 ms, which agrees with `elapsed_ticks`.

**A missed prediction.** Before the full-log run, I predicted a full scan would take 65 to 85 ms, based on about 61 µs of SPI clock time per read. It took 125 ms, about 122 µs per read. The partial scans had already pointed to about 124 ms, but I kept the original prediction on record to test it as written. The extra time per read has not yet been broken down between gaps on the bus and work in the firmware.

**A startup bug found while re-capturing the evidence.** Every capture showed the same oddity on the first SPI transaction after reset: SCK sat high before chip select fell, dipped at the chip select edge, then dropped low just before clocking began. The decoder read the dip as an extra clock edge, so that transaction decoded one bit off (`81 BF C8 00` instead of `03 7F 90 00`). The flash usually ignored it. But on one boot right after flashing through OpenOCD, the scan read slot 0 of a full log as blank, reported an empty log, and the logger tried to append at slot 0. The append's destination blank check found the slot programmed and refused to write, so no data was lost.

The cause is in the startup order. `HAL_SPI_Init` configures SPI1 but leaves it disabled, and `HAL_SPI_Transmit` enables it on the first transfer, after the firmware has already pulled chip select low. Until then the SCK pin is not driven to its Mode 0 idle level and floats high. The leading explanation is that the chip select edge coupled into the floating SCK line, and on that boot the flash counted the dip as a clock edge, shifted its command by one bit, and returned nothing.

The fix (3fa350d) enables SPI1 once right after initialization, while chip select is still high, so SCK is driven low before the flash is ever selected. After the fix, captures of both an OpenOCD boot and a reset-button boot show SCK low before chip select falls, no dip, a first transaction that decodes directly as `03 7F 90 00` returning slot 0's record, and the expected `SCAN_FULL` in 125 ms.

**Earlier bring-up work** includes logic analyzer captures of each W25Q64 command sequence, 29 on-board tests of the record builder, a board table test of the classifier with a mutation check, 11 host tests of the old linear scan, and a neighbor erase test on the test sectors with a negative control (evidence at commit 00e5e66 in [`tests/evidence/flash_erase_neighbor/`](tests/evidence/flash_erase_neighbor/); the test code has since been removed).

**Host tests of the wraparound scan.** 14 host tests in [`tests/scan_host/`](tests/scan_host/) run the scan against an 8-slot RAM image (4 sectors of 2). Tests 1 to 7 are states the firmware can reach, each traced forward from a fresh chip under the erase-ahead rule: an empty log, a wrap, a torn record, an interrupted erase, and corrupt slots after a wrap. The rest cover error paths and bad configurations. Six of seven mutations of the scan were caught, and the one that was not gives the same answer by construction ([notes](tests/1bab99c/)). The flash driver also has 9 host tests against a mock HAL in [`tests/flash_host/`](tests/flash_host/), last run at 412ac74. None of them calls `Flash_PageProgram`, so the DMA path is tested only on hardware.

**Firmware version.** The full-log evidence was captured on the 689b536 image. No binary hash was recorded, so the link between each run and its commit rests on flashing builds of committed source. Since then the code changed by removing functions that had no callers (checked with `git grep`), building the provisioning code only when `PROVISION_LOG` is set, and the SPI startup fix in 3fa350d. The fix does change the boot path, so the full-log boot was captured again on 3fa350d and gave the same result.

## Limits

These were not tested, or were tested only partly:

- **Power loss.** Resume was shown across resets between appends, never across a power cut during a flash program, and there is no USB-unplug power cycle run. Torn records were tested only as simulated records in host and board tests. The accurate claim is "recovers from torn records (simulated)", not "survives power loss".
- **Untested paths on hardware.** The CORRUPT skip has not run on real flash with the current code (an earlier board test passed, but that code was lost, and the host tests cover the algorithm). The `READBACK MISMATCH` path has only fired under the `spiMutex` mutation, not during normal operation. The `SAMPLES SKIPPED` path and the erase-ahead and boot erase fault paths have never fired on hardware.
- **Reset during an erase.** The boot erase exists for a reset that lands in the middle of an erase-ahead, and that case has not been tried on hardware. On hardware the boot erase has only cleared sectors that were already blank. Erasing sectors that held records was shown only by the erase-ahead. The interrupted erase is covered only as a simulated state in host test 5.
- **Short history and flash wear.** The log keeps only the last 2 to 3 minutes. One lap of 1024 slots takes 256 s, so each sector is erased about 340 times a day, plus once per boot for one of them. At the 100,000 erase cycles commonly quoted for this chip (not checked against the datasheet), that wears the log region out in under a year of continuous running. A larger log region or wear leveling would fix both.
- **Flash yield.** Not shown: whether sleeping a tick per poll changes the erase time. Boot erases, which poll, and erase-aheads, which sleep, have all taken 49 to 53 ms, which is within normal variation.
- **Idle counter.** The count is a sample taken once per tick, so work shorter than a tick that blocks before the next tick is invisible to it. The I2C status polls in the sensor wait are like this. Elapsed and idle times on the ERASE AHEAD line come from different 1 kHz clocks (TIM6 and SysTick), so they can differ by one. After the sensor yield, 50 idle ticks per 10 s window (1.3 ms per sample) are still missing from the prediction. The leading explanation, not tested, is the 8-byte data read, compensation, CRC and `snprintf`, which run straight into the SAMPLE print without blocking.
- **Sequence limits.** A `seq` past 0xFFFFFFFF is not handled. At 4 samples a second that takes about 34 years. Two valid records with the same `seq` should not happen. If they did, the scan would pick the one in the lower slot, and no test covers it.
- **Records lost at reset.** Records waiting in the queue are lost on a reset, and the next boot reuses their `seq`. That can be up to 4 records. It has not been observed, because every reset in the logs fell between cycles. The drop counter only counts records the queue refused, not records stranded in it when StorageTask stops.
- **Stack margins.** Measured on the normal path and the DROP path (f2ba10c). The SKIPPED and error paths have not run. A high-water mark is the lowest value seen, not a guaranteed worst case: StorageTask showed 652 bytes free in shorter runs and 624 in one 52 s run, with the same code. At 46e9126 it showed 636 bytes free in the first four reports (to 40 s), then 608 from the fifth (50 s) on, before any erase-ahead, although the yield path had run on every append from the start. At a543a07 it went from 628 to 600 between the first and second reports. All three late steps were 28 bytes. At 9c489dc there was no late step in a 3 minute run. At 5d63ab5, with DMA, it went from 628 to 616 between 20 and 30 s, a 12 byte step, and the mutation run's single write reached only 628. The DMA completion is a new interrupt, and when it arrives while StorageTask is still running it can stack a frame at a depth the polling path never reached. The leading explanation, not proven, is an interrupt arriving at StorageTask's deepest call and stacking its exception frame on the task's stack.
- **Overflow detection.** The check runs only at a context switch and only looks at the last 16 bytes of each stack. An overflow that faults before the next switch, or a large frame that skips past those 16 bytes without writing them, is not caught by the hook. If that overflow causes a fault, the HardFault report should print it, but no overflow fault has been forced. The hook was forced once, in SensorTask only.
- **HardFault report.** Forced only as bus faults, in a task and in `main()`. Not tried: a fault inside an interrupt (EXC_RETURN `0xFFFFFFF1`), a task with an FPU frame (`0xFFFFFFED`), a fault while a task is in the middle of `HAL_UART_Transmit`, and a fault with a corrupt stack. The stacked LR is only the last return address the core saw, and in two of the three runs it pointed into code that had already returned, so the report does not give a call chain. When BFARVALID is clear, BFAR and MMFAR hold garbage. The report halts and does not reset the board.
- **Erase time.** Every measured erase took about 50 ms. A slow erase near the 400 ms worst case has not been seen, so the claim that one drops no samples rests on the queue holding 1 s of records, not on a measured slow erase.
- **Polling drivers.** UART, I2C and SPI transfers use blocking HAL calls that poll, so a task in the middle of one keeps the CPU. The exceptions are the page program data, which goes by DMA, and the waits for the flash to finish an erase or program and for the BME280 to finish a measurement, which sleep.
- **DMA paths not exercised.** The timeout and abort path and the error callback path have never fired on hardware. The CPU time DMA saves was not measured. It is too small for the idle counter to see, and the DWT cycle counter would be needed. The 100 ms wait timeout is far above the 50 µs transfer, so a stuck DMA would cost one slow, failed append, not a hang.
- **Address mapping.** Slot to address mapping was checked on the wire for slots 0 and 0x3FF only, not stepped across all 1024.
- **Addressing bugs.** The readback compare cannot catch a bug that sends both the program and the readback to the same wrong address. Only a later scan would.
- **Bad wiring.** The scan reports only failures that HAL reports. If SPI succeeds but returns garbage, the result is CORRUPT slots, not `SCAN_IO_ERROR`.
- **No timestamps.** Time is implied by `seq` at 250 ms per step. The tick on each SAMPLE line exists only on the console, not in flash. Reboots and downtime leave no trace in flash.
- **SPI startup fix.** The failing boot was seen once and was not captured on the analyzer, so the link between the SCK glitch and that failure is an explanation, not a direct observation. The fix is verified by the glitch disappearing on two boots, not by a long run of repeated boots. A single false blank still ends the scan early by design, and the append's blank check is the backstop for that case.
- **Analyzer setup.** The channel mapping was read from the waveforms, not traced on the wires, and the sample rate was not recorded.
- **Neighbor erase test.** Only the upper neighbor of sector A was checked, so a downward spill is unobserved. The test pattern cannot detect shifts that are a multiple of 7 bytes within a page, and its early exits printed no verdict.
- **Datasheet figures.** Timing numbers used during design (BME280 measurement time, page program and erase times) and the F446 CRC unit details have not been rechecked against the datasheets.
- **Metadata journal.** `metadata_journal.c` and `metadata_crc.c` are in the repository but are host tested only and not compiled into the firmware. That work is paused.
- **Provisioning safety.** A provisioning image left flashed erases the log on every reset.
- **Boot scan time.** Pass 1 reads all 1024 slots on every boot, so the scan takes about 125 ms even on an empty log. The fill-once scan stopped at the first blank slot.
- **Live dump order and polled reads.** `dump` walks slots `0` to `1023` in slot order rather than sequence order, and it does not pause logging, so records appended mid-dump can appear in the output if the writer is ahead of the reader's slot. It calls polled `Flash_Read` one 16 byte slot at a time. On a post-wrap dump, idle time dropped to about 41% during the ~5 s dump window. The `CRC_Lock` / `CRC_Unlock` guard passed a smoke test at f75366a, but the mid-CRC preemption race itself has not been forced on hardware.

## Future work

- DMA for flash reads, now that `dump` reads the whole log
- A larger log region or wear leveling, for longer history and less wear per sector
- A real power-cut test during flash programming and during an erase, and a power-cycle resume run
- Finding the last 1.3 ms of busy time per sample, for example by timing the data read with the DWT cycle counter
- A forced run of the SKIPPED and error paths with the STACK report on
- A repeated-boot test that resets the board many times and checks every scan result
- Finishing the metadata journal

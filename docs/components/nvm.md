# Persistent data (ecu_nvm)

## Overview

`ecu_nvm` stores small **versioned records** in one exclusive flash partition. It
provides an explicit init and synchronous read, write and delete. It is built on
Zephyr NVS, Flash Map and one mutex.

It does **not** provide:

- dynamic allocation;
- a background queue or cache;
- raw logging;
- custom wear leveling;
- multi-record transactions.

Software components (SWCs) that need persistence own a thread that calls the
blocking write. The demo LED configuration shows this pattern. See
[Architecture](../architecture.md) for where it fits. Every return code is listed
in the API reference (`ecu_nvm.h`, Doxygen group *Persistent data*).

To use it:

- enable `CONFIG_ECU_NVM` (on by default for native_sim and Arduino UNO Q);
- add `components/nvm` to `EXTRA_ZEPHYR_MODULES`;
- point the `ecu-nvm` Devicetree alias at an exclusive fixed partition that has a
  working Zephyr flash driver.

The public API contains no NVS types. `src/nvm_private.h` is the backend
boundary: a ZMS backend could implement the same synchronous operations while
keeping the envelope and the API unchanged. ZMS is not implemented.

## Lifecycle and usage rules

```c
int ecu_nvm_init(void);
int ecu_nvm_read(uint16_t id, uint16_t expected_version, void *data, size_t expected_size);
int ecu_nvm_write(uint16_t id, uint16_t version, const void *data, size_t size);
int ecu_nvm_delete(uint16_t id);
```

- **Thread context only.** An ISR gets `-EWOULDBLOCK`, which is checked first.
  Argument errors (`-EINVAL`) are checked next, before the init state, so
  calling read, write or delete with bad arguments before init gives `-EINVAL`,
  not `-EACCES`.
- **Init.** `ecu_nvm_init()` is explicit and idempotent: it returns 0 again
  after a success, and can be retried after a failure. It mounts existing
  storage and never clears or formats it. The standard NVS startup recovery can
  still perform flash operations, so init needs a suitable execution window.
  `src/main.c` calls it first, before CAN and the task manager start.
- **Serialization.** The mutex serializes whole operations, covering the shared
  scratch buffer, validation, NVS access and the final copy. Application code
  never holds it. Separate calls are not atomic with each other.
- **Read.** A failed read leaves the caller's buffer untouched.
- **Write.**
  - The input must stay stable until the call returns.
  - Writing unchanged data returns 0, because NVS suppresses the flash write.
- **Delete** is idempotent.
- **Payload.**
  - Sizes are 1..`CONFIG_ECU_NVM_MAX_PAYLOAD_SIZE`, and all 16-bit version
    values are valid, zero included.
  - The SWC owns the payload's meaning and a portable serialization, so never
    persist C structure padding.
  - The manager owns the envelope and the integrity checks; SWCs add no storage
    headers.
- **Blocking.** Write, delete and mount can block for a long time, for example
  during garbage collection or erase. Never call them from Task Manager
  callbacks, CAN or UDS callbacks, ISRs or the system workqueue. Use an
  SWC-owned thread instead.

## Record IDs

IDs are fixed at compile time by each component; there is no runtime allocator.

| ID range | Ownership |
| --- | --- |
| `0x0000` | Invalid |
| `0x0001..0x0FFF` | Framework components (`ECU_NVM_FRAMEWORK_ID_MIN..MAX`) |
| `0x1000..0xFFFE` | SWCs (`ECU_NVM_SWC_ID_MIN..MAX`); the LED configuration owns `0x1000` |
| `0xFFFF` | Forbidden: NVS uses it for sector-close, GC and free markers |

The `0xFFFF` restriction was checked against `subsys/kvss/nvs/nvs.c` in the pinned
Zephyr v4.5.0. The framework and SWC ranges are a convention: the manager accepts
both ranges and does no access control.

## Errors

| Return | From | Meaning |
| --- | --- | --- |
| `0` | all | Success (for a write, also when the data is unchanged) |
| `-EWOULDBLOCK` | all | Called from an ISR |
| `-EINVAL` | read, write, delete | ID `0x0000` or `0xFFFF`, NULL buffer, or a size of zero or above the limit |
| `-EACCES` | read, write, delete | Init has not succeeded |
| `-ENOENT` | read | Record missing or deleted |
| `-EBADMSG` | all but delete | Read: bad magic, length field of zero or not matching the stored size, a record above the configured maximum, or a data CRC failure. Init: inconsistent NVS area. NVS `-EDEADLK` and `-ESPIPE` also map here |
| `-EPROTONOSUPPORT` | read | Different payload version, newer or older |
| `-EMSGSIZE` | read | Valid record with a different payload size |
| `-ENOSPC` | write, delete | NVS full |
| `-ENODEV` | init | Partition or device unavailable, or unsupported geometry |
| `-EIO` | all | Flash driver failure (read, write, erase), or a short write |

A read checks, in this order:

1. the envelope (magic and length);
2. the version;
3. the size.

A version mismatch therefore takes precedence over a size mismatch. Records
larger than the configured maximum are rejected (`-EBADMSG`) without copying, so
keep `CONFIG_ECU_NVM_MAX_PAYLOAD_SIZE` stable across firmware revisions that
share records.

The manager never migrates, overwrites or downgrades records on its own. On a
version mismatch the caller decides whether to migrate, use defaults or fail.
The LED demo uses its default **only** for `-ENOENT`, and fails startup on any
other error, including a payload byte other than 0 or 1.

## Record format and integrity

Each record is one NVS entry: an 8-byte envelope followed by the payload.

| Byte offset | Encoding |
| --- | --- |
| 0..3 | Magic `ECN1` (`45 43 4E 31`) |
| 4..5 | Payload version, unsigned little-endian 16-bit |
| 6..7 | Exact payload byte count, unsigned little-endian 16-bit (never 0) |
| 8.. | Payload bytes, without padding |

```mermaid
flowchart TD
    r(["ecu_nvm_read(id, version, data, size)"]) --> isr{"ISR?"}
    isr -- yes --> e1["-EWOULDBLOCK"]
    isr -- no --> args{"valid id, data, size?"}
    args -- no --> e2["-EINVAL"]
    args -- yes --> lock["lock mutex"] --> init{"initialized?"}
    init -- no --> e3["-EACCES"]
    init -- yes --> nvs["nvs_read() of the whole record into the scratch buffer<br/>(full read, so NVS checks the data CRC)"]
    nvs -- "driver error" --> e4["-EIO"]
    nvs -- "CRC error" --> e5["-EBADMSG"]
    nvs -- "not found" --> e6["-ENOENT"]
    nvs -- ok --> env{"magic ECN1, length != 0,<br/>length == stored size - 8?"}
    env -- no --> e5
    env -- yes --> ver{"version == expected?"}
    ver -- no --> e7["-EPROTONOSUPPORT"]
    ver -- yes --> sz{"length == expected size?"}
    sz -- no --> e8["-EMSGSIZE"]
    sz -- yes --> copy["copy payload to caller"] --> ok(["0"])
```

The envelope is serialized with Zephyr byte-order helpers, not with packed
structures.

How integrity is protected:

- The component selects `CONFIG_NVS_DATA_CRC=y`. The NVS CRC-32 protects the
  envelope and the payload, and the NVS ATE CRC-8 protects the metadata.
- The manager always reads the whole record, because NVS checks the data CRC
  only on a full read.
- The CRC detects accidental corruption. It is not authentication.

Telling CRC failures apart from driver failures:

- The pinned NVS returns `-EIO` for both a data CRC failure and a flash driver
  failure.
- To tell them apart, a small private forwarding flash device wraps the real
  driver. It records whether a read, write or erase failed and forwards
  everything else unchanged.
- An NVS `-EIO` with no driver failure becomes `-EBADMSG`; a real driver failure
  stays `-EIO`.
- Zephyr is not patched. NVS still owns lookup, CRC checking and recovery.

During recovery, NVS ignores incomplete or invalid **metadata** and may return
an older valid value, or report the record as absent. The manager cannot tell
such a lost record apart from an ID that was never written. Corruption in a
visible record's envelope or data is reported as `-EBADMSG`.

Enabling the NVS data CRC on an area that was written without it is
incompatible. Use a dedicated area with an explicit migration or erase
procedure, and never autoformat. The
[Zephyr NVS documentation](https://docs.zephyrproject.org/latest/services/storage/nvs/nvs.html)
covers CRC validation, interrupted writes, unchanged-data suppression and sector
requirements.

## Partition and linker configuration

`ecu_nvm_init()` checks the whole partition and returns `-ENODEV` unless all of
these hold:

- uniform power-of-two erase pages of at most 64 KiB, with one NVS sector per
  page;
- an offset and a size that are page-aligned;
- 2..65535 sectors;
- a power-of-two write block of at most 32 bytes;
- the largest record, plus its CRC and four aligned ATEs, fits in one sector.

Build-time checks:

- A missing alias fails the build.
- A build assertion forbids `CONFIG_NVS_INIT_BAD_MEMORY_REGION`, so storage is
  never formatted automatically.

| Board | Exclusive partition (flash offset) | Geometry | Status |
| --- | --- | --- | --- |
| Arduino UNO Q | `storage_partition`, `0xE0000..0x100000`, 128 KiB | 16 × 8192-byte sectors, 16-byte write block | Enabled by default |
| native_sim | `storage_partition`, `0xFC000..0x100000`, 16 KiB | 4 × 4096-byte sectors, 1-byte write block | Enabled; simulated, file-backed flash |
| S32K148 EVB | None | Driver unavailable in the pinned HAL | Disabled; startup logs a warning |

The `ecu-nvm` alias can point either at a `zephyr,mapped-partition` node (the
binding used in-tree since Zephyr v4.5.0) or at a child of a legacy
`fixed-partitions` node. For a mapped partition, `DT_REG_ADDR()` returns a CPU
address (UNO Q: `0x080E0000`), so the component and the tests use
`PARTITION_NODE_OFFSET()` for flash offsets.

On the UNO Q:

- The alias reuses the existing upstream node `partition@e0000`; the other
  partitions are unchanged.
- Declaring partitions does not constrain the linker. The application boots
  directly at `0x08000000`, without `CONFIG_USE_DT_CODE_PARTITION` and without
  MCUboot.
- `boards/arduino_uno_q.conf` limits `CONFIG_FLASH_LOAD_SIZE` to `0xE0000`, so
  the linked image cannot grow into the NVM area.
- For an XIP build on the same flash, the component asserts at build time that
  the image region does not overlap the partition.
- An MCUboot build needs its own code-partition and boot configuration.

On S32K148:

- The upstream FTFC flash controller is disabled.
- Enabling it fails in `drivers/flash/soc_flash_mcux.c`, because the pinned S32
  HAL lacks `fsl_flash.h`.
- Setting `CONFIG_ECU_NVM=y` on S32K1 therefore fails early with a clear CMake
  error.

Other boards must opt in. They must provide:

- an exclusive partition and the `ecu-nvm` alias;
- a linker region that keeps the image out of that partition;
- a supported flash driver.

Sharing the area with settings, file systems or bootloader data is not
supported.

## Application persistence example

`app/src/app_led_config.c` owns one record: ID `0x1000`, version 1, a single
payload byte that is 0 or 1. The default is *enabled*.

- `app_tasks_init()` calls `app_led_config_init()` before the task manager
  starts. It loads the value and starts the persistence thread.
- That thread exists only with `CONFIG_ECU_NVM`. Its priority is
  `CONFIG_APP_LED_PERSIST_PRIORITY` (default 8) and its stack size
  `CONFIG_APP_LED_PERSIST_STACK_SIZE` (default 2048).

```mermaid
sequenceDiagram
    autonumber
    participant U as UDS worker (RID 0xF002) or other caller
    participant CFG as app_led_config
    participant TM as Task manager (led_main)
    participant P as app_led_persistence_thread
    participant N as ecu_nvm
    U->>CFG: app_led_config_set_enabled(v)
    CFG->>CFG: spinlock: if changed, enabled = v, generation++
    CFG->>TM: ecu_task_notify(app_led_task, CONFIG_CHANGED)
    CFG-->>U: 0 (accepted in memory, not yet durable)
    TM->>CFG: app_led_config_request_persistence()
    CFG->>P: k_sem_give(config_wake)
    TM->>TM: re-evaluate LED with the new setting
    P->>CFG: spinlock: snapshot value and generation; dirty?
    alt dirty
        P->>N: ecu_nvm_write(0x1000, v1, 1 byte)  (blocking, no lock held)
        N-->>P: result
        P->>CFG: spinlock: record error; saved_generation = snapshot if ok
        opt a newer change arrived during the write
            P->>P: k_sem_give(config_wake) again
        end
    end
```

- **Changes during a write.** A change that arrives during a write stays dirty
  and triggers another pass. If the earlier write failed, the newer snapshot is
  still tried.
- **Failed writes.** A write that failed with no newer change keeps its error
  and its pending status. It is retried only when the setter is called again,
  even with the same value. There is no endless retry loop and no silent drop.
- **Coalescing.** Intermediate settings may coalesce into the latest one: this
  is state persistence, not a history log. High-frequency data such as CAN
  counters or LED transitions is never persisted.
- **Status.** `app_led_config_status()` reports the pending state and the
  errno of the last write.

RoutineControl `0xF002` exposes this setting over UDS:

- **Start** (`0x01`) takes one byte, 0 or 1.
- **Results** (`0x03`) takes no input.
- Both return three bytes: `[enabled, pending, last write failed]`.
- **Errors:** stop returns NRC `0x12`, a wrong length `0x13`, a value above 1
  `0x31`, and a rejected setter `0x22`.
- A positive start response means the setting was accepted **in memory**. It is
  not an acknowledgement that the value is durable.
- The handler never writes flash.
- Production use needs an authorization policy from the application.

## Flash timing, wear and hardware validation

Software design cannot remove hardware flash stalls. On single-bank controllers,
programming and erasing can stall instruction fetch for every thread and delay
CAN ISRs. Some drivers also mask interrupts; the pinned MCUX driver does.

On the UNO Q, the NVM area is in bank 1, which also holds the direct-boot image.
CAN reception, can_comm TX timing and UDS deadlines can therefore all be
affected. No real-time-safe write is guaranteed.

Before enabling persistence in a real ECU workload, measure on the target:

1. The worst-case latency of read, write, delete and erase/GC. Include a
   nearly full partition, unchanged writes and concurrent requests.
2. CAN RX drops, TX spacing and UDS poll gaps, P2 deadlines and transport
   timeouts during those operations, using timestamps, GPIO toggles or tracing.
3. That records persist and deletions hold after a reset and after full power
   removal, together with the version and size mismatch policy on the next
   boot.
4. Stack headroom of the persistence thread, the task manager, CAN and UDS on all
   error paths.

None of these target measurements has been made yet. Native flash simulation
validates the software behaviour only. It does not cover hardware stalls, wear,
power loss, bootloader compatibility or timing. Plan write frequency from the
device's endurance specification.

## Configuration

| Kconfig symbol | Default | Range | Meaning |
| --- | --- | --- | --- |
| `CONFIG_ECU_NVM` | y on native_sim and UNO Q (root `Kconfig`) | | Enable. Selects `FLASH`, `FLASH_MAP`, `FLASH_PAGE_LAYOUT`, `NVS`, `NVS_DATA_CRC` |
| `CONFIG_ECU_NVM_MAX_PAYLOAD_SIZE` | 256 | 1–4096 | Largest payload, which is also the size of the shared scratch buffer |
| `CONFIG_APP_LED_PERSIST_STACK_SIZE` | 2048 | 1024–16384 | Demo persistence thread stack, in bytes (root `Kconfig`) |
| `CONFIG_APP_LED_PERSIST_PRIORITY` | 8 | 0–14 | Demo persistence thread priority (root `Kconfig`) |

## Automated verification

| Suite | Covers |
| --- | --- |
| `tests/nvm` | Argument, ID and ISR rejection; explicit init; invalid region rejected without autoformat, then retry; version, size and unchanged writes; malformed envelopes with valid NVS CRC; data bit corruption; distinct driver I/O failures; concurrent callers; sector rotation and GC; full storage; read-only remount |
| `tests/nvm_backend` | Production NVS adapter with fault injection: device readiness, erase-page geometry and uniformity, write alignment and capacity, NVS result classification, observed driver failures |
| `tests/nvm_app` | Init order; missing-record default; rejecting newer or invalid configuration; callbacks handing work to the SWC thread; updates during a held write; no writes for unchanged values; visible error and explicit retry |
| `tests/nvm_reboot` | native_sim software reboot with file-backed flash. Records, tombstones and version and size errors survive a process restart (not a physical power cycle) |

Twister and the component coverage report include these suites automatically.
`tools/test_nvm_socketcan.py` runs the real application twice over SocketCAN,
sharing one temporary flash file. It checks RoutineControl `0xF002` validation,
the durability status and the restored setting in the second process. GitHub CI
and `tools/run_ci.sh` run it after the application smoke test; see
[Testing](../testing/overview.md).

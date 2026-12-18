# Architecture

ZephyrECU is a small set of Zephyr modules, the **components**, plus a demo
application made of **SWCs** (software components) wired together by
`src/main.c`. Each component is a Zephyr module with its own `Kconfig`, listed
in `EXTRA_ZEPHYR_MODULES` in the root `CMakeLists.txt`. Each has one public
header, documented in the API reference.

| Component | Header | Role | Details |
| --- | --- | --- | --- |
| `can_if` | `can_if.h` | Sole owner of the CAN controller: RX routing, raw TX | [CAN interface](components/can-if.md) |
| `can_comm` | `can_comm.h`, generated `can_cfg.h` / `can_signals.h` | DBC signals: RX cache and callbacks, TX scheduling | [CAN communication](components/can-comm.md), [DBC code generation](components/dbc-codegen.md) |
| `diag_uds` | `diag_uds.h` | UDS server (iso14229 + isotp-c) over can_if | [UDS diagnostics](components/diag-uds.md) |
| `nvm` | `ecu_nvm.h` | Versioned persistent records on NVS | [Persistent data](components/nvm.md) |
| `task_manager` | `ecu_task_manager.h` | Periodic and event-driven application callbacks on one thread | [Task manager](components/task-manager.md) |

## Layers

```mermaid
flowchart TB
    subgraph APP["Application (app/, src/main.c)"]
        main["main.c<br/>startup orchestration"]
        tasks["app_tasks<br/>LED + monitor tasks"]
        ledcfg["app_led_config<br/>persisted LED enable"]
        diag["app_diag<br/>DIDs / routines"]
        led["app_led<br/>led0 / led1"]
    end
    subgraph COMP["ZephyrECU components (components/)"]
        tm["task_manager"]
        comm["can_comm"]
        uds["diag_uds"]
        nvm["nvm"]
        cif["can_if"]
    end
    subgraph EXT["Generated and third-party"]
        gen["can_cfg / can_signals<br/>(generated from DBC)"]
        iso["iso14229 + isotp-c<br/>(west module)"]
    end
    subgraph ZEPHYR["Zephyr RTOS"]
        can["CAN driver"]
        gpio["GPIO"]
        nvs["NVS + Flash Map + flash driver"]
        kernel["Kernel: threads, msgq, sem, mutex"]
    end
    main --> tasks & diag & led & ledcfg
    main --> cif & comm & uds & nvm & tm
    tasks --> comm & tm & led & ledcfg
    ledcfg --> nvm & tasks
    diag --> uds & led & ledcfg
    comm --> cif & gen
    uds --> cif & iso
    cif --> can
    nvm --> nvs
    led --> gpio
    tm --> kernel
```

Rules that hold throughout the code base:

- Only `can_if` calls Zephyr CAN APIs. `can_comm` and `diag_uds` are its two
  consumers and never touch the driver.
- Components do not depend on the application. The application uses only the
  public headers.
- `app_led_config` and `app_tasks` include each other. The LED task triggers
  persistence, and a configuration change notifies the LED task. This is the
  only cycle, and it stays inside the demo application.
- iso14229 is a west module pinned in `west.yml`. The generated `can_comm`
  sources are committed to Git.

## Threads

All repository threads are created suspended (`K_THREAD_DEFINE` with
`SYS_FOREVER_MS`) and started explicitly during startup.

| Thread | Owner | Default priority | Default stack | Kconfig | Started by |
| --- | --- | --- | --- | --- | --- |
| `worker_id` (UDS worker) | diag_uds | 4 | 4096 | `CONFIG_DIAG_UDS_PRIORITY`, `_STACK_SIZE`, `_POLL_MS` | `diag_uds_start()` |
| `dispatcher_id` (CAN RX dispatcher) | can_if | 5 | 2048 | `CONFIG_CAN_IF_DISPATCH_PRIORITY`, `_STACK_SIZE` | `can_if_start()` |
| `comm_id` (CAN TX scheduler) | can_comm | 6 | 2048 | `CONFIG_CAN_COMM_PRIORITY`, `_STACK_SIZE` | `can_comm_start()` |
| `ecu_task_thread` (application tasks) | task_manager | 7 | 2048 | `CONFIG_ECU_TASK_MANAGER_PRIORITY`, `_STACK_SIZE` | `ecu_task_manager_start()` |
| `app_led_persistence_thread` | app_led_config (only with `CONFIG_ECU_NVM`) | 8 | 2048 | `CONFIG_APP_LED_PERSIST_PRIORITY`, `_STACK_SIZE` | `app_led_config_init()` |

The main thread returns after startup. Zephyr's own threads (idle, logging,
system workqueue) also run, and so does the RX thread of the native_sim
SocketCAN driver (upstream priority 2).

Callback execution contexts:

| Callback | Runs on |
| --- | --- |
| `can_if` RX consumers, which includes all `can_comm` PDU and signal callbacks | `can_if` dispatcher thread |
| `can_if` TX completion, and `can_comm`/`diag_uds` completion hooks | Driver context, possibly an ISR |
| UDS DID and routine handlers | UDS worker thread |
| Task callbacks | `ecu_task_thread` |
| `ecu_nvm_write()` / `ecu_nvm_delete()` | Only SWC-owned threads, never any of the contexts above |

## Startup sequence

`src/main.c` initializes everything before starting any thread. If any step
fails, it logs the error and returns; there is no rollback, so threads that are
already running keep running.

```mermaid
sequenceDiagram
    autonumber
    participant M as main()
    participant LED as app_led
    participant NVM as ecu_nvm
    participant IF as can_if
    participant CC as can_comm
    participant AT as app_tasks / app_led_config
    participant UDS as diag_uds
    participant AD as app_diag
    participant TM as task_manager
    M->>LED: app_led_init() (both LEDs off)
    opt CONFIG_ECU_NVM
        M->>NVM: ecu_nvm_init() (mount NVS)
    end
    M->>IF: can_if_init() (normal mode, state callback)
    M->>CC: can_comm_init() (RX routes 0x120, 0x18FF0101)
    M->>AT: app_tasks_init()
    AT->>NVM: ecu_nvm_read(0x1000) and start the persistence thread
    AT->>CC: register LedRequest and Demand signal callbacks
    M->>UDS: diag_uds_init() (RX routes 0x7E0, 0x7DF)
    M->>AD: app_diag_register() (F190, F186, F001, F002)
    M->>IF: can_if_start() (controller and dispatcher thread)
    M->>UDS: diag_uds_start() (worker, waits up to 100 ms)
    M->>CC: can_comm_start() (TX scheduler)
    M->>TM: ecu_task_manager_start() (application tasks)
    M->>M: LOG "ZephyrECU CAN and diagnostics ready", return
```

The order matters:

- Routes and handlers must be registered before their component starts, because
  registration freezes on start.
- `can_comm_start()` and `diag_uds_start()` return `-EACCES` while `can_if` is
  still stopped.
- Configuration must be loaded before `ecu_task_manager_start()`, so that no
  task sees an uninitialized setting.

## Main runtime flows

### LED command: CAN to GPIO

```mermaid
sequenceDiagram
    autonumber
    participant BUS as CAN bus
    participant D as can_if dispatcher (prio 5)
    participant CC as can_comm
    participant TM as ecu_task_thread (prio 7)
    participant LED as app_led / led0
    BUS->>D: LedCommand 0x120 (driver ISR → RX queue)
    D->>CC: receive(): decode, range-check, update cache
    CC->>TM: LedRequest changed → on_led_command() → ecu_task_notify(CAN_RX)
    TM->>CC: led_main(): can_comm_get_signal(LedRequest)
    TM->>LED: app_led_set(config enabled and valid and raw != 0)
    Note over TM: Every 100 ms led_main also runs with events == 0, so after the 60 ms RX timeout the LED goes off
```

### Demand to StatusEvent, and periodic status

```mermaid
sequenceDiagram
    autonumber
    participant D as can_if dispatcher (prio 5)
    participant CC as can_comm cache
    participant S as can_comm scheduler (prio 6)
    participant TM as ecu_task_thread (prio 7)
    participant IF as can_if_send
    D->>CC: Demand changed → on_demand(): EventCount++, EventValue = f(Demand)
    CC->>CC: EventValue is TRIGGERED_ON_CHANGE → pending_trigger
    S->>IF: StatusEvent 0x221 (min-delay 15 ms)
    loop every 10 ms
        TM->>CC: monitor_main(): Counter++, LedStatus = LED state
    end
    loop every 40 ms
        S->>IF: StatusPeriodic 0x220
    end
```

### Diagnostics and persistence

UDS requests go through the dispatcher into the UDS worker, which calls the
demo handlers and replies on `0x7E8`; see the request diagram in
[diag-uds.md](components/diag-uds.md). Routine `0xF002` changes the LED setting in memory.
The LED task then wakes the persistence thread, which performs the blocking NVM
write; see the persistence diagram in [nvm.md](components/nvm.md).

## Build, documentation and CI

```mermaid
flowchart LR
    dbc["dbc/automotive.dbc<br/>dbc/can_policy.yaml"] -->|"tools/dbc_codegen.py<br/>(manual, committed)"| gen["components/can_comm/generated"]
    gen --> build
    src["components/, app/, src/"] --> build["west build<br/>(CMake + Zephyr)"]
    build --> fw["build/zephyr/zephyr.elf / .exe"]
    hdr["public headers + docs/**/*.md + README.md"] --> dox["doxygen docs/doxygen/Doxyfile<br/>(target zephyrecu_docs, part of every build<br/>when Doxygen is installed)"]
    build -.-> dox
    dox --> api["docs/api/html (gitignored)"]
    subgraph CI["GitHub Actions (.github/workflows/ci.yml)"]
        j1["codegen: fixtures + codec oracle"]
        j2["docs: Doxygen, warnings as errors"]
        j3["native-sim: Twister + coverage + SocketCAN integration"]
        j4["windows-build: s32k148_evb, arduino_uno_q"]
        j5["publish-pages (main only):<br/>coverage at /, API docs at /api/"]
        j1 & j2 & j3 & j4 --> j5
    end
```

- **Firmware builds** compile the committed generated sources and need neither
  Python nor cantools.
- **Documentation:** the `zephyrecu_docs` target runs Doxygen when a header, a
  page or the Doxygen configuration changes. If Doxygen is not installed, CMake
  prints a warning and the firmware build continues. To skip it, pass
  `-DZEPHYRECU_DOCS=OFF`.
- **Testing:** [Testing](testing/overview.md) describes the unit tests, the integration
  tests, the Docker runner (`tools/run_docker.sh`) and the CI jobs.

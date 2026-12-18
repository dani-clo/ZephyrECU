# CAN communication (can_comm)

## Overview

`can_comm` provides signal-level access to the CAN messages (PDUs) described in the
DBC. It sits on top of [`can_if`](can-if.md) and below the application SWCs:

- **RX:** one `can_if` route per RX PDU. Received frames are validated, decoded
  and range-checked into a signal cache, then PDU and signal callbacks are
  notified.
- **TX:** setters update the cache and the PDU buffer, and one scheduler thread
  sends PERIODIC, EVENT and MIXED PDUs through `can_if_send()`.
- **Configuration:** the PDU and signal tables, enums and typed accessors are C
  sources generated from the DBC. See [DBC code generation](dbc-codegen.md).

CAN filters, driver callbacks, controller start and raw sends remain in `can_if`.
`diag_uds` uses the same controller independently. See
[Architecture](../architecture.md) for the system view. Every return code is listed
in the API reference (`can_comm.h`, Doxygen group *CAN communication*).

Two headers form the public API:

- `can_comm.h`: generic access by `can_pdu_id_t` / `can_signal_id_t`. It includes
  the generated `can_cfg.h`, which defines those enums and
  `CAN_COMM_MAX_PDU_SIGNALS`.
- `can_signals.h` (generated): typed raw accessors such as
  `can_signal_status_event_event_value_set_raw()`, plus the
  `can_signal_decode()` / `can_signal_encode()` codec.

## Demo PDUs

| PDU | CAN ID | DLC | Direction and mode |
| --- | --- | --- | --- |
| LedCommand | standard `0x120` | 4 | RX, 60 ms timeout |
| VehicleFeedback | extended `0x18FF0101` | 8 | RX, 100 ms timeout |
| StatusPeriodic | standard `0x220` | 2 | TX PERIODIC, 40 ms |
| StatusEvent | standard `0x221` | 3 | TX EVENT, 15 ms min-delay |
| StatusMixed | standard `0x222` | 3 | TX MIXED, 100 ms, 20 ms min-delay |

LedCommand contains `LedRequest` and the Motorola signed signal `Demand`.
VehicleFeedback contains the Intel unsigned 32-bit signal `Counter` and the
Motorola signed signal `Temperature`. The DBC defines their layout and scaling.
Generated C names include both the PDU name and the signal name, so repeated
signal names such as `Counter` stay distinct.

## Lifecycle

```c
can_if_init();
can_comm_init();               /* registers RX routes, loads initial values */
/* register can_comm callbacks (and diag_uds handlers) here */
can_if_start();
can_comm_start();              /* freezes registration, starts the TX scheduler */
```

- All public calls are thread-only; an ISR gets `-EWOULDBLOCK`. Getters, setters
  and triggers return `-EACCES` before `can_comm_init()`.
- If a route registration fails, `can_comm_init()` can be retried. Routes
  already registered are kept and not duplicated.
- `can_comm_start()` returns `-EACCES` until `can_if` has started. Frames
  received between `can_if_start()` and `can_comm_start()` are **dropped and not
  counted**, so keep that window short.
- The lifecycle is one-shot: there is no stop, reset or unregister operation.
  Callbacks and contexts must stay valid for the application lifetime.
- Registration rules:
  - a duplicate callback/context pair returns `-EALREADY`;
  - a full registry (`CONFIG_CAN_COMM_MAX_CALLBACKS` per PDU or signal) returns
    `-ENOSPC`;
  - registering after start returns `-EBUSY`;
  - registering on a **TX** PDU or signal returns `-EACCES`.

## Reading and writing signals

`can_comm_get_signal()` returns a `can_comm_sample_t` with these fields:

- the raw integer value;
- the physical value, `raw * scale + offset`;
- `received` and `valid`;
- the RX age in milliseconds.

`can_comm_set_signal_raw()` takes an unscaled integer and rejects values outside
the DBC bit-width and physical bounds with `-ERANGE`. It returns `-EACCES` for
signals of RX PDUs. The generated typed accessors use the smallest suitable
8/16/32-bit C type:

```c
can_signal_status_event_event_value_set_raw(-123);
can_signal_led_command_led_request_get_raw(&raw, &valid);
```

- **TX samples** are always valid and contain the current cache value: the
  initial value or the last one written. They do not confirm bus delivery.
- **RX samples** are invalid before the first reception and once
  `age >= timeout`. The getter still succeeds and keeps the last value, so
  callers must check `valid`. The age starts when the dispatcher accepts the PDU;
  there is no hardware RX timestamp. Invalid PDUs do not refresh the age.
- There is no timeout callback. A consumer that needs to act on stale data must
  poll validity at a suitable interval. The demo LED task does this every
  100 ms. A PDU becoming valid again does not count as a signal change.

## RX path and notifications

```mermaid
sequenceDiagram
    autonumber
    participant D as can_if dispatcher thread
    participant R as can_comm receive()
    participant C as Signal cache (mutex)
    participant A as App callbacks
    D->>R: frame for an RX PDU route
    R->>C: lock
    alt can_comm not started
        R->>C: unlock, frame dropped (not counted)
    else
        R->>R: check DLC, ID and type, decode every signal, range-check
        alt any check fails
            R->>C: rx_invalid++, unlock (whole PDU rejected)
        else valid
            R->>C: update raw cache, PDU state, age, rx_pdus++
            R->>C: unlock
            R->>A: PDU callbacks (every valid reception)
            R->>A: signal callbacks (only changed signals, first reception counts)
        end
    end
```

- Each PDU requires its exact DLC and a valid raw value for every signal. A
  malformed PDU is rejected as a whole.
- Signals are decoded into temporary storage first; the whole cache is then
  updated under one mutex. No client callback and no driver send runs while that
  mutex is held.
- PDU callbacks receive an immutable snapshot with the original bytes and the
  raw values in generated signal order. Signal callbacks receive their own value
  snapshot.
- Other threads can use getters and setters at the same time. Separate getter
  calls are not one multi-signal transaction.
- Callbacks run on the `can_if` dispatcher thread, which they share with
  `diag_uds` enqueueing. They may call getters, setters and
  `can_comm_trigger_tx()`, but must stay brief: slow callbacks can overflow the
  common CAN RX queue (see [can-if.md](can-if.md)). `can_comm` has no RX queue
  of its own.

## TX scheduler

One thread (`comm_id`) is created suspended at boot and started by
`can_comm_start()`. It runs one scheduling pass, sleeps 1 ms and repeats, using
absolute 64-bit uptime deadlines. The component therefore requires
`CONFIG_SYS_CLOCK_TICKS_PER_SEC >= 1000`.

TX behaviour by PDU mode:

| Mode | Sends when | Ignores |
| --- | --- | --- |
| PERIODIC | Its periodic deadline passes | Setters (they only update the cache) and triggers, which return `-EACCES` |
| EVENT | `can_comm_trigger_tx()` is called, or a `TRIGGERED_ON_CHANGE` signal is written with a new value | `PENDING` writes and unchanged values |
| MIXED | A periodic deadline passes or an event arrives, through one shared send path | Nothing; events never move the periodic grid, and simultaneous requests produce one frame |

```mermaid
flowchart TD
    start(["scheduler pass, every 1 ms"]) --> pick["next PDU, rotating start"]
    pick --> rx{"RX PDU?"}
    rx -- yes --> to{"valid and age >= timeout?"}
    to -- yes --> inv["mark invalid, rx_timeouts++"] --> more
    to -- no --> more
    rx -- no --> comp{"completion ready?"}
    comp -- yes --> done["clear in_flight, tx_completed++ or tx_completion_errors++"] --> per
    comp -- no --> per{"periodic deadline passed?"}
    per -- yes --> pend["pending_periodic = true, advance on grid, skip missed periods"] --> gate
    per -- no --> gate{"in flight, nothing pending, or min_delay not elapsed?"}
    gate -- yes --> more
    gate -- no --> send["snapshot PDU, clear pending, in_flight = true, can_if_send"]
    send --> res{"result"}
    res -- "-EAGAIN" --> retry["restore pending flags, tx_busy++"] --> more
    res -- "0" --> ok["tx_submitted++, record attempt time"] --> more
    res -- other --> err["tx_submit_errors++, clear in_flight, record attempt time"] --> more
    more{"more PDUs?"} -- yes --> pick
    more -- no --> sleep(["sleep 1 ms"])
```

- **First transmission:** the first periodic deadline is start + period, so
  nothing is sent at t = 0. Triggers and on-change writes made between
  `can_comm_init()` and `can_comm_start()` stay pending and are sent once the
  scheduler runs.
- **Coalescing:** event requests coalesce into one flag. A transmission copies
  the newest coherent PDU data. Events that arrive during a submission or while
  a frame is in flight stay pending for a later send. Each PDU has at most one
  frame in flight. The shared `can_if` TX slot arbitrates between all
  application and diagnostic traffic.
- **Minimum delay:** it counts from the last submission attempt that returned
  anything other than `-EAGAIN`, and applies to both periodic and event sends. It
  can defer a periodic send, but the next deadline stays on its original grid.
- **Missed periods** coalesce: there is no catch-up burst. The scan order rotates
  so that the first PDU is not favoured when the TX slot is busy.
- **Errors:**
  - `-EAGAIN` keeps the request pending for the next pass, with the latest data.
  - Any other submission error consumes the attempt and is counted. Only the
    next periodic deadline or a new event retries.
  - Completion errors are counted separately and do not replay stale data.
  - The driver completion callback only publishes atomic status to the
    scheduler, including when it runs inline or in an ISR.
  - A completion that never arrives leaves the PDU in flight. There is no
    speculative retry that could duplicate a physical send. The native driver
    limitation described in [can-if.md](can-if.md) applies.

`can_comm_get_stats()` returns a mutex-consistent copy of these wrapping 32-bit
counters:

- RX: `rx_pdus`, `rx_invalid`, `rx_timeouts`;
- TX: `tx_submitted`, `tx_completed`, `tx_submit_errors`,
  `tx_completion_errors`, `tx_busy`.

## Configuration

| Kconfig symbol | Default | Range | Meaning |
| --- | --- | --- | --- |
| `CONFIG_CAN_COMM` | n | | Enable the component. Depends on `CAN_IF` and `SYS_CLOCK_TICKS_PER_SEC >= 1000` |
| `CONFIG_CAN_COMM_MAX_CALLBACKS` | 4 | 1–16 | Callbacks per RX PDU and per RX signal |
| `CONFIG_CAN_COMM_STACK_SIZE` | 2048 | 1024–16384 | TX scheduler stack, in bytes |
| `CONFIG_CAN_COMM_PRIORITY` | 6 | 0–14 | TX scheduler priority (below the CAN dispatcher at 5 and UDS at 4) |

Dispatch latency depends on the RTOS tick, on other work and, on native_sim, on
the host.

## Usage and test coverage

The demo application uses `can_comm` from `app/src/app_tasks.c`, which works as
follows:

- An `LedRequest` signal callback notifies the LED task, which reads the signal
  and drives `led0`.
- A `Demand` signal callback writes `StatusEvent.EventCount` and `EventValue`.
  `EventValue` is `TRIGGERED_ON_CHANGE`, so writing it sends `0x221`.
- A 10 ms monitor task writes `StatusPeriodic.Counter` and `LedStatus`, which
  are sent every 40 ms.

The dedicated exerciser (`tests/can_comm_socketcan`) tests the component without
the application. Native tests do not establish hardware CAN electrical
behaviour, target scheduling latency or stack high-water margins.

# CAN interface (can_if)

## Overview

`can_if` is the lowest ZephyrECU layer and the **only** code that calls Zephyr CAN
APIs. It owns the `zephyr,canbus` controller selected in Devicetree and provides:

- normal-mode configuration and controller start;
- exact-ID RX routes, each backed by one hardware filter, with one or more
  software consumers;
- one dispatcher thread that delivers received frames to consumers;
- non-blocking raw TX with at most one frame outstanding;
- atomic counters and controller state.

`can_comm` (application signals) and `diag_uds` (diagnostics) are its two
consumers in the demo. See [Architecture](../architecture.md) for the full picture
and the API reference (`can_if.h`, Doxygen group *CAN interface*) for every
function's return codes.

Terms used below:

- **Route:** one CAN identifier plus frame type (standard or extended).
- **Consumer:** a callback/context pair registered on a route.
- **Ingress:** the driver RX callback that copies frames into the queue.
- **TX slot:** the single internal buffer that holds the frame being sent.

## Lifecycle

All lifecycle calls are thread-only (an ISR gets `-EWOULDBLOCK`) and
non-blocking: a concurrent lifecycle call gets `-EBUSY` instead of waiting.

```c
can_if_init();                 /* device ready, normal mode, state callback */
can_if_register_rx(...);       /* once per consumer, before start */
can_if_start();                /* controller + dispatcher thread; freezes routes */
```

- Repeating a successful `can_if_init()` or `can_if_start()` returns `-EALREADY`.
  A failed call can be retried.
- Registering before init returns `-EACCES`; after start it returns `-EBUSY`.
- `can_if_send()` before start returns `-ENETDOWN`.
- Before start, `can_if_get_stats()` reports `CAN_IF_STOPPED`. `can_comm_start()`
  and `diag_uds_start()` use this to refuse to start before CAN.
- There is no stop, restart, unregister or software recovery API. The
  application initializes once for its whole lifetime.

Bitrate and controller selection are Devicetree responsibilities. For example, the
UNO Q board keeps its upstream 125 kbit/s setting.

## RX routing

`can_if_register_rx(id, extended, callback, context)` takes an **exact** 11-bit or
29-bit identifier; there is no mask or wildcard API.

- Standard and extended frames with the same numeric ID are different routes.
- The first consumer of a route installs one full-mask hardware filter. Further
  consumers share it and are called in registration order.
- The same callback/context pair on the same route returns `-EALREADY`. The same
  callback with a different context is allowed.
- `-ENOSPC` means that the route table (`CONFIG_CAN_IF_MAX_ROUTES`) or the route's
  consumer slots (`CONFIG_CAN_IF_MAX_CONSUMERS`) are full. A failed hardware
  filter installation does not consume a route entry.
- Callbacks and contexts must stay valid for the application lifetime.

Only Classical CAN **data** frames are delivered. The dispatcher rejects invalid
IDs, DLC > 8, RTR, FD, BRS, ESI and unknown flags before any consumer runs, and
counts them in `rx_invalid`. Drivers may discard unsupported frame types before
ingress; those never reach the counters. Zero-length frames are valid.

```mermaid
sequenceDiagram
    autonumber
    participant DRV as CAN driver (ISR or driver thread)
    participant Q as RX k_msgq
    participant D as can_if dispatcher thread
    participant C as Consumers (can_comm, diag_uds)
    DRV->>Q: rx_ingress(): k_msgq_put(K_NO_WAIT)
    alt queue full
        Q-->>DRV: rejected, rx_dropped++ (newest frame lost)
    else
        Q-->>DRV: rx_queued++
    end
    D->>Q: k_msgq_get(K_FOREVER)
    D->>D: validate flags, DLC, ID (else rx_invalid++)
    D->>D: find route (else rx_unmatched++)
    loop each consumer, registration order
        D->>C: callback(frame, context), rx_callbacks++
    end
    D->>D: rx_dispatched++
```

### RX context, memory and backpressure

- The ingress callback runs in driver context, possibly an ISR. It copies the
  whole Zephyr frame into a fixed `k_msgq` with `K_NO_WAIT` and updates one
  atomic counter. It never decodes, logs, blocks, allocates or calls
  application code.
- On overflow the **newest frame is dropped**. Frames already queued keep FIFO
  order. Drops are visible in `rx_dropped`, without per-frame logging.
- The dispatcher thread starts only after the controller starts. It blocks on an
  empty queue and otherwise drains the queue continuously.
- Each frame is copied into a zero-initialized `can_if_frame_t`; bytes beyond
  DLC are zero. Consumers borrow it until they return and must copy it to keep
  it.
- Consumers run on the dispatcher thread and must be brief. Slow consumers delay
  every route and eventually cause queue drops; the SocketCAN integration test
  deliberately demonstrates this.
- The route table is immutable while the dispatcher runs, so dispatch needs no
  lock.

## TX submission and completion

`can_if_send(frame, callback, context)` is thread-only. It validates the frame,
copies it into the TX slot and calls `can_send()` with `K_NO_WAIT` and an internal
completion callback. It never uses Zephyr's synchronous NULL-callback path,
which waits indefinitely for completion.

```mermaid
sequenceDiagram
    autonumber
    participant T as Caller thread
    participant IF as can_if_send()
    participant DRV as CAN driver
    T->>IF: can_if_send(frame, cb, ctx)
    IF->>IF: try-lock submit mutex and CAS tx_pending 0→1
    alt slot busy or concurrent submission
        IF-->>T: -EAGAIN (tx_busy++)
    else slot acquired
        IF->>IF: copy frame into TX slot
        IF->>DRV: can_send(K_NO_WAIT, tx_done)
        alt driver rejects
            DRV-->>IF: error
            IF->>IF: tx_submit_errors++, release slot
            IF-->>T: error (no callback follows)
        else accepted
            IF-->>T: 0 (submitted, not yet transmitted)
            DRV-)IF: tx_done(status), possibly ISR, possibly before send() returns
            IF->>IF: tx_completed++ or tx_completion_errors++
            IF-)T: cb(status, ctx)
            IF->>IF: clear tx_pending (slot free)
        end
    end
```

- A return of **0** means that the driver **accepted** the frame, not that it was
  transmitted.
- Only **one** frame can be outstanding; this limit is fixed in the code, not set
  through Kconfig. While a frame is outstanding, or another submission is in
  progress, the call returns `-EAGAIN`. There is no internal queue and no retry:
  the caller chooses its own retry or coalescing policy. Frames that were
  submitted successfully cannot overtake each other.
- A driver submission error is returned unchanged and releases the slot. No
  completion callback follows.
- The optional completion callback receives the driver status unchanged. It may
  run in ISR context and before `can_if_send()` returns. It must not block and
  must not call `can_if_send()`. The slot stays occupied until the callback
  returns.
- The caller may reuse its frame as soon as `can_if_send()` returns. The callback
  context must stay valid until completion. Because a failing driver may never
  complete, use a long-lived context.
- The slot is never reused on a timeout, because a late completion must never
  reference a reused payload or context. If a driver never reports completion,
  `tx_pending` stays true and every later send returns `-EAGAIN`. This state is
  visible in the stats, but recovering from it automatically is out of scope.

## Controller state and statistics

The state-change callback only updates atomic state, the bus-off count and the
driver RX/TX error counters. The initial state is sampled after start. No
logging and no application callbacks run there. Bus-off recovery follows the
upstream normal-mode driver; `can_if` adds no restart policy of its own.

`can_if_get_stats()` is callable from threads and ISRs. Each field is read
atomically, but the result is not a transactional snapshot. Counters wrap at 32
bits.

- `rx_queued`: successful ingress copies.
- `rx_dispatched`: valid routed frames, counted after all consumers return.
- `rx_callbacks`: individual consumer calls.
- `rx_unmatched`: valid frames with no route. This is a defensive count and is
  normally zero with exact hardware filters.
- `tx_busy`: local `-EAGAIN` contention, counted separately from
  `tx_submit_errors` (driver rejections).
- `last_tx_error`: the most recent submission or completion error. It is not
  cleared by a later success.

## Configuration

| Kconfig symbol | Default | Range | Meaning |
| --- | --- | --- | --- |
| `CONFIG_CAN_IF` | n | | Enable the component (depends on `CAN`) |
| `CONFIG_CAN_IF_RX_QUEUE_SIZE` | 32 | 1–256 | RX queue capacity, in frames |
| `CONFIG_CAN_IF_MAX_ROUTES` | 8 | 1–64 | Distinct routes, which equals the number of hardware filters |
| `CONFIG_CAN_IF_MAX_CONSUMERS` | 4 | 1–16 | Consumers per route |
| `CONFIG_CAN_IF_DISPATCH_STACK_SIZE` | 2048 | 1024–16384 | Dispatcher stack, in bytes |
| `CONFIG_CAN_IF_DISPATCH_PRIORITY` | 5 | 0–14 | Dispatcher preemptive priority |

The TX slot (one outstanding frame) is fixed and has no Kconfig option.

## Limitations and native driver notes

Hardware ISR latency, stack high-water marks and timing remain on-target
validation tasks.

These notes describe the upstream native (SocketCAN) driver in Zephyr v4.5.0.
They come from upstream and are not enforced by this repository.

- Its RX thread runs at priority 2, so it can enqueue promptly while the
  priority-5 dispatcher runs.
- It does not implement state-change notifications. While started, it reports
  error-active with zero error counters, so it cannot exercise bus-off or
  electrical errors. Unit tests inject those events through Zephyr's fake
  driver; physical verification requires a board.
- `can_native_linux_send()` logs a failed host write but returns 0, and can leave
  its TX semaphore occupied without a completion. An interface-down or write
  failure can therefore look like a successful submission followed by a TX
  that stays pending forever. `can_if` reports the driver's result faithfully
  and does not claim the frame was transmitted. Keep `vcan0` up during
  integration tests, and restart the simulator after such a host interface
  failure.

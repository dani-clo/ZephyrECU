# Application task manager (ecu_task_manager)

## Overview

`task_manager` runs short application callbacks one after another on one
dedicated Zephyr thread, `ecu_task_thread`. Each task has an optional period and
a 32-bit event mask. ISRs and threads post events with `ecu_task_notify()`, and
the task runs on its period or when events arrive, whichever comes first.

Tasks are defined at build time. There is no dynamic registration, allocation,
per-task priority, stop API or shutdown. Component threads (the `can_if`
dispatcher, the `can_comm` scheduler, the UDS worker and SWC persistence threads)
keep their own scheduling. See [Architecture](../architecture.md) for how they fit
together. Every return code is listed in the API reference
(`ecu_task_manager.h`, Doxygen group *Application task manager*).

To use it, enable `CONFIG_ECU_TASK_MANAGER`, add the component to
`EXTRA_ZEPHYR_MODULES` and include `ecu_task_manager.h`.

## Defining tasks

```c
static void monitor(uint32_t events) { /* short application processing */ }
ECU_TASK_DEFINE(monitor_task, monitor, 10);   /* 10 ms period */
/* In another file or header: ECU_TASK_DECLARE(monitor_task); */
```

- `ECU_TASK_DEFINE(name, cb, ms)` emits a static descriptor and its runtime
  state, plus a constant public handle called `name`, of type `ecu_task_id_t`.
- **Names** must be unique across the application. Descriptors live in a ROM
  iterable section sorted by symbol name, so **dispatch order is the lexical
  order of the names**, whatever the source file or translation unit. This order
  also breaks ties between simultaneous deadlines.
- **Callbacks** must not be NULL. The macro does not check this and a NULL
  callback crashes the worker.
- **Periods** are compile-time constants in milliseconds, in the range
  [0, UINT32_MAX]. Period 0 means event-only. Other periods are rounded up to
  whole ticks.
- The macro's internal structures are visible only so that they can be stored
  statically. Do not inspect, modify or fabricate them.

## Lifecycle

- `ecu_task_manager_start()`:
  - is thread-only; an ISR gets `-EWOULDBLOCK`;
  - succeeds for exactly one caller; repeated or concurrent calls get
    `-EALREADY`.
- No callback runs before start. The first periodic release of every task is one
  period after the common start time.
- The worker priority is lower than the startup code in `main()`, so in the demo
  callbacks start running once `main()` returns or blocks. Application data must
  be ready before start.
- Having no tasks at all is valid; the worker then sleeps forever.

The order in the demo's `src/main.c` is: infrastructure and NVM init, then SWC
configuration loads, then CAN callback registration, then CAN, UDS and can_comm
start, and finally `ecu_task_manager_start()`. The LED configuration is loaded
from NVM inside `app_tasks_init()`, before the task manager starts.

## Events and execution

`ecu_task_notify(task, mask)`:

- **Context.** Works in ISR and thread context. It never calls application code
  and never waits.
- **Validation.** It validates the handle by comparing it against the
  registered descriptors **before dereferencing it**. A NULL or unknown handle,
  or a zero mask, returns `-EINVAL`. The check costs O(number of tasks), so keep
  the task count reasonable for ISR use.
- **Posting.** It atomically ORs the mask into the task's pending bits and gives
  a binary semaphore. A semaphore token cannot be lost between the worker's scan
  and its wait.
- **Before start.** Events posted before start stay pending and are delivered
  after start.
- **Coalescing.** Repeated bits coalesce: the pending bits are flags, not a
  message queue, and do not count posts.

```mermaid
flowchart TD
    wake(["worker wakes: semaphore or earliest deadline"]) --> scan["for each task, lexical order"]
    scan --> prep["events = atomic exchange of pending bits with 0<br/>due = period != 0 and now >= next"]
    prep --> any{"due or events != 0?"}
    any -- no --> nexttask
    any -- yes --> stats["if due: missed += skipped releases, late++ if now is past the release,<br/>next = first release after now<br/>invocations++"]
    stats --> cb["callback(events)<br/>(events == 0 means periodic only)"]
    cb --> comp["after the callback: skip every release up to completion (inclusive),<br/>missed += skipped"]
    comp --> nexttask{"more tasks?"}
    nexttask -- yes --> scan
    nexttask -- no --> wait["k_sem_take until the earliest next release (or forever)"]
    wait --> wake
```

The same callback handles both kinds of trigger:

| At the task's dispatch check | Result |
| --- | --- |
| Periodic release only | One invocation with `events == 0` |
| Pending events only | One invocation with the accumulated non-zero bits |
| Both | One invocation with the accumulated non-zero bits |
| Neither | No invocation |

The pending bits are exchanged with zero **before** the callback runs.

- A post that arrives during a callback is kept for the next invocation.
- An early event does not move the periodic phase.
- Callbacks never run concurrently with each other.

Callbacks must be short and non-blocking: no sleeps, no queue waits, no flash
writes and no long processing.

- A slow callback delays every task.
- Event floods can keep the thread busy, and there is no admission control and
  no per-task latency guarantee.
- Components that need payload queues or blocking work should own their own
  queues and threads, as the LED persistence thread does.

## Anchored periods and statistics

Each task keeps an absolute next release time in uptime ticks. At dispatch the
task is due when `now >= next`.

- If several releases have passed, one invocation represents the latest release
  at or before `now`, and the older releases are counted as missed.
- After the callback, **every** release at or before the completion time is
  skipped, including one exactly equal to it.

No release is replayed, and the original phase is kept.

Worked example for a 10 ms task:

- **Normal start:** it is due at 10, runs there and finishes at 27. Release 20
  is missed and the next release is 30.
- **Late first dispatch:** if it is first dispatched at 35, releases 10 and 20
  are missed, release 30 is represented by a *late* invocation, and the next
  release is 40.
- **Finishing on a release:** if it finishes at exactly 40, that release is
  skipped and the next one is 50.

Each scan visits each task at most once and reads a fresh time for each, so a
long callback never causes a catch-up burst.

`ecu_task_get_stats(task, &stats)` returns a coherent snapshot under a short
spinlock, from an ISR or a thread. Counters start at zero, are never reset and
saturate at `UINT64_MAX`:

- `invocations`: callbacks selected to run, counted before they are called.
- `missed_periods`: periodic releases skipped, both before dispatch and up to
  the end of the callback. A late invocation does not count as missed.
- `late_invocations`: periodic invocations dispatched strictly after the latest
  release they represent. This measures dispatch lateness, not callback run
  time. Event-only invocations are never late.

A query made during a callback includes that invocation, but may not yet include
the releases that will be skipped when it completes.

## Demo tasks

`app/src/app_tasks.c` defines two tasks. Lexical order runs `app_led_task` before
`app_monitor_task`.

| Task | Period | Events | Work |
| --- | --- | --- | --- |
| `app_led_task` (`led_main`) | 100 ms | `ECU_EVENT_CAN_RX` (bit 0), `ECU_EVENT_CONFIG_CHANGED` (bit 1) | On `CONFIG_CHANGED`, wakes the LED persistence thread. Then reads `LedCommand.LedRequest` and sets `led0` to `config enabled && valid && raw != 0`. The 100 ms period turns the LED off after the RX timeout |
| `app_monitor_task` (`monitor_main`) | 10 ms | none | Increments `StatusPeriodic.Counter` and copies the LED state into `LedStatus`. can_comm sends them every 40 ms |

- **LedRequest.** The `LedRequest` signal callback runs on the **can_if
  dispatcher** thread. It only posts `ECU_EVENT_CAN_RX` and never keeps the
  borrowed sample; the task reads the current value itself.
- **Demand.** A second signal callback, also on the can_if dispatcher, runs
  only when `LedCommand.Demand` changes. It converts the value into
  `StatusEvent.EventValue`: the same physical value, rounded to the 0.25 step.
  It first increments `EventCount`, which wraps at 255. `EventValue` is
  `TRIGGERED_ON_CHANGE`, so can_comm sends 0x221 only when the converted value
  changes, at most once every 15 ms and with the latest value. `EventCount` also
  counts changes coalesced by that minimum delay.
- **Configuration changes.** `app_led_config_set_enabled()` (from UDS routine
  0xF002) posts `ECU_EVENT_CONFIG_CHANGED`. The LED task then re-evaluates the
  LED and hands persistence over to the SWC thread, without blocking on flash.

## Priorities and stack

Default preemptive priorities (a smaller number is more urgent):

| Thread | Kconfig | Default |
| --- | --- | --- |
| UDS worker | `CONFIG_DIAG_UDS_PRIORITY` | 4 |
| CAN RX dispatcher (can_if) | `CONFIG_CAN_IF_DISPATCH_PRIORITY` | 5 |
| CAN TX scheduler (can_comm) | `CONFIG_CAN_COMM_PRIORITY` | 6 |
| Application tasks (`ecu_task_thread`) | `CONFIG_ECU_TASK_MANAGER_PRIORITY` | 7 |
| LED persistence (with `CONFIG_ECU_NVM`) | `CONFIG_APP_LED_PERSIST_PRIORITY` | 8 |

The CAN and UDS threads can preempt application callbacks, so callbacks must not
hold locks those threads need, and must not disable interrupts, for long. Check
the relative priorities again whenever any of them changes. The numbers alone do
not prove hardware timing.

`CONFIG_ECU_TASK_MANAGER_STACK_SIZE` defaults to 2048 bytes. Size it for the
**deepest callback call chain**, including getters, drivers, logging and error
paths, plus preemption overhead. Callbacks run one at a time, so their stacks do
not add up.

The default is a starting budget, not a measured bound. To measure it on each
board:

1. Enable `CONFIG_INIT_STACKS`, `CONFIG_THREAD_STACK_INFO` and the thread
   analyzer.
2. Exercise every callback and error path under maximum CAN and UDS load.
3. Read the peak use with `thread_analyzer_print()`.
4. Add margin, then repeat on the release configuration.

## Configuration

| Kconfig symbol | Default | Range | Meaning |
| --- | --- | --- | --- |
| `CONFIG_ECU_TASK_MANAGER` | n | | Enable |
| `CONFIG_ECU_TASK_MANAGER_STACK_SIZE` | 2048 | 1024–32768 | Worker stack, in bytes |
| `CONFIG_ECU_TASK_MANAGER_PRIORITY` | 7 | 0–14 | Worker priority |

The worker waits on absolute 64-bit tick deadlines (`K_TIMEOUT_ABS_TICKS`).

## Verification

`tests/task_manager` runs on native_sim with real Zephyr threads, ISR offload, the
fake CAN driver and the application SWCs. It checks the following:

- startup and invalid handles;
- all event bits, coalescing before start, and notifications during dispatch;
- that every task runs on the same thread, and distinct periodic rates;
- real IRQ CAN ingress driving the deferred LED processing while can_comm TX
  continues.

It then suspends only the manager thread and drives the scheduler transitions
with explicit absolute ticks. This verifies boundaries, missed releases, phase
preservation, ordering of simultaneous tasks and counter saturation, without
depending on host timing. This test-only access is not a public API.

Run all suites with the Twister command in [Testing](../testing/overview.md), or with
`./tools/run_docker.sh`.

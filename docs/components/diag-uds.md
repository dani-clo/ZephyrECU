# UDS diagnostics (diag_uds)

## Overview

`diag_uds` is an ISO 14229 (UDS) diagnostic server. It is built from the
west-managed [iso14229](https://github.com/driftregion/iso14229) library and the
ISO-TP transport bundled with it (`isotp-c`). All CAN traffic goes through
[`can_if`](can-if.md); Zephyr's own ISO-TP stays disabled (`CONFIG_ISOTP=n`).

Applications register synchronous **DID** (data identifier) and **routine**
handlers and include only `diag_uds.h`. They never see CAN identifiers, the
upstream server type or ISO-TP APIs. One worker thread owns all protocol state.
See [Architecture](../architecture.md) for the system view. Every return code is
listed in the API reference (`diag_uds.h`, Doxygen group *UDS diagnostics*).

### Glossary

| Term | Meaning |
| --- | --- |
| SID | Service identifier, the first byte of a request (for example `0x22`) |
| DID / RID | Data identifier (read with `0x22`) / routine identifier (`0x31`) |
| NRC | Negative response code. A negative response is `7F <SID> <NRC>` |
| SF / FF / CF / FC | ISO-TP single frame / first frame / consecutive frame / flow control |
| STmin | Minimum separation time between consecutive frames, requested by the receiver |
| Physical / functional | Request addressed to this ECU (`0x7E0`) / broadcast to all ECUs (`0x7DF`) |
| P2 / P2* | Maximum server response time / extended response time after ResponsePending |
| S3 | Inactivity timeout that returns a non-default session to the default one |

## Lifecycle

The startup order in `src/main.c` is:

1. `app_led_init()`, then `ecu_nvm_init()` when NVM is enabled.
2. `can_if_init()`.
3. `can_comm_init()`, then `app_tasks_init()`.
4. `diag_uds_init()`, which registers the physical and functional RX routes in
   `can_if`. It does not start CAN.
5. `app_diag_register()`, which registers the DID and routine handlers.
6. `can_if_start()`.
7. `diag_uds_start()`, which starts the worker. It waits up to 100 ms for the
   worker to initialize iso14229.
8. `can_comm_start()`, then `ecu_task_manager_start()`.

Lifecycle rules:

- All lifecycle calls are thread-only (an ISR gets `-EWOULDBLOCK`) and do not wait
  on contention (`-EBUSY`).
- Repeating a successful init or start returns `-EALREADY`.
- Registration:
  - registering before init returns `-EACCES`; after start, `-EBUSY`;
  - a duplicate DID or RID returns `-EALREADY`, and a full registry `-ENOSPC`;
  - a NULL handler returns `-EINVAL`.
- `diag_uds_init()` returns `-EINVAL` if two of the configured CAN IDs are equal.
  If installing a filter fails, init can be retried; routes already installed
  are reused.
- `diag_uds_start()` returns these errors:
  - `-EACCES` before init or while `can_if` is still stopped;
  - `-ETIMEDOUT` if the worker does not become ready within 100 ms;
  - `-EIO` if initializing iso14229 or ISO-TP fails.
- Handler contexts must stay valid for the application lifetime. There is no
  unregistration, restart or support for concurrent testers.
- `diag_uds_get_stats()` is safe from threads and ISRs.

## Request flow

The worker alone initializes and mutates the upstream server, the physical and
functional ISO-TP links, the response buffer and the transport state. The
`can_if` dispatcher only copies frames into the diagnostic queue. Driver TX
callbacks only update atomics. No CAN callback and no application thread
changes library state.

```mermaid
sequenceDiagram
    autonumber
    participant T as Tester
    participant D as can_if dispatcher
    participant Q as diag RX queue
    participant W as UDS worker thread
    participant L as iso14229 + isotp-c
    participant H as App handler
    T->>D: request frame on 0x7E0 (physical) or 0x7DF (functional)
    D->>Q: receive_frame(): copy, K_NO_WAIT (else rx_dropped++)
    loop every CONFIG_DIAG_UDS_POLL_MS
        W->>Q: take up to 8 frames
        W->>W: validate PCI, DLC, addressing (else rx_invalid++)
        W->>L: isotp_on_can_message()
        W->>L: UDSServerPoll()
        L->>W: complete request: admission check
        alt not admitted
            W->>W: enqueue NRC 7F SID NRC (suppressed if functional)
        else admitted
            L->>H: DID / routine handler (synchronous)
            H-->>L: DIAG_UDS_OK + data, or NRC
            L->>W: response copied into the response buffer (deadline = request + P2)
        end
        W->>W: flush_response(): wait while any can_if TX is pending
        W->>L: ISO-TP send (SF, or FF + CFs paced by FC)
        L->>D: isotp_user_send_can() → can_if_send() on 0x7E8
        D-->>T: response frames
    end
```

```mermaid
stateDiagram-v2
    [*] --> Default
    Default --> Extended: 10 03
    Extended --> Default: 10 01
    Extended --> Extended: any admitted request (S3 = now + 5100 ms)
    Extended --> Default: S3 expired (session_timeouts++)
    Default --> Default: 10 01
    note right of Default
        Other 0x10 subfunctions return NRC 0x12.
        DID 0xF186 reports the current session.
    end note
```

## Services

Only these SIDs reach the upstream service parser:

| Service | Policy |
| --- | --- |
| `0x10` DiagnosticSessionControl | Exactly two bytes; only default (`0x01`) and extended (`0x03`) sessions |
| `0x3E` TesterPresent | Exactly two bytes; zero subfunction, positive-response suppression supported |
| `0x22` ReadDataByIdentifier | Odd request length, 1 to 32 DIDs; registered handlers |
| `0x31` RoutineControl | 4 to 68 bytes; **physical requests only**; registered handlers |

Requests are answered as follows:

- Any other service gets NRC `0x11` on physical requests, before its upstream
  parser runs.
- A supported service with an invalid length gets `0x13`.
- An unknown DID or RID gets `0x31`.
- Memory or flash access, SecurityAccess, ECUReset and file transfer are not
  available.

Handler results:

- A handler returns `DIAG_UDS_OK` or one NRC from an explicit allowlist: `0x10`,
  `0x12`, `0x13`, `0x14`, `0x22` or `0x31`. Any other value becomes `0x10`
  GeneralReject and increments `handler_errors`.
- A DID handler that returns OK with length 0 gets `0x10`.
- Output longer than the 128-byte handler buffer gets `0x14` and increments
  `handler_errors`.
- The library checks the size of the final combined response.
- Handlers must complete promptly. Slow or asynchronous handlers and `0x78`
  ResponsePending are not supported. P2* is advertised, but no pending-response
  exchange is available.

### Functional addressing

- Functional requests must be single frames of at most 7 UDS bytes. Functional
  multi-frame requests are rejected without sending flow control.
- Supported functional requests are answered on the **physical response ID**,
  including segmented read responses.
- The server sends every frame, flow control included, on the physical
  **response** ID `0x7E8`.
- RoutineControl is physical-only and stays silent on functional addressing.
- On functional addressing the NRCs `0x11`, `0x12`, `0x31`, `0x7E` and `0x7F` are
  suppressed. Upstream handles suppression of positive responses.
- Only one tester request can be outstanding at a time, and request pipelining
  is not supported. While a complete request waits to be processed, overlapping
  data frames are dropped and counted in `rx_busy`.

## Demo handlers

`app/src/app_diag.c` registers the following handlers through
`app_diag_register()`. `diag_uds` itself does not depend on the application.

| Identifier | Behaviour |
| --- | --- |
| DID `0xF190` | ASCII `ZephyrECU-UDS-01` without NUL (16 bytes, multi-frame); demo identification, not a VIN |
| DID `0xF186` | Active session byte (`0x01` or `0x03`) |
| RID `0xF001`, start `0x01` | Toggle the diagnostic LED (`led1`) and return one state byte |
| RID `0xF001`, results `0x03` | Read that LED without changing it |
| RID `0xF002`, start `0x01` + 1 byte | Set the persisted LED enable (0 or 1); only built with `CONFIG_ECU_NVM` |
| RID `0xF002`, results `0x03` | Return `[enabled, save pending, last save failed]` |

Error responses of these routines:

- **RID 0xF001:**
  - accepts no option bytes;
  - stop (`0x02`) returns `0x12`;
  - option data returns `0x13`.
- **RID 0xF002:**
  - stop returns `0x12`;
  - a wrong option length returns `0x13`;
  - a value above 1 returns `0x31`;
  - a rejected setting returns `0x22`.

  Persistence is asynchronous; see [nvm.md](nvm.md).

On the UNO Q, Devicetree `led1` selects the green RGB channel, separate from the
primary `led0`. native_sim keeps both LED states in memory and logs them.

## Timing

| Parameter | Value | Notes |
| --- | --- | --- |
| P2 (advertised) | 50 ms | Maximum response time, not an intended delay; a pending response expires at the request's P2 deadline |
| P2* (advertised) | 5000 ms | Advertised only; ResponsePending is not used |
| S3 | 5100 ms | Refreshed by every admitted request in the extended session, including suppressed TesterPresent |
| Internal `server.p2_ms` | 1 ms | The pinned library re-arms `p2_timer` after each response, so immediate handlers answer at the next poll |
| FlowControl retry | 100 ms | A failed FC send is retried from the worker until accepted or this deadline expires |

- **Worker loop.** Each iteration does the following, in order:
  1. Handle TX completion errors.
  2. Retry a pending FlowControl.
  3. Consume up to **8** queued frames. RX is paused while an FC retry is
     pending.
  4. Poll iso14229.
  5. Try to send pending output.
  6. Sleep `CONFIG_DIAG_UDS_POLL_MS`.

  This bounds the RX work done between polls.
- **Priorities:**
  - native driver RX thread: 2 (upstream);
  - UDS worker: 4;
  - `can_if` dispatcher: 5.

  With these priorities the driver can deliver confirmations promptly while the
  worker sleeps between polls.
- **Tick rate.** The tick rate must be at least 1000 Hz; the supplied
  configuration uses exactly 1000 Hz.
- **Clocks.**
  - `UDSMillis()` returns absolute uptime in milliseconds.
  - `isotp_user_get_us()` converts the 64-bit uptime tick count to microseconds
    before reducing it to 32 bits. It therefore wraps about every 71.6 minutes,
    with 1 ms resolution, and the bundled transport handles wrap-aware
    deadlines.
  - A tester's shorter STmin is always exceeded, because of the worker interval.
- **Statistics.** The poll count, the largest poll gap and gaps of at least 5 ms
  appear in the statistics. These are scheduling observations, not an on-target
  timing certification. How the host tests treat them is described in
  [Testing](../testing/overview.md).

## Output, backpressure and errors

- **Response buffer.** The adapter owns one full UDS response buffer. The server
  hands a copy to it, and the adapter submits it through ISO-TP once no `can_if`
  TX is pending, including application traffic from `can_comm`.
- **First-frame retry.** A temporary SF/FF submission failure is retried only
  until that request's P2 deadline.
- **Consecutive frames.** CF backpressure (`-EAGAIN`) maps to
  `ISOTP_RET_NOSPACE`, so `isotp-c` retries on its next poll.
- **Permanent failures** are counted and abort the pending output. There is no
  unbounded queue.
- **Send hook.** `isotp_user_send_can()` accepts only the physical response ID
  and forwards frames through `can_if_send()`. A return of 0 means the driver
  accepted the frame; `-EAGAIN` maps to `ISOTP_RET_NOSPACE`, and anything else to
  `ISOTP_RET_ERROR`. The driver completion callback counts completions
  separately.
- **FlowControl.** The pinned library ignores the return value of its
  FlowControl send. To cover this, the adapter keeps one failed FC frame and
  retries it from the worker until it is accepted or the 100 ms deadline
  expires.
- **TX completion errors.** When the worker sees a TX completion error, it does
  the following:
  - resets both physical link states, `requestInProgress` and the response
    buffer;
  - drops any pending FC;
  - counts a transport error.

  A later valid tester exchange can then recover. This does not recover a
  native CAN driver that never reports TX completion, because `can_if` keeps its
  slot until completion (see [can-if.md](can-if.md)).
- **Counters.** All conditions are observable through `diag_uds_get_stats()`:
  malformed PCI/DLC, functional multi-frame traffic, queue drops, busy ingress,
  transport failures, handler errors, TX errors and session timeouts.
  `suppressed` counts only suppression done by the adapter, not NRC or
  positive-response suppression done upstream.

## Configuration

| Kconfig symbol | Default | Range | Meaning |
| --- | --- | --- | --- |
| `CONFIG_DIAG_UDS` | n | | Enable. Depends on `CAN_IF`, `!ISOTP`, `SYS_CLOCK_TICKS_PER_SEC >= 1000` |
| `CONFIG_DIAG_UDS_PHYSICAL_RX_ID` | `0x7E0` | 11-bit | Physical request ID |
| `CONFIG_DIAG_UDS_PHYSICAL_TX_ID` | `0x7E8` | 11-bit | Physical response ID (all server TX) |
| `CONFIG_DIAG_UDS_FUNCTIONAL_RX_ID` | `0x7DF` | 11-bit | Functional request ID |
| `CONFIG_DIAG_UDS_RX_QUEUE_SIZE` | 32 | 1–256 | Diagnostic RX queue, in frames |
| `CONFIG_DIAG_UDS_MAX_HANDLERS` | 8 | 1–32 | Entries per registry (DIDs, and separately routines) |
| `CONFIG_DIAG_UDS_STACK_SIZE` | 4096 | 2048–16384 | Worker stack, in bytes |
| `CONFIG_DIAG_UDS_PRIORITY` | 4 | 0–14 | Worker priority |
| `CONFIG_DIAG_UDS_POLL_MS` | 1 | 1–2 | Worker poll interval |

These values are fixed in `diag_uds.c` and have no Kconfig option:

- handler output buffer: 128 bytes;
- routine input: at most 64 bytes;
- at most 32 DIDs per read request;
- P2 50 ms, P2* 5000 ms, S3 5100 ms;
- 8 frames consumed per worker iteration.

The diagnostic queue and the `can_if` queue are both bounded and drop the newest
frame on overflow. Their drops are counted separately.

## Build and dependency

- **Pinned version.** The dependency is iso14229 tag `0.11.0`, pinned in
  `west.yml` to `8a7eb23d6ab9d52f66ce36b07ba456613709c78e`. Its version string
  still reports `0.10.2`; the integration follows the headers and sources that
  are actually checked out.
- **Locating the sources.** `components/diag_uds/CMakeLists.txt` resolves
  `ISO14229_ROOT` from `WEST_TOPDIR`. If the sources are missing, it fails with a
  `west update` hint.
- **Compile definitions.** Upstream and the adapter are both compiled with
  `UDS_SYS=5` and `UDS_CUSTOM_MILLIS=1`. The pinned header then enables
  `UDS_TP_ISOTP_C` and its four-argument
  `isotp_user_send_can(..., void *context)` ABI.
- **Library target.** Upstream is built as a separate library target, so the
  first-party `-Wall -Wextra` flags apply only to the adapter.
  `_POSIX_C_SOURCE=200809L` exposes `strnlen` for the strict-C17 native build.
- **Upstream sources** are not modified, including the services this server does
  not use. The admission check runs before any upstream parser.

## Dependency limitations

Upstream [OSS-Fuzz report #144](https://github.com/driftregion/iso14229/issues/144)
and [report #145](https://github.com/driftregion/iso14229/issues/145) were open as
of 2026-10-23. Their public issue bodies link external reproducers but give too
little detail to judge whether they apply to this adapter. The admission tests
for supported services and for malformed requests do not prove that the
dependency is free of vulnerabilities.
[Issue #117](https://github.com/driftregion/iso14229/issues/117) concerns
subfunctions of the `0x38` file-transfer service, which this server rejects.

# DBC code generation

## Overview

`tools/dbc_codegen.py` turns a DBC file, plus an optional YAML policy, into the C
configuration used by [`can_comm`](can-comm.md). The generated sources are
**committed to Git**. CMake only compiles them, so firmware builds do not need
Python or cantools; regenerate by hand after changing the DBC or the policy.

```mermaid
flowchart LR
    dbc[("dbc/automotive.dbc<br/>IDs, layout, scaling,<br/>timing attributes")] --> gen
    yaml[("dbc/can_policy.yaml<br/>optional overrides,<br/>local node")] -.-> gen
    gen["tools/dbc_codegen.py<br/>cantools strict parse<br/>+ subset validation"] --> out
    subgraph out["components/can_comm/generated/ (committed)"]
        cfgh["can_cfg.h<br/>PDU/signal enums, config structs"]
        cfgc["can_cfg.c<br/>config tables"]
        sigh["can_signals.h<br/>codec + typed accessors"]
        sigc["can_signals.c"]
    end
    out --> cmake["CMake: can_comm library"] --> fw["zephyr.elf"]
    gen -.->|"--check in CI and run_ci.sh"| out
```

The DBC defines the CAN IDs, frame type, DLC, sender and receivers, signal layout,
signedness, scale, offset and physical bounds. DBC attributes can also supply
timing, TX modes and signal triggers. The optional YAML policy selects the local
node and overrides those values, keyed by DBC names.

- **TX direction** follows the DBC sender: a PDU is TX when the selected node is
  its sender.
- **RX PDUs:** every signal of an RX PDU must name the local node as a receiver.

## Running the generator

```sh
python -m pip install -r tools/requirements-codegen.txt
python tools/dbc_codegen.py            # demo: dbc/automotive.dbc + dbc/can_policy.yaml
python tools/dbc_codegen.py --check    # compare only, never writes
python -m unittest discover -s tests/codegen -v
```

The generator uses cantools 44.0.0 for strict DBC parsing. It writes four files:
`can_cfg.[ch]` and `can_signals.[ch]` in `components/can_comm/generated/`.
`--check` compares bytes without modifying files and fails on stale output. The
output contains no timestamp, machine path or random data, so generation is
deterministic.

The generated headers carry Doxygen comments and appear in the API reference
under *CAN communication*.

Freshness and correctness are checked in these places:

- **GitHub CI:** the `codegen` job runs the `tests/codegen` suite, including a
  `--check` test and compiled codec round-trips against cantools, in parallel
  with the other jobs. The Windows build job also runs `--check` before
  building.
- **`tools/run_ci.sh`:** runs `--check` and the codec suite before Twister.

## Supported DBC subset

**Supported:**

- Classical CAN, DLC 1..8, standard and extended IDs, exactly one sender.
- 1..16 integer signals per PDU, each 1..32 bits wide, with Intel or Motorola
  layout, signed or unsigned.
- A positive finite scale, a finite offset and explicit finite physical bounds.
- At most 32 PDUs and 128 signals in total.
- Signals must not overlap. cantools enforces this in `strict` mode.

**Defaults:**

- An unspecified initial raw value is zero, clamped into the allowed raw range.
  An explicit DBC initial value must fit that range.
- Unused TX bits are zero.
- DBC choice values stay plain numeric raw values in C.

**Rejected:**

- Multiplexing, CAN FD, container PDUs and floating-point signals.
- Non-positive scales, signals wider than 32 bits and invalid-value markers.
- Ambiguous name or route mappings.
- Duplicate or unknown policy keys, malformed values and missing RX timeouts.

The subset is deliberately bounded: unsupported constructs are rejected, never
silently approximated.

## DBC-only configuration and YAML overrides

For a custom DBC, select the local node explicitly and optionally supply YAML:

```sh
python tools/dbc_codegen.py --dbc network.dbc --node ECU --out generated
python tools/dbc_codegen.py --dbc network.dbc --node ECU --policy overrides.yml --out generated
python tools/dbc_codegen.py --dbc network.dbc --node ECU --out generated --check
```

The Python API is `generate(dbc, policy=None, node=None)` (and equivalently
`model`).

- No policy file is discovered automatically by the Python API, or by the CLI
  when `--dbc` is given, even if that path names the demo DBC.
- Only the CLI without `--dbc` falls back to `dbc/automotive.dbc` plus
  `dbc/can_policy.yaml` (if present).
- A policy requested explicitly must exist.

Choose the node with `--node NAME` or with YAML `node: NAME`. If both are given,
they must agree. Automatic selection only happens when `BU_` declares exactly
one node. The selected node must be declared in `BU_`, even if it appears as a
sender or receiver elsewhere.

For each field, precedence is **explicit YAML > explicit DBC attribute > DBC
attribute default (`BA_DEF_DEF_`) > generator default**. An override replaces
only its own field. For example, switching a cyclic message to EVENT also
requires setting its period to zero. Invalid or null YAML values are rejected;
they never fall back to the DBC. A valid YAML override can replace an
unsupported DBC value, provided cantools can parse the DBC.

| Setting | DBC attribute (scope, type) | YAML field | Generator default |
| --- | --- | --- | --- |
| TX period | `GenMsgCycleTime` (`BO_`, `INT`) | `period_ms` | 0 |
| TX mode | `GenMsgSendType` (`BO_`, `ENUM`) | `mode` | PERIODIC if the resolved period > 0, otherwise EVENT |
| TX minimum delay | `GenMsgDelayTime` (`BO_`, `INT`) | `min_delay_ms` | 0 |
| RX timeout | `ZephyrECU_RxTimeoutMs` (`BO_`, `INT`) | `timeout_ms` | Required; never inferred |
| TX signal trigger | `ZephyrECU_SignalTrigger` (`SG_`, `ENUM`) | `signals.<signal>` | PENDING |

`GenMsgCycleTime` is widely used. The other attribute names and the enum mapping
below are a **ZephyrECU convention**, not a promise of compatibility with every
DBC tool.

`GenMsgSendType` labels map to modes as follows:

| Label | Mode |
| --- | --- |
| `Cyclic` | PERIODIC |
| `OnWrite` | EVENT |
| `CyclicAndOnWrite` | MIXED |

- Enum indices are resolved through their DBC definitions, so reordered labels
  still work.
- Signal trigger labels must be `PENDING` or `TRIGGERED_ON_CHANGE`.
- Any other label or type, or an invalid index, is rejected when it is used.
- TX attributes are ignored on RX PDUs, and RX timeouts are ignored on TX PDUs.
  Unrelated DBC attributes have no effect.

Timing rules:

- All times are integer milliseconds, at most 2147483647.
- PERIODIC and MIXED require a positive period; EVENT requires period 0.
- The minimum delay may be zero.
- The RX timeout must be positive. No default is chosen, because the timeout
  decides when received data becomes invalid.
- With no TX timing attributes or overrides, the EVENT/PENDING defaults send
  only on explicit `can_comm_trigger_tx()` calls: no periodic traffic, and no
  automatic sends on signal writes.

A partial override can be as small as:

```yaml
node: ECU
pdus:
  ECU_Periodic:
    period_ms: 75
    signals:
      Counter: TRIGGERED_ON_CHANGE
  Tester_Input:
    timeout_ms: 600
```

Allowed keys:

- Root: `node`, `pdus`.
- TX PDU: `mode`, `period_ms`, `min_delay_ms`, `signals`.
- RX PDU: `timeout_ms`.

Unknown PDU names, signal names and fields are errors, as are duplicate keys and
non-mapping policies. Leaving out a PDU or a signal is allowed, and an empty
mapping keeps the DBC or default values.

Runnable DBC-only examples live in `tests/codegen/fixtures/dbc_only`. The tests
compile both examples and round-trip them against cantools. They also cover
partial YAML, attribute defaults, invalid configurations, node selection and the
CLI checks. See the fixture suite README (`tests/codegen/fixtures/README.md`).

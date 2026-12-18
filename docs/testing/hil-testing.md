# Hardware-in-the-loop tests

`tools/hil_test.py` checks the flashed demo application on a real board through a
host SocketCAN interface and, optionally, the board's serial console. It is not
tied to one board: CAN IDs, DLCs, periods, RX timeouts, min-delays and signal
scaling are resolved from `dbc/automotive.dbc` and `dbc/can_policy.yaml` with the
same code as the generator. The board, its NVM configuration and the image to flash
come from the Zephyr build directory.

## Setup

- The board on a CAN bus with the host adapter, with termination. Bring the host
  interface up at the board's bitrate, e.g.
  `sudo ip link set can0 up type can bitrate 500000`. The script uses `can0` by
  default; pass `--can <iface>` for another interface.
- Optional: the console on a USB-UART adapter (`--console /dev/ttyUSB0`).
- The workspace virtual environment with `tools/requirements-codegen.txt`.

## Run

From this repository, after `west build -p -b <board>`:

```sh
python tools/hil_test.py --console /dev/ttyUSB0 --flash
```

The build directory defaults to `build`, as for west; if you built with
`west build -d <dir>`, pass the same directory with `--build-dir <dir>`.
Omit `--flash` to test the firmware already on the board. Select tests with
`--tests uds,event`. The exit code is non-zero if any test fails.

| Test | Checks | Needs |
| --- | --- | --- |
| `boot` | Reset is observed on CAN (TX pause or Counter restart); console shows the Zephyr banner, CAN/UDS ready, NVS mounted if enabled, no `<err>` | reset; console for the log |
| `periodic` | Every PERIODIC/MIXED TX PDU: DLC and mean period within 5 % of the policy; StatusPeriodic.Counter advances | — |
| `uds` | TesterPresent (physical and functional), F186, F190 multi-frame with flow control, session control, F001 toggle and restore, NRCs | — |
| `led` | LedRequest drives LedStatus; LED turns off after the LedCommand RX timeout | NVM LED setting enabled |
| `event` | Demand → EventValue scaling and rounding, no frame without a value change, EventCount increments, burst coalescing with min-delay spacing | hardware timestamps for spacing |
| `nvm_write` | F002 write durable without error, disabled setting overrides LedRequest, out-of-range rejected | NVM build |
| `nvm_persistence` | F002 values 0 and 1 survive a reset and are applied to the LED | NVM build, reset |

A test whose requirement is missing reports SKIP instead of FAIL. NVM tests
restore the original LED setting when they finish.

## Boards

`--board` defaults to `CONFIG_BOARD` from the build directory and selects a
preset for flashing and resetting:

| Board | Flash | Reset |
| --- | --- | --- |
| `arduino_uno_q` | ADB + on-board OpenOCD, application only (no mass erase) | OpenOCD `reset run` via ADB |
| others | `west flash -d <build-dir>` | none: pass `--reset-cmd` or `--manual-reset` |

`--flash-cmd` and `--reset-cmd` override a preset; flash commands may use
`{elf}`, `{hex}`, `{bin}` and `{build_dir}`. `--manual-reset` asks you to press
the board's reset button when a reset is needed. To add a board permanently, add
an entry to `BOARDS` in the script.

## Notes

- Min-delay spacing is checked only when the CAN adapter provides hardware RX
  timestamps; USB adapters deliver frames in batches, so host time is unreliable.
- A host controller in ERROR-WARNING/ERROR-PASSIVE is reported. It can be stale,
  for example from earlier runs without a powered transceiver.
- The `uds` and `led` checks use application constants that are not in the DBC
  (UDS IDs 0x7E0/0x7DF/0x7E8, routines F001/F002, LED task period); keep them in
  sync with `app/src` if those change.

[Back to testing](overview.md).

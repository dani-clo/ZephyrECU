# ZephyrECU

[![CI](https://github.com/dani-clo/ZephyrECU/actions/workflows/ci.yml/badge.svg)](https://github.com/dani-clo/ZephyrECU/actions/workflows/ci.yml)
[![Coverage (components)](https://img.shields.io/endpoint?url=https%3A%2F%2Fdani-clo.github.io%2FZephyrECU%2Fbadge.json)](https://dani-clo.github.io/ZephyrECU/)
[![License: Apache-2.0](https://img.shields.io/badge/License-Apache--2.0-blue.svg)](LICENSE)

ZephyrECU is a lightweight, non-AUTOSAR automotive ECU framework built on
Zephyr RTOS. It brings together CAN communication, DBC-generated signals
and UDS diagnostics through a modular architecture, without the complexity
of a full AUTOSAR stack.

Start with the [architecture overview](docs/architecture.md), then see the
[CAN interface](docs/components/can-if.md), [communication](docs/components/can-comm.md),
[DBC code generation](docs/components/dbc-codegen.md), [diagnostic](docs/components/diag-uds.md),
[application task](docs/components/task-manager.md) and [persistent data](docs/components/nvm.md)
pages for behaviour and limitations. The full API reference is generated with
Doxygen; see the Documentation section below.

## Features

- **CAN interface:** RX filtering, callback dispatching and asynchronous TX.
- **DBC-based communication:** generated PDUs/signals, periodic and event-driven TX.
- **UDS diagnostics:** ISO 14229 via iso14229 with bundled ISO-TP.
- **Application tasks:** static periodic callbacks and ISR-safe events on one explicit-start thread.
- **Persistent data:** synchronous versioned NVS records, with SWC-owned persistence workers.
- **Automated testing:** Zephyr native_sim, SocketCAN integration and Linux/Windows CI.

## Clone and setup

Use Python >= 3.12, Git, CMake, Ninja, gperf, a devicetree compiler and a
Zephyr-compatible toolchain. From the directory where you want the workspace:

```sh
mkdir zephyrecu-workspace
cd zephyrecu-workspace
git clone https://github.com/dani-clo/ZephyrECU.git ZephyrECU
python3 -m venv .venv
. .venv/bin/activate
pip install west
west init -l ZephyrECU
west update --narrow -o=--depth=1
pip install -r zephyr/scripts/requirements-base.txt \
  -r ZephyrECU/tools/requirements-codegen.txt
west zephyr-export
west sdk install
```

The repository's `west.yml` selects Zephyr and its required modules. Dependencies
are downloaded alongside `ZephyrECU` in the workspace.

## Build and board support

From `ZephyrECU`, with the workspace virtual environment active:

```sh
west build -p always -b <board>
```

ZephyrECU can target any Zephyr-supported board with a CAN controller and driver.
The devicetree must define `zephyr,canbus` under `/chosen`, pointing to an enabled
CAN controller. If it is missing, add a board overlay, as done in
[`boards/arduino_uno_q.overlay`](boards/arduino_uno_q.overlay), configuring the
controller, pins and bitrate. The demo application also requires `led0` and
`led1` GPIO aliases on hardware boards.

For a new HAL family, add its module (for example, `hal_stm32`) to
`projects[name=zephyr].import.name-allowlist` in [`west.yml`](west.yml), then run
`west update` from the workspace root before building.

NVM is enabled by default on UNO Q and native_sim. S32K148 currently lacks
the required flash driver in the pinned HAL and builds with persistence disabled;
see the [NVM contract](docs/components/nvm.md) for partition bounds and validation limits.

The reference target is NXP S32K148 EVB (`s32k148_evb`). Build for it or
Arduino UNO Q with:

```sh
west build -p always -b arduino_uno_q
west build -p always -b s32k148_evb
```

Board overlays and configuration fragments in [`boards/`](boards/) (currently
`arduino_uno_q` and `native_sim`) are selected automatically; `s32k148_evb`
builds with its upstream board definition alone. Firmware outputs are in
`build/zephyr/`. Flash a board using west with:

```sh
west flash
```

See the [UNO Q guide](docs/boards/arduino-uno-q.md) for flashing and
console setup for this specific board without a west runner and using adb instead.

## Docker and testing

A Docker image is provided through [`Dockerfile.ci`](Dockerfile.ci). Build it and
run the unit tests, integration tests and application smoke test with:

```sh
./tools/run_docker.sh
```

See [Testing](docs/testing/overview.md) for Docker and native virtual environment setup,
unit tests, integration tests, manual CAN checks and GitHub Actions.

DBC generator tests and compiled C round-trips against cantools can be run with
`python -m unittest discover -s tests/codegen -v`; see the
[fixture suite](tests/codegen/fixtures/) README for dependencies and coverage.
Custom DBCs can generate without YAML using `--dbc network.dbc --node ECU`;
see [DBC code generation](docs/components/dbc-codegen.md) for DBC attributes and optional
YAML overrides.

## Documentation

The API reference is generated with Doxygen from the public headers and the
pages in [`docs/`](docs/):

- **Online:** <https://dani-clo.github.io/ZephyrECU/api/>, published by CI from
  `main`.
- **Local:** every `west build` of the application writes `docs/api/html/index.html`
  (gitignored) when Doxygen >= 1.9.8 is installed (`sudo apt install doxygen
  graphviz`). Without Doxygen the build only prints a warning. Use
  `west build -t zephyrecu_docs` to regenerate only the documentation, or
  `-DZEPHYRECU_DOCS=OFF` to skip it.

Architecture and flow diagrams are written in Mermaid inside the Markdown pages,
so they render both on GitHub and in the Doxygen HTML. See
[Testing](docs/testing/overview.md) for the CI check.

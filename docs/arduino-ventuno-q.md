# Arduino VENTUNO Q

The STM32H5F5 MCU of the VENTUNO Q runs ZephyrECU. Upstream Zephyr v4.5.0
supports the SoC but not the board, so the board definition is kept out of tree in
[`boards/arduino/ventuno_q`](../boards/arduino/ventuno_q), copied unchanged from
Arduino's Zephyr fork (see its README).

From this repository, with the workspace virtual environment active:

```sh
west build -p always -b arduino_ventuno_q
```

`boards/arduino_ventuno_q.overlay` and `.conf` are selected automatically.

## CAN

FDCAN1 (PD0 RX / PD1 TX) is wired to the on-board TJA1051 transceiver. The
board's `can-transceiver-gpio` phy drives its enable line (PI11), so no
application GPIO is needed. The application sets 500 kbit/s; the FDCAN kernel
clock is the 48 MHz HSE.

## Flashing and console

The board's Linux side drives the MCU's SWD through OpenOCD, as on the UNO Q:

```sh
adb push build/zephyr/zephyr.elf /tmp/zephyrecu.elf
adb shell '/opt/openocd/bin/openocd -s /opt/openocd -f openocd_gpiod.cfg -c "reset_config srst_only srst_push_pull; program /tmp/zephyrecu.elf verify reset exit"'
```

This programs only the application and replaces the MCU firmware installed by
Arduino. The console is USART3 at 115200 baud.

## NVM

NVM uses the existing 64 KiB `storage` partition at flash offset `0x1F0000`
(8 × 8 KiB sectors). The image keeps its direct-boot origin at `0x08000000`, and
`CONFIG_FLASH_LOAD_SIZE=0x1F0000` stops it before storage. No MCUboot is used.
Persistence across an MCU reset is verified by the hardware-in-the-loop tests.

To verify a flashed board, run
`python tools/hil_test.py --console /dev/ttyUSB0 --flash`;
see [hardware-in-the-loop tests](hil-testing.md).

[Back to the README](../README.md).

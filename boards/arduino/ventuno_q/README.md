# Arduino VENTUNO Q (out-of-tree)

Board definition copied unchanged from Arduino's Zephyr fork
(`arduino/zephyr`, branch `zephyr-arduino-v4.5.0`, commit `b262abd26e`
"boards: add Arduino Ventuno Q"), because upstream Zephyr v4.5.0 has the
STM32H5F5 SoC but not this board. Remove this directory once the board is
available in the Zephyr revision pinned by `west.yml`.

Application-specific settings live in `boards/arduino_ventuno_q.overlay` and
`boards/arduino_ventuno_q.conf`, as for the other boards.

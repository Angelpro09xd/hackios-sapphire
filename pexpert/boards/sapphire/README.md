# Xiaomi Redmi Note 13 4G (`sapphire`, `sapphiren`)

| | |
| --- | --- |
| Device | Xiaomi Redmi Note 13 4G |
| SoC | Snapdragon 685 (SM6225, "khaje"); `soc.dtsi` |
| State | Boots to the home screen of iOS 27.2 (24B119) and is usable as a telephone. Last seen on the phone on 2026-12-30. |

The image is started with `fastboot boot` and needs an unlocked bootloader. iOS lives on a partition of its own, which has to be made
first and described in `board.dts`: its `storage` section is a template, and without it the kernel writes to no storage.

What works, how to build it and which firmware you must supply: [sapphire/README.md](../../../sapphire/README.md).

## Where the values come from

From the phone's Android device tree, Xiaomi's published kernel, Linux's drivers for the SoC (`gcc-khaje.c`, `dispcc-khaje.c`) and
measurements on the phone. The device tree itself is not in the repository.

## Notes

- The processors are ARMv8.0: no LSE atomics, PAN, UAO or FP16. Apple's programs use some of them; the kernel does that work for them
  (`osfmk/arm64/a64emu.c`).
- The virtual timer is interrupt 19, not 27: boot argument `gic_vtimer=19`.
- The pins are in three tiles (west 0x500000, south 0x900000, east 0xd00000). A pin looked for in the wrong one hangs the bus.
- The panel (n7, 38 0c 0a) is a video mode one with its brightness set over DCS.

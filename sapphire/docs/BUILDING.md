# Building

What was checked for this release, on Ubuntu under WSL with LLVM 20 and the iPhoneOS 16.5 SDK:

- the kernel builds from this repository with no firmware (GPU, cameras and mobile data are then left out);
- with the firmware headers and the phone's own board values it gives the same code as the kernel the author's phone runs;
- everything in `sapphire/` builds with `sapphire/build.sh`.

**Known:** HackiOS's host tests (`make check`) were not brought up to date with this port. On the author's machine 40 of them already fail in
HackiOS's source as published, and more fail here: most because their stand-ins for the kernel lack the functions this port adds.

**Not checked:** starting from nothing on a second phone. The steps after the kernel are an outline of what was done on one phone, not a
tested recipe.

## 1. The kernel

[doc/building/building.md](../../doc/building/building.md) lists what must be installed. This SoC's processors are ARMv8.0, so the flags are
needed: without them the kernel does not start.

```sh
sapphire/tools/mkfirmware.py --gpu DIR --ipa DIR       # see FIRMWARE.md

export DARWIN_SDK=~/sdks/iPhoneOS16.5.sdk TOOLCHAIN=llvm XNU_CLANG_DIR=/usr/lib/llvm-20/bin
export XNU_CPU_FLAGS="-march=armv8-a+crc+crypto -moutline-atomics -mtune=cortex-a73 -D__ARM_ARCH_8_2__=1 -DDARWIN_ARMV80=1"
makedefs/build.sh
```

The result is `../xnu-12377-darwin/BUILD/obj/mach.development.bcm2837`.

## 2. The phone's own programs and tweaks

```sh
XNUDEPS=../xnu-12377-darwin-deps sapphire/build.sh
```

`sapphire/out/` then has the tweaks and their package, the programs (`/darwin/bin`) and the libraries (`/darwin/lib`).
`sapphire/ramdisk/inject.conf` says which library goes into which program.

The bridge in `sapphire/telephony/puente.c` patches CommCenter of **iOS 27.2 (24B119)**. With another version it has to be looked at again.

## 3. The GPU engine

`userland/arcturus/` is built with `-DARCTURUS_CHIP_A610 -mcpu=cortex-a73` and Mesa: see its
[README](../../userland/arcturus/README.md). It goes to `/darwin/lib/ArcturusEngine.bundle`.

## 4. A partition

iOS and its data were put on a partition of their own, 64 GiB, with the system at its start and the data volume from 16 GiB on.
Making one changes the phone's partition table: a mistake there can leave the phone without a system, and no script for it is given.

Its place is written in the `storage` section of `pexpert/boards/sapphire/board.dts`, which is only a template here. **While it is
commented out the kernel writes to no storage.** Never copy these values from another phone.

## 5. The image

HackiOS's boot loader and its own UEFI are used (`boot/opencore`, with a dump of your phone). The image holds the loader, the kernel,
the RAM disk and the boot arguments. Start it from the bootloader; nothing is flashed:

```sh
fastboot boot image.img
```

The boot arguments of the author's phone:

```
root_apfs=ufs_iosroot launchd_unsecure_cache=1 bootcpu=4 cpus=7 gic_vtimer=19 thermal=2 th_trip=850 th_clear=780 th_critical=1000
gpu=1 metal=1 metal_cpu=0 fb_planes=0 gpu_mhz=980 fb_hz=120 ufs_write=1 var_apfs=1 apfs_grow=1 varlog=15 lowdma_mb=128
touchscreen=1 buttons=1 battery=1 cpufreq=1 backlight=2 usbnet=2 modem=1 wifi=1 bt=2 audio=2 cam=1 torch=3 qsee=1 failsafe=1
metal_procs=cameracaptured cs_relax_platform_task_ports=1 atm_diagnostic_config=0x400 msgbuf=1048576
```

- **Never use `var_apfs=format`** on a phone with data: it empties the data volume.
- `gpu_mhz=980` is the clock the author's phone runs at. Start lower.
- `usbnet=2` gives a network over USB, for SSH. Make your own SSH keys; an image holds the private one, one more reason not to share it.

## After the first start

There is no NFC driver, and iOS's NFC service then fails and starts again every 15 seconds. Turn it off once, on the phone:

```sh
launchctl disable system/com.apple.nfcd
```

# iOS 27.2 on the Redmi Note 13 4G (`sapphire`)

*[En español](README.es.md)*

iOS 27.2 running natively on a Xiaomi Redmi Note 13 4G (`sapphire`, `sapphiren`): Snapdragon 685 (SM6225), Adreno 610, 6 GB of
memory. There is no Android underneath and nothing is emulated as a machine: Apple's open XNU kernel, built with this phone's
drivers, starts Apple's own user space.

This is a port of [HackiOS](https://github.com/oosexgang/hakios-xnu-kernel). The repository is its source with this phone's
kernel drivers, GPU engine changes, telephone bridge and tweaks added.

> **There is no image to download.** A working image holds Apple's, Qualcomm's and Xiaomi's files, which nobody here may give away.
> This is source code: you build it with files from your own phone and your own IPSW. It is meant for people who build kernels.

> **It can cost you your data.** It needs an unlocked bootloader and a partition of its own. Back up everything first, `persist`
> and the modem's partitions included. Not a daily telephone: **do not rely on it for emergency calls**, which were never tested.

## What works

Seen on one phone, on 2026-12-30 or in the days before, with iOS 27.2 (24B119).

| What | State |
| --- | --- |
| Home screen, applications, Settings, widgets | Works |
| GPU (Adreno 610) | Works: Metal through Arcturus Engine, with Liquid Glass |
| Screen | 1080x2400 at 120 Hz; brightness works |
| Touch, buttons, vibration | Works |
| Wi-Fi | Works: 802.11n at 2.4 GHz, about 4.3 MB/s; a link that died silently is noticed and joined again |
| Bluetooth | Music works; calls through headphones do not |
| Calls | Work both ways; speaker and mute too |
| SMS | Sent and received. MMS not tested |
| Mobile data | Works: 4G, about 22 Mbit/s measured |
| Airplane mode | Works |
| Sound, microphone | Work |
| Cameras | Main (12 MP and 108 MP), front (7 MP and 16 MP) and macro work. The ultra wide gives no picture |
| Video | Recorded in 720p by the processor: there is no driver for the hardware codec |
| Fingerprint | The sensor in the screen works as Touch ID; tested little |
| Passcode, charging, battery, flashlight, thermal control | Work |
| Jailbreak and tweaks | Work (ElleKit, Sileo) |
| Personal Hotspot | Does not work |
| Face ID, NFC | Do not work |

### Speed

Frames shown per second while moving, on a 120 Hz screen, measured on the phone:

| Scrolling a page in Safari | Before the last fix | Now |
| --- | --- | --- |
| Four sites, one after another | 85 / 84 / 62 / 64 | 102 / 120 / 109 / 107 |

The interface is mostly between 90 and 113. Search (about 72) and the Control Center (about 87) are the slowest. The first two
minutes after a start are slower, while iOS starts its services.

## What is here

| Where | What |
| --- | --- |
| `bsd/dev/board/`, `iokit/Kernel/`, `osfmk/arm64/`, `makedefs/patches/` | The kernel: this phone's drivers, ARMv8.0 support |
| `userland/arcturus/` | The GPU engine, with the Adreno 610 |
| `pexpert/boards/sapphire/` | The phone, described as data |
| `sapphire/telephony/` | The bridge between CommCenter and the Qualcomm modem, call sound, the call screen's buttons |
| `sapphire/fingerprint/` | The fingerprint service, its Touch ID side and its lock screen |
| `sapphire/tweaks/` | The tweaks: a lighter interface, 108 MP photographs and others |
| `sapphire/ramdisk/` | Small programs and the start-up files |
| `sapphire/tools/` | The firmware header maker and the measuring tools |

- [Building](docs/BUILDING.md)
- [Firmware you must supply](docs/FIRMWARE.md)
- [Credits and licences](CREDITS.md)

## State of the project

The author considers this port finished. Problems may be reported, but fixes are not promised.

Not affiliated with Apple, Xiaomi or Qualcomm. iOS, iPhone, Face ID and Touch ID are Apple's trademarks.

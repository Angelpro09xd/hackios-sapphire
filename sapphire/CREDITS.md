# Credits and licences

This port stands on other people's work.

| Project | What comes from it | Licence |
| --- | --- | --- |
| Apple's [xnu](https://github.com/apple-oss-distributions/xnu) | The kernel (fetched when it is built; only our changes are here) | APSL 2.0 |
| [HackiOS](https://github.com/oosexgang/hakios-xnu-kernel), OOSEX GANG and contributors | The base of this repository: loader, kernel overlay, user space, Arcturus Engine, the GSI | See [NOTICE.md](../NOTICE.md) |
| [topaz-woa](https://github.com/MakrSas/topaz-woa), MakrSas | The modem's start-up (`TopazModem.cpp` began as a port of its driver) | BSD-2-Clause-Patent, [text](licenses/topaz-woa.txt) |
| [ios-topaz](https://github.com/MakrSas/ios-topaz), MakrSas | iOS 16 on the Redmi Note 12 4G, the same SoC: Wi-Fi, touch and much of what was known about the hardware | None stated; its [credits](https://github.com/MakrSas/ios-topaz/blob/topaz/CREDITS.md) |
| [ios-sweet](https://github.com/dipa-studio/ios-sweet), dipa-studio | The port ios-topaz is built on | MIT, [text](licenses/ios-sweet.txt) |
| [Mesa](https://mesa3d.org) / freedreno | The shader compiler and what is known about the Adreno | MIT |
| Linux, [libqmi](https://gitlab.freedesktop.org/mobile-broadband/libqmi) | Register layouts, start-up order and message layouts, as documentation | Not copied |

## This port's own files

By Angelpro09_Dev.

- What is compiled into the kernel or changes it (`bsd/`, `iokit/`, `osfmk/`, `pexpert/pexpert/`, `makedefs/patches/`): APSL 2.0, as the rest of the
  overlay (`APPLE_LICENSE`), keeping the notices of the files they come from.
- `userland/`: the licence of the file or directory changed.
- `sapphire/` and `pexpert/boards/sapphire/`: MIT (`LICENSE`).

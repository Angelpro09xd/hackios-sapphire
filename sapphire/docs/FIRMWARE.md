# Firmware you must supply

None of these files are in the repository, and none may be added to it: they belong to Qualcomm, Xiaomi or Apple. Take them from
your own phone and your own IPSW. **A kernel or an image built with them must not be published either.**

| What | From | Where it goes | Without it |
| --- | --- | --- | --- |
| `a630_sqe.fw`, `a610_zap.mdt`, `a610_zap.b02` | Android's `/vendor/firmware` | `sapphire/tools/mkfirmware.py --gpu DIR` | The GPU does not start |
| `ipa_fws.mdt`, `ipa_fws.elf` | Android's `/vendor/firmware` | `sapphire/tools/mkfirmware.py --ipa DIR` | No mobile data, and the modem stops at the first packet |
| The camera sensors' register tables | The vendor's camera libraries | `bsd/dev/board/media/sapphire_camera_tables.h` | No cameras |
| `crbtfw21.tlv`, `crnv21.bin` | The phone's `bluetooth_a` partition (read only) | `/darwin/fw/` in the RAM disk | No Bluetooth |
| `camera-*.isp` (the pictures' tuning) | The vendor's tuning | `/darwin/fw/` in the RAM disk | The cameras' colours are wrong |
| `voice_handset.arp`, `voice_speaker.arp` (call sound) | Made from Android's audio calibration | `/darwin/share/voz/` in the RAM disk | Calls without sound |
| The iPhone's device tree and identity | Your own IPSW | HackiOS's tools (`boot/loader/mkidentity.py`) | iOS does not start |

The modem's and the fingerprint sensor's firmware are read from the phone's own partitions when it runs. Those partitions, and
`persist`, are never written.

## The camera tables

There is no tool here that makes them. The header is a list of register writes for each sensor and mode, in the order the vendor's
library sends them:

```c
struct cam_reg { uint16_t addr, val; uint16_t blen; uint8_t dt, delay_ms; uint32_t boff; };
```

`addr` and `val` are the register and its value, `dt` the data's size, `delay_ms` a wait afterwards. When `blen` is not 0 the entry
is a burst of that many bytes from `cam_burst[]`, starting at `boff`. The arrays' names are at the top of
`bsd/dev/board/media/sapphire_camera.c`: `hm6_` is the S5KHM6 (main), `ov_` the OV16A1Q (front), `h7_` the S5K4H7 (ultra wide) and `sc_` the
SC202PCS (macro).

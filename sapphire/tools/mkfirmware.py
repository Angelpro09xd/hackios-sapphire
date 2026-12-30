#!/usr/bin/env python3
"""The firmware headers the kernel is built with, made from YOUR phone's own files. They are Qualcomm's and Xiaomi's:
never commit them (.gitignore leaves them out) and never publish a kernel or an image built with them.

  mkfirmware.py --gpu DIR   DIR has a630_sqe.fw, a610_zap.mdt, a610_zap.b02   (Android: /vendor/firmware)
  mkfirmware.py --ipa DIR   DIR has ipa_fws.mdt and ipa_fws.elf               (Android: /vendor/firmware)
"""
import argparse, pathlib, sys

TOP = pathlib.Path(__file__).resolve().parents[2]


def array(name, data, align):
    rows = ",\n\t".join(",".join("0x%02x" % b for b in data[i:i + 24]) for i in range(0, len(data), 24))
    return "static const uint8_t %s[%d] __attribute__((aligned(%d))) = {\n\t%s\n};\n" % (name, len(data), align, rows)


def make(directory, files, to, align):
    missing = [f for _, f in files if not (directory / f).is_file()]
    if missing:
        sys.exit("%s: not there: %s" % (directory, ", ".join(missing)))
    text = "/* made by sapphire/tools/mkfirmware.py from a phone's own firmware: not to be published */\n"
    text += "".join(array(n, (directory / f).read_bytes(), align) for n, f in files)
    (TOP / to).write_text(text)
    print("made", to)


a = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
a.add_argument("--gpu", type=pathlib.Path)
a.add_argument("--ipa", type=pathlib.Path)
o = a.parse_args()
if not (o.gpu or o.ipa):
    a.error("nothing to do: --gpu and/or --ipa")
if o.gpu:
    make(o.gpu, [("a610_sqe", "a630_sqe.fw"), ("a610_zap_mdt", "a610_zap.mdt"), ("a610_zap_b02", "a610_zap.b02")],
         "bsd/dev/board/gpu/adreno_a610_fw.h", 8)
if o.ipa:
    make(o.ipa, [("ipa_fws_mdt", "ipa_fws.mdt"), ("ipa_fws_elf", "ipa_fws.elf")], "iokit/Kernel/arm/ipa_fws.h", 16)

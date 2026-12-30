#!/usr/bin/env bash
# sapphire/build.sh [OUT]: this phone's own programs, tweaks and libraries (everything in sapphire/), and the package with the tweaks.
#   DARWIN_SDK      an iPhoneOS SDK (default ~/sdks/iPhoneOS16.5.sdk)
#   XNUDEPS         what makedefs/build.sh made (its host/bin has xnu-clang); XNU_CLANG_DIR: LLVM's programs
# Nothing here is Apple's or Xiaomi's. dpkg-deb makes the package; without it the files are left in OUT.
set -eu
cd "$(dirname "$0")"
SDK=${DARWIN_SDK:-$HOME/sdks/iPhoneOS16.5.sdk}
OUT=$(mkdir -p "${1:-out}" && cd "${1:-out}" && pwd)
[ -d "$SDK" ] || { echo "no iPhoneOS SDK at $SDK (DARWIN_SDK=)" >&2; exit 1; }
[ -z "${XNUDEPS:-}" ] || PATH=$XNUDEPS/host/bin:$PATH
command -v xnu-clang > /dev/null || { echo "no xnu-clang: run makedefs/build.sh first and set XNUDEPS" >&2; exit 1; }
VERSION=$(cat VERSION)
CC="xnu-clang -arch arm64 -isysroot $SDK -O1 -mios-version-min=16.0 -Wl,-fixup_chains -Wl,-adhoc_codesign -Wno-everything"
failed=0
one() { # NAME SOURCE FLAGS...
	local name=$1 source=$2; shift 2
	mkdir -p "$OUT/$(dirname "$name")"
	if $CC "$@" -o "$OUT/$name" "$source" 2> "$OUT/log.txt"; then echo "  $name"; else echo "  $name: FAILED"; grep -m5 -E 'error|undefined' "$OUT/log.txt" || cat "$OUT/log.txt"; failed=1; fi
}
T=/var/jb/usr/lib/TweakInject
tweak() { # NAME SOURCE FLAGS...
	local name=$1 source=$2; shift 2
	one "tweaks/$name.dylib" "$source" -fobjc-arc -dynamiclib -install_name "$T/$name.dylib" -lobjc -framework Foundation "$@"
	cp "$(dirname "$source")/$name.plist" "$OUT/tweaks/"
}
UI="-framework UIKit -framework QuartzCore -framework CoreGraphics"
echo "tweaks"
tweak Fluidez tweaks/fluidez.m $UI -framework IOSurface
tweak Arreglos tweaks/arreglos.m -include fcntl.h -include unistd.h -framework CoreGraphics -framework CoreVideo
tweak Ajustes tweaks/ajustes.m $UI
tweak Cascos tweaks/cascos.m
tweak Camara108 tweaks/cam108.m $UI -framework AVFoundation
tweak Lab tweaks/lab.m $UI
echo "fingerprint"
tweak SapphireFingerprint fingerprint/SapphireFingerprint.m $UI
tweak SapphireFingerprintSettings fingerprint/SapphireFingerprintSettings.m $UI
for p in fpd fpctl fpload fpsave; do one bin/$p fingerprint/$p.c -framework CoreFoundation; done
one bin/biometria fingerprint/biometria.m -lobjc -framework Foundation
echo "telephone"
lib="-dynamiclib -framework CoreFoundation"
one lib/libdarwin-telefono.dylib telephony/puente.c $lib -framework IOKit -install_name /darwin/lib/libdarwin-telefono.dylib
one lib/libdarwin-botones.dylib telephony/botones.m -fobjc-arc $lib -lobjc -framework Foundation -install_name /darwin/lib/libdarwin-botones.dylib
one lib/libdarwin-ubicacion.dylib telephony/ubicacion.m $lib -lobjc -framework Foundation -install_name /darwin/lib/libdarwin-ubicacion.dylib
one bin/llamadas telephony/llamadas.c
one bin/qmitool telephony/qmitool.c
echo "ramdisk and tools"
one lib/libdarwin-fondo.dylib ramdisk/fondo.c $lib -install_name /darwin/lib/libdarwin-fondo.dylib
for p in hot superponer; do one bin/$p ramdisk/$p.c; done
one bin/codigo ../userland/init/codigo.c
for p in ritmo kprof hilcpu; do one tools/$p tools/$p.c; done
for p in abre uprof smp; do one tools/$p tools/$p.m -fobjc-arc -lobjc -framework Foundation; done
rm -f "$OUT/log.txt"
[ $failed = 0 ] || exit 1

# the package: the tweaks everybody can use (Lab is a developer's; the fingerprint's want fpd and the kernel's TrustZone client)
if command -v dpkg-deb > /dev/null; then
	root=$(mktemp -d); trap 'rm -rf "$root"' EXIT
	mkdir -p "$root/DEBIAN" "$root$T"; chmod 755 "$root" "$root/DEBIAN"
	sed "s/@VERSION@/$VERSION/" package/control > "$root/DEBIAN/control"
	cp package/triggers "$root/DEBIAN/"; install -m755 package/postinst "$root/DEBIAN/postinst"
	for t in Fluidez Arreglos Ajustes Cascos Camara108; do install -m755 "$OUT/tweaks/$t.dylib" "$root$T/"; install -m644 "$OUT/tweaks/$t.plist" "$root$T/"; done
	dpkg-deb --root-owner-group -Zgzip -b "$root" "$OUT/com.sapphire.tweaks_${VERSION}_iphoneos-arm64.deb"
fi

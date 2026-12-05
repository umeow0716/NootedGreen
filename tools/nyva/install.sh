#!/bin/sh
# Build the Tahoe VA front (nyva) and install it as the accelerator's video
# bundle (run on the guest as root). On the ICL personality nyva runs Tahoe's own
# ICL VA driver and needs nothing else; the TGL personality also needs the
# patched TGL VA driver, made from a donor copy when one is given or found.
set -eu
cd "$(dirname "$0")"
work=$(mktemp -d)
# Donor VA driver binary (TGL personality only); macOS updates delete the copy in /Library/Extensions.
driver=${1:-/Library/Extensions/AppleIntelTGLGraphicsVADriver.bundle/Contents/MacOS/AppleIntelTGLGraphicsVADriver}
bundle=/Library/GPUBundles/NootedYellowTGLMediaAdapter.bundle
clang++ -std=c++17 -O2 -bundle -Wno-vla-cxx-extension -I ../../NootedYellow -I . nyva.cpp -framework IOSurface -framework IOKit \
	-framework CoreFoundation -o "$work/nyva"
donor=
[ -f "$driver" ] && /usr/bin/python3 patch-vadriver.py "$driver" "$work/driver" && donor=1
stage=$work/NootedYellowTGLMediaAdapter.bundle
mkdir -p "$stage/Contents/MacOS"
cat > "$stage/Contents/Info.plist" <<PLIST
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
  <key>CFBundleExecutable</key><string>NootedYellowTGLMediaAdapter</string>
  <key>CFBundleIdentifier</key><string>dev.umeow0716.NootedYellowTGLMediaAdapter</string>
  <key>CFBundleName</key><string>NootedYellowTGLMediaAdapter</string>
  <key>CFBundlePackageType</key><string>BNDL</string>
</dict></plist>
PLIST
install -m 755 "$work/nyva" "$stage/Contents/MacOS/NootedYellowTGLMediaAdapter"
codesign -f -s - "$stage/Contents/MacOS/NootedYellowTGLMediaAdapter"
if [ -n "$donor" ]; then
	install -m 755 "$work/driver" "$stage/Contents/MacOS/AppleIntelTGLGraphicsVADriver"
	codesign -f -s - "$stage/Contents/MacOS/AppleIntelTGLGraphicsVADriver"
else
	echo "no TGL donor VA driver: ICL personality only"
fi
if ls kernels/*.gen12 >/dev/null 2>&1; then
	mkdir -p "$stage/Contents/Resources"
	install -m 644 kernels/*.gen12 "$stage/Contents/Resources/"
fi
# The adapter's code goes to /usr/local/lib/NootedYellow (see install-bundle.sh).
../install-bundle.sh "$stage"
# AppleGVAHEVCEncoder loads the VA driver its IOGVACodec names (Gen11) from /Library/GPUBundles first: point that name at the adapter.
alias=/Library/GPUBundles/AppleIntelICLGraphicsVADriver.bundle
rm -rf "$alias"
mkdir -p "$alias/Contents/MacOS"
cp "$bundle/Contents/Info.plist" "$alias/Contents/Info.plist"
ln -s "$bundle/Contents/MacOS/NootedYellowTGLMediaAdapter" "$alias/Contents/MacOS/AppleIntelICLGraphicsVADriver"
if [ -n "$donor" ]; then ln -s "$bundle/Contents/MacOS/AppleIntelTGLGraphicsVADriver" "$alias/Contents/MacOS/AppleIntelTGLGraphicsVADriver"; fi
if [ -d "$bundle/Contents/Resources" ]; then ln -s "$bundle/Contents/Resources" "$alias/Contents/Resources"; fi
rm -rf "$work"

#!/bin/bash
# Build the ICL Metal and OpenGL front bundles on macOS (Command Line Tools)
# and install them to /Library/GPUBundles (asks for the admin password).
#   IGA_API=<igc>/visa/iga/IGALibrary/api IGA_LIB=<libiga.a> ./build.sh [--no-install]
# libiga.a: build Intel's IGA library from intel-graphics-compiler, for
# example with Makefile.iga in this directory.
set -e
cd "$(dirname "$0")"
API=${IGA_API:?set IGA_API to IGALibrary/api of intel-graphics-compiler}
LIB=${IGA_LIB:?set IGA_LIB to the libiga.a static library}
OUT=build
mkdir -p $OUT

clang++ -std=c++17 -O2 -I"$API" -c ny_g11to12.cpp -o $OUT/ny_g11to12.o
clang++ -std=c++17 -O2 nyxlate.cpp $OUT/ny_g11to12.o "$LIB" -o $OUT/nyxlate

bundle() { # name info.plist sources...
	local name=$1 info=$2; shift 2
	clang++ -std=c++17 -O2 -bundle -I"$API" "$@" $OUT/ny_g11to12.o "$LIB" -o $OUT/$name
	rm -rf $OUT/$name.bundle
	mkdir -p $OUT/$name.bundle/Contents/MacOS
	cp $info $OUT/$name.bundle/Contents/Info.plist
	cp $OUT/$name $OUT/$name.bundle/Contents/MacOS/
	codesign -f -s - $OUT/$name.bundle
}
bundle NootedYellowICLMTLDriver Info.plist -fobjc-arc nymtl.mm -framework Foundation
bundle NootedYellowICLGLDriver Info-gl.plist nygl.mm

[ "${1:-}" = --no-install ] && exit 0
for b in NootedYellowICLMTLDriver NootedYellowICLGLDriver; do
	sudo rm -rf /Library/GPUBundles/$b.bundle
	sudo cp -R $OUT/$b.bundle /Library/GPUBundles/
done
echo installed

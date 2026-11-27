#!/bin/bash
# Build on the guest: libiga.a (~/iga-build) + translator + front bundle.
#   usage (host): build.sh            -> builds and installs /Library/GPUBundles/NootedGreenICLMTLDriver.bundle
set -e
cd "$(dirname "$0")"
G=${NG_GUEST:-umeow@192.168.122.68}
ssh -o BatchMode=yes $G 'mkdir -p ~/ngmtl'
scp -q ng_g11to12.cpp ng_g11to12.hpp ngmtl.mm ngl.mm ngxlate.cpp Info.plist Info-gl.plist $G:ngmtl/
ssh -o BatchMode=yes $G 'set -e; cd ~/ngmtl
API=/Users/umeow/iga-src/visa/iga/IGALibrary/api
clang++ -std=c++17 -O2 -I$API -c ng_g11to12.cpp -o ng_g11to12.o
clang++ -std=c++17 -O2 ngxlate.cpp ng_g11to12.o ~/iga-build/libiga.a -o ngxlate
clang++ -std=c++17 -O2 -fobjc-arc -bundle -I$API ngmtl.mm ng_g11to12.o ~/iga-build/libiga.a -framework Foundation -o NootedGreenICLMTLDriver
rm -rf NootedGreenICLMTLDriver.bundle; mkdir -p NootedGreenICLMTLDriver.bundle/Contents/MacOS
cp Info.plist NootedGreenICLMTLDriver.bundle/Contents/; cp NootedGreenICLMTLDriver NootedGreenICLMTLDriver.bundle/Contents/MacOS/
codesign -f -s - NootedGreenICLMTLDriver.bundle
echo 0000 | sudo -S -p "" rm -rf /Library/GPUBundles/NootedGreenICLMTLDriver.bundle
echo 0000 | sudo -S -p "" cp -R NootedGreenICLMTLDriver.bundle /Library/GPUBundles/
clang++ -std=c++17 -O2 -bundle -I$API ngl.mm ng_g11to12.o ~/iga-build/libiga.a -o NootedGreenICLGLDriver
rm -rf NootedGreenICLGLDriver.bundle; mkdir -p NootedGreenICLGLDriver.bundle/Contents/MacOS
cp Info-gl.plist NootedGreenICLGLDriver.bundle/Contents/Info.plist; cp NootedGreenICLGLDriver NootedGreenICLGLDriver.bundle/Contents/MacOS/
codesign -f -s - NootedGreenICLGLDriver.bundle
echo 0000 | sudo -S -p "" rm -rf /Library/GPUBundles/NootedGreenICLGLDriver.bundle
echo 0000 | sudo -S -p "" cp -R NootedGreenICLGLDriver.bundle /Library/GPUBundles/
echo installed'

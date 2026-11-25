#!/bin/bash
# Host build of ngxlate for offline translator work.
set -e
cd "$(dirname "$0")"
API=${IGA_API:?path to IGALibrary/api}
LIB=${IGA_LIB:?path to libiga static library}
g++ -std=c++17 -O2 -I$API ngxlate.cpp ng_g11to12.cpp $LIB -o ngxlate

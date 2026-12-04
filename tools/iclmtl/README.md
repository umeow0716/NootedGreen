# NootedYellowICLMTLDriver (ICL front bundle)

Loaded by Metal in place of Apple's `AppleIntelICLGraphicsMTLDriver` when the
kext runs Tahoe's ICL driver on the Gen12 VF (`-nyicl`). It loads Apple's
driver and:

- translates every Gen11 kernel Apple compiles (`decodeKernelBinary`, shader
  info vtables, built-in blit kernels) to Gen12 with `ny_g11to12.cpp` (IGA);
- forces render compression and HiZ off;
- fixes the zero pitch Apple leaves in display-surface states.

`build.sh` builds both bundles on macOS (`IGA_API`, `IGA_LIB`: Intel's IGA
library from intel-graphics-compiler, e.g. built with `Makefile.iga`) and
installs them to `/Library/GPUBundles`. `hostbuild.sh` builds the offline
translator `nyxlate` (`IGA_API`, `IGA_LIB`); `kk.py` uses it to regenerate
`NootedYellow/kern_icl_kernels.inc` (the kext's embedded Blit3D/Resolve3D
kernels).

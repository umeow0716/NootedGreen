# NootedYellow

[![Watch the NootedYellow demo](docs/media/nootedyellow-demo.jpg)](https://youtu.be/-3AuzOD92CA)

[Watch the demo (3 min, no audio)](https://youtu.be/-3AuzOD92CA). It shows
the VM booting in virt-manager, connecting through Looking Glass, and running
a browser display test. Motion test by [Blur Busters TestUFO](https://www.testufo.com/).

Lilu plugin that runs Apple's graphics drivers on an Intel Xe-LP SR-IOV
virtual function inside a macOS Tahoe virtual machine. The default stack is
Tahoe's own Ice Lake driver (Metal 3), translated for the Gen12 GPU; the older
Tiger Lake donor stack (Metal 2) remains as an experimental option.

This fork targets one setup: a Raptor Lake-P iGPU (i7-13620H, `8086:a7a8`)
whose VF is passed to a QEMU/KVM guest by a Linux host running
[i915-sriov-dkms](https://github.com/strongtz/i915-sriov-dkms). Other Xe-LP
GPUs may work but have not been tried.

[Setup guide](docs/setup-guide.md) for the Linux host, Looking Glass, and
the macOS guest.

| Feature | Status | Notes |
|---|:---:|---|
| Metal 3 | ✅ | ICL stack; the TGL stack gives Metal 2 |
| WindowServer compositing (transparency, blur) | ✅ | |
| OpenGL / OpenCL | ✅ | Hardware, through the ICL GL front bundle |
| MPS, MPSGraph, Core ML on the GPU | ✅ | |
| Safari WebGL / WebGL2 / WebGPU | ✅ | WebGPU needs a one-time `defaults write`, see below |
| H.264 decode / encode | ✅ | Encode: I/P frames (Gen12 VDEnc has no H.264 B frames) |
| HEVC decode / encode (Main, Main 10) | ✅ | Encode includes B frames |
| VP9 decode (profiles 0 and 2) | ✅ | Up to 4096 wide |
| Screen recording (QuickTime, Shift-Cmd-5), ScreenCaptureKit | ✅ | |
| Looking Glass output, 1920x1080 at 144 Hz | ✅ | Through [lg-macos](https://github.com/umeow0716/lg-macos) |
| Other Xe-LP iGPUs (12th-14th gen) | ⚠️ | Untested; only `8086:a7a8` has been tried |
| AV1, ProRes, MPEG-2, VC-1, JPEG hardware codecs | ❌ | macOS has no hardware path for them on this GPU |
| Physical display outputs (HDMI, DP, internal panel) | ❌ | A VF has no display engine |
| Resolutions above 1920x1080, multiple displays | ❌ | QEMU's virtio-vga has 8 MiB of VRAM |
| Sleep / wake | ❌ | Not supported |
| macOS releases other than Tahoe | ❌ | |

## Status

Working on macOS Tahoe 26.7 (`25G229`), 26.7.2 (`25G332`) and 26.7.3 (`25G342`):

- Metal 3 with the ICL stack (`-nyicl`): WindowServer compositing, Metal apps,
  mesh shaders, ray tracing, indirect dispatch, argument buffers tier 2.
  Gen11 kernels and commands are translated to Gen12 at compile and submit
  time. The TGL stack provides Metal 2 only.
- OpenGL (hardware) and OpenCL through the ICL GL front bundle
- Tessellation and MSAA (ICL stack); Metal GPU timestamps/counters (both stacks)
- Metal binary archives (build, serialize, reload without recompiling)
- Metal function pointers, visible function tables, dynamic libraries,
  stitched functions and binary functions in compute pipelines
- H.264 hardware decode and encode through VideoToolbox
- HEVC hardware decode (Main and Main 10) and encode (Main and Main 10,
  including B frames) through VideoToolbox
- VTPixelTransferSession conversions and scaling on the GPU (VideoToolbox's
  Metal path; AppleGVA's VEBOX pixel processor is declined)
- VP9 hardware decode (profiles 0 and 2, up to 4096 wide)
- Looking Glass output at 1920x1080 144 Hz (separate `lg-macos` project)
- Display modes on QEMU's virtio-vga: 60/120/144 Hz and resolutions up to
  1920x1080 (its VRAM is fixed at 8 MiB), switchable in System Settings
- Safari decodes H.264 and HEVC on the GPU (same VideoToolbox front)
- MPS, MPSGraph and Core ML on the GPU (ML Program models; NeuralNetwork
  models and Vision once the process uses Metal)
- ScreenCaptureKit capture and screen recording (QuickTime, Shift-Cmd-5)
- Safari WebGL/WebGL2 and WebGPU (ICL stack). Tahoe's WebGPU refuses
  any VM unless enabled once: `defaults write -g WebKitAllowWebGPUOnVMs -bool YES`

Known issues:

- Only macOS Tahoe is supported. On a minor update the kext checks the
  IOAcceleratorFamily2 layout it depends on and boots without acceleration if it
  changed. Tested on `25G229`, `25G332` and `25G342` (updated in place from
  `25G332` with no changes).

## Requirements

- macOS Tahoe (tested `25G229`, `25G332`, `25G342`)
- [Lilu](https://github.com/acidanthera/Lilu) 1.7.2 or newer
- ICL stack: nothing beyond macOS itself for Metal and OpenGL (the ICL kext and
  bundles ship with Tahoe). The optional `tools/nyva` media adapter uses
  Tahoe's Ice Lake VA driver by default.
- TGL stack (experimental): Tiger Lake kexts and user-space bundles from an
  older macOS release, installed in `/Library/Extensions` (not included):
  `AppleIntelTGLGraphics.kext`, `AppleIntelTGLGraphicsMTLDriver.bundle`,
  `AppleIntelTGLGraphicsGLDriver.bundle`, `AppleIntelTGLGraphicsVADriver.bundle`,
  `AppleIntelTGLGraphicsVAME.bundle`, `AppleIntelGraphicsShared.bundle`
- HEVC encode: no `AAPL,slot-name` device property on the iGPU (VideoToolbox
  then treats it as a slotted GPU and the encoder refuses it).
- Host: i915-sriov-dkms with VFs enabled.

User-space pieces built from this repo:

- `tools/iclmtl`: Metal and OpenGL front bundles for the ICL stack
  (`NootedYellowICLMTLDriver`, `NootedYellowICLGLDriver` in `/Library/GPUBundles`;
  `build.sh` builds them on macOS with Intel's IGA library).
- `NYShim` (TGL stack): replaces `impostor.dylib` in the TGL Metal driver bundle
  (`NYShim/install.sh`).
- `tools/nyva`: VideoToolbox front end for Tahoe's ICL VA driver (plus, optionally,
  a patched TGL VA driver), installed as
  `/Library/GPUBundles/NootedYellowTGLMediaAdapter.bundle` (`tools/nyva/install.sh [TGL VA driver binary]`).

## Installing (ICL stack)

Releases ship the kext and the two ICL front bundles. On the guest:

1. Add `Lilu.kext` and `NootedYellow.kext` to OpenCore (`EFI/OC/Kexts` and
   `Kernel/Add`, Lilu first) and set the boot args below
   (`-nyicl nysched=4 -nymediaadapter`).
2. Install `NootedYellowICLMTLDriver.bundle` and `NootedYellowICLGLDriver.bundle`
   with `sudo tools/install-bundle.sh NootedYellowICLMTLDriver.bundle
   NootedYellowICLGLDriver.bundle`. The installer keeps both ICL front
   executables inside their bundles in `/Library/GPUBundles`.
3. Optional, for hardware video: build and install the media adapter on the
   guest with `sudo tools/nyva/install.sh` (needs the Command Line Tools). It
   runs Tahoe's own Ice Lake VA driver, so nothing else is needed: H.264
   decode and encode (I/P frames, no B frames), HEVC 8/10-bit decode and
   encode, VP9 decode. Without it VideoToolbox decodes and encodes in software;
   drop `-nymediaadapter` in that case. The older Tiger Lake VA driver path is
   still there as a fallback: pass that driver's binary from an older macOS
   release (not included) to `install.sh` and create `/Users/Shared/nyva-tgl`.
4. Reboot. System Information should list the GPU with Metal 3, and
   `sudo dmesg | grep nyellow` shows the kext's log.

For display output use [lg-macos](https://github.com/umeow0716/lg-macos)
(Looking Glass host for macOS).

## Updating macOS

The macOS installer removes `AppleIntelTGLGraphics.kext` from
`/Library/Extensions`. After a minor update, copy it back, install the Kernel
Debug Kit matching the new build (`kmutil` refuses to rebuild the auxiliary kernel
collection without it) and rebuild the collection with `kmutil create`.

## Upgrading from NootedGreen

The kext, its bundle identifier and the boot args changed names, so the old
kext is not replaced in place:

- Remove `NootedGreen.kext` everywhere it is installed (OpenCore `Kernel/Add`
  and `EFI/OC/Kexts`, `/Library/Extensions`) and rebuild the auxiliary kernel
  collection without it. With a different bundle identifier both kexts would
  load and patch the GPU twice.
- Rename the boot args: `-ngicl` -> `-nyicl`, `ngreenSched=` -> `nysched=`,
  `-ngreenmediaadapter` -> `-nymediaadapter`, `-NGreenDebug` -> `-nydbg`, and
  every other `-ng*`/`-ngreen*` arg to `-ny*` (table below).
- Delete `NootedGreenICLMTLDriver.bundle`, `NootedGreenICLGLDriver.bundle`
  and `NootedGreenTGLMediaAdapter.bundle` from `/Library/GPUBundles` and
  install the `NootedYellow*` bundles.

## Boot args

ICL stack (default):

```
-nyicl nysched=4 -nymediaadapter
```

TGL stack (experimental, Metal 2):

```
-nytglgfx nysched=4 -nymediaadapter -nytglearly
```

| Arg | Purpose |
|---|---|
| `-nyicl` | Drive Tahoe's ICL accelerator (Metal 3) with the Gen11->Gen12 translation, the Metal/GL front bundles and video. |
| `-nyiclnomedia` | ICL stack: no video engines (VideoToolbox falls back to software). |
| `-nytglgfx` | Load the TGL accelerator kext without the framebuffer (the VF has no display engine). |
| `nysched=N` | Scheduler type. A VF always uses `4`. |
| `-nymediaadapter` | Point VideoToolbox at `NootedYellowTGLMediaAdapter.bundle`. Also enables HEVC decode/encode and VP9 decode. |
| `-nynohevc`, `-nynohevcenc`, `-nynovp9` | Turn off HEVC decode, HEVC encode or VP9 decode. |
| `-nytglearly` | Load the TGL kext early in boot. |
| `-nyvadump` | Log the first few video decode batches. |
| `-nydbg` | Debug logging. |
| `-nytglfb`, `-nytglwithgfx` | Physical GPU only: load the TGL framebuffer as well. A VF refuses these. |

## Building

Run `tools/fetch-deps.sh` once to download Lilu and MacKernelSDK, then build the
**NootedYellow** scheme of `NootedYellow.xcodeproj` with Xcode.

## Authors

- **Stefano Giammori** ([@sgiammori](https://github.com/sgiammori)) — original NootedGreen, which NootedYellow is forked from
- **umeow0716** ([@umeow0716](https://github.com/umeow0716)) — SR-IOV VF and macOS Tahoe support

## Thanks to

- **Visual Ehrmanntraut** — author of the upstream ChefKiss code this project builds on
- [@shl628](https://github.com/lshbluesky)
- [@jalavoui](https://github.com/macintelk) — developer of NootedBlue

## License

[Thou Shalt Not Profit License 1.0](LICENSE)

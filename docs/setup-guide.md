# Set up a macOS Tahoe VM with Intel GPU SR-IOV

NootedYellow runs inside macOS and drives an Intel Xe-LP SR-IOV virtual
function (VF). Linux keeps the physical function (PF) and provisions the VF.
QEMU passes the VF through to the VM, a virtual display provides the desktop,
and Looking Glass carries the captured frames back to Linux. This guide covers
that VM-specific setup. WhateverXe and the null-noth NVIDIA driver have their
own hardware and installation requirements.

The reference machine uses an Intel Core i7-13620H with Raptor Lake-P graphics
(`8086:a7a8`), Linux with `i915-sriov-dkms`, QEMU/KVM with libvirt, and macOS
Tahoe with OpenCore. See the [README](../README.md) for tested Tahoe builds
and the Lilu requirement.

## 1. Install the Linux graphics driver and enable one VF

Enable Intel virtualization and VT-d in firmware. Install the kernel headers
for your running kernel, DKMS, and the Intel graphics firmware package for your
distribution. Follow the host installation instructions for a version of
`i915-sriov-dkms` that supports your kernel. If your host uses Secure Boot,
follow the project's module-signing instructions. [i915-sriov-dkms host setup](https://github.com/strongtz/i915-sriov-dkms#host-installation)

For the i915 configuration, add these parameters to your bootloader's Linux
kernel command line and reboot. The last parameter matches the reference
Xe-LP host. Check your driver release for support for that option.

```text
intel_iommu=on i915.enable_guc=3 i915.max_vfs=1 module_blacklist=xe i915.xelp_enable_ccs=1
```

**Start with one PF on Linux and one VF for the VM.** On the author's
Raptor Lake-P laptop, configuring the driver for eight VFs prevented the KDE
Plasma desktop (KWin) from starting normally. The author had to switch to a
text console (TTY) and reconfigure the i915 module to recover. GPU memory
allocation is a possible cause, but it has not been confirmed.

The PF is the GPU's existing PCI function. `i915.max_vfs` sets the driver
limit, while `sriov_numvfs` reports how many VFs are actually enabled.

Run the following on Linux. Substitute your PF's PCI address if it differs.
If a VF is already enabled, check the count before writing. Shut down every
guest using this GPU before changing the VF count. Linux requires resetting
the count to `0` before changing it from another nonzero value.

```sh
pf=/sys/bus/pci/devices/0000:00:02.0
dkms status
lspci -nnk -s 00:02.0
cat "$pf/sriov_totalvfs" "$pf/sriov_numvfs"
# Run when sriov_numvfs is 0.
printf '1\n' | sudo tee "$pf/sriov_numvfs"
readlink -f "$pf/virtfn0"
cat "$pf/sriov_numvfs"
```

The PF should report `Kernel driver in use: i915`, the enabled count should
be `1`, and `virtfn0` should resolve to a PCI device such as `0000:00:02.1`.
Check that the VF has an IOMMU group and inspect its members. Libvirt must
be able to assign the group without taking the host PF away from i915.

```sh
vf=$(basename "$(readlink -f "$pf/virtfn0")")
lspci -nnk -s "$vf"
ls -l "/sys/bus/pci/devices/$vf/iommu_group/devices/"
sudo journalctl -k -b | grep -Ei 'DMAR|IOMMU|GuC|SR-IOV'
```

Once verified, use the distribution's VF provisioning mechanism to recreate
one VF at boot before libvirt starts the VM. Check `sriov_numvfs` after reboot.
The example uses libvirt's managed PCI assignment, which handles binding the
VF to `vfio-pci` when the VM starts.

## 2. Set up the Looking Glass shared buffer on Linux

Install a Looking Glass Linux client compatible with the `lg-macos` guest
host. The companion project uses the B8-rc1 codebase, which is a starting
point for choosing the client. With the Looking Glass source for your chosen
version and the running kernel's headers installed, build KVMFR using DKMS.
The example uses a 64 MiB buffer for a 1920×1080 desktop.

```sh
# From the root of the Looking Glass source tree.
cd module
sudo dkms install .
sudo modprobe kvmfr static_size_mb=64
test -c /dev/kvmfr0
ls -l /dev/kvmfr0
```

Create `/etc/modprobe.d/kvmfr.conf` with `options kvmfr static_size_mb=64`
and `/etc/modules-load.d/kvmfr.conf` with `kvmfr` to load the module at boot.
The device must exist as a character device before QEMU starts. Give both the
QEMU service account and your desktop user access to it. Use a udev rule to
persist ownership and permissions, and update libvirt's device ACL and
AppArmor or SELinux policy as required by your distribution. [Looking Glass KVMFR setup](https://looking-glass.io/docs/B7/ivshmem_kvmfr/)

QEMU exposes this buffer to macOS as an `ivshmem-plain` PCI device. Keep the
QEMU backend size of `67108864` bytes in sync with KVMFR's `64` MiB setting.
The macOS capture process starts after the guest is installed.

## 3. Configure the VM

Use the [example libvirt XML](examples/macos-tahoe-sriov.xml) as a starting
point. It is based on the Raptor Lake-P reference VM with Q35, OVMF, a SATA
OpenCore disk, a VirtIO system disk, and a loopback SPICE console. Keep SPICE
available for installation and recovery.

### Prepare the OpenCore and Tahoe recovery disks

The VM uses a virtual disk for OpenCore and a separate Apple Recovery image.
If you already have a Tahoe-compatible QEMU/OpenCore EFI, reuse it for the
OpenCore disk. Otherwise, start with the QEMU boot-disk layout in OSX-KVM.
Use its VM configuration as the baseline for the emulated CPU, firmware, and
devices. [OSX-KVM preparation and installation](https://github.com/kholia/OSX-KVM#preparation)

On Linux, use OSX-KVM's `fetch-macOS-v2.py` and select **Tahoe (26)** to
download Apple's `BaseSystem.dmg`. Convert the DMG to a raw disk image and
create a separate empty system disk. The size below is an example. Apple
Recovery needs network access to download the rest of the installer.
[Dortania's Linux recovery download instructions](https://dortania.github.io/OpenCore-Install-Guide/installer-guide/linux-install.html#downloading-macos)

```sh
dmg2img -i BaseSystem.dmg BaseSystem.img
qemu-img create -f qcow2 macOS-Tahoe.qcow2 128G
```

The example already has entries for the OpenCore and system disks. For a
separate raw recovery image, add this entry under `<devices>`. Replace the
path and keep the OpenCore disk first in the boot order.

```xml
<disk type="file" device="disk">
  <driver name="qemu" type="raw"/>
  <source file="/var/lib/libvirt/images/BaseSystem.img"/>
  <target dev="sdb" bus="sata"/>
  <readonly/>
</disk>
```

### Review the XML before defining the domain

| XML field | What to set |
| --- | --- |
| `<name>` | Choose a unique name if the example name is already in use. Use that name with `virsh start`. |
| `<os><type machine="…">` and `<emulator>` | Use a Q35 version supported by your QEMU binary and the actual path to that binary. |
| `<loader>` and `<nvram>` | Point to your OVMF code image and its matching variables template. Use a unique writable NVRAM path for this VM. |
| Disk `<source file="…">` | Set the paths to the OpenCore QCOW2, the macOS system QCOW2, and the raw recovery image if attached separately. The QEMU service account needs access to each path. |
| `<hostdev><source><address>` | Enter the **host VF** address from step 1. The example uses host `0000:00:02.1`. The address outside `<source>` is the guest address. Keep guest `0000:00:02.0` available if you use the example mapping. |
| Apple SMC in `<qemu:commandline>` | Replace `REPLACE_WITH_YOUR_MACOS_VM_OSK` using your existing macOS QEMU baseline. |
| `<memory>`, `<currentMemory>`, `<vcpu>`, and `<cpu><topology>` | Adjust resources for your host as needed. Keep the CPU topology consistent with the vCPU count and use a CPU model compatible with your OpenCore baseline. |
| `<interface><source network="…">` | Choose an active libvirt network with internet access for Apple Recovery. The example uses `default`. |
| Looking Glass backend in `<qemu:commandline>` | Verify that `mem-path` and `size` match the KVMFR device and buffer configured in step 2. The example uses `/dev/kvmfr0` and `67108864` bytes. |

Keep the VirtIO display with 3D acceleration disabled and retain SPICE for
the installation console. The VF supplies GPU acceleration. For HEVC
encoding, omit the iGPU's `AAPL,slot-name` property in OpenCore.

```sh
virt-xml-validate macos-tahoe-sriov.xml
virsh -c qemu:///system define macos-tahoe-sriov.xml
virsh -c qemu:///system start macos-tahoe-sriov
```

Check `lspci -nnk -s <VF-address>` on the host while the VM is running. The
VF should use `vfio-pci` and the PF should still use `i915`.

## 4. Install macOS Tahoe

1. Open the VM's SPICE console and choose the Tahoe recovery or installer
   entry in OpenCore.
2. In Disk Utility, choose **View > Show All Devices**. Select the VM's
   system disk by its size and erase it as APFS with a GUID Partition Map.
   Leave the OpenCore disk intact.
3. Install Tahoe on that disk. After a restart, choose the macOS Installer
   entry in OpenCore if it appears. Keep booting through OpenCore until
   Setup Assistant finishes.
4. Log in through SPICE and confirm that the desktop works. Save a copy of
   your working OpenCore EFI before adding graphics kexts.

## 5. Install NootedYellow and start Looking Glass

Choose a version from [NootedYellow Releases](https://github.com/umeow0716/NootedYellow/releases)
and use the downloads and source from that same release.

| Download | Where it is used |
| --- | --- |
| `NootedYellow-<version>-kext.zip` | Extract `NootedYellow.kext` and add it to OpenCore in step 1. Get Lilu separately from [Lilu Releases](https://github.com/acidanthera/Lilu/releases). |
| `NootedYellow-<version>-ICL-bundles.zip` | Extract the Metal and OpenGL bundles and give both paths to `tools/install-bundle.sh` in step 2. |
| Source code for the release tag | Use this checkout or extracted source archive inside macOS. It supplies `tools/install-bundle.sh` and `tools/nyva/install.sh`. The media adapter is built in the guest in step 3. |
| `SHA256SUMS` | Verify the downloaded kext and bundle archives. On Linux, run `sha256sum -c SHA256SUMS` from the directory containing both ZIP files and the checksum file. |

1. Inside the guest, add Lilu and NootedYellow to `EFI/OC/Kexts` and
   `Kernel/Add`, with Lilu first. Use `-nyicl nysched=4` in OpenCore's
   boot arguments.
2. From the NootedYellow release source directory, install the release's two ICL bundles.
   Supply their actual paths.

   ```sh
   sudo tools/install-bundle.sh /path/to/NootedYellowICLMTLDriver.bundle \
     /path/to/NootedYellowICLGLDriver.bundle
   ```

3. For hardware video, install the Command Line Tools, run
   `sudo tools/nyva/install.sh` from the same source directory, and add
   `-nymediaadapter` to the boot arguments. The default media adapter uses
   Tahoe's Ice Lake VA driver. See the [ICL installation instructions](../README.md#installing-icl-stack).
4. Reboot. In **System Information > Graphics/Displays**, check for Metal
   support. Use `sudo dmesg | grep nyellow` to inspect the kext log. If the
   guest fails to boot with the new EFI, restore the saved OpenCore EFI.
5. Inside the guest, build the [lg-macos](https://github.com/umeow0716/lg-macos)
   IVSHMEM kext with `sh kext/build.sh` from that checkout and add
   `kext/build/IVSHMEM.kext` to OpenCore and `Kernel/Add`. Reboot, log in
   through SPICE, and check that `kmutil showloaded | grep -i ivshmem`
   lists it. Build the capture process with `sh build-host.sh` and run
   `./build/host/looking-glass-host` in the guest's logged-in GUI session.
   Grant the requesting app screen recording permission in **System Settings >
   Privacy & Security** and restart the capture process if prompted.
6. On Linux, connect the client to the same buffer. Keep SPICE available
   until video and input work through Looking Glass. The command below uses
   the companion host's LGMP input path.

   ```sh
   looking-glass-client -f /dev/kvmfr0 spice:enable=no
   ```

If the client waits for the host, check that it can open `/dev/kvmfr0`, the
guest loaded IVSHMEM, and the capture process is running in the logged-in
session with screen recording permission. If SPICE works but Metal is absent,
check VF assignment and the NootedYellow boot log first.

## 6. Start Looking Glass automatically when the VM boots

Once video and input work in step 5, you can set up the guest so that starting
it in virt-manager is enough to connect from Looking Glass. macOS signs in to
the selected account during boot, and a LaunchAgent starts
`looking-glass-host` as soon as that account's desktop session opens.

1. In macOS, open **System Settings > Users & Groups**. Set
   **Automatically log in as** to the guest account you want to use and
   enter its password when prompted. The VM will boot to that account's
   unlocked desktop. If automatic login is unavailable, for example when
   FileVault is enabled, keep using SPICE for the initial sign-in.
   [Apple's automatic login instructions](https://support.apple.com/en-us/102316)
2. From the `lg-macos` checkout inside the guest, install the host binary
   you built in step 5 to a fixed path. Run that installed copy once from
   the guest desktop. In **System Settings > Privacy & Security > Screen &
   System Audio Recording**, grant screen recording permission if prompted
   and confirm that Looking Glass can display the desktop. Stop the
   manually started process before loading the LaunchAgent.

   ```sh
   sudo mkdir -p /usr/local/bin
   sudo install -m 755 build/host/looking-glass-host /usr/local/bin/looking-glass-host
   /usr/local/bin/looking-glass-host
   ```

3. In a terminal in the guest desktop, create and load a per-user
   LaunchAgent. If you already installed `io.looking-glass.host` using
   `lg-macos`'s `install-host.sh`, use that existing LaunchAgent and skip
   the creation and bootstrap commands below.

   ```sh
   mkdir -p "$HOME/Library/LaunchAgents"
   agent="$HOME/Library/LaunchAgents/io.looking-glass.host.plist"
   cat > "$agent" <<'PLIST'
   <?xml version="1.0" encoding="UTF-8"?>
   <!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
   <plist version="1.0">
   <dict>
     <key>Label</key>
     <string>io.looking-glass.host</string>
     <key>ProgramArguments</key>
     <array>
       <string>/usr/local/bin/looking-glass-host</string>
     </array>
     <key>LimitLoadToSessionType</key>
     <string>Aqua</string>
     <key>RunAtLoad</key>
     <true/>
   </dict>
   </plist>
   PLIST
   plutil -lint "$agent"
   launchctl bootstrap "gui/$(id -u)" "$agent"
   ```

4. Check the service with
   `launchctl print "gui/$(id -u)/io.looking-glass.host"`. The next time
   you start the VM from virt-manager, open the Linux Looking Glass client
   as in step 5. It may show a waiting screen until macOS opens the desktop
   and the host starts sending frames.

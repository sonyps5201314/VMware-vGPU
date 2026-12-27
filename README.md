# VMware-vGPU

**English** | [简体中文](README.zh-CN.md)

Metal acceleration for Intel macOS guests in VMware Workstation on Windows. macOS in the VM draws with
your PC's own GPU, so its desktop, apps and games are accelerated.

VMware-vGPU ports [Reims vGPU](https://github.com/steelbrain/reims-vgpu), a virtual GPU for macOS VMs that
upstream runs in QEMU, to VMware Workstation. Reims' guest drivers, its Metal plug-in and its host library,
which carries Metal calls out over Vulkan, are used as they are. Only the layer tied to QEMU (the PCI
device's registers, shared memory and interrupts) is replaced with one that works inside VMware.

![macOS Tahoe in a VMware Workstation window: Chrome runs the WebGL Aquarium with 20,000 fish at 60 fps, and About This Mac shows the GeForce RTX 4060 Laptop GPU](docs/images/macos-tahoe-in-vmware.webp)

*macOS Tahoe 26.7 in a VMware Workstation 26.5 window, drawing with the host's GeForce RTX 4060 Laptop GPU:
Chrome runs the [WebGL Aquarium](https://webglsamples.org/aquarium/aquarium.html) with 20,000 fish at 60
frames per second.*

## What works

Tested on one machine: Windows 11 Pro 23H2, an NVIDIA GeForce RTX 4060 Laptop GPU (driver 581.57),
VMware Workstation 26.5.0, and macOS Tahoe 26.7 for Intel Macs.

- macOS's default Metal device is the host's GPU (Metal 3), and WindowServer composites the whole desktop
  on it.
- The VMware window shows the accelerated desktop at about 60 frames per second, and the resolution
  follows the window's size.
- Metal, SceneKit and Core Animation apps, Blender, and Safari's WebGL and WebGPU draw correctly.
- Sound through VMware's HD Audio, Apple ID sign-in, and Software Update work.
- On a PC with two GPUs, the Start menu's GPU Selection switches macOS between them when it restarts:
  tested with the CPU's Intel graphics (Core i9-13900HX) as well as the NVIDIA GPU.
- One command creates the VM, downloads macOS from Apple, installs it and sets up your account, with
  nothing to click.

Upstream Reims is in beta, so how well an app runs still depends on your GPU and its driver. Other GPUs,
hosts and macOS versions have not been tested.

## Requirements

- 64-bit Windows 11. Windows 10 has not been tested.
- VMware Workstation Pro, tested with 26.5.0. The installer unlocks macOS guests in it with
  [unlocker](https://github.com/sonyps5201314/unlocker).
- A GPU whose Vulkan driver Reims supports. On a PC with two GPUs, the discrete one is used unless you
  [choose another](#choosing-the-gpu).
- [PowerShell 7.2](https://learn.microsoft.com/powershell/scripting/install/installing-powershell-on-windows)
  or later.
- About 60 GB of free disk space for the VM (its disk can grow to 128 GB), and about 20 GB for the
  installer image it makes.
- 16 GB of RAM or more: the VM takes 8 GB.

## Get started

1. Download `VMware-vGPU-<version>-windows-x64.zip` from
   [Releases](https://github.com/sonyps5201314/VMware-vGPU/releases), check it against `SHA256SUMS`, and
   extract it to a folder you will keep, such as `C:\VMware-vGPU`. Then, in PowerShell 7 in that folder,
   run `Get-ChildItem -Recurse | Unblock-File` so that Windows lets the downloaded scripts run.
2. Open PowerShell 7 **as administrator** in that folder and run:

   ```powershell
   .\register.ps1                    # start macOS VMs through VMware-vGPU's launcher
   .\host-core-parking.ps1 -Unpark   # recommended: keeps the VM's sound from tearing (see Notes)
   ```

   `register.ps1` makes Windows start `vmware-vmx.exe` through the launcher beside it (an Image File
   Execution Options entry). The launcher starts the GPU backend for macOS VMs only, and starts every other
   VM as before. It also adds **VMware-vGPU GPU Selection** to the Start menu.
3. Open PowerShell 7, not as administrator, in the same folder and run:

   ```powershell
   .\scripts\install-macos-vm.ps1 -Path D:\VMs\macOS -Version 26 -UserName alice -AutoLogin
   ```

   It asks for the password of the account to create, then goes on by itself:
   - it unlocks macOS guests in VMware if they are not yet (one UAC prompt; unlocking stops VMware's
     services, so shut down any running VM first);
   - it creates the VM (8 GB of RAM, 8 cores, a 128 GB disk) and downloads macOS 26 from Apple, checking
     every chunk against Apple's hashes;
   - it installs macOS, creates the account, skips Setup Assistant, and turns on Remote Login with a key
     for it in the VM's `ssh` folder;
   - it approves the sound driver in System Settings through the VM's VNC server, which listens on this PC
     only and is turned off afterwards, and starts the VM.

   On the test machine this took about half an hour once the installer was downloaded. The account name
   and password must be ASCII.
4. From then on, open the VM in VMware Workstation and start it as usual.

Other ways to get the installer: `-PrintUrls` lists Apple's direct links for a download manager, and
`-Package <InstallAssistant.pkg>` then takes the file it downloaded, checking every chunk;
`-Installer <image>` takes an offline installer image you already have. The comments at the top of
`scripts\install-macos-vm.ps1` describe every option, such as `-Language`, `-MemoryMB`, `-Cores` and
`-DiskGB`.

If approving the sound driver fails after several tries, a window comes up and asks you to click
**Allow** under System Settings > Privacy & Security in the VM yourself. Please
[open an issue](https://github.com/sonyps5201314/VMware-vGPU/issues) when that happens.

## Choosing the GPU

On a PC with more than one GPU, such as a laptop with an NVIDIA GPU beside the CPU's Intel graphics, macOS
uses the discrete GPU by default. To use another one, open **VMware-vGPU GPU Selection** in the Start
menu, pick the GPU and click **Apply**. The choice takes effect the next time macOS starts: restart macOS
(Apple menu > Restart), with no need to power off the VM. A running macOS cannot change GPUs, because
every Metal object it has lives on the GPU it started with. The window lists the running macOS VMs and
marks those still on another GPU.

The list holds the GPUs upstream Reims can use: Vulkan 1.2 or later, graphics and compute on one queue,
and able to present to a window. `gpu-select.exe --list` prints the same list, and `gpu-select.exe --set
auto` or `--set <vendor>:<device>` (the hex PCI IDs the list shows) makes the choice from a script. The
choice is kept for each Windows user, in the `Gpu` value of `HKCU\Software\VMware-vGPU`.

An integrated GPU, whose memory is the PC's own, is slower than a discrete one. On it, upstream draws the
guest's surfaces in place, so the screen's width is a multiple of 16 pixels: when the VMware window is a
few pixels wider than that, black bands of up to 15 pixels in all stay beside the picture.

## Notes

- **Don't suspend the VM**: macOS loses the GPU when it resumes. Shut macOS down instead.
- **Sound.** macOS 26 for Intel has no driver for VMware's HD Audio, so the installer adds
  [VoodooHDA](https://github.com/sonyps5201314/VoodooHDA/tree/vmware-port). When Windows parks CPU cores,
  the VM's idle vCPUs crowd onto the few cores left and the sound tears. `host-core-parking.ps1 -Unpark`
  keeps every core unparked while the PC is on AC power, and `-Restore` undoes it.
- **Keep the folder.** The registration points at the folder you extracted. After moving it, run
  `register.ps1` again in the new place. `register.ps1 -Off` removes the registration and the Start menu
  entry.
- **VMware updates** overwrite the files unlocker patched: run `scripts\unlocker.ps1` again after one.
- **Logs** go to `reims-vmware-host.log` beside the launcher, or to `%TEMP%\reims-vmware-host.log` where
  that folder is not writable.
- In Metal the GPU is named `AMD - <your GPU's name>`, the name upstream Reims gives it for macOS for
  Intel Macs. About This Mac shows the GPU's own name.

## Building from source

You need Visual Studio 2026 with "Desktop development with C++" (the v145 toolset), rustup and Git. Rust
uses the nightly toolchain upstream Reims pins (`reims-vgpu\rust-toolchain.toml`), which the script installs
when it is missing.

```powershell
.\scripts\build.ps1             # fetch the pinned upstreams and forks, build VMware-vGPU.slnx (incremental)
.\scripts\build.ps1 -Register   # then register the launcher in the build tree (asks for elevation once)
.\scripts\build.ps1 -Unpark     # then turn off core parking on AC power (asks for elevation once)
.\scripts\build.ps1 -Test       # then run upstream Reims' unit tests
.\scripts\build.ps1 -Dist       # release build, packed into artifacts\dist\
```

[VMware-vGPU.slnx](VMware-vGPU.slnx) opens in Visual Studio as well. The guest's kexts build on macOS, as
[CI](.github/workflows/ci.yml) builds them: Reims' set with `make -C reims-vgpu/guest set`, the PCI nub
with `make -C guest/vmware-pci FORK=<reims-vgpu checkout>`, and the sound driver with
`make -C guest/voodoohda SRC=<VoodooHDA checkout>/tranc`.

The design, the measurements behind it and the known limits are in [PORT-PLAN.md](PORT-PLAN.md) and
[evidence/](evidence/), in Chinese.

## How it works

VMware cannot add a custom PCI device to a VM, so the device's BARs live in the guest's own RAM:

- **OpenCore**'s `ReservedMemory` reserves a page at guest physical address 0x1FFE00000 (BAR 0, the
  register mailbox) and 1 GiB at 0x200000000 (BAR 2, the library's region).
- The **host backend** ([host/reims-vmware-host](host/reims-vmware-host/), in Rust) hands the guest's RAM
  and BAR 2 to upstream's host library, `reims_vgpu_c.dll`, answers the guest's register accesses and
  interrupts the guest. It runs inside the vmware-vmx process (`reims_vmx.dll`): the launcher
  ([host/vmx-launcher](host/vmx-launcher/)) adds [host/vmx-loader](host/vmx-loader/) to vmx's import table
  with [Detours](https://github.com/microsoft/Detours), and the loader starts the backend before vmx's
  entry point. The guest's register accesses go through VMware's backdoor (command 0x2A, answered on the
  vCPU's thread), and the host wakes the guest through the SVGA device's MSI. It can also run as a
  separate process, `reims-vmware-host.exe`. Each time macOS starts, it reads the GPU chosen in GPU
  Selection ([host/gpu-select](host/gpu-select/)) and names it to the library (`MESA_VK_DEVICE_SELECT`).
- The **guest nub** ([guest/vmware-pci](guest/vmware-pci/), a kext) publishes a synthetic `IOPCIDevice`
  (1234:5247) whose BARs point at that RAM, and upstream's ReimsGraphics and RgfxAccelerator drive it as
  they do on QEMU. It also answers `kern.hv_vmm_present` for each process as Apple ID and Software Update
  need it.
- The backend mirrors Reims' display into VMware's SVGA screen, so the VMware window shows the accelerated
  desktop.

## Repository layout

| Path | Contents |
|---|---|
| `host/reims-vmware-host/` | The host backend: `reims_vmx.dll` inside vmx, and the standalone `reims-vmware-host.exe` |
| `host/vmx-launcher/`, `host/vmx-loader/`, `host/vmx-shim/`, `host/vmx-common/` | Putting the backend into vmware-vmx: the launcher, the loader inside vmx, a side-loading shim for machines that block Image File Execution Options, and their shared code |
| `host/gpu-select/` | GPU Selection in the Start menu (`gpu-select.exe`) |
| `guest/vmware-pci/` | The guest nub kext |
| `guest/opencore/`, `guest/vmware-setup/` | The OpenCore settings merged into the boot disk, and the scripts the unattended install runs in the guest |
| `guest/voodoohda/` | The sound driver's build |
| `guest/tools/` | Checks and measurements run in the guest (`metal_check`, `metal_gpu_address` and others) |
| `scripts/` | Building and packaging, the pinned upstreams (`bootstrap.ps1`), creating and installing VMs, unlocking VMware |
| `experiments/`, `offline-media/` | One-off experiments from the design stage |
| `evidence/` | The raw record of each measurement, in Chinese |

## Upstreams and forks

`scripts/bootstrap.ps1` clones these beside the repository, at the commits it pins:

- [Reims vGPU](https://github.com/steelbrain/reims-vgpu), from our fork's
  [`vmware-port-master`](https://github.com/sonyps5201314/reims-vgpu/tree/vmware-port-master) branch;
- [metal2vulkan](https://github.com/steelbrain/metal2vulkan), Reims' Metal runtime over Vulkan, from our fork's
  [`vmware-port`](https://github.com/sonyps5201314/metal2vulkan/tree/vmware-port) branch;
- [reims-util](https://github.com/steelbrain/reims-util), which makes the OpenCore boot disk and the offline
  installer, from our fork's [`vmware-port`](https://github.com/sonyps5201314/reims-util/tree/vmware-port)
  branch;
- [VoodooHDA](https://github.com/CloverHackyColor/VoodooHDA), from our fork's
  [`vmware-port`](https://github.com/sonyps5201314/VoodooHDA/tree/vmware-port) branch;
- [Detours](https://github.com/microsoft/Detours), as it is.

The installer also uses [unlocker](https://github.com/sonyps5201314/unlocker) (a fork of
[DrDonk/unlocker](https://github.com/DrDonk/unlocker)) and the [OpenCore](https://github.com/acidanthera/OpenCorePkg)
release that reims-util pins. Fixes that are not specific to VMware go to the upstream projects as pull
requests.

These were references while porting, and are not built from: [OC4VM](https://github.com/DrDonk/OC4VM),
[open-vm-tools](https://github.com/vmware/open-vm-tools) (the backdoor protocol), and the SVGA device's
drivers in [Mesa](https://gitlab.freedesktop.org/mesa/mesa/-/tree/main/src/gallium/drivers/svga) and
[Linux](https://github.com/torvalds/linux/tree/master/drivers/gpu/drm/vmwgfx).

## License

`GPL-2.0-or-later OR LGPL-3.0-or-later`, at your choice, as upstream Reims: see [LICENSE](LICENSE). The
projects above keep their own licenses, and a release package carries them (in `third-party-licenses`
and `guest\licenses`).

macOS and Metal are trademarks of Apple Inc. VMware and VMware Workstation are trademarks of Broadcom Inc.
or its subsidiaries. VMware-vGPU is an independent project, not affiliated with, sponsored by, or endorsed
by Apple or Broadcom. Apple's license for macOS says where macOS may run; following it is up to you.

## Donation support

![image](https://user-images.githubusercontent.com/20564099/120247596-ad225480-c2a6-11eb-82fe-65767385289c.png)
![image](https://user-images.githubusercontent.com/20564099/120248272-0f7c5480-c2a9-11eb-9b92-b6d98cb83089.png)

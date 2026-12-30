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
- The VMware window shows the accelerated desktop, and the resolution follows the window's size. The
  refresh rate follows the screen the window is on, up to 120 Hz; on a 240 Hz screen we measured about
  95 frames per second, the most VMware's window itself shows.
- Metal, SceneKit and Core Animation apps, Blender, and Safari's WebGL and WebGPU draw correctly.
- Sound through VMware's HD Audio, Apple ID sign-in, and Software Update work.
- On a PC with two GPUs, the Start menu's GPU Selection switches macOS between them when it restarts:
  tested with the CPU's Intel graphics (Core i9-13900HX) as well as the NVIDIA GPU.
- A wizard creates the VM, downloads macOS from Apple, installs it and sets up your account, with
  nothing to click along the way. It also installs VMware Tools: copy and paste, drag and drop, shared
  folders, and `vmrun`'s guest operations work as in a Windows or Linux VM.

Upstream Reims is in beta, so how well an app runs still depends on your GPU and its driver. Other GPUs,
hosts and macOS versions have not been tested.

## Requirements

- 64-bit Windows 11. Windows 10 has not been tested.
- VMware Workstation Pro, tested with 26.5.0. VMware-vGPU unlocks macOS guests in it with
  [unlocker](https://github.com/sonyps5201314/unlocker). On a VMware build that VMware-vGPU doesn't know
  yet, such as a later update, graphics use a slightly slower path; we tested that with the statistics
  build that comes with 26.5.0.
- A GPU whose Vulkan driver Reims supports. On a PC with two GPUs, the discrete one is used unless you
  [choose another](#choosing-the-gpu).
- About 60 GB of free disk space for the VM (its disk can grow to 128 GB), and about 20 GB for the
  installer image it makes.
- 16 GB of RAM or more: the VM takes 8 GB.

## Get started

1. Close VMware Workstation and its VMs, so that macOS guests can be unlocked in it.
2. Download `VMware-vGPU-<version>-setup.exe` from
   [Releases](https://github.com/sonyps5201314/VMware-vGPU/releases) and run it. The installer is not
   signed, so Windows may say it protected your PC: click **More info**, then **Run anyway**. Each option
   in the installer says what it does, and Windows asks once for administrator rights.
3. On the installer's last page, keep **Create a macOS virtual machine now** checked; later, **VMware-vGPU
   New macOS VM** in the Start menu opens the same wizard. Pick where macOS comes from (Apple's servers,
   an `InstallAssistant.pkg` your download manager saved, or an offline installer you already have), the
   VM's name and folder, and the account to create. The wizard then goes on by itself: it downloads macOS,
   checking every chunk against Apple's hashes, creates the VM, installs macOS, creates the account,
   skips Setup Assistant and sets the time zone to Windows'. On the test machine this took about half an hour once macOS was downloaded.
4. From then on, open the VM in VMware Workstation and start it as usual.

A VM made with VMware's own New Virtual Machine Wizard does not get GPU acceleration. When that wizard
recognizes a macOS installer, VMware-vGPU offers to open its own wizard instead.

When a macOS VM starts, VMware-vGPU checks for a new version in the background and, unless you chose
otherwise in the installer, asks before installing it. **VMware-vGPU Settings** in the Start menu also
checks for one, changes the choices you made in the installer, and uninstalls.

<details>
<summary>Without the installer: the portable package and the command line</summary>

`VMware-vGPU-<version>-windows-x64.zip` holds the same files as the installer.

1. Check it against `SHA256SUMS`. Right-click it, choose **Properties**, check **Unblock** and click
   **OK**, then extract it to a folder you will keep, such as `C:\VMware-vGPU`.
2. Run `vgpu-setup.exe` in that folder. It opens VMware-vGPU Settings: click **Register**, which makes
   macOS VMs start through the launcher in this folder, and **Unlock VMware** if it says VMware is not
   unlocked. After moving the folder, register again from the new place.
3. Create VMs with `new-macos-vm.exe` in the folder, the same wizard as above.

`vgpu-setup.exe` does all of this from a command line as well, asking once through UAC for the commands
that need administrator rights. It is a windowed program, so in PowerShell append `| Out-Host` to wait for
it (in cmd, `start /wait`):

```powershell
.\vgpu-setup.exe --register --shortcuts --watcher --unpark | Out-Host  # register this folder: Start menu, reminder, core parking
.\vgpu-setup.exe --status | Out-Host                                   # version, registration, VMware and core parking
.\vgpu-setup.exe --help | Out-Host                                     # every command, such as --update, --unlock and --unregister
.\VMware-vGPU-<version>-setup.exe --install --policy prompt | Out-Host # install without the wizard
```

The wizard runs `scripts\install-macos-vm.ps1`, which also runs by itself in Windows PowerShell 5.1, the
one built into Windows:

```powershell
powershell -ExecutionPolicy Bypass -File .\scripts\install-macos-vm.ps1 -Path D:\VMs\macOS -Version 26 -UserName alice -AutoLogin
```

It asks for the account's password and does what the wizard does. `-PrintUrls` lists Apple's direct links
for a download manager, `-Package <InstallAssistant.pkg>` takes the file it saved, and `-Installer <image>`
takes an offline installer you already have. The comments at the top of the script describe every option,
such as `-Language`, `-MemoryMB`, `-Cores` and `-DiskGB`. The account name and password must be ASCII.

</details>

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

An integrated GPU, whose memory is the PC's own, is slower than a discrete one.

## Notes

- **Don't suspend the VM**: macOS loses the GPU when it resumes. Shut macOS down instead.
- **Sound.** macOS 26 for Intel has no driver for VMware's HD Audio, so the VM's boot disk adds
  [VoodooHDA](https://github.com/sonyps5201314/VoodooHDA/tree/vmware-port), built with Apple's IOAudioFamily
  inside so that OpenCore loads it like VMware-vGPU's own drivers: there is nothing to approve, and System
  Integrity Protection stays on. If the sound stutters or tears, keep CPU cores unparked on AC power in
  **VMware-vGPU Settings**.
- **VMware Tools** come from your VMware's own `darwin.iso` (version 12.1.1, which unlocker copies into
  VMware's folder). With System Integrity Protection on, its installer can't finish on macOS 26, so the
  wizard puts in the parts itself: the shared folders' driver goes on the boot disk like the others, and the
  file `vmrun`'s guest operations sign in through is written from Recovery. VMware's graphics driver is left
  out: VMware-vGPU shows the picture through that device. Shared folders are off for a new VM, as in VMware;
  turn them on in the VM's settings. The first time they are used, macOS asks whether
  "vmware-tools-daemon" may access files on a network volume: click **Allow**. Until then, a `vmrun`
  guest command that reads or writes a shared folder waits. A Terminal or ssh session may need the same
  permission for network volumes; Finder doesn't.
- **VMware updates** overwrite the files unlocker patched, and macOS VMs then crash and restart over and
  over. The next time you start one, VMware-vGPU offers to unlock VMware first: if you agree, it closes
  VMware's window, unlocks it and starts the VM. **Unlock VMware** in **VMware-vGPU Settings** does the
  same on its own, and creating a macOS VM unlocks VMware when it needs to.
- **Logs.** The launcher and the GPU backend write `vmx-launcher.log`, `vmx-loader.log` and
  `reims-vmware-host.log` beside themselves, or in `%TEMP%` where that folder is not writable, as in an
  installed copy. The New macOS VM wizard keeps its logs in `%LOCALAPPDATA%\VMware-vGPU\logs`.
- In Metal the GPU is named `AMD - <your GPU's name>`, the name upstream Reims gives it for macOS for
  Intel Macs. About This Mac shows the GPU's own name.

## Building from source

You need Visual Studio 2026 with "Desktop development with C++" (the v145 toolset), PowerShell 7, rustup
and Git. Rust uses the nightly toolchain upstream Reims pins (`reims-vgpu\rust-toolchain.toml`), which the
script installs when it is missing.

```powershell
.\scripts\build.ps1             # fetch the pinned upstreams and forks, build VMware-vGPU.slnx (incremental)
.\scripts\build.ps1 -Register   # then register the launcher in the build tree (asks for elevation once)
.\scripts\build.ps1 -Unpark     # then keep CPU cores unparked on AC power (asks for elevation once)
.\scripts\build.ps1 -Test       # then run upstream Reims' unit tests and the self-tests of our programs
.\scripts\build.ps1 -Dist       # release build, packed into artifacts\dist\ (with -Guest <guest kexts>, also setup.exe)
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
  register mailbox) and 1 GiB at 0x200000000 (BAR 2, the library's region). OpenCore also injects the
  guest's kexts (upstream's, the nub below and VoodooHDA), so they load with System Integrity Protection on
  and nothing to approve.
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
| `host/setup/` | The installer and VMware-vGPU Settings (`vgpu-setup.exe`), which also does updating, registering, unlocking and uninstalling from the command line |
| `host/new-vm/` | The New macOS VM wizard, and the reminder in VMware's own wizard (`new-macos-vm.exe`) |
| `host/update/` | Finding, checking and putting in place a new version, for `vgpu-setup.exe` |
| `host/gpu-select/` | GPU Selection in the Start menu (`gpu-select.exe`) |
| `guest/vmware-pci/` | The guest nub kext |
| `guest/opencore/`, `guest/vmware-setup/` | The OpenCore settings merged into the boot disk, and the scripts the unattended install runs in the guest |
| `guest/voodoohda/` | The sound driver's build |
| `guest/tools/` | Checks and measurements run in the guest (`metal_check`, `metal_gpu_address` and others) |
| `scripts/` | Building and packaging, the pinned upstreams (`bootstrap.ps1`), creating and installing VMs |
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
  [`vmware-port`](https://github.com/sonyps5201314/VoodooHDA/tree/vmware-port) branch, built as upstream
  builds it for boot loaders: with Apple's IOAudioFamily 740.1 inside;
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
and `guest\licenses`). `VoodooHDA.kext` contains Apple's IOAudioFamily, whose source code is available under
the Apple Public Source License 1.1 in our VoodooHDA fork, in
[`tranc/IOAudioFamily`](https://github.com/sonyps5201314/VoodooHDA/tree/vmware-port/tranc/IOAudioFamily).

macOS and Metal are trademarks of Apple Inc. VMware and VMware Workstation are trademarks of Broadcom Inc.
or its subsidiaries. VMware-vGPU is an independent project, not affiliated with, sponsored by, or endorsed
by Apple or Broadcom. Apple's license for macOS says where macOS may run; following it is up to you.

## Donation support

![image](https://user-images.githubusercontent.com/20564099/120247596-ad225480-c2a6-11eb-82fe-65767385289c.png)
![image](https://user-images.githubusercontent.com/20564099/120248272-0f7c5480-c2a9-11eb-9b92-b6d98cb83089.png)

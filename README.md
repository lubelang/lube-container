<div align="center">

<img src="resources/LubeContainer.png" width="112" alt="Lube Container icon" />

# Lube Container (`lcontainer`)

**Native Windows 11 Containers & Hardware Virtual Machines built in [Lube](https://github.com/lubelang/lube) + pure C99 & Objective-C — 2.9 MB desktop app bundle, zero Electron, zero QEMU dependency on macOS.**

[![Lube](https://img.shields.io/badge/Built%20with-Lube%20v0.1.2-0284c7?style=for-the-badge)](https://github.com/lubelang/lube)
[![Hypervisor](https://img.shields.io/badge/macOS-Apple%20Virtualization.framework-111827?style=for-the-badge)](#architecture)
[![Disk Engine](https://img.shields.io/badge/Engine-C99%20GPT%20%7C%20FAT32%20%7C%20VHDX%20%7C%20ISO9660-0ea5e9?style=for-the-badge)](#storage--provisioning-engine)
[![License: MIT](https://img.shields.io/badge/License-MIT-22c55e?style=for-the-badge)](LICENSE)

</div>

---

Lube Container runs **real Windows 11 ARM64 (with x64/x86 Prism emulation), Windows 11 Enterprise LTSC, Tiny11, Windows Server 2025, and bare-metal UEFI images** as fast, scriptable, snapshot-friendly containers:

- **Native Apple Silicon Hypervisor (`Virtualization.framework`):** Hardware-accelerated CPU virtualization, NVMe OS storage (`VZNVMExpressControllerDeviceConfiguration`), XHCI USB installer + provisioning media (`VZUSBMassStorageDeviceConfiguration`), VirtioGPU 3D display (`VZVirtualMachineView`), VirtioFS `Z:\` shared host folders, NAT `vmnet` DHCP IP discovery, VirtioSound audio, Spice clipboard sync, `vsock`, and optional nested virtualization.
- **Zero-Dependency Pure C99 Disk & ISO Engine (`src/c/lc_disk.c`):** Creates sparse `RAW`, `VHDX 1.0`, and `VHD` virtual disks; instant APFS `clonefile()` / Linux `FICLONE` Copy-on-Write snapshots & full-container clones in `< 0.2 ms`; ECMA-119 **ISO-9660 + Joliet** image builder/inspector; and programmatic **GPT + FAT32 EFI System Partition** builder (verified end-to-end by booting a real ARM64 PE32+ UEFI binary inside `VZVirtualMachine`).
- **Unattended Windows 11 Provisioning:** Automatically compiles `autounattend.xml` (`LabConfig` TPM/SecureBoot/RAM bypass, `BypassNRO`, GPT/NTFS NVMe partition layout, VirtIO driver paths), `lube-setup.cmd`, and `lube-guest-agent.ps1` (token-authenticated HTTP/REST PowerShell bridge on TCP port `4779`) into `provision.iso`.
- **Declarative `Containerfile` Compiler & Docker-Style CLI:** Build reproducible Windows containers using `FROM`, `USER`, `WORKDIR`, `ENV`, `EXPOSE`, `VOLUME`, `RUN`, and `CMD`, then control them via `lcontainer run`, `ps`, `exec`, `cp`, `snapshot`, `clone`, `port`, and `open`.
- **Tiny 2.9 MB macOS Desktop App (`Lube Container.app`):** Native Cocoa `NSWindow` + `WKWebView` dashboard with live WebSocket telemetry, `--hot` instant UI/code reloading, interactive Windows display window, serial console, Guest PowerShell terminal, and UUP / VirtIO media manager.

---

## Screenshots

| Containers Dashboard, CoW Snapshots & Port Forwards | Create Windows VM Wizard |
| :---: | :---: |
| ![Containers Dashboard](docs/screenshots/dashboard.png) | ![Create Wizard](docs/screenshots/create_wizard.png) |

| Images, ISOs & VirtIO / UUP Catalog | Declarative `Containerfile` Studio |
| :---: | :---: |
| ![Images & ISOs](docs/screenshots/images.png) | ![Containerfile Studio](docs/screenshots/containerfile.png) |

---

## Quick Start

### 1. Build, Test & Install (macOS / Linux / Windows UCRT64)

```sh
git clone https://github.com/lubelang/lube-container.git
cd lube-container

# Build pure C99/ObjC plugin, compile native binary (568 KB), run all 40 E2E checks,
# and bundle + codesign /Applications/Lube Container.app with Virtualization entitlements
make test app install
```

Check your host capabilities and launch the desktop UI:

```sh
lcontainer status
lcontainer          # opens /Applications/Lube Container.app GUI
lcontainer --web    # headless HTTP/WebSocket dashboard
```

---

## Hosting Windows 11 (ARM64) Step-by-Step

1. **Acquire an official Windows 11 ARM64 ISO**
   - Download from Microsoft ([Windows 11 ARM64](https://www.microsoft.com/en-us/software-download/windows11arm64)) or query public builds via UUP dump right inside Lube Container (`lcontainer fetch-uup "Windows 11 arm64"`).
   - Optionally import into Lube Container's library using zero-copy APFS cloning and fetch VirtIO drivers:
     ```sh
     lcontainer import ~/Downloads/Win11_24H2_English_Arm64.iso
     lcontainer fetch-virtio
     ```
2. **Create & Boot Your Windows Container**
   ```sh
   lcontainer run \
     --name win11-dev \
     --preset win11-arm64-pro \
     --cpus 4 --mem 4096 --disk 64 \
     --iso ~/Downloads/Win11_24H2_English_Arm64.iso \
     --share ~/Projects \
     -p 3389:3389 -p 8080:8080
   ```
   Open the live native Windows GPU window at any time:
   ```sh
   lcontainer open win11-dev
   ```
3. **Instant APFS CoW Snapshots, PowerShell `exec` & Cloning**
   ```sh
   # Instant zero-copy APFS snapshot (~0.1 ms)
   lcontainer snapshot create win11-dev clean-oobe

   # Run PowerShell commands directly inside Windows via Guest Agent (:4779)
   lcontainer exec win11-dev "Get-ComputerInfo | Select-Object CsName,OsBuildNumber"

   # Clone entire Windows VM instantly using APFS copy-on-write
   lcontainer clone win11-dev win11-sandbox
   ```

---

## Declarative `Containerfile` Reference

Define reproducible Windows environments in a `Containerfile` (see [`examples/Containerfile`](examples/Containerfile)):

```dockerfile
FROM win11-arm64-pro
USER Admin
WORKDIR C:\workspace

ENV LUBE_CONTAINER=1
EXPOSE 3389
EXPOSE 8080
VOLUME ./shared:Z:\

RUN mkdir C:\workspace
RUN powershell -Command "Write-Output 'Provisioned by Lube Container' | Out-File C:\workspace\READY.txt"
CMD powershell.exe -NoLogo
```

Compile and start:

```sh
lcontainer build -t my-win-ci examples/Containerfile
lcontainer start --display my-win-ci
```

---

## CLI Command Reference

| Command | Description |
| --- | --- |
| `lcontainer ps` | List Windows containers, VM state, CPU/RAM, MAC, DHCP IP & active port forwards |
| `lcontainer create [opts] [name]` | Create sparse NVMe/VHDX/VHD disk + unattended `provision.iso` |
| `lcontainer run [opts] [name]` | Create and boot container immediately |
| `lcontainer build [-t name] <Containerfile>` | Compile declarative `Containerfile` into container + `provision.iso` |
| `lcontainer start [--display] <name>` | Start container hypervisor (`VZVirtualMachine` on macOS, `qemu/KVM` on Linux) |
| `lcontainer stop [--force] <name>` | Request clean ACPI shutdown or force power off |
| `lcontainer pause` / `resume <name>` | Pause or resume live VM execution |
| `lcontainer open <name>` | Open native Cocoa `VZVirtualMachineView` GPU display window |
| `lcontainer keys <name> <combo>` | Inject USB HID keystroke (`ctrl+alt+del`, `enter`, `esc`, etc.) |
| `lcontainer exec <name> <ps-cmd>` | Execute PowerShell inside Windows via authenticated Guest Agent `:4779` |
| `lcontainer cp <src> <dst>` | Copy files between host and guest (`lcontainer cp ./app.exe win11:C:\\app.exe`) |
| `lcontainer snapshot create\|restore` | Create or restore instant APFS CoW / Linux `FICLONE` disk + NVRAM snapshots |
| `lcontainer clone <src> [new-name]` | Copy-on-write clone of an entire container |
| `lcontainer port add\|ls\|rm` | Manage multithreaded host↔guest TCP port forwarders |
| `lcontainer import \| pull \| fetch-virtio \| fetch-uup` | Manage local ISO/VHDX library, VirtIO drivers, and UUP builds |
| `lcontainer disk create\|inspect\|resize` | Pure C99 virtual disk inspection (`RAW`, `VHDX 1.0`, `VHD`, `GPT`, `MBR`, `ISO9660`) |
| `lcontainer iso build\|inspect` | Pure C99 ECMA-119 ISO-9660 + Joliet builder & parser |
| `lcontainer esp build <out.img> [MB]` | Build bootable GPT + FAT32 EFI System Partition with embedded ARM64 UEFI test binary |
| `lcontainer status \| caps` | Report host OS, CPU, RAM, disk space & hypervisor capabilities |

---

## Architecture

- **[`src/c/vz_darwin.m`](src/c/vz_darwin.m):** Native macOS `Virtualization.framework` host (`VZEFIBootLoader`, `VZNVMExpressControllerDeviceConfiguration`, `VZXHCIControllerConfiguration`, `VZVirtioGraphicsDeviceConfiguration`, `VZVirtioFileSystemDeviceConfiguration`, `VZNATNetworkDeviceAttachment`, `VZSpiceAgentPortAttachment`, `VZVirtioSocketDeviceConfiguration`, `VZVirtualMachineView` window controller).
- **[`src/c/lc_disk.c`](src/c/lc_disk.c):** Strict `-std=c99 -pedantic -Werror` virtual disk, CoW `clonefile()`/`FICLONE`, VHDX 1.0, VHD, ISO-9660 + Joliet, and GPT + FAT32 EFI image engine.
- **[`src/c/lcontainer_os.c`](src/c/lcontainer_os.c):** Cross-platform Lube plugin (`json_parse`, `hash_*`, `ws_*`, multithreaded `select()` TCP port-forwarder, macOS VMnet DHCP lease lookup, Cocoa frameless `WKWebView` window & AppKit menu bridge).
- **[`src/`](src):** Pure Lube modules implementing state management ([`state.lube`](src/state.lube)), Windows unattend/agent/Containerfile synthesis ([`unattend.lube`](src/unattend.lube)), ISO & UUP orchestration ([`iso_manager.lube`](src/iso_manager.lube)), container lifecycle ([`runtime.lube`](src/runtime.lube)), CLI router ([`cli.lube`](src/cli.lube)), and HTTP/WebSocket hot-reload RPC server ([`server.lube`](src/server.lube)).

---

## License

MIT — see [LICENSE](LICENSE).

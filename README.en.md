<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
<div align="center">

# Native macOS on the OnePlus Pad 2 Pro

**Your next Mac doesn't have to be a Mac**

The OnePlus Pad 2 Pro runs macOS directly, with touch, a pressure-sensitive stylus and the magnetic keyboard; the CPU performance of its Snapdragon 8 Elite sits between Apple M2 and M3.

[![release](https://img.shields.io/badge/release-v0.5.0_preview-orange)](CHANGELOG.en.md) ![macOS](https://img.shields.io/badge/macOS-27.3-lightgrey) [![license](https://img.shields.io/badge/license-BSD--2--Clause--Patent-blue)](LICENSES/)

[Highlights](#highlights) · [Status](#status) · [Install](#install) · [FAQ](#faq) · [How it works](#how-it-works) · [Sponsor](#sponsor) · [中文](README.md)

</div>

> **Preview release**: some features are still in development. Installing erases all data on the tablet; back it up first and read the [disclaimer](#disclaimer) at the end.

Currently supports the 512 GB OnePlus Pad 2 Pro (OPD2413), with 12 GB or 16 GB of RAM.

## Highlights

- **Native execution**: the XNU kernel drives the hardware directly, with no virtualization layer; all eight CPU cores are enabled, with performance on par with Linux on the same device.
- **Flagship performance**: Snapdragon 8 Elite, with CPU performance between Apple M2 and M3; the Adreno 830 GPU provides hardware graphics acceleration.
- **Touch-enabled macOS**: a 13.2-inch 3.4K touchscreen at 120 Hz. Touchscreen Macs are currently found only in Apple's high-end MacBook Pro.
- **Exceptional value**: a macOS device with touch and stylus support for the price of a tablet.
- **Mobile productivity**: the active stylus supports pressure and tilt; the magnetic keyboard cover has an integrated trackpad that works as a native trackpad, with three- and four-finger gestures, suited to development, writing and everyday office work.
- **Three operating systems**: Android, Ubuntu and macOS can be installed on the same device and switched from the unified boot menu or via `boot-switch`.
- **Fully open source**: kernel patches, drivers and toolchain are all open source; every external dependency is pinned by version and checksum, and the whole system builds locally from source.

Current limitations are listed under [Status](#status).

Demos and development updates are published on Xiaohongshu (RED) as [yzddmr6](https://xhslink.cn/o/7ioJZ8wAado).

## Status

✅ supported　🟡 partially supported　❌ not yet supported

| Status | Feature | Notes |
| :---: | --- | --- |
| ✅ | System | macOS 27.3 developer beta, boots straight to the desktop; runs arm64 apps, including ad-hoc signed ones |
| ✅ | Performance | All eight CPU cores enabled; about 14.8 GiB usable on the 16 GB model |
| ✅ | Storage | Installed on the internal storage; data persists across restarts |
| ✅ | Display and graphics | Adreno 830 hardware acceleration, 120 Hz refresh rate, [five HiDPI scales](docs/hidpi.en.md) |
| ✅ | Brightness and rotation | Brightness control, native auto-brightness and auto-rotation in all four orientations, with touch following |
| ✅ | Touchscreen | Native multi-touch: direct finger operation, scrolling with momentum, pinch zoom and multi-finger gestures; shows the on-screen keyboard automatically when the keyboard cover is detached with no external keyboard connected, hides it when reattached, and works on the lock screen and at the login window |
| ✅ | Stylus | Writing with pressure and tilt; charging the stylus under macOS is not yet supported |
| ✅ | Keyboard cover | Keyboard with Mac key positions (Command on both sides of the space bar, Option outside it, the magnifier key as fn), media keys, Caps Lock indicator and trackpad |
| ✅ | Trackpad | The keyboard cover's trackpad works as a native trackpad: tap, drag, secondary click, scrolling with momentum, zoom; three or four fingers switch desktops and open Mission Control; adjustable in the Trackpad pane of System Settings |
| ✅ | Wi‑Fi | Connects to 5 GHz WPA2 networks from the system Wi‑Fi menu |
| ✅ | Audio | Playback on six speakers; recording on the two built-in microphones, 48 kHz stereo |
| ✅ | Battery and charging | Battery level, with low-battery warnings and automatic sleep before the battery runs out; the stock 67 W SUPERVOOC charger and USB PD chargers with PPS charge directly through the two charge pumps, other USB PD and QC chargers at 9 V; charging stops when full, with the charge voltage and current following the cell temperature. A computer's USB port supplies too little power, so the battery still drains |
| ✅ | Sleep and wake | Wake by power key, opening the keyboard cover or timer; Wi‑Fi reconnects after wake; closing the cover turns the screen off |
| ✅ | Thermal protection | Reads hardware temperatures and throttles automatically when overheating |
| 🟡 | Camera | Photos with front and rear cameras through the ErhaiCamera app (fixed focus); video recording is not yet supported and other apps cannot access the cameras |
| ✅ | Flashlight | Run `piano-torch on` or `piano-torch off` in Terminal |
| ✅ | Multi-boot | Coexists with Ubuntu and Android; switches via the UniXNU boot menu or `boot-switch` |
| ✅ | USB-C peripherals | External USB devices and docks (keyboards, mice, flash drives), including 5 V OTG power and powered docks |
| ✅ | Bluetooth | Classic and LE Bluetooth; pairs with keyboards, mice and headphones, and keeps pairings across restarts |
| ✅ | Video playback | H.264 hardware decoding up to 1080p, used by default in Safari and Chrome 159 or later; HEVC (8-bit and 10-bit, up to 1080p) hardware decoding through VideoToolbox; higher resolutions, VP9, AV1 and Chrome 158 or earlier decode in software |
| ❌ | External displays | Video output is not yet supported |
| ❌ | Deep standby | In development |
| ❌ | Apple Account, iCloud, App Store, online system updates, FileVault | They depend on a Mac's security chip, which this device lacks |
| ❌ | x86 apps | Only arm64 apps are supported |

**Roadmap**: deep standby; external displays, stylus charging; hardware decoding for 4K, VP9 and AV1 video.

## Install

**Requirements**

- A OnePlus Pad 2 Pro (OPD2413), 512 GB (12 GB or 16 GB of RAM), with an unlocked bootloader
- An x86_64 Linux host (at least 8 CPUs) with Docker and about 70 GiB of free disk space; full requirements in [Build](docs/BUILD.en.md)
- An Apple Account (a free one suffices) to download the Xcode SDKs and the Kernel Debug Kit (KDK) from Apple's developer site; where to place them is described in [Build](docs/BUILD.en.md)
- A USB-C data cable

> Installing **erases all data on the tablet** (Android, Linux and macOS). Back it up first.

Put the tablet in fastboot mode and connect it to the host with the cable. `DEVICE_SERIAL` is the serial number shown by `fastboot devices`.

1. **Build the bundle**: `--layout` accepts `macos` (macOS only), `android-macos`, `linux-macos` or `android-linux-macos`.

   ```sh
   tools/build bundle --inputs /path/to/inputs --output /path/to/build --layout macos --serial DEVICE_SERIAL
   ```

2. **Install**: without `--erase-android` the installer only previews its actions and writes nothing; once they look right, add the flag to execute. Before writing, the installer backs up the partition table and boot partitions to the host.

   ```sh
   python3 tools/install --serial DEVICE_SERIAL --bundle /path/to/build/bundle-macos \
     --layout macos --work /path/to/private-install --erase-android
   ```

3. **First boot**: boots macOS by default (multi-boot layouts display the UniXNU menu; on `macos` only, hold a Volume key at power-on to open the menu). The default account is `erhai` with password `yzddmr6`; change it after the first login by running `passwd` in Terminal.

Multi-boot installation, upgrades and restoring Android are covered in [Install, upgrade and recovery](docs/INSTALL.en.md).

## FAQ

<details>
<summary><b>Which devices are supported?</b></summary>

Versions of the OnePlus Pad 2 Pro (OPD2413):

| Version | Installable |
| --- | --- |
| 16 GB + 512 GB | Yes |
| 12 GB + 512 GB | Yes |
| 8 GB + 256 GB, 12 GB + 256 GB | Not yet |

The amount of RAM does not matter: the bundle is built from this tablet's own memory layout, and the installer checks it again before writing. Storage is limited to 512 GB for now: the installer plans the 512 GB partition layout and refuses other capacities before writing anything. The international OnePlus Pad 3 is a different model and is not supported yet.

The installer checks the model and the partition layout and refuses to install on anything else, so it never writes to another device.

</details>

<details>
<summary><b>Does installation erase my data? Can I restore Android?</b></summary>

It erases all user data of Android, Linux and macOS, so back up first. The stock bootloaders, firmware and Android system partitions remain unchanged, and before writing the installer backs up the partition table and boot partitions to the host. Running `tools/install restore-android` with that backup restores stock Android (initial setup is required again); see [Recovery](docs/INSTALL.en.md#recovery).

</details>

<details>
<summary><b>Why must I build it myself instead of downloading a prebuilt image?</b></summary>

The bundle contains macOS system files and Apple components, which users can only obtain from Apple locally; in addition, the kernel combines GPL- and APSL-licensed code, and under those licenses the combined build output cannot be distributed. The build is fully automatic and takes a single command.

</details>

<details>
<summary><b>Are the App Store, iCloud and Apple Account supported?</b></summary>

No. These services depend on a Mac's security chip and Apple's secure boot, which this device lacks. Install the Apple silicon (arm64) version of apps from the developers' websites, including apps with only an ad-hoc signature.

</details>

<details>
<summary><b>How do I upgrade to a new version?</b></summary>

Build the bundle of the new version and run `tools/install update`. An upgrade replaces only this project's kernel and components and leaves user files and settings untouched; a new macOS version requires a fresh installation. See [Upgrade](docs/INSTALL.en.md#upgrade).

</details>

<details>
<summary><b>How do I recover from a failed installation or a device that won't boot?</b></summary>

The stock bootloader is never modified, so fastboot is always available. An interrupted installation can resume from the same work directory. After two consecutive failures to reach the desktop, the boot manager automatically tries the previous payload and pauses on the menu. See [Recovery](docs/INSTALL.en.md#recovery).

</details>

More answers are in the [FAQ](docs/FAQ.en.md). To report a problem, open an [issue](../../issues); to contribute, read [CONTRIBUTING](CONTRIBUTING.en.md); for security issues, see [SECURITY](SECURITY.en.md).

## How it works

```text
Linux host
│  Inputs: macOS, SDKs and KDK obtained from Apple, plus this repository
│
├─▶ tools/build    builds the bundle (personal use only, not redistributable)
└─▶ tools/install  writes the macOS partitions over USB
                       │
                       ▼
OnePlus Pad 2 Pro starts
│  Stock bootloaders (XBL → ABL, unlocked, unmodified); the stock Gunyah hypervisor stays at EL2
│
└─▶ boot_a Stage 0
     ├─▶ Stock Android kernel (layouts with Android, via request or charger/recovery mode)
     └─▶ Board UEFI → UniXNU boot menu on macos_esp (UniXNU.efi)
          ├─▶ Ubuntu: loads kernel from linux_rootfs via Ext4Dxe with live FDT transplant
          └─▶ macOS: DarwinBoot reads BOOT.BIN from the ESP
               └─▶ XNU kernel: Apple's open-source kernel plus this project's patches, at EL1
                    └─▶ Native drivers: display, GPU, storage, touch, stylus, keyboard, Wi‑Fi, audio, sensors, power, cameras
                         └─▶ macOS desktop

Partitions: Android (16 GiB) │ Linux (optional) │ macOS: ESP · system volume · Data
```

The drivers are implemented after this device's mainline Linux port, [linux-sm8750](https://github.com/yzddmr6/linux-sm8750); the macOS system files are obtained from Apple and assembled locally. Details in [Architecture](docs/ARCHITECTURE.en.md).

## Sponsor

Porting macOS to a new mobile platform means implementing kernel patches and device drivers from scratch and debugging them repeatedly on real hardware, which takes substantial effort. This project is developed and maintained independently by its author. If it is useful to you, a donation helps accelerate its development. Entirely voluntary; thank you for your support.

Thank you to everyone who has donated; see the [sponsor list](SPONSORS.md).

Technical articles are published on the WeChat official account 熵减矩阵.

<div align="center">
<table>
<tr><th>WeChat tip</th><th>WeChat official account: 熵减矩阵</th></tr>
<tr>
<td align="center"><img src="docs/images/sponsor-wechat.png" height="260" alt="WeChat tip code"></td>
<td align="center"><img src="docs/images/wechat-official-account.png" height="260" alt="WeChat official account: 熵减矩阵"></td>
</tr>
</table>
</div>

## Acknowledgements

This project uses code or designs from UniXNU, Leo Zhang's UniXNU-xiaomipad8pro, Droid-VM, Mesa (Turnip), SunUEFI and community ports to several SM8750 devices. Sources and licences in full are in [NOTICE](NOTICE).

## License

Original code is BSD-2-Clause-Patent, XNU patches APSL-2.0, code taken from Linux GPL-2.0-only, Mesa/Turnip patches MIT, project images CC-BY-4.0. The SPDX identifier in each file is authoritative; full texts are in [LICENSES/](LICENSES/), and third-party sources and the bundled stock firmware are described in [NOTICE](NOTICE). This repository publishes source only; build output must not be distributed, see the [FAQ](docs/FAQ.en.md) for why.

## Disclaimer

<details>
<summary>By downloading, building, installing or using this project you confirm that you have read and agree to these terms (click to expand)</summary>

- This project is an experimental preview provided "as is", without warranty of any kind, express or implied, including but not limited to the warranties of merchantability, fitness for a particular purpose and non-infringement.
- Unlocking the bootloader, repartitioning and installing a third-party system carry risks, including total data loss, an unbootable tablet, a void warranty or other damage. Decide for yourself whether you accept these risks, and back up before installing.
- In no event shall the authors or contributors be liable for any direct or indirect damage arising from installing or using this project, and no after-sales support is provided.
- If you do not agree with these terms, do not install.
- This project is not affiliated with or endorsed by Apple, Qualcomm or OnePlus. macOS is a trademark of Apple Inc. This repository neither contains nor distributes Apple binaries or macOS system files; you obtain the system files from Apple locally, must comply with Apple's software license agreements when using them, and are responsible for confirming that you do.

</details>

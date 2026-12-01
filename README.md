# vwmkdir: faster folder creation on exFAT for the PS Vita

`vwmkdir.skprx` is a taiHEN kernel plugin for **PS Vita firmware 3.74** that makes Sony's exFAT driver
(SceExfatfs) create folders about **12× faster** on cards with large clusters. It writes exactly the
same bytes to exactly the same sectors as the original driver, in 2 card commands instead of 128.

It matters most for SD2Vita / microSD users with 64 KiB clusters (the exFAT default for large cards),
and for anything that creates many folders: installing VPKs, extracting archives, copying folder trees,
FTP uploads. On a 1 TB card it cut the install of a test package with 361 folders from **101.6 s to
41.7 s**.

> **Firmware 3.74 only.** The plugin checks the driver's module NID and the code bytes at every place
> it touches, and refuses to install on anything else, so on other firmware it does nothing. Read
> [Risks](#risks) before installing.

It is part of the [VitaWorks](https://github.com/Buyukcaglar/VitaWorks) project on PS Vita storage
performance, together with the [VitaShell fork](https://github.com/Buyukcaglar/VitaShell) with faster
VPK installs and the [vwagent](https://github.com/Buyukcaglar/vwagent) remote test agent.

## Contents

- [Results](#results)
- [The problem](#the-problem)
- [How the patch works](#how-the-patch-works)
- [Safety checks](#safety-checks)
- [Requirements](#requirements)
- [Install](#install)
- [Check that it is active](#check-that-it-is-active)
- [Uninstall](#uninstall)
- [Build](#build)
- [How it was verified](#how-it-was-verified)
- [Risks](#risks)
- [Porting to other firmware](#porting-to-other-firmware)
- [License](#license)

## Results

All measurements: PS Vita on firmware 3.74, SanDisk 1 TB microSD in an SD2Vita adapter, exFAT with
64 KiB clusters, IOStaging plugin with a 512 KiB buffer.

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/mkdir-time-dark.svg">
  <img alt="Time to create one folder: 158 ms with stock SceExfatfs, 13.0 ms with vwmkdir (kernel trace); FTP MKD median 15.5 ms including about 3.6 ms network round trip" src="docs/mkdir-time-light.svg">
</picture>

| Measurement | Stock SceExfatfs | With vwmkdir |
|---|---|---|
| One mkdir, kernel trace of 10 test folders | 158 ms (128 card writes) | **13.0 ms** (2 card writes) |
| FTP `MKD`, median, includes ~3.6 ms network round trip | ~158 ms | **15.5 ms** |

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/install-time-dark.svg">
  <img alt="VPK install time: many_small 101.6 s without vwmkdir, 41.7 s with it; mixed 32.7 s vs 32.0 s" src="docs/install-time-light.svg">
</picture>

| VPK install with the VitaWorks VitaShell | Without vwmkdir | With vwmkdir |
|---|---|---|
| many_small: 2,503 files in 361 folders | 98.0 / 105.1 s (mean 101.6 s) | 40.5 / 45.7 / 38.8 s (mean **41.7 s**) |
| mixed: 605 files in 13 folders | 36.7 / 28.7 s (mean 32.7 s) | 33.3 / 30.7 s (mean 32.0 s) |

The gain scales with the number of folders: `mixed` creates only 13 folders, so its difference is
within the run-to-run noise of this card (8–10 s). Every installed file was compared byte-for-byte
with the package while the patch was active: 2,502/2,502 and 604/604 identical.

## The problem

Creating a folder on exFAT allocates one cluster for the new directory and must fill it with zeros.
SceExfatfs on 3.74 does that one 512-byte cache unit at a time:

1. `mkdir` (text offset `+0x86D8`) zeroes a 512-byte buffer and writes unit 0 of the new cluster;
2. then a loop (`+0x89F4`–`+0x8A1C`) calls the unit writer `sub_14700(cluster, idx, fs, buf)` for
   `idx = 1 … n-1` with the same zero buffer.

Each call becomes its own one-sector write command to the card. With 64 KiB clusters that is 128
separate one-sector writes for every folder. A one-sector write costs the card about 1.1 ms plus
command overhead, so a single `mkdir` takes ~158 ms, while creating a file takes only 3–7 ms. A
package with 361 folders spends about 57 s just creating them.

All of the driver's device writes go through `sub_1315C(fs, -, lba, size_bytes, buf)`, which calls
`ksceVopPwrite` and accepts any multiple of 512 bytes. The unit writer computes the sector as:

```
sector = fs+0xC + u16(fs+0x10) + (cluster - 2) * sectors_per_cluster(fs+0xC0) + idx * (unit >> fs+0xB8)
```

## How the patch works

vwmkdir hooks the unit writer `sub_14700` with taiHEN and only acts on calls that come from the mkdir
loop, which it recognises by the return address (`+0x8A19`):

- **idx 1, first call of the loop:** if the file system is exFAT with 512-byte sectors, the unit size is
  a whole number of sectors, the cluster holds at least 3 units, and the buffer the loop passed is
  **all zeros**, vwmkdir writes units 1 … n-1 in one `sub_1315C` call (two for clusters over 64 KiB) from
  its own 64 KiB zero buffer. It then records the thread, file system and cluster in one of 8 slots.
- **idx 2 … n-1 from the same thread, file system and cluster:** those sectors are already written, so
  the call returns success without writing. The slot is freed after the last unit.
- **Anything else** (other callers, other file systems, other sector sizes, a non-zero buffer, all
  slots busy): the original function runs unchanged.
- **A write error** is returned to the loop exactly as the original would, and the loop stops as it
  originally does.

The result is identical on the card: the same sectors receive the same zeros, in one 1-sector write
plus one 127-sector write instead of 128 one-sector writes.

The module never unloads (a hook must not be released while a call may be inside it). Rebooting
removes it.

## Safety checks

The plugin installs its hook only when everything matches the analysed build:

1. SceExfatfs is loaded and its module NID is `0x062E807B` (firmware 3.74);
2. the code bytes at the three sites it relies on match: the unit writer's prologue, the mkdir loop,
   and the sector writer's prologue;
3. the 64 KiB zero buffer could be allocated.

It writes the outcome to `ux0:data/vwbench/vwmkdir_status.bin` (16 bytes, little-endian: magic
`VWMK`, step, two values). The file is only written if the folder `ux0:data/vwbench` exists (it does
when the VitaWorks VW Bench app has been run); create the folder first if you want the status.

| Step | Meaning |
|---|---|
| 1 | SceExfatfs not found (value 1: error code) |
| 2 | Wrong module NID, not firmware 3.74 (value 1: the NID found) |
| 3 | Could not locate the module's code |
| 4 | Code bytes differ from the analysed build: nothing installed |
| 5 | Zero buffer allocation failed |
| 6 | taiHEN refused the hook: nothing installed |
| 7 | **Hook installed** (value 1: hook id, value 2: code base address) |

In every case except 7 the driver runs completely unchanged.

## Requirements

- PS Vita or PS TV on firmware **3.74** with HENkaku Ensō and taiHEN.
- Any exFAT-formatted storage. The gain is proportional to the cluster size: 64 KiB clusters gain the
  most; with 32 KiB clusters the stock driver issues 64 writes per folder instead of 128.

## Install

1. Copy `vwmkdir.skprx` to `ur0:tai/`.
2. Add it to the `*KERNEL` section of `ur0:tai/config.txt`. If you use an SD2Vita driver plugin
   (storagemgr, YAMT, gamesd) or IOStaging, put vwmkdir **after** them:

   ```
   *KERNEL
   ur0:tai/yamt.skprx
   ur0:tai/iostaging.skprx
   ur0:tai/vwmkdir.skprx
   ```

3. Reboot.

Keep a copy of your previous `config.txt`. If the console misbehaves at boot, hold **L** while it
starts to skip taiHEN plugins, then remove the line.

## Check that it is active

- Read the status file (step 7 = installed), or
- time a folder creation: with 64 KiB clusters, an FTP `MKD` or creating a folder in VitaShell should
  take ~15 ms instead of ~160 ms.

## Uninstall

Remove the `ur0:tai/vwmkdir.skprx` line from `ur0:tai/config.txt` and reboot.

## Build

Requires [VitaSDK](https://vitasdk.org/) (Linux or WSL), with its taiHEN stubs.

```sh
./build.sh            # -> build/vwmkdir.skprx
```

or by hand: `mkdir build && cd build && cmake .. && make`.

## How it was verified

The analysis and tools are in the [VitaWorks](https://github.com/Buyukcaglar/VitaWorks) repository.

1. **Static analysis.** A read-only kernel module copied the loaded code of SceExfatfs; the mkdir path,
   the unit writer and the sector writer were disassembled with Capstone.
2. **Observation before any change.** A pass-through observer hook on the unit writer recorded 1,280
   calls during 10 mkdirs: the predicted sector matched the actual one in **1280/1280** calls, the
   return addresses were `+0x893D` ×10 (unit 0) and `+0x8A19` ×1270 (the loop) and nothing else, and
   every cluster showed units 0 … 127.
3. **Patched, traced test.** With a kernel trace of every SD command, mkdir dropped from 158 ms to
   13.0 ms: one 1-sector and one 127-sector write, starting at the sector the original loop would have
   written next. All 20 folders made by the test passed: each listed as empty, accepted a sub-folder
   and a 4 KiB file that read back intact, and was removed cleanly.
4. **Real workloads.** VitaShell VPK installs with 361 and 13 folders, every installed file compared
   byte-for-byte with the package.
5. **Daily use.** Loaded at every boot on the test console since 2026-12-01.

## Risks

This plugin changes how the console's file system driver writes to your memory card. It has been
verified as described above on one console and one card, but:

- a bug in a kernel plugin that writes to storage can corrupt the file system;
- it has only been tested on firmware 3.74 with exFAT, 512-byte sectors and 64 KiB clusters (it
  refuses other firmware, and falls back to the original code for other sector sizes);
- **back up anything you cannot lose before installing it.**

The software is provided without warranty (see the license).

## Porting to other firmware

The common HENkaku firmware versions (3.60, 3.65) have different SceExfatfs builds. Porting needs
the module NID, the offsets of the three functions and their code signatures for that build; the
VitaWorks repository has the dump and disassembly tools used for 3.74. Contributions are welcome,
but each port must go through the same observe-first verification before the hook acts.

## License

GPL-3.0, see [LICENSE](LICENSE).

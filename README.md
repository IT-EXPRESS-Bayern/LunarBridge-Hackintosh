[![License: GPL-3.0-only](https://img.shields.io/badge/License-GPL--3.0--only-blue)](LICENSE)
[![Native diagnostic build](https://github.com/IT-EXPRESS-Bayern/LunarBridge-Hackintosh/actions/workflows/native-build.yml/badge.svg?branch=main)](https://github.com/IT-EXPRESS-Bayern/LunarBridge-Hackintosh/actions/workflows/native-build.yml)
[![Metal shader compiler CI](https://github.com/IT-EXPRESS-Bayern/LunarBridge-Hackintosh/actions/workflows/metal-shader.yml/badge.svg?branch=main)](https://github.com/IT-EXPRESS-Bayern/LunarBridge-Hackintosh/actions/workflows/metal-shader.yml)
![Target: Arc 130V / Xe2](https://img.shields.io/badge/Target-Arc%20130V%20%2F%20Xe2-007ec6)
![Platform: Lunar Lake](https://img.shields.io/badge/Platform-Lunar%20Lake-007ec6)
![Stage: Experimental](https://img.shields.io/badge/Stage-Experimental-orange)
[![Contributors](https://img.shields.io/github/contributors/IT-EXPRESS-Bayern/LunarBridge-Hackintosh)](https://github.com/IT-EXPRESS-Bayern/LunarBridge-Hackintosh/graphs/contributors)
![Status: background development](https://img.shields.io/badge/Status-background%20development-yellow)

# LunarBridge

**Native macOS driver research for Intel Lunar Lake and Arc 130V.**

[Deutsch](README.de.md) · [Repository](https://github.com/IT-EXPRESS-Bayern/LunarBridge-Hackintosh) · [Verified evidence](docs/VALIDATION.md)

> **Project status:** LunarBridge continues in the background. Updates come less often,
> but the project is not abandoned: issues and pull requests are still read and
> contributions are welcome.

The [offline recovery graphics analysis](docs/RECOVERY_GRAPHICS.md) records
actual Metal/IOAccelerator observations, an original read-only parser, 32 synthetic format tests and reproducible steps
for contributors. The source image was inspected on Windows before installing
macOS; native Arc acceleration remains unqualified.

The subsequent [IOKit call investigation](docs/IOACCEL_CALLS.md) records 78 call
sites from 216 functions, connection types and concrete structure sizes for
Device, Shared Memory and Command Queue. An additional read-only tool and 24
synthetic tests make these findings reproducible.

LunarBridge currently provides a built **native diagnostic Kext**, tracker and
trace tools, an OpenCore installer with rollback, and tested CPU-side Xe2 shader
and memory components. **Native Arc 130V GPU execution, a Metal provider and
accelerated display are not implemented.** The workflow badges show build jobs;
they do not certify target-device support. Real shader-compiler CI evidence is
still pending.

The initial target is the **Samsung Galaxy Book5 Pro 16 (NP960XHA-KG3DE)** with
Intel Core Ultra 5 226V and Arc 130V: PCI `8086:64A0`, Samsung subsystem
`144D:C1DD`. The intended installation is native macOS Tahoe on an external
USB-C SSD, Windows on the internal disk, and a choice at boot. That installation
has not been qualified on this laptop.

## What is finished, in progress or blocked?

Green means verified within the stated scope; orange means prepared work or
pending integration; red means a required native implementation is missing.
Arrows show dependencies, not an already running GPU pipeline.

```mermaid
flowchart TD
    windows["DONE: own Windows Arc kernel<br/>64 / 64 results verified"]
    diagnostic["DONE: native diagnostic build<br/>Two CI profiles and installer checks"]
    payload["DONE: CPU Xe2 payload<br/>37 tests; GPU bindings unresolved"]
    ggtt["IN PROGRESS: GGTT write plan<br/>31 tests; native binding pending"]
    compiler["IN PROGRESS: MSL → AIR → SPIR-V<br/>Prepared; real compiler CI pending"]
    memory["BLOCKED: native GPU memory<br/>GPU-VA, PAT2 and global GGTT ownership"]
    submission["BLOCKED: native execution<br/>GuC startup and queue submission"]
    metal["BLOCKED: Metal and display<br/>Provider and accelerated output missing"]

    windows --> payload
    payload --> memory
    ggtt --> memory
    diagnostic --> memory
    memory --> submission
    submission --> metal
    compiler --> metal

    classDef done fill:#dcfce7,stroke:#15803d,color:#14532d
    classDef progress fill:#fff7ed,stroke:#c2410c,color:#7c2d12
    classDef blocked fill:#fee2e2,stroke:#b91c1c,color:#7f1d1d
    class windows,diagnostic,payload done
    class ggtt,compiler progress
    class memory,submission,metal blocked
```

| Component | State | What the evidence establishes |
| --- | --- | --- |
| Own Xe2 kernel | **Done — Windows** | One real Arc 130V OpenCL run; 64/64 correct outputs. [Proof and fixtures](gpu-toolchain/README.md) |
| Diagnostic Kext + installer | **Done — build/package** | Both native CI profiles passed; unsigned diagnostic bundle. [Validation](docs/VALIDATION.json) |
| Native Main-GT forcewake | **In progress — target qualification** | Implemented and host-tested; off by default, no native Samsung test. [Bring-up](docs/GPU_BRINGUP.md) |
| Own CPU shader payload | **Done — CPU format** | 37 payload tests plus 37 historical inspector tests; GPU pointers remain unresolved. [Payload contract](gpu-toolchain/KERNEL_PAYLOAD.md) |
| GGTT write plan | **Complete — CPU planner + executor** | 31 tests / 132 actual C++ calls; integrated host DLL and macOS object build. `lb_ggtt_execute` writes a plan under a held forcewake: it refuses if any target slot is already present, applies Wa_22019338487 on the media GT, reads every PTE back, then does the LNL barrier read and the Xe2 GGTT TLB invalidation. The kext runs it in its opt-in GuC bring-up (`--guc-load`): PAT, GGTT bind of `lnl_guc_70.bin` at `0xFE000000`, GuC load, all in one held wake; the image comes from the kext's Resources or from `tools/collect_macos.py --guc-firmware` through user-client selector 10. Not yet run on the target. [GGTT](docs/GGTT_BINDING.md) |
| GuC scheduler codec | **Complete — CPU protocol** | 25 tests at the production C++ codec; register/mode/submit/deregister messages, no live firmware or queue. [Scheduler contract](docs/GUC_SCHEDULER.md) |
| MSL → AIR → Shader SPIR-V | **In progress — compiler qualification** | 64 offline tests passed; real MSL and LLVM commands succeeded, then private AIR metadata was refused. A bounded classifier and real compiler help diagnose that field; translation remains unverified. [Compiler bridge](docs/METAL_SHADER_BRIDGE.md) |
| Mesa CPU parser | **In progress — provenance qualification** | 29 offline tests passed; pinned `spirv2nir` built on real CI. Streaming hashes now handle its large generated NIR source; binary/help/source qualification remains open. [Backend seams](docs/METAL_BACKEND_SEAMS.md) |
| Arc interface contract | **Complete — CPU contract** | 46 tests against the compiled table plus 13 against the pinned sources; the 12 Linux Arc ioctls mapped onto the macOS 26 external-method shape, verified with no mismatch. Apple's newest Intel driver is Gen11, so no Xe2 driver exists to reuse. [Interface diff](docs/ARC_INTERFACE_DIFF.md) |
| Ported Xe2 PAT and LRC contracts | **Complete — CPU port** | 31 tests whose expected values are parsed out of the pinned Intel MIT sources: the 32-entry PAT table with its register plan, and the render/compute LRC layout, context image, descriptor and ring prologue. `lb_xe2_pat_execute` programs the table through the Xe2 MCR steering semaphore (`xe_gt_mcr.c`) and reads every entry back; the kext runs it inside the held forcewake only with `LBEnablePATProgramming` (build flag `--pat-program`) and publishes `LBPATStatus`. Not yet run on the target; nothing is submitted. [Linux port](docs/ARC_PORT_FROM_LINUX.md) |
| Xe2 PPGTT tree | **Complete — CPU port** | 19 tests; the five-level tree (`va_bits` 48, `vm_max_level` 4) built from staged leaves in a caller-owned page pool, its root is the entry the LRC publishes, and every tree is read back by two independent walkers. No DMA mapping, TLB invalidation or GPU walk. [Linux port](docs/ARC_PORT_FROM_LINUX.md) |
| GuC load sequence | **Complete — CPU plan** | 19 tests; WOPCM partition with readback, boot parameters, SHIM and MOCS, RSA, the uCode DMA and the status poll as one ordered plan rebuilt from the pinned sources, plus the exact `guc_load_done()` classifier, an evaluator, and `lb_guc_load_execute`: a register-callback executor that runs only under a held forcewake lease, touches only the GuC load registers, bounds every poll and still clears UOS_MOVE after a DMA timeout. Not wired into the kext; no upload or authenticated firmware. [Linux port](docs/ARC_PORT_FROM_LINUX.md) |
| macOS ABI recovery | **Complete — tooling, unused** | The published validation contract parsed from pinned xnu source and certified by clang; a dispatch-table scanner proven against compiler-emitted, stripped, legacy, relocatable and kernel-collection images; platform and graphics-stack collectors. 123 tests. No Apple binary read yet. [Runbook](docs/ABI_RECOVERY.md) |
| Recon audit | **Complete — one command** | One run builds both libraries with `-Werror`, runs all 25 suites (609 tests), verifies the 74 pinned sources, re-derives 73 upstream facts with line citations and ranks what is still open; 27 tests hold its own guarantees. [Recon](docs/RECON.md) |
| Native memory + execution | **Blocked — implementation missing** | GPU-VA binding, programmed PAT2, global GGTT ownership, GuC startup and queue submission remain missing. [Architecture](docs/GPU_DESIGN.md) |
| Metal provider + display | **Blocked — implementation missing** | No LunarBridge system Metal provider, accelerated display or WindowServer integration. [Hardware scope](docs/HARDWARE_SUPPORT.md) |

The verified diagnostic artifact comes from [build 38132276514](https://github.com/IT-EXPRESS-Bayern/LunarBridge-Hackintosh/actions/runs/38132276514)
at source [3b7550d](https://github.com/IT-EXPRESS-Bayern/LunarBridge-Hackintosh/commit/3b7550d154ee017487c1858591af2d02f4cbed05):
a **78,960-byte kernel binary**, 28 corresponding-source files checked against
that commit, and packaged installer CLI plan/install/rollback checks for both
profiles in synthetic EFIs. The binary contains the GGTT planner and GuC
scheduler codec. Later compiler work has its own evidence and is separate
from this diagnostic artifact.

A separate [Metal smoke test](docs/METAL_VALIDATION.json) passed on an Intel
macOS CI host with 65,536 correct outputs. It used that host's existing Metal
provider. The CI host is not the Samsung and this result does not validate a
LunarBridge Arc driver. **No native Samsung macOS hardware test has passed.**

## Develop and check on Windows

Use Python 3.12+, portable **Zig 0.15.2** and external MacKernelSDK headers.
Run from the repository root; substitute your own compiler and SDK paths:

```powershell
python tools/fetch_references.py
python gpu-prototype/build_gpu.py --compiler C:/path/to/zig.exe --sdk C:/path/to/MacKernelSDK --host-dir build/host --object-dir build/macos
python gpu-prototype/test_gpu_foundation.py build/host/lnl_host.dll
python -m unittest discover -s gpu-toolchain/tests -p test_xe2_shader.py
python -m unittest discover -s gpu-toolchain/tests -p test_own_kernel_payload.py
```

This builds the Windows test DLL and macOS object files, and runs CPU/offline
checks. It does not link or load a Kext on Windows. The integrated host library
also contains the [GGTT planner](docs/GGTT_BINDING.md) and [GuC codec](docs/GUC_SCHEDULER.md).
The [validation record](docs/VALIDATION.md) lists the other test suites and their
specific limits. [Hardware variants](docs/HARDWARE_VARIANTS.md) explains why
the common Intel device ID is useful while OEM display and runtime qualification
remain separate requirements.

## Build the real native diagnostic bundle

On an Intel Mac with Xcode Command Line Tools, Python and the external SDK:

```sh
python3 tools/build_native.py --sdk /path/to/MacKernelSDK --out build/native
```

The same [native build workflow](.github/workflows/native-build.yml) runs on an
Intel macOS 26 CI host with a pinned SDK checkout. It produces
`build/native/LunarBridge.kext`, `LunarBridge-Installer.zip` and a build report,
including corresponding source and license notices. The bundle is unsigned;
successful compilation and linking do not establish target loading or GPU
execution. There is no local Mac available for this development setup.

MMIO, DMA preparation and forcewake probing are disabled by default. Their
explicit options and remaining device checks are in [native bring-up](docs/GPU_BRINGUP.md),
[DMA backend](docs/DMA_BACKEND.md) and [native service](docs/NATIVE_BACKEND.md).

## Installer, traces and boot target

The [installer](docs/INSTALLER.md) manages only the graphics diagnostic Kext in
an explicitly selected OpenCore EFI: `plan`, backed-up `install` and `rollback`.
It does not partition the SSD or establish a working dual boot.
The [macOS collector and trace guide](docs/DIAGNOSTICS.md) explains snapshots,
bounded events and failure triage; the [diagnostic issue template](.github/ISSUE_TEMPLATE/native-diagnostics.yml)
keeps reports tied to their source and phase.

Firmware UEFI Secure Boot is deferred for the first native attempt, with the
strict profile retained for later qualification in the OpenCore test profiles,
which are maintained outside this repository.
SIP and AMFI remain enabled in the test plan. Boot selection, firmware trust, external-SSD
installation, display and sleep/wake still need actual Samsung tests.

## Modules

Hardware drivers remain separate bundles; compatibility tools remain user-space
modules. Package boundaries are documented in [driver modules](docs/DRIVER_MODULES.md).
This repository contains graphics, diagnostics and the graphics installer. The
other modules (I2C/GPIO/HID, HDR and Samsung settings, native and Windows
application compatibility, IPU7 camera, OpenCore and dual boot) continue in the
background and are currently not published.

## Community development and future GPU ports

LunarBridge is intended as a shared foundation for building and modifying native
drivers. The [Arc interface comparison](docs/ARC_INTERFACE_DIFF.md) sets the Linux
Arc 130V driver interface against the macOS 26 kernel contract, operation by
operation, and documents what the macOS-shaped operation table changed and why.
The [Linux port](docs/ARC_PORT_FROM_LINUX.md) carries that further: the Xe2 PAT
and LRC hardware contracts are ported into this driver, shaped by the last
Apple-compatible driver generation, with every value cited back to its source.
For the macOS half that no published source covers, the
[Apple driver analysis](docs/APPLE_DRIVER_ANALYSIS.md) describes how to map the
interface of a locally installed Gen11 driver — names, counts and hashes only,
with the binary staying where it is. [`tools/recon.py`](tools/recon.py) runs all
of that in one command and writes a ranked findings report; see
[Recon](docs/RECON.md). What is still missing for acceleration is the private
macOS interface, and [ABI recovery](docs/ABI_RECOVERY.md) is the runbook for
collecting it on the target machine — interface facts only, no Apple code.
The [architecture and module contracts](docs/ARCHITECTURE.md) explain
component boundaries; the [porting guide](docs/PORTING_GUIDE.md) describes reuse,
generation-specific work, tests and licensing. After the initial native Arc
130V path is completed and qualified, other graphics units are intended follow-up
targets. Each port needs its own device, ABI and firmware contracts plus actual
hardware evidence.

## Contributors

[![Contributors](https://contrib.rocks/image?repo=IT-EXPRESS-Bayern/LunarBridge-Hackintosh)](https://github.com/IT-EXPRESS-Bayern/LunarBridge-Hackintosh/graphs/contributors)

Contributions of any size are welcome, see [CONTRIBUTING.md](CONTRIBUTING.md).

## License and upstream work

Own LunarBridge work is **GPL-3.0-only**: commercial use and paid support are
allowed, with the GPL's corresponding-source obligations when covered work is
distributed. See [LICENSE](LICENSE) and [licensing scope](docs/LICENSING.md).
Intel MIT references, the external converter's LGPL license, Apple reference
headers, SDKs, firmware and separate-module dependencies retain their original
licenses. See [NOTICE](NOTICE) and [license status](LICENSE-STATUS.txt).
This repository does not redistribute proprietary Apple or Windows drivers.

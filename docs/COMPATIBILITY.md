# Compatibility and hardware

**v0.1.0 makes no stable-compatibility claims.** The tables below classify
configurations by the evidence the project actually has, not by what the code
might be able to do. A tier is not a guarantee, a supported-title list or a
statement that gameplay is stable.

AnyKyty targets **AMD, NVIDIA and Intel GPUs through Vulkan wherever the
required features exist**. It detects vendor, device, driver, Vulkan features,
VRAM, system RAM and display at run time, then chooses budgets, feature paths
and fallbacks. The reference machine is one tested configuration, not the
target profile.

## Tier definitions

| Tier | Meaning |
|---|---|
| **Supported** | The release is intended for this general configuration, and at least one direct observation on this revision reached real rendering. Still not a gameplay or stability guarantee. |
| **Tested reference (not a support guarantee)** | The local machine used for the project's observations. It is not a recommended profile, a minimum, or a promise that similar hardware works. |
| **Experimental** | The code path exists and is expected to be usable, but evidence is partial, from an earlier revision, or only from contributor reports. Behaviour may differ or fail. |
| **Untested** | No direct evidence for this release. It may work; do not assume it does. |

Evidence is deliberately conservative. After earlier machine-check events,
GPU/runtime testing was resumed on the reference machine and v0.1.0 reached real
rendering in several runs. No new machine-check event occurred in those runs.
The runs also exposed an unresolved 512x512 D16 image-allocation failure under
high device-memory budgets and host-RAM exhaustion during world load; both are
recorded in [KNOWN_ISSUES.md](KNOWN_ISSUES.md). No sustained player-controlled
gameplay is demonstrated. No GPU validation is claimed for a configuration that
was not run.

## GPU requirements

### Required

A usable Vulkan device must provide:

- **Vulkan 1.1 or newer**, with graphics, compute and presentation support.
- **Sparse binding and sparse buffer residency**, including a queue family that
  can bind sparse memory.
- **Timeline semaphores.**
- **A sparse guest-memory mirror large enough for the title.** AnyKyty keeps the
  guest memory the GPU reads and writes in one sparse buffer that mirrors it
  address-for-address, binding video memory in 64 KiB blocks as the title uses
  them. The probe requires at least 64 GiB of sparse virtual range; current
  NVIDIA drivers accept a much larger probe. This is virtual address space, not
  physical VRAM.

A device that cannot provide the mirror is refused. The message starts with
`[kyty-mirror] no mirror:` and states the reason. There is currently no
fallback without the mirror. This is a hard architectural requirement, not a
preset.

### Optional, with fallbacks

| Feature | If unavailable |
|---|---|
| `VK_KHR_ray_query` and acceleration structures | Ray tracing is emulated in shaders, or served empty where the emulation path says so. The launcher shows the selected mode. |
| `VK_EXT_graphics_pipeline_library` | Pipelines are built without per-stage libraries. Also disabled on RADV even when advertised, because some fast-linked pipelines hang the GPU there. |
| `VK_KHR_pipeline_binary` | Pipelines are compiled and cached normally; no per-pipeline binary files are written. |
| Fragment-shader barycentric | The feature is not enabled. The renderer prints a warning; some titles may render incorrectly or crash. This affects some older AMD devices, including Polaris-class GPUs; it is detected, not assumed. |
| `VK_EXT_memory_budget` | The allocator uses the heap size instead of the driver-reported budget. |
| DMA-BUF / external-memory host import | Host-pointer import is tried next; if that fails, the range is copied. The path is logged. |
| Mailbox/immediate present modes | FIFO is used. |
| HDR10 output | SDR presentation is used. |
| A supported upscaler (FSR 1, CMAA2, RCAS) | Bilinear presentation scaling is used. |

A missing optional feature degrades with a warning or log line. A missing
required feature is a clear refusal, not a silent wrong-rendering path.

## GPU and platform matrix

The tier reflects the evidence available for **this release**, not an expected
capability ranking. Newer or larger hardware is often marked Experimental or
Untested because it was not run, not because it is expected to be worse. The
reference configuration is the only configuration with a direct v0.1.0
rendering observation.

### Graphics

| Configuration | Tier | Evidence basis | Notes |
|---|---|---|---|
| **AMD RADV, Linux — reference RX 580 (Polaris, GCN)** | **Tested reference (not a support guarantee)** | Local v0.1.0 source reached real rendering repeatedly (about 1,900-2,300 presented frames per 3-4 minute run). No sustained gameplay. One run hit a RADV ring timeout; high-budget runs hit an unresolved 512x512 D16 allocation failure. | Fragment-shader barycentric is unavailable; the detected fallback warns. Host-import and memory paths are selected from the device/driver. This is the reference, not a public default profile. |
| AMD RADV, Linux — RDNA 2/3/4 (e.g. RX 6000/7000/9000) | Experimental | Contributor report on an earlier revision: an RX 9070 XT reached a first cutscene at about 29.6 FPS. Not revalidated on v0.1.0. | The code selects features from the detected device. No v0.1.0 gameplay evidence. |
| AMDVLK, Linux | Untested | No v0.1.0 report. | The Vulkan path is vendor-neutral where features exist; AMDVLK-specific behaviour is unmeasured. |
| **NVIDIA proprietary, Linux** | Experimental | Strong prior evidence on an earlier AnyKyty line (RTX 4080 SUPER benchmark), not revalidated on v0.1.0. | Sparse mirror and native ray tracing are exercised by the code path. No v0.1.0 local run. |
| NVIDIA proprietary, Windows | Experimental | Earlier contributor runs reached menus/early scenes; a specific NVIDIA driver crash in the shader compiler was reported and later drivers were better. Not revalidated on v0.1.0. | Windows runtime is less tested than Linux. See [KNOWN_ISSUES.md](KNOWN_ISSUES.md). |
| AMD proprietary, Windows | Untested | The project has no report of a title reaching gameplay on Windows with AMD. | Not the same as "does not work"; it is unmeasured. |
| **Intel ANV, Linux** | Experimental | No v0.1.0 report. The Vulkan path is expected to be usable where sparse requirements are met. | Sparse-buffer size and driver behaviour must be verified per device. |
| Intel, Windows | Untested | No report. | — |
| Software Vulkan (lavapipe/llvmpipe) | Untested / not for play | Used in some CPU-side tests where a device is needed. | Far too slow for a title; sparse support and behaviour vary. Do not use as a compatibility result. |
| Multiple GPUs / hybrid graphics | Untested | No report. | Select a device explicitly with `ANYPS5_GPU` if automatic selection picks the wrong one. |

### Operating system

| Platform | Tier | Evidence basis |
|---|---|---|
| **Linux x86-64** | **Supported** | Main target; reference runs and the CPU-side test suite. |
| Windows x86-64 | Experimental | Builds and CI coverage exist; earlier runtime reports are limited and not revalidated for v0.1.0. |
| macOS | Untested for title execution | The relinker can build Mach-O output, but the release targets Linux and Windows. Do not treat macOS as a supported runtime. |
| ARM64 | Untested for title execution | Converted PS5 titles are x86-64 code. The relinker can be built on ARM hosts; that is not the same as running a title natively. |

**Direct FPKG streaming is available on Linux and Windows in v0.1.0.** The
in-tree `libpkgstream` target builds `libpkgstream.so` on Linux and
`libpkgstream.dll` on Windows from the same sources and C ABI. A prepared
`app0/` tree or `app0.zar` remains available on both platforms.

### CPU

| Configuration | Tier | Evidence basis |
|---|---|---|
| **x86-64 with AVX2, FMA, F16C, BMI1, BMI2, LZCNT, MOVBE** | **Supported** | The PS5's Zen 2-era baseline; the reference Ryzen 7 5800X has it. |
| x86-64 without one of those extensions | Untested / refused by default | The title stops before running guest code and names the missing extensions. The relinker's `--to-intel` can lower some AMD-only instructions during conversion, but it cannot translate instructions generated at run time. |
| Intel x86-64 with `--to-intel` conversion | Experimental | The conversion path exists; performance and coverage are not validated for v0.1.0. |
| ARM64 CPU | Not applicable for native title execution | No x86-64 guest execution without a translator, which this project does not provide. |

**Build baseline versus guest baseline.** Host binaries default to
`x86-64-v3` (AVX2). Packagers can lower the host build target with
`-DANYPS5_MARCH=x86-64-v2` for older x86-64 hosts. That changes the
relinker/libraries/Kyty host code; it does **not** lower the converted title's
own ISA requirements, and AnyKyty does not emulate AVX2. A v2 host build can
therefore still fail on a title whose guest code uses AVX2. `x86-64-v2` is the
documented lower build target; lower targets are not a validated configuration.
An empty `ANYPS5_MARCH` is not a portable baseline: non-Kyty targets follow the
compiler default while the Kyty core and shim still use `x86-64-v3`. See
[BUILDING.md](BUILDING.md#instruction-set-target-anyps5_march).

### Memory

| Configuration | Tier | Evidence basis |
|---|---|---|
| **24 GB system RAM (reference)** | **Tested reference (not a support guarantee)** | Reached rendering; world load can still exhaust host RAM on the test title. |
| 16 GB system RAM | Experimental | Not validated for v0.1.0. Large titles are expected to hit host-memory pressure earlier. |
| 32 GB or more | Experimental | More RAM delays pressure but does not by itself fix import residency; no v0.1.0 validation. |
| 8 GB VRAM (reference RX 580) | **Tested reference (not a support guarantee)** | Reached rendering; the adaptive budget and spill paths are exercised. |
| 4–6 GB VRAM | Experimental | May work at lower reported resolution and budget; no v0.1.0 evidence. |
| 12 GB+ VRAM | Experimental | Expected to allow higher resolution/budgets; no v0.1.0 evidence. |

There is **no validated minimum RAM or VRAM** for v0.1.0. The dominant failure
on the reference machine is host RAM during world load, not a fixed VRAM
threshold. More memory may delay the stop; it is not known to remove it. The
memory tiers follow the same evidence rule: a larger machine is unmeasured, not
"less supported".

## Resolution and scaling

Two mechanisms are separate:

- **Reported output resolution** (`APS5_OUTPUT_RESOLUTION`). The title is told
  the display is 1080p-class below 2560×1440 and 4K-class at or above it. A
  title that adapts to the display then renders fewer or more pixels. This is
  the main GPU-load lever. Unset, it follows the display.
- **Presentation scaling** (`ANYPS5_UPSCALE`). `fsr` uses FSR 1 when the window
  is larger than the title's image; `cmaa2` applies CMAA2 anti-aliasing at 1:1;
  `rcas` applies RCAS sharpening at 1:1. Unset uses a bilinear blit.

The launcher's presets combine a reported-resolution choice with a presentation
choice. Lowering only the presentation scale does not reduce the title's render
cost. A title with its own dynamic-resolution or graphics settings may override
the reported class; use the title's own settings when it offers them.

## Title compatibility

The project does not maintain a supported-title list. The only v0.1.0 title
observation is:

| Title | ID | v0.1.0 status |
|---|---|---|
| Game 6 | GAME00000 (neutral release id) | Reaches real rendering on the reference machine. **Sustained player-controlled gameplay has not been demonstrated.** World load can exhaust host RAM. |

Reports from earlier revisions (Unity, Unreal Engine 4 and in-house titles on
Linux/Windows, NVIDIA/AMD) are historical. They are not v0.1.0 compatibility
evidence and must not be quoted as such.

**PS4 titles (GNM) do not run.** The Kyty driver stops at start with:
`PS4 (GNM) titles are not supported by the Kyty GPU driver`.

**PS VR / OpenXR is not supported.** A VR title may skip headset setup when no
device is found; that does not mean VR gameplay works.

## Rendered FPS versus presentation FPS

Compatibility reports must not collapse these:

- **Rendered FPS** is the rate at which new frames are produced by the title's
  GPU work.
- **Presentation FPS** is the rate at which completed frames are handed to the
  window and displayed. It is affected by vblank, present mode, frame limiting,
  early flip, duplicate frames and compositor behaviour.

A steady presentation counter during a loading screen, a compile stall or a
frozen scene is not gameplay FPS. The launcher shows both values separately;
the measurement definitions are in
[STATUS.md](STATUS.md#rendered-fps-versus-presentation-fps).

## Reporting a configuration

Use the report structure in
[CONTRIBUTING.md](CONTRIBUTING.md#hardware-and-compatibility-reports). Include
the launcher's detected-hardware block, the preset and any overrides, whether
caches were cold or warm, how far the title got, and whether frames were new or
repeated. Do not attach game data or screenshots of copyrighted content.

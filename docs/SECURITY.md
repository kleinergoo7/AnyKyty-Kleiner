# Security policy

AnyKyty is an experimental developer preview. It runs converted console titles
as ordinary native programs on your computer. Treat that as running untrusted
software, because it is.

## Supported versions

Security fixes are considered for the current preview only. v0.1.0 is the first
public release; there are no long-term-support branches. A fix may require a
new build, and old builds are not supported indefinitely.

## Threat model

### A converted title is native code, not a sandbox

The relinker produces a normal ELF or PE executable. It runs with your user
account's permissions and can read, write, execute and network-access anything
that account can. It has none of the console's sandbox, privilege separation or
memory protections. Any game, module or patch you convert should be treated with
the same suspicion as any other native program from the same source.

### Address-space layout randomisation is reduced or absent

The converted executable is placed at a fixed base by default (Linux
`0x400000`, Windows preferred `0x400000`), and the output is not position
independent unless the deprecated lazy-binding path is used. This is necessary
for titles that assume the console's image layout. It also makes memory
corruption easier to exploit than in a PIE executable.

### The GPU and driver are in the trust boundary

The title supplies GPU command buffers, shaders and resource descriptions. The
Kyty core validates and translates them, but a driver bug, a malformed command
stream or a bad shader can crash the process, reset the GPU or, in principle,
trigger a driver vulnerability. Keep GPU drivers current and use a machine you
can afford to reboot.

### FPKG streaming reads a file you supply

With `ANYPS5_PKG`, the runtime opens the package you selected and reads it
through `libpkgstream`. A malicious or corrupt package can cause parser errors,
huge allocations or a crash. The launcher does not execute the package; it
passes the path to the runtime. Do not open a package from an untrusted source.

### Network and host integration

The system libraries implement console services on the host. Some titles may
attempt network access, open URLs, read host devices or write save data. The
runtime has host-side settings for some of these behaviours, but it is not a
security boundary. If you need isolation, use a separate user account, a
container or a virtual machine.

## Recommended hardening

- Run converted titles as a **separate unprivileged user**, or in a container or
  VM, especially for a title or patch you did not produce yourself.
- Keep the title, its modules and the FPKG on a filesystem you can restore.
- Do not run the launcher or a title as root/administrator.
- Do not disable the OS firewall, SELinux/AppArmor, memory protection, overcommit
  safeguards or the OOM killer to make a title run.
- Keep the GPU driver and Vulkan loader current. A device-loss or driver crash is
  not a security guarantee either way.
- Back up saves and caches before testing a new build.
- Do not install AnyKyty's `.prx` libraries system-wide; keep them in the
  runtime layout.

## Reporting a vulnerability

Do **not** open a public issue with exploit details, a working proof of concept,
a game dump, keys, firmware or personal data.

Once the public repository and its private security-advisory channel are
available, use that channel and include:

- the affected version/commit and platform;
- the component (relinker, a system library, the Kyty core, the launcher, the
  packaging);
- a minimal description and impact;
- reproduction steps that do not require copyrighted game data;
- whether the issue is in AnyKyty or in a third-party dependency/driver.

If no private channel is listed yet, contact the maintainers through the
project's published private contact rather than posting details publicly. A
coordinated disclosure is preferred; the project is small and may need time to
respond. There is no bug bounty.

## Supply chain and build integrity

- Build from a known commit and review the submodule revisions. The full build
  uses bundled third-party sources; `ANYPS5_USE_SYSTEM_DEPS=ON` changes the
  trust boundary to your distribution's packages.
- `libpkgstream` is built from vendored KytyPS5 package-reader sources in this
  repository. Keep the GPL-2.0-only, Kyty MIT and kraken notices with any
  redistributed build, and do not replace it with an untrusted prebuilt.
- Prefer a reproducible build environment and record the toolchain versions
  (GCC, Clang/LLVM, CMake, Ninja, Vulkan headers).
- Verify release archives with the published SHA-256 digest when one is
  provided. A browser download may lose the execute bit; restore it
  deliberately.
- Do not run a binary or install a package from an unofficial mirror.
- The project does not distribute game data, firmware, keys or proprietary SDK
  material, and a release archive should never contain them. If you find such
  material in a release, report it as a security/privacy issue.

## Privacy

- The runtime writes logs, frame profiles, caches and saves locally. Review them
  before sharing: they can contain paths, host names, game identifiers and
  title-derived data.
- Game-derived shader/pipeline caches can contain proprietary shader code. Do
  not publish them.
- The launcher's hardware report is intended for bug reports. It may include
  GPU, driver, OS, CPU and memory information; it should not include credentials
  or personal file paths. Redact before posting.
- Do not attach screenshots of copyrighted game content to a public report.

## Licence and warranty

AnyKyty is distributed under GPL-2.0. It comes with no warranty, to the extent
permitted by law. The security posture above is a description of the current
design, not a guarantee that the software is fit for a particular purpose.

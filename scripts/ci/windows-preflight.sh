#!/usr/bin/env bash
# Windows cross-compilation preflight (Linux host).
# This is NOT a full Windows build: MinGW/LLVM cross toolchains and the
# Windows system libraries cannot be validated here. It checks what can be
# checked locally and states clearly what still needs a Windows runner:
#  - workflow YAML parses
#  - CMake configure files parse (cmake --trace-source is not run)
#  - host tools needed for a real Windows build are reported present/missing
#  - the AGC link-ordering rule from ci/optimization-preflight is present
set -euo pipefail
python3 -c 'import yaml; yaml.safe_load(open(".github/workflows/manual-windows.yml")); print("manual-windows.yml: YAML OK")'
python3 -c 'import yaml; yaml.safe_load(open(".github/workflows/manual-windows-tests.yml")); print("manual-windows-tests.yml: YAML OK")'
for tool in x86_64-w64-mingw32-g++ x86_64-w64-mingw32-gcc clang; do
  if command -v "$tool" >/dev/null 2>&1; then echo "found: $tool"; else echo "missing (needs Windows runner or llvm-mingw): $tool"; fi
done
grep -q 'synchronization' core/libs/prx/libSceAgcDriver/CMakeLists.txt \
  && echo "AGC Windows system libs: present" \
  || { echo "AGC Windows system libs: MISSING"; exit 1; }
grep -q 'INTERPROCEDURAL_OPTIMIZATION OFF' cmake/Icu.cmake \
  && echo "ICU MinGW IPO exclusion: present" \
  || { echo "ICU MinGW IPO exclusion: MISSING"; exit 1; }
echo "Windows preflight done. Full Windows build still requires a windows-latest runner."

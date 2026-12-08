#!/usr/bin/env bash
# Compile/static-validate the System V variadic ABI regression tests for Windows.
#
# Windows artifacts are compiled and inspected only. This script MUST NOT
# execute them and MUST NOT use Wine, Proton, Winelib or a VM.
#
# Outputs (default <data-disk>/anykyty-builds/windows-abi-static):
#   gcc/abi.exe, llvm/abi.exe, llvm/abi.ll, reports/*.txt, build-info.txt
set -euo pipefail

ROOT_DIR=$(cd "$(dirname "$0")/../.." && pwd -P)
OUT=${OUT:-<data-disk>/anykyty-builds/windows-abi-static}
LLVM_MINGW_ROOT=${LLVM_MINGW_ROOT:-/opt/llvm-mingw}
JOBS=${JOBS:-8}
GCC_CXX=${GCC_CXX:-x86_64-w64-mingw32-g++}
LLVM_CXX=${LLVM_CXX:-"$LLVM_MINGW_ROOT/bin/x86_64-w64-mingw32-clang++"}
SOURCES=(
  "$ROOT_DIR/core/libs/tests/GuestSysvVariadicAbi.cpp"
  "$ROOT_DIR/core/libs/tests/GuestSysvVariadicAbiThrow.cpp"
)
COMMON=(-std=c++20 -O3 -DNDEBUG -I"$ROOT_DIR/core/libs")
GCC_FLAGS=()
# A DWARF-configured MinGW GCC needs -fno-asynchronous-unwind-tables; an SEH
# toolchain must not receive it (it selects SjLj). Probe exactly as CMake does.
if printf '#ifdef __USING_SJLJ_EXCEPTIONS__\n#error\n#endif\nint main(){return 0;}\n' |
   "$GCC_CXX" -std=c++20 -fno-asynchronous-unwind-tables -x c++ -fsyntax-only - >/dev/null 2>&1; then
  GCC_FLAGS+=(-fno-asynchronous-unwind-tables)
fi

for file in "${SOURCES[@]}"; do
  [ -f "$file" ] || { echo "missing ABI test source: $file" >&2; exit 2; }
done
for compiler in "$GCC_CXX" "$LLVM_CXX"; do
  command -v "$compiler" >/dev/null 2>&1 || { echo "missing compiler: $compiler" >&2; exit 2; }
done

rm -rf "$OUT"
mkdir -p "$OUT/gcc" "$OUT/llvm" "$OUT/reports"
{
  echo "source_commit=$(git -C "$ROOT_DIR" rev-parse HEAD)"
  echo "source_branch=$(git -C "$ROOT_DIR" rev-parse --abbrev-ref HEAD)"
  echo "date_utc=$(date -u +%Y-%m-%dT%H:%M:%SZ)"
  echo "gcc=$($GCC_CXX --version | head -1)"
  echo "gcc_flags=${GCC_FLAGS[*]:-}"
  echo "llvm=$($LLVM_CXX --version | head -1)"
} > "$OUT/build-info.txt"

echo "[windows-abi] GCC MinGW-w64 compile/link"
"$GCC_CXX" "${COMMON[@]}" "${GCC_FLAGS[@]}" "${SOURCES[@]}" -o "$OUT/gcc/abi.exe"

echo "[windows-abi] LLVM-MinGW compile/link"
"$LLVM_CXX" "${COMMON[@]}" "${SOURCES[@]}" -o "$OUT/llvm/abi.exe"

echo "[windows-abi] LLVM IR (System V convention and body retention)"
for source in "${SOURCES[@]}"; do
  name=$(basename "$source" .cpp)
  "$LLVM_CXX" "${COMMON[@]}" -S -emit-llvm "$source" -o "$OUT/llvm/$name.ll"
done
grep -hq 'x86_64_sysvcc' "$OUT"/llvm/*.ll
grep -hq '__aps5_body' "$OUT"/llvm/*.ll
grep -hq '%rdi' "$OUT"/llvm/*.ll
grep -hq '%xmm0' "$OUT"/llvm/*.ll
cat "$OUT"/llvm/*.ll > "$OUT/llvm/abi.ll"

echo "[windows-abi] GCC assembly (System V register capture)"
"$GCC_CXX" "${COMMON[@]}" "${GCC_FLAGS[@]}" -S "${SOURCES[0]}" -o "$OUT/gcc/abi.s"
grep -q 'rdi\|rsi\|r8\|r9' "$OUT/gcc/abi.s"
grep -q 'xmm0\|xmm1' "$OUT/gcc/abi.s"

for mode in gcc llvm; do
  exe="$OUT/$mode/abi.exe"
  llvm-readobj --file-headers --coff-imports --unwind "$exe" > "$OUT/reports/$mode.readobj.txt"
  llvm-objdump -p "$exe" > "$OUT/reports/$mode.objdump.txt"
  grep -q 'Format: COFF-x86-64' "$OUT/reports/$mode.readobj.txt"
  grep -q 'DLL Name: KERNEL32.dll' "$OUT/reports/$mode.objdump.txt"
  grep -Eq 'RuntimeFunction|\.pdata' "$OUT/reports/$mode.objdump.txt" "$OUT/reports/$mode.readobj.txt"
done

echo "[windows-abi] no binary was executed"
echo "[windows-abi] evidence: $OUT"

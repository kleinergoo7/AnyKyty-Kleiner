#!/bin/sh
# check-shipped-spirv.sh -- KI-21 regression audit: fail if a shipped binary
# contains SPIRV-Tools (Apache-2.0) code.
#
# Shipped binaries (kyty_gpu, kyty_gpu.prx, libSceAgcDriver.prx) must not
# link SPIRV-Tools; see THIRD_PARTY_NOTICES.md (KI-21) and
# docs/dev/experimental/LICENSING_HARDENING.md. Test/tool builds made with
# -DKYTY_TESTS_IN_PRX=ON *do* link SPIRV-Tools and must never be shipped;
# this script is how that is enforced mechanically.
#
# Usage:
#   scripts/ci/check-shipped-spirv.sh <binary> [<binary> ...]
#   scripts/ci/check-shipped-spirv.sh --link-txt <link.txt> [<binary> ...]
#
#   <binary>     ELF object/executable/shared library to audit
#                (static archives .a are also accepted).
#   --link-txt   also audit a CMake link file (link.txt / build.ninja rule
#                text) for SPIRV-Tools libraries on the link line.
#                May be given repeatedly.
#
# Exit status: 0 = clean, 1 = SPIRV-Tools contamination found, 2 = usage
# error (missing file/tool). Runs anywhere binutils (nm/objdump/strings)
# is available, including the noble chroot; no network needed.
#
# Matching is deliberately narrow to avoid false positives from the
# emulator's own SPIR-V vocabulary (e.g. *_SPV shader blobs, the Spirv
# canonicalizer namespace, or prose strings mentioning SPIRV-Tools):
# SPIRV-Tools C++ namespace (mangled _ZN8spvtools / demangled spvtools::),
# its C API entry points (spvValidator*, spvBinaryParse, ...), its library
# file names, and DT_NEEDED entries naming libSPIRV-Tools.

set -u

# SPIRV-Tools identifiers, ERE. Keep in sync with LICENSING_HARDENING.md.
PATTERN='spvtools|SPIRV-Tools-(opt|static|link|diff|reduce|fuzz)|libSPIRV-Tools|spvBinaryParse|spvBinaryToText|spvValidator[A-Z]|spvOptimizer|spvContext(Create|Destroy)|SpirvTools'

fail=0
checked=0
link_txts=""

usage() {
	echo "usage: $0 [--link-txt <file>] <binary> [<binary> ...]" >&2
	exit 2
}

while [ $# -gt 0 ]; do
	case "$1" in
	--link-txt)
		[ $# -ge 2 ] || usage
		link_txts="$link_txts $2"
		shift 2
		;;
	--help | -h)
		usage
		;;
	-*)
		echo "check-shipped-spirv: unknown option: $1" >&2
		usage
		;;
	*)
		break
		;;
	esac
done

[ $# -ge 1 ] || usage

for tool in nm objdump; do
	command -v "$tool" >/dev/null 2>&1 || {
		echo "check-shipped-spirv: required tool not found on PATH: $tool" >&2
		exit 2
	}
done

audit_file() {
	# $1 = file to audit; returns 0 clean, 1 contaminated.
	file=$1
	[ -f "$file" ] || {
		echo "check-shipped-spirv: no such file: $file" >&2
		return 2
	}

	hits=$(mktemp) || return 2

	# 1. Symbol tables, defined and undefined: nm covers both for ELF
	#    objects/executables/shared libraries and for .a archives;
	#    -D additionally covers the dynamic symbol table of stripped
	#    binaries; -C demangles so spvtools:: is visible in text form.
	{ nm "$file" 2>/dev/null; nm -D "$file" 2>/dev/null; nm -C "$file" 2>/dev/null; } \
		| grep -E "$PATTERN" >>"$hits" 2>/dev/null || true

	# 2. Dynamic dependencies: a shared libSPIRV-Tools* in DT_NEEDED.
	objdump -p "$file" 2>/dev/null | grep -E "NEEDED.*$PATTERN" >>"$hits" || true

	# 3. Stripped-binary fallback: library/object file names embedded in
	#    the binary (assertion paths etc.). Plain prose mentions of
	#    "SPIRV-Tools" in log strings intentionally do NOT match; only
	#    the narrow PATTERN above is searched.
	if command -v strings >/dev/null 2>&1; then
		strings "$file" 2>/dev/null | grep -E "$PATTERN" >>"$hits" || true
	fi

	if [ -s "$hits" ]; then
		echo "FAIL: SPIRV-Tools (Apache-2.0) contamination in $file:"
		sort -u "$hits" | head -20 | sed 's/^/  /'
		rm -f "$hits"
		return 1
	fi
	rm -f "$hits"
	return 0
}

for binary in "$@"; do
	checked=$((checked + 1))
	audit_file "$binary"
	rc=$?
	if [ "$rc" -eq 2 ]; then
		exit 2
	elif [ "$rc" -ne 0 ]; then
		fail=1
	fi
done

for link_txt in $link_txts; do
	[ -f "$link_txt" ] || {
		echo "check-shipped-spirv: no such file: $link_txt" >&2
		exit 2
	}
	if grep -E "$PATTERN" "$link_txt" >/dev/null 2>&1; then
		echo "FAIL: SPIRV-Tools on link line in $link_txt:"
		grep -E "$PATTERN" "$link_txt" | head -5 | sed 's/^/  /'
		fail=1
	fi
done

if [ "$fail" -ne 0 ]; then
	echo "check-shipped-spirv: KI-21 VIOLATION -- SPIRV-Tools must not be linked into shipped binaries (see docs/dev/experimental/LICENSING_HARDENING.md)" >&2
	exit 1
fi

echo "PASS: no SPIRV-Tools symbols/libraries in $checked audited file(s)"
exit 0

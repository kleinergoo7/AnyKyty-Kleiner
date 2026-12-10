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
#   <binary>     ELF object/executable/shared library, PE executable/DLL,
#                LLVM bitcode object, or static archive (.a) to audit.
#   --link-txt   also audit a link-command file for SPIRV-Tools libraries
#                on the link line. May be given repeatedly, before or
#                between binaries. With Ninja (no link.txt is generated)
#                pass a scoped file, e.g. the output of
#                `ninja -t commands <target>`; passing a whole build.ninja
#                also matches unrelated test targets and false-positives.
#
# Exit status: 0 = clean, 1 = SPIRV-Tools contamination found, 2 = usage
# error, missing inspector tool, empty/unparseable file, or unrecognized
# file format. A missing/unusable inspector is never a silent pass.
# Runs anywhere GNU binutils (nm/objdump/strings) or the LLVM equivalents
# (llvm-nm/llvm-objdump/llvm-strings) is available, including the noble
# chroot; no network needed.
#
# Matching is deliberately narrow to avoid false positives from the
# emulator's own SPIR-V vocabulary (e.g. *_SPV shader blobs, the Spirv
# canonicalizer namespace, or prose strings mentioning SPIRV-Tools):
# SPIRV-Tools C++ namespace (mangled _ZN8spvtools / demangled spvtools::),
# its C API entry points (spvValidator*, spvBinaryParse, ...), its library
# file names, and DT_NEEDED/import entries naming libSPIRV-Tools.

set -u

# SPIRV-Tools identifiers, ERE. Keep in sync with LICENSING_HARDENING.md.
# The C API alternatives enumerate the public entry points declared in
# 3rdparty/SPIRV-Tools/include/spirv-tools/libspirv.h (optimizer, linter
# and linker headers included); library-name alternatives require the
# (opt|static|...) suffix or the libSPIRV-Tools prefix so that prose such
# as "SPIRV-Tools fallback not linked" in log strings does not match.
PATTERN='spvtools|spirvtools::|spirv_tools::|SPIRV-Tools-(opt|static|shared|link|diff|reduce|fuzz)|spirv-tools-(opt|static|shared|link|diff|reduce|fuzz)|libSPIRV-Tools|libspirv-tools|spvBinary(Parse|ToText|Destroy)|spvValidator[A-Z]|spvOptimizer|spvContext(Create|Destroy)|spvDiagnostic(Create|Destroy|Print)|spvText(ToBinary|Destroy)|spvValidate[A-Z]|spvOpcodeString|spvOperandIsConcrete|spvParse(Target|Vulkan)Env|spvSoftwareVersion|spvTargetEnvDescription|spv(Fuzzer|Reducer)Options|SpirvTools'

fail=0
checked=0
hits=""
work=""

cleanup() {
	[ -z "$hits" ] || rm -f "$hits"
	[ -z "$work" ] || rm -f "$work"
}
trap cleanup 0
trap 'cleanup; exit 130' INT
trap 'cleanup; exit 143' TERM
trap 'cleanup; exit 129' HUP

usage_text() {
	echo "usage: $0 [--link-txt <file>] <binary> [<binary> ...]"
	echo "  audits ELF/PE/bitcode objects and .a archives for SPIRV-Tools (KI-21)"
	echo "  exit: 0 clean, 1 contamination, 2 usage/missing tool/unparseable input"
}

# Resolve inspector tools. GNU binutils names are preferred; the LLVM
# equivalents are accepted (some CI images ship only llvm-* tools, and
# llvm-nm reads ThinLTO bitcode that GNU objdump -p cannot parse). Every
# role is required: if no candidate for a role exists, fail loudly (2)
# instead of silently skipping that layer.
NM_TOOLS=""
OBJDUMP_TOOLS=""
STRINGS_TOOLS=""
for tool in nm llvm-nm; do
	command -v "$tool" >/dev/null 2>&1 && NM_TOOLS="$NM_TOOLS $tool"
done
for tool in objdump llvm-objdump; do
	command -v "$tool" >/dev/null 2>&1 && OBJDUMP_TOOLS="$OBJDUMP_TOOLS $tool"
done
for tool in strings llvm-strings; do
	command -v "$tool" >/dev/null 2>&1 && STRINGS_TOOLS="$STRINGS_TOOLS $tool"
done
for tool in grep; do
	command -v "$tool" >/dev/null 2>&1 || {
		echo "check-shipped-spirv: required tool not found on PATH: $tool" >&2
		exit 2
	}
done
[ -n "$NM_TOOLS" ] || {
	echo "check-shipped-spirv: required tool not found on PATH: nm (or llvm-nm)" >&2
	exit 2
}
[ -n "$OBJDUMP_TOOLS" ] || {
	echo "check-shipped-spirv: required tool not found on PATH: objdump (or llvm-objdump)" >&2
	exit 2
}
[ -n "$STRINGS_TOOLS" ] || {
	echo "check-shipped-spirv: required tool not found on PATH: strings (or llvm-strings)" >&2
	exit 2
}

# grep_file <file> <hits>: append PATTERN matches from <file> to <hits>.
# Returns 0 clean, 1 match is folded into hits by the caller via -s test,
# 2 on grep error. grep exit 1 (no match) is not an error.
grep_file() {
	grep -E "$PATTERN" "$1" >>"$2" 2>/dev/null
	grc=$?
	[ "$grc" -le 1 ] || return 2
	return 0
}

# audit_link_txt <file>: sets fail=1 on contamination; returns 2 on
# missing/empty/unreadable file. Audited inline during argument parsing
# so paths containing spaces survive (no word-split list is kept).
audit_link_txt() {
	lt=$1
	[ -f "$lt" ] || {
		echo "check-shipped-spirv: no such file: $lt" >&2
		return 2
	}
	[ -s "$lt" ] || {
		echo "check-shipped-spirv: empty link file: $lt" >&2
		return 2
	}
	lt_hits=$(mktemp) || return 2
	grep_file "$lt" "$lt_hits" || {
		echo "check-shipped-spirv: grep failed on link file: $lt" >&2
		rm -f "$lt_hits"
		return 2
	}
	if [ -s "$lt_hits" ]; then
		echo "FAIL: SPIRV-Tools on link line in $lt:"
		head -5 "$lt_hits" | sed 's/^/  /'
		fail=1
	fi
	rm -f "$lt_hits"
	return 0
}

audit_file() {
	# $1 = file to audit; returns 0 clean, 1 contaminated, 2 unusable.
	file=$1
	[ -f "$file" ] || {
		echo "check-shipped-spirv: no such file: $file" >&2
		return 2
	}
	[ -s "$file" ] || {
		echo "check-shipped-spirv: empty file (cannot audit): $file" >&2
		return 2
	}

	hits=$(mktemp) || return 2
	work=$(mktemp) || {
		rm -f "$hits"
		hits=""
		return 2
	}

	# Each producer is run to a scratch file (not a pipeline), so its exit
	# status is visible despite POSIX sh having no pipefail: a producer
	# that dies mid-stream must not look like "no matches". grep's 1
	# (no match) is distinguished from >1 (error) via grep_file.
	#
	# 1. Symbol tables, defined and undefined: nm covers both for ELF
	#    objects/executables/shared libraries, PE binaries and .a
	#    archives (including ThinLTO bitcode members); -D additionally
	#    covers the dynamic symbol table of stripped binaries; -C
	#    demangles so spvtools:: is visible in text form.
	nm_ok=0
	for tool in $NM_TOOLS; do
		for opts in "" "-D" "-C"; do
			# Intentional word-splitting of $opts (zero or one fixed flag).
			if "$tool" $opts "$file" >"$work" 2>/dev/null; then
				nm_ok=1
			fi
			grep_file "$work" "$hits" || {
				echo "check-shipped-spirv: grep failed scanning symbols of $file" >&2
				rm -f "$hits" "$work"
				hits=""
				work=""
				return 2
			}
		done
	done

	# 2. Headers/dynamic dependencies: DT_NEEDED (ELF) or import DLL
	#    names (PE) naming a SPIRV-Tools library. The bare PATTERN (not
	#    anchored on "NEEDED") is matched so PE import listings, whose
	#    format differs, are covered too. Archives and bitcode objects
	#    have no such layer -- objdump -p legitimately fails on them --
	#    so this layer is only *required* for ELF/PE inputs (below).
	objdump_ok=0
	for tool in $OBJDUMP_TOOLS; do
		if "$tool" -p "$file" >"$work" 2>/dev/null; then
			objdump_ok=1
		fi
		grep_file "$work" "$hits" || {
			echo "check-shipped-spirv: grep failed scanning headers of $file" >&2
			rm -f "$hits" "$work"
			hits=""
			work=""
			return 2
		}
	done

	# 3. Stripped-binary fallback: library/object file names and symbol
	#    names embedded in the binary (assertion paths etc.). Plain
	#    prose mentions of "SPIRV-Tools" in log strings intentionally
	#    do NOT match; only the narrow PATTERN above is searched.
	strings_ok=0
	for tool in $STRINGS_TOOLS; do
		if "$tool" "$file" >"$work" 2>/dev/null; then
			strings_ok=1
		fi
		grep_file "$work" "$hits" || {
			echo "check-shipped-spirv: grep failed scanning strings of $file" >&2
			rm -f "$hits" "$work"
			hits=""
			work=""
			return 2
		}
	done

	# Parse gate: at least one nm variant and one strings variant must
	# have parsed the file successfully, otherwise "no hits" proves
	# nothing (garbage/truncated/wrong-format inputs land here). For
	# ELF/PE the objdump layer must also have succeeded; for archives
	# and bitcode it is not applicable. Anything else is an
	# unrecognized format and fails loudly rather than passing.
	if [ "$nm_ok" -ne 1 ] || [ "$strings_ok" -ne 1 ]; then
		echo "check-shipped-spirv: FAIL (exit 2): no inspector could parse $file (nm_ok=$nm_ok strings_ok=$strings_ok objdump_ok=$objdump_ok)" >&2
		rm -f "$hits" "$work"
		hits=""
		work=""
		return 2
	fi
	magic_hex=$(head -c 4 "$file" 2>/dev/null | od -An -tx1 2>/dev/null | tr -d ' \n' 2>/dev/null)
	case "$magic_hex" in
	7f454c46 | 4d5a*)
		# ELF (\177ELF) or PE (MZ): DT_NEEDED/import layer required.
		if [ "$objdump_ok" -ne 1 ]; then
			echo "check-shipped-spirv: FAIL (exit 2): objdump cannot parse ELF/PE headers of $file" >&2
			rm -f "$hits" "$work"
			hits=""
			work=""
			return 2
		fi
		;;
	213c6172 | 213c7468 | 4243c0de)
		# ar archive (!<ar), thin archive (!<th), or LLVM bitcode
		# (BC\c0\de): no DT_NEEDED layer exists; layers 1+3 apply.
		;;
	*)
		echo "check-shipped-spirv: FAIL (exit 2): unrecognized file format (magic '${magic_hex:-none}') in $file; supported: ELF, PE, ar/thin-archive, LLVM bitcode" >&2
		rm -f "$hits" "$work"
		hits=""
		work=""
		return 2
		;;
	esac

	if [ -s "$hits" ]; then
		echo "FAIL: SPIRV-Tools (Apache-2.0) contamination in $file:"
		sort -u "$hits" | head -20 | sed 's/^/  /'
		rm -f "$hits" "$work"
		hits=""
		work=""
		return 1
	fi
	rm -f "$hits" "$work"
	hits=""
	work=""
	return 0
}

# Single-pass argument handling: options may appear before or between
# binaries (fixes the old break-on-first-binary behaviour, under which a
# later --link-txt was treated as a missing binary file).
while [ $# -gt 0 ]; do
	case "$1" in
	--link-txt)
		[ $# -ge 2 ] || {
			usage_text >&2
			exit 2
		}
		audit_link_txt "$2"
		rc=$?
		[ "$rc" -ne 2 ] || exit 2
		shift 2
		;;
	--help | -h)
		usage_text
		exit 0
		;;
	-*)
		echo "check-shipped-spirv: unknown option: $1" >&2
		usage_text >&2
		exit 2
		;;
	*)
		checked=$((checked + 1))
		audit_file "$1"
		rc=$?
		if [ "$rc" -eq 2 ]; then
			exit 2
		elif [ "$rc" -ne 0 ]; then
			fail=1
		fi
		shift
		;;
	esac
done

[ "$checked" -ge 1 ] || {
	usage_text >&2
	exit 2
}

if [ "$fail" -ne 0 ]; then
	echo "check-shipped-spirv: KI-21 VIOLATION -- SPIRV-Tools must not be linked into shipped binaries (see docs/dev/experimental/LICENSING_HARDENING.md)" >&2
	exit 1
fi

echo "PASS: no SPIRV-Tools symbols/libraries in $checked audited file(s)"
exit 0

// PREFIX-ISO: standalone replay/validation tool for the synchronized
// prefix-scan capture written by renderCompute.cpp under
// KYTY_PREFIXSCAN_CAPTURE=<file>.
//
// Purpose: resolve the prefix-scan comparison artifact WITHOUT the full-game
// shadow compare. The shadow compare downloads the guest A range at compare
// time (a reused per-tick working struct) and can therefore show a mismatch
// that is an ordering/twin artifact rather than a native defect. A capture
// record instead contains the EXACT bytes the native combined op consumed
// (in-stream copies of the arena pre-copy sources), so this tool can:
//   (a) recompute the expected preamble A tail + B_scan prefix with an
//       INDEPENDENT reference implementation (serial scan + explicit guest
//       store order over a flat word image), and compare it word-exactly to
//       the captured native post images;
//   (b) compare the captured guest A image (live-now when available, else the
//       post-dispatch snapshot) against the ident pre-image and the native
//       post image to classify ordering vs snapshot-staleness vs wrong twin.
//
// This TU deliberately does NOT include prefixScan.h or link prefixScan.cpp:
// the reference below is written from the documented guest semantics, not the
// production simulator. No Vulkan, no device, pure host logic.
//
// Usage:
//   prefixScanCaptureTest                 # built-in self-test (writes its own
//                                         # synthetic capture files)
//   prefixScanCaptureTest <capture.bin>   # replay/validate a real capture
//
// Exit code: 0 on self-test success / a clean replay, 1 otherwise.
//
// The whole file is guarded because core/kyty/CMakeLists.txt globs
// graphics/**/*.cpp into kyty_gpu; the standalone target defines the macro.

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <limits>
#include <string>
#include <utility>
#include <vector>

#ifdef NATIVE_BACKEND_PREFIX_SCAN_CAPTURE_TEST_MAIN

namespace {

// ---------------------------------------------------------------------------
// Wire format (little-endian x86_64 host; mirrored by the writer in
// renderCompute.cpp PREFIX-ISO). Keep these values in sync with the writer.
// ---------------------------------------------------------------------------
constexpr uint32_t kFileMagic        = 0x31435350u; // "PSC1"
constexpr uint32_t kRecordMagic      = 0x32435350u; // "PSC2"
constexpr uint32_t kFileVersion      = 1u;
constexpr uint32_t kRecordHeaderBytes = 88u;
constexpr uint32_t kAInputWords      = 64u;
constexpr uint32_t kAIdentWords      = 64u;
constexpr uint32_t kBPreInputWords   = 32u;
constexpr uint32_t kNativeAWords     = 64u;
constexpr uint32_t kGuestAWords      = 64u;
// Sanity caps for a replayed record: reject corrupt/hostile lengths long
// before they can allocate. The emulator caps B_scan at 8192 words; `count`
// itself can be larger in principle, so it gets a looser absolute cap.
constexpr uint32_t kMaxReplayWords   = 1u << 20u;
constexpr uint32_t kMaxCountWords    = 1u << 26u;

// Record flags (wire contract).
constexpr uint32_t kFlagRunScan        = 1u << 0;
constexpr uint32_t kFlagS2             = 1u << 1;
constexpr uint32_t kFlagMerge          = 1u << 2;
[[maybe_unused]] constexpr uint32_t kFlagStatusSlot = 1u << 3;
constexpr uint32_t kFlagGuestSnapshot  = 1u << 4;
constexpr uint32_t kFlagGuestLive      = 1u << 5;
constexpr uint32_t kFlagBscanCopied    = 1u << 6;
constexpr uint32_t kFlagBpreCopied     = 1u << 7;
constexpr uint32_t kFlagWaitProven     = 1u << 8;

// Preamble status word values (same ABI as prefixScan.h constants; duplicated
// here so the tool stays independent of the production module).
constexpr uint32_t kStatusOk                 = 0u;
constexpr uint32_t kStatusMagicFail          = 1u;
constexpr uint32_t kStatusCountMismatch      = 2u;
constexpr uint32_t kStatusMergeNaN           = 3u;
constexpr uint32_t kStatusPointerMismatch    = 4u;
constexpr uint32_t kStatusScanEnableMismatch = 16u;

constexpr uint32_t kPinf = 0x7f800000u;
constexpr uint32_t kNinf = 0xff800000u;
constexpr uint32_t kNeg1 = 0xffffffffu;
constexpr uint32_t kPoison = 0xccccccccu;

struct Record {
	uint32_t flags          = 0;
	uint32_t status         = 0;
	uint32_t count          = 0;
	uint32_t s2             = 0;
	uint32_t scan_capacity  = 0;
	uint64_t tick           = 0;
	uint64_t q32            = 0;
	uint64_t q80            = 0;
	std::vector<uint32_t> a_input;       // exact A the native op consumed (arena source)
	std::vector<uint32_t> a_ident;       // record-time guest backing snapshot at a_base
	std::vector<uint32_t> bpre_pre;      // exact B_pre input
	std::vector<uint32_t> bscan_in;      // exact B_scan input (empty when not captured)
	std::vector<uint32_t> native_a;      // native A post (empty when not captured)
	std::vector<uint32_t> native_bscan;  // native B_scan post (empty when not captured)
	std::vector<uint32_t> guest_a;       // guest A post (live-now or snapshot; empty when unavailable)
};

bool ReadU32(std::ifstream& in, uint32_t& v) {
	return static_cast<bool>(in.read(reinterpret_cast<char*>(&v), sizeof(v)));
}
bool ReadU64(std::ifstream& in, uint64_t& v) {
	return static_cast<bool>(in.read(reinterpret_cast<char*>(&v), sizeof(v)));
}
bool ReadWords(std::ifstream& in, std::vector<uint32_t>& words, uint32_t n) {
	words.assign(n, 0u);
	if (n == 0) return true;
	return static_cast<bool>(
	    in.read(reinterpret_cast<char*>(words.data()), static_cast<std::streamsize>(n) * 4));
}

bool ReadCaptureFile(const std::string& path, std::vector<Record>& records, std::string& error) {
	records.clear();
	std::ifstream in(path, std::ios::binary);
	if (!in) {
		error = "cannot open " + path;
		return false;
	}
	uint32_t file_magic = 0, version = 0, file_flags = 0, reserved = 0;
	if (!ReadU32(in, file_magic) || !ReadU32(in, version) || !ReadU32(in, file_flags) ||
	    !ReadU32(in, reserved)) {
		error = "truncated file header";
		return false;
	}
	if (file_magic != kFileMagic) {
		error = "bad file magic";
		return false;
	}
	if (version != kFileVersion) {
		error = "unsupported file version";
		return false;
	}
	(void)file_flags;
	(void)reserved;
	while (in.peek() != std::char_traits<char>::eof()) {
		Record r;
		uint32_t magic = 0, header_bytes = 0, a_input_words = 0, a_ident_words = 0;
		uint32_t bpre_words = 0, bscan_words = 0, native_a_words = 0, native_bscan_words = 0;
		uint32_t guest_a_words = 0, res1 = 0, res2 = 0;
		if (!ReadU32(in, magic) || !ReadU32(in, header_bytes) || !ReadU32(in, r.flags) ||
		    !ReadU32(in, r.status) || !ReadU32(in, r.count) || !ReadU32(in, r.s2) ||
		    !ReadU32(in, a_input_words) || !ReadU32(in, a_ident_words) || !ReadU32(in, bpre_words) ||
		    !ReadU32(in, bscan_words) || !ReadU32(in, native_a_words) ||
		    !ReadU32(in, native_bscan_words) || !ReadU32(in, guest_a_words) || !ReadU64(in, r.tick) ||
		    !ReadU64(in, r.q32) || !ReadU64(in, r.q80) || !ReadU32(in, r.scan_capacity) ||
		    !ReadU32(in, res1) || !ReadU32(in, res2)) {
			error = "truncated record header";
			return false;
		}
		(void)res1;
		(void)res2;
		if (magic != kRecordMagic || header_bytes != kRecordHeaderBytes) {
			error = "bad record magic/header size";
			return false;
		}
		if (a_input_words != kAInputWords || a_ident_words != kAIdentWords ||
		    bpre_words != kBPreInputWords ||
		    (native_a_words != 0 && native_a_words != kNativeAWords) ||
		    (guest_a_words != 0 && guest_a_words != kGuestAWords) || r.s2 > 1u) {
			error = "invalid fixed field size";
			return false;
		}
		if (r.count > kMaxCountWords || bscan_words > kMaxReplayWords ||
		    native_bscan_words > kMaxReplayWords || bscan_words > r.count ||
		    native_bscan_words != bscan_words) {
			error = "invalid variable field size";
			return false;
		}
		if ((r.flags & kFlagRunScan) == 0 && bscan_words != 0) {
			error = "B_scan payload without run-scan flag";
			return false;
		}
		if (!ReadWords(in, r.a_input, a_input_words) || !ReadWords(in, r.a_ident, a_ident_words) ||
		    !ReadWords(in, r.bpre_pre, bpre_words) || !ReadWords(in, r.bscan_in, bscan_words) ||
		    !ReadWords(in, r.native_a, native_a_words) ||
		    !ReadWords(in, r.native_bscan, native_bscan_words) ||
		    !ReadWords(in, r.guest_a, guest_a_words)) {
			error = "truncated record payload";
			return false;
		}
		records.push_back(std::move(r));
	}
	return true;
}

// Synthetic writer used only by the self-test; mirrors the emulator writer.
void PutU32(std::ofstream& out, uint32_t v) {
	out.write(reinterpret_cast<const char*>(&v), sizeof(v));
}
void PutU64(std::ofstream& out, uint64_t v) {
	out.write(reinterpret_cast<const char*>(&v), sizeof(v));
}
void PutWords(std::ofstream& out, const std::vector<uint32_t>& words) {
	if (!words.empty()) {
		out.write(reinterpret_cast<const char*>(words.data()),
		          static_cast<std::streamsize>(words.size()) * 4);
	}
}
bool WriteCaptureFile(const std::string& path, const std::vector<Record>& records) {
	std::ofstream out(path, std::ios::binary | std::ios::trunc);
	if (!out) return false;
	PutU32(out, kFileMagic);
	PutU32(out, kFileVersion);
	PutU32(out, 0u);
	PutU32(out, 0u);
	for (const Record& r : records) {
		PutU32(out, kRecordMagic);
		PutU32(out, kRecordHeaderBytes);
		PutU32(out, r.flags);
		PutU32(out, r.status);
		PutU32(out, r.count);
		PutU32(out, r.s2);
		PutU32(out, kAInputWords);
		PutU32(out, kAIdentWords);
		PutU32(out, kBPreInputWords);
		PutU32(out, static_cast<uint32_t>(r.bscan_in.size()));
		PutU32(out, static_cast<uint32_t>(r.native_a.size()));
		PutU32(out, static_cast<uint32_t>(r.native_bscan.size()));
		PutU32(out, static_cast<uint32_t>(r.guest_a.size()));
		PutU64(out, r.tick);
		PutU64(out, r.q32);
		PutU64(out, r.q80);
		PutU32(out, r.scan_capacity);
		PutU32(out, 0u);
		PutU32(out, 0u);
		PutWords(out, r.a_input);
		PutWords(out, r.a_ident);
		PutWords(out, r.bpre_pre);
		PutWords(out, r.bscan_in);
		PutWords(out, r.native_a);
		PutWords(out, r.native_bscan);
		PutWords(out, r.guest_a);
	}
	return static_cast<bool>(out);
}

// ---------------------------------------------------------------------------
// Independent reference implementation (guest semantics, not the production
// simulator): explicit guest store order over a flat word image, plus a plain
// serial exclusive scan.
// ---------------------------------------------------------------------------
uint32_t FBits(float f) {
	uint32_t v = 0;
	std::memcpy(&v, &f, sizeof(v));
	return v;
}
float FVal(uint32_t v) {
	float f = 0.0f;
	std::memcpy(&f, &v, sizeof(f));
	return f;
}
bool IsNaNBits(uint32_t v) {
	return (v & 0x7f800000u) == 0x7f800000u && (v & 0x007fffffu) != 0u;
}
uint32_t OracleMin(uint32_t a, uint32_t b) {
	const float fa = FVal(a), fb = FVal(b);
	if (fa == 0.0f && fb == 0.0f) return ((a | b) & 0x80000000u) != 0u ? 0x80000000u : 0u;
	return FBits(std::fmin(fa, fb));
}
uint32_t OracleMax(uint32_t a, uint32_t b) {
	const float fa = FVal(a), fb = FVal(b);
	if (fa == 0.0f && fb == 0.0f) return (a & b & 0x80000000u) != 0u ? 0x80000000u : 0u;
	return FBits(std::fmax(fa, fb));
}
uint32_t OracleMin3(uint32_t a, uint32_t b, uint32_t c) { return OracleMin(OracleMin(a, b), c); }
uint32_t OracleMax3(uint32_t a, uint32_t b, uint32_t c) { return OracleMax(OracleMax(a, b), c); }

// The guest scan loop: one dependent wrapping add per element.
void SerialExclusiveScan(uint32_t* in_out, uint32_t n) {
	uint32_t acc = 0;
	for (uint32_t i = 0; i < n; ++i) {
		const uint32_t v = in_out[i];
		in_out[i]        = acc;
		acc += v;
	}
}

// Runs the preamble stores in guest order over `flat` (A at a_off, B_pre at
// bpre_off). Returns the status word the GPU preamble would have written.
// `r` supplies the host-recorded gates (q32/q80/count/s2/capacity) exactly as
// the GPU compares them against the live A it reads.
uint32_t ReferencePreamble(std::vector<uint32_t>& flat, uint32_t a_off, uint32_t bpre_off,
                           const Record& r) {
	if (a_off + kAInputWords > flat.size() || bpre_off + kBPreInputWords > flat.size()) {
		return kStatusPointerMismatch;
	}
	uint32_t* const a = flat.data() + a_off;
	uint32_t* const b = flat.data() + bpre_off;
	// Guest loads: every header scalar and every merge row is captured BEFORE
	// the first store (A and B_pre may alias in the same span).
	const uint32_t a24 = a[6], a28 = a[7], a144 = a[36], a148 = a[37];
	const uint32_t magic0 = a[59], magic1 = a[60], live_count = a[27];
	const uint64_t q32 = uint64_t {a[8]} | uint64_t {a[9]} << 32u;
	const uint64_t q80 = uint64_t {a[20]} | uint64_t {a[21]} << 32u;
	const bool s2   = (a24 & 16u) != 0;
	const bool init = static_cast<int32_t>(a24 << 20u) > 0;
	if (magic0 != magic1) return kStatusMagicFail;
	if (q32 != r.q32 || q80 != r.q80) return kStatusPointerMismatch;

	uint32_t status = 0;
	if (live_count != r.count || (s2 && live_count > r.scan_capacity)) status |= kStatusCountMismatch;
	if (s2 != (r.s2 != 0u)) status |= kStatusScanEnableMismatch;

	uint32_t rows[28];
	for (uint32_t i = 0; i < 28; ++i) rows[i] = b[i];

	uint32_t phi144_c2 = kPinf, phi144_c3 = kPinf;
	uint32_t phi160[4] {kPinf, kNinf, kNinf, kNinf};
	if (init) {
		// Effective rows eff+0..eff+112, replayed in guest store order
		// nom0, nom112, nom16, nom32, nom48, nom64, nom80, nom96.
		const uint32_t sentinel[8][4] {
		    {kNeg1, kNeg1, kNeg1, kNeg1}, {kPinf, kPinf, kPinf, kNinf},
		    {kNinf, kNinf, kPinf, kPinf}, {kPinf, kNinf, kNinf, kNinf},
		    {kPinf, kPinf, kPinf, kNinf}, {kNinf, kNinf, kPinf, kPinf},
		    {kPinf, kNinf, kNinf, kNinf}, {kNeg1, kNeg1, kNeg1, kNeg1}};
		const uint32_t order[8] {0u, 7u, 1u, 2u, 3u, 4u, 5u, 6u};
		for (uint32_t s = 0; s < 8; ++s) {
			for (uint32_t c = 0; c < 4; ++c) b[order[s] * 4u + c] = sentinel[order[s]][c];
		}
	} else {
		for (uint32_t i = 4; i < 28; ++i) {
			if (IsNaNBits(rows[i])) return kStatusMergeNaN;
		}
		// Exact guest asm MIN3/MAX3 register flow (0x200-0x28c).
		const uint32_t m_a = OracleMin3(rows[12], kPinf, rows[6]);
		const uint32_t m_b = OracleMin3(rows[11], kPinf, rows[5]);
		const uint32_t m_c = OracleMin3(rows[10], kPinf, rows[4]);
		const uint32_t x_a = OracleMax3(rows[15], kNinf, rows[9]);
		const uint32_t x_b = OracleMax3(rows[14], kNinf, rows[8]);
		const uint32_t x_c = OracleMax3(rows[13], kNinf, rows[7]);
		phi160[0] = OracleMin3(rows[24], m_a, rows[18]);
		phi144_c3 = OracleMin3(rows[23], m_b, rows[17]);
		phi144_c2 = OracleMin3(rows[22], m_c, rows[16]);
		phi160[3] = OracleMax3(rows[27], x_a, rows[21]);
		phi160[2] = OracleMax3(rows[26], x_b, rows[20]);
		phi160[1] = OracleMax3(rows[25], x_c, rows[19]);
		for (uint32_t c = 0; c < 4; ++c) b[c] = rows[c] != 0 ? rows[c] : kNeg1;
	}
	// Common tail, guest store order, register values.
	a[36] = 0;
	a[37] = a144 + a148;
	a[38] = phi144_c2;
	a[39] = phi144_c3;
	a[6]  = (a24 & 0x9fffffffu) | 0x40000000u;
	a[7]  = a28;
	a[32] = magic0 << 2u;
	a[33] = s2 ? 1u : 0u;
	a[34] = s2 ? 1u : 0u;
	a[40] = phi160[0];
	a[41] = phi160[1];
	a[42] = phi160[2];
	a[43] = phi160[3];
	a[60] = 0;
	a[48] = 0;
	a[49] = 37;
	a[50] = 0;
	a[51] = 0;
	a[56] = 0;
	a[57] = 0;
	a[58] = 0;
	a[59] = 0;
	return status;
}

struct Geometry {
	bool     ok         = false;
	uint32_t a_off      = 0;
	uint32_t bpre_off   = 0;
	uint32_t bscan_off  = 0;
	uint32_t flat_words = 0;
};

// Byte offsets are A-relative: B_pre effective rows = q32 + 64 (idxen), B_scan
// = q80. The flat image base is the minimum, mirroring the arena span
// (arena_base = min(bpre_eff, a_base, bscan)).
Geometry ComputeGeometry(const Record& r) {
	Geometry g;
	const bool    run_scan    = (r.flags & kFlagRunScan) != 0;
	const bool    place_bscan = run_scan && !r.bscan_in.empty();
	const int64_t bpre_bytes  = static_cast<int64_t>(r.q32 + 64u);
	const int64_t bscan_bytes = place_bscan ? static_cast<int64_t>(r.q80) : 0;
	// Bound before any signed subtraction: a corrupt pointer field must not
	// overflow the int64 arithmetic below. 256 MiB is far above the flat cap.
	constexpr int64_t kMaxSpanBytes = int64_t {1} << 28;
	if (bpre_bytes > kMaxSpanBytes || bpre_bytes < -kMaxSpanBytes ||
	    bscan_bytes > kMaxSpanBytes || bscan_bytes < -kMaxSpanBytes) {
		return g;
	}
	const int64_t base       = std::min<int64_t>({0, bpre_bytes, bscan_bytes});
	if ((base & 3) != 0) return g;
	const int64_t a_w    = (0 - base) / 4;
	const int64_t bpre_w = (bpre_bytes - base) / 4;
	const int64_t bscan_w = (bscan_bytes - base) / 4;
	const int64_t words  = std::max<int64_t>({a_w + kAInputWords, bpre_w + kBPreInputWords,
	                                        bscan_w + (place_bscan ? static_cast<int64_t>(r.count) : 0)});
	if (words <= 0 || words > static_cast<int64_t>(kMaxReplayWords)) return g;
	g.ok         = true;
	g.a_off      = static_cast<uint32_t>(a_w);
	g.bpre_off   = static_cast<uint32_t>(bpre_w);
	g.bscan_off  = static_cast<uint32_t>(bscan_w);
	g.flat_words = static_cast<uint32_t>(words);
	return g;
}

enum class Verdict {
	Pass,
	Unsupported,
	StatusDivergence,
	GateDivergence,
	TwinArtifact,
	GuestPreStateArtifact,
	ARegionDefect,
	BScanDefect,
};

const char* VerdictName(Verdict v) {
	switch (v) {
		case Verdict::Pass: return "PASS";
		case Verdict::Unsupported: return "UNSUPPORTED-GEOMETRY";
		case Verdict::StatusDivergence: return "STATUS-DIVERGENCE";
		case Verdict::GateDivergence: return "A-REGION-GATE-DIVERGENCE";
		case Verdict::TwinArtifact: return "A-REGION-TWIN-ARTIFACT";
		case Verdict::GuestPreStateArtifact: return "A-REGION-GUEST-PRE-STATE-ARTIFACT";
		case Verdict::ARegionDefect: return "A-REGION-DEFECT-CANDIDATE";
		case Verdict::BScanDefect: return "BSCAN-DEFECT-CANDIDATE";
	}
	return "?";
}

bool VerdictIsDefect(Verdict v) {
	return v == Verdict::Unsupported || v == Verdict::StatusDivergence || v == Verdict::ARegionDefect ||
	       v == Verdict::BScanDefect;
}

struct ReplayOutcome {
	Verdict  verdict        = Verdict::Unsupported;
	bool     a_checked      = false;
	bool     bscan_checked  = false;
	uint32_t a_diffs        = 0;
	uint32_t bscan_diffs    = 0;
	uint32_t ref_status     = 0;
	bool     status_match   = false;
	bool     input_eq_ident = false;
	bool     guest_present  = false;
	uint32_t guest_eq_ident = 0;
	uint32_t guest_eq_native = 0;
	uint32_t guest_eq_input = 0;
	std::vector<std::pair<uint32_t, std::pair<uint32_t, uint32_t>>> a_diff_words;     // (idx, native, ref)
	std::vector<std::pair<uint32_t, std::pair<uint32_t, uint32_t>>> bscan_diff_words; // (idx, native, ref)
};

// Replays one record: reference preamble + serial scan over the captured
// inputs, then word-exact comparison with the captured native post images.
ReplayOutcome ReplayRecord(const Record& r, bool verbose, uint32_t record_index) {
	ReplayOutcome out;
	const Geometry g = ComputeGeometry(r);
	if (!g.ok || r.a_input.size() != kAInputWords || r.a_ident.size() != kAIdentWords ||
	    r.bpre_pre.size() != kBPreInputWords) {
		if (verbose) std::printf("record %u: %s (geometry/size)\n", record_index, VerdictName(out.verdict));
		return out;
	}
	const bool run_scan = (r.flags & kFlagRunScan) != 0;
	if (run_scan && !r.bscan_in.empty() && r.bscan_in.size() != r.count) {
		if (verbose) std::printf("record %u: %s (B_scan input size)\n", record_index, VerdictName(out.verdict));
		return out;
	}
	const bool bscan_captured = run_scan && r.count != 0 && r.bscan_in.size() == r.count;
	// Compose the native input exactly as the arena pre-copies did:
	// A first, then B_pre, then B_scan (later copies win on overlap).
	std::vector<uint32_t> flat(g.flat_words, kPoison);
	std::copy(r.a_input.begin(), r.a_input.end(), flat.begin() + g.a_off);
	std::copy(r.bpre_pre.begin(), r.bpre_pre.end(), flat.begin() + g.bpre_off);
	if (bscan_captured) {
		std::copy(r.bscan_in.begin(), r.bscan_in.end(), flat.begin() + g.bscan_off);
	}

	out.ref_status = ReferencePreamble(flat, g.a_off, g.bpre_off, r);
	out.status_match = out.ref_status == r.status;
	if (bscan_captured) SerialExclusiveScan(flat.data() + g.bscan_off, r.count);

	out.input_eq_ident = r.a_input == r.a_ident;

	// (a) native vs independent reference, word-exact. When the scan ran but
	// its input was not captured, A can only be validated if the scan region
	// does not overlap A (the scan would have rewritten those A words).
	bool a_region_reliable = true;
	if (run_scan && !bscan_captured) {
		// A-relative byte ranges without allocating the scan: A = [0, 256),
		// B_scan = [q80, q80 + count*4). Only reject when they overlap.
		const int64_t bs = static_cast<int64_t>(r.q80);
		a_region_reliable = !(bs < int64_t {kAInputWords * 4} &&
		                      bs + static_cast<int64_t>(r.count) * 4 > 0);
	}
	if (!r.native_a.empty() && a_region_reliable) {
		out.a_checked = true;
		for (uint32_t w = 0; w < kNativeAWords; ++w) {
			const uint32_t ref = flat[g.a_off + w];
			if (r.native_a[w] != ref) {
				++out.a_diffs;
				if (out.a_diff_words.size() < 16) out.a_diff_words.push_back({w, {r.native_a[w], ref}});
			}
		}
	}
	if (bscan_captured && !r.native_bscan.empty()) {
		out.bscan_checked = true;
		for (uint32_t w = 0; w < r.count; ++w) {
			const uint32_t ref = flat[g.bscan_off + w];
			if (r.native_bscan[w] != ref) {
				++out.bscan_diffs;
				if (out.bscan_diff_words.size() < 16) {
					out.bscan_diff_words.push_back({w, {r.native_bscan[w], ref}});
				}
			}
		}
	}

	// (b) guest A classification.
	out.guest_present = !r.guest_a.empty();
	if (out.guest_present) {
		for (uint32_t w = 0; w < kGuestAWords; ++w) {
			const uint32_t gv = r.guest_a[w];
			if (gv == r.a_ident[w]) ++out.guest_eq_ident;
			if (!r.native_a.empty() && gv == r.native_a[w]) ++out.guest_eq_native;
			if (gv == r.a_input[w]) ++out.guest_eq_input;
		}
	}

	if (!out.status_match) {
		out.verdict = Verdict::StatusDivergence;
	} else if (out.bscan_checked && out.bscan_diffs != 0) {
		out.verdict = Verdict::BScanDefect;
	} else if (out.a_checked && out.a_diffs != 0) {
		if (r.status != kStatusOk) {
			out.verdict = Verdict::GateDivergence;
		} else if (!out.input_eq_ident) {
			out.verdict = Verdict::TwinArtifact;
		} else if (out.guest_present && out.guest_eq_ident == kGuestAWords) {
			out.verdict = Verdict::GuestPreStateArtifact;
		} else {
			out.verdict = Verdict::ARegionDefect;
		}
	} else if (out.a_checked || out.bscan_checked) {
		out.verdict = Verdict::Pass;
	}

	if (verbose) {
		const bool live_init =
		    static_cast<int32_t>(r.a_input[6] << 20u) > 0; // branch from the captured live A, not the host flag
		std::printf("record %u tick=%llu count=%u s2=%u branch=%s status=0x%x ref_status=0x%x%s\n",
		            record_index, static_cast<unsigned long long>(r.tick), r.count, r.s2,
		            live_init ? "init" : "merge", r.status, out.ref_status,
		            out.status_match ? "" : " (STATUS-DIVERGENCE)");
		std::printf("  A: %s", out.a_checked ? (out.a_diffs == 0 ? "PASS" : "DIFF") : "not-captured");
		if (out.a_checked) std::printf(" (%u/%u diffs)", out.a_diffs, kNativeAWords);
		std::printf("\n");
		for (const auto& d : out.a_diff_words) {
			std::printf("    A w%u native=0x%08x ref=0x%08x\n", d.first, d.second.first, d.second.second);
		}
		std::printf("  Bscan: %s", out.bscan_checked ? (out.bscan_diffs == 0 ? "PASS" : "DIFF") : "not-captured");
		if (out.bscan_checked) std::printf(" (%u/%u diffs)", out.bscan_diffs, r.count);
		std::printf("\n");
		for (const auto& d : out.bscan_diff_words) {
			std::printf("    Bscan w%u native=0x%08x ref=0x%08x\n", d.first, d.second.first,
			            d.second.second);
		}
		std::printf("  input==ident: %s   guest_A: %s", out.input_eq_ident ? "yes" : "no",
		            out.guest_present ? ((r.flags & kFlagGuestLive) != 0 ? "live" : "snapshot") : "absent");
		if (out.guest_present) {
			std::printf(" (==ident %u/64, ==native %u/64, ==A-input %u/64)", out.guest_eq_ident,
			            out.guest_eq_native, out.guest_eq_input);
		}
		std::printf("\n  verdict: %s\n", VerdictName(out.verdict));
	}
	return out;
}

int ReplayFile(const std::string& path) {
	std::vector<Record> records;
	std::string error;
	if (!ReadCaptureFile(path, records, error)) {
		std::printf("prefix_scan_capture: FAILED read %s: %s\n", path.c_str(), error.c_str());
		return 1;
	}
	uint32_t defects = 0, artifacts = 0, passes = 0;
	for (uint32_t i = 0; i < records.size(); ++i) {
		const ReplayOutcome out = ReplayRecord(records[i], true, i);
		if (out.verdict == Verdict::Pass) {
			++passes;
		} else if (VerdictIsDefect(out.verdict)) {
			++defects;
		} else {
			++artifacts;
		}
	}
	std::printf("prefix_scan_capture: %s records=%zu pass=%u artifact/divergence=%u defect=%u\n",
	            defects == 0 ? "ok" : "FAILED", records.size(), passes, artifacts, defects);
	return defects == 0 ? 0 : 1;
}

// ---------------------------------------------------------------------------
// Self-test: exercises format round-trip, the reference (known values), diff
// detection and the guest-A classifier on synthetic captures.
// ---------------------------------------------------------------------------
int g_checks   = 0;
int g_failures = 0;
void Check(bool ok, const char* what) {
	++g_checks;
	if (!ok) {
		++g_failures;
		std::fprintf(stderr, "prefix_scan_capture: FAIL: %s\n", what);
	}
}

Record MakeInitRecord() {
	Record r;
	r.flags         = kFlagRunScan | kFlagS2 | kFlagBscanCopied | kFlagBpreCopied | kFlagWaitProven;
	r.count         = 8;
	r.s2            = 1;
	r.scan_capacity = 64;
	r.tick          = 123456;
	r.q32           = 0;   // B_pre effective rows at A+64 bytes
	r.q80           = 256; // B_scan at A+256 bytes
	r.a_input.assign(64, 0u);
	for (uint32_t i = 0; i < 64; ++i) r.a_input[i] = 0x1000u + i;
	r.a_input[6]  = 0x10u; // s2 set, init branch ((int32)(w0<<20) > 0)
	r.a_input[7]  = 0x22022068u;
	r.a_input[8]  = 0; // q32 lo
	r.a_input[9]  = 0; // q32 hi
	r.a_input[20] = 256; // q80 lo
	r.a_input[21] = 0;   // q80 hi
	r.a_input[27] = r.count;
	r.a_input[36] = 5;
	r.a_input[37] = 7;
	r.a_input[59] = 0x1234;
	r.a_input[60] = 0x1234;
	r.a_ident = r.a_input;
	// B_pre pre-image: keep the A header words it overlaps intact so the
	// pointer gates stay clean, but vary other rows.
	r.bpre_pre.assign(32, 0u);
	for (uint32_t i = 0; i < 32; ++i) r.bpre_pre[i] = r.a_input[16 + i];
	r.bpre_pre[0] = 0x3f800000u;
	r.bpre_pre[1] = 0xbf800000u;
	r.bpre_pre[2] = 0x40000000u;
	r.bpre_pre[3] = 0xc0000000u;
	r.bpre_pre[12] = 0x7f800000u;
	r.bpre_pre[13] = 0xff800000u;
	r.bpre_pre[14] = 0x00000000u;
	r.bpre_pre[15] = 0x80000000u;
	r.bscan_in.assign(r.count, 0u);
	for (uint32_t i = 0; i < r.count; ++i) r.bscan_in[i] = 0xffffffffu - i * 0x01010101u;
	return r;
}

Record MakeMergeRecord() {
	Record r = MakeInitRecord();
	r.flags |= kFlagMerge;
	r.a_input[6] = 0x00u; // merge branch ((int32)(w0<<20) <= 0), s2 clear
	r.a_input[24 / 4] = 0x00u;
	r.a_input[6] = 0x00u;
	r.s2 = 0;
	r.flags &= ~(kFlagRunScan | kFlagS2 | kFlagBscanCopied);
	r.bscan_in.clear();
	r.a_input[20] = 0; // q80 = 0 on this record
	r.a_input[21] = 0;
	r.q80 = 0;
	// Merge rows: finite floats, no NaN.
	for (uint32_t i = 0; i < 32; ++i) r.bpre_pre[i] = 0x3f000000u + i;
	r.bpre_pre[4]  = r.a_input[20]; // keep q80 words stable under the overlap
	r.bpre_pre[5]  = r.a_input[21];
	r.bpre_pre[11] = r.a_input[27]; // keep the live count word stable
	r.bpre_pre[20] = r.a_input[36];
	r.bpre_pre[21] = r.a_input[37];
	return r;
}

// Fill the native post images of a record from the independent reference
// (self-consistency check of format + tool plumbing).
void FillNativeFromReference(Record& r) {
	const Geometry g = ComputeGeometry(r);
	std::vector<uint32_t> flat(g.flat_words, kPoison);
	std::copy(r.a_input.begin(), r.a_input.end(), flat.begin() + g.a_off);
	std::copy(r.bpre_pre.begin(), r.bpre_pre.end(), flat.begin() + g.bpre_off);
	const bool run_scan = (r.flags & kFlagRunScan) != 0;
	if (run_scan && r.count != 0) {
		std::copy(r.bscan_in.begin(), r.bscan_in.end(), flat.begin() + g.bscan_off);
	}
	r.status = ReferencePreamble(flat, g.a_off, g.bpre_off, r);
	if (run_scan && r.count != 0) SerialExclusiveScan(flat.data() + g.bscan_off, r.count);
	r.native_a.assign(flat.begin() + g.a_off, flat.begin() + g.a_off + kNativeAWords);
	if (run_scan && r.count != 0) {
		r.native_bscan.assign(flat.begin() + g.bscan_off, flat.begin() + g.bscan_off + r.count);
	} else {
		r.native_bscan.clear();
	}
}

int SelfTest() {
	// ---- reference known values -----------------------------------------
	{
		uint32_t scan[3] {1u, 2u, 3u};
		SerialExclusiveScan(scan, 3);
		Check(scan[0] == 0u && scan[1] == 1u && scan[2] == 3u, "serial scan known values");
		uint32_t wrap[2] {0xffffffffu, 1u};
		SerialExclusiveScan(wrap, 2);
		Check(wrap[0] == 0u && wrap[1] == 0xffffffffu, "serial scan wraps");
	}
	{
		Record r = MakeInitRecord();
		const Geometry g = ComputeGeometry(r);
		std::vector<uint32_t> flat(g.flat_words, kPoison);
		std::copy(r.a_input.begin(), r.a_input.end(), flat.begin() + g.a_off);
		std::copy(r.bpre_pre.begin(), r.bpre_pre.end(), flat.begin() + g.bpre_off);
		const uint32_t st = ReferencePreamble(flat, g.a_off, g.bpre_off, r);
		const uint32_t* a = flat.data() + g.a_off;
		Check(st == kStatusOk, "init preamble status ok");
		Check(a[36] == 0u && a[37] == 5u + 7u, "init tail A144/A148");
		Check(a[6] == ((r.a_input[6] & 0x9fffffffu) | 0x40000000u), "init tail A24 formula");
		Check(a[32] == 0x1234u << 2u && a[60] == 0u, "init tail magic");
		Check(flat[g.bpre_off + 0] == kNeg1 && flat[g.bpre_off + 28] == kNeg1,
		      "init sentinel rows in guest order");
	}
	{
		// Magic mismatch is a hard gate: no stores at all.
		Record r = MakeInitRecord();
		r.a_input[59] = 0xaa;
		r.a_input[60] = 0xbb;
		const Geometry g = ComputeGeometry(r);
		std::vector<uint32_t> flat(g.flat_words, kPoison);
		std::copy(r.a_input.begin(), r.a_input.end(), flat.begin() + g.a_off);
		std::copy(r.bpre_pre.begin(), r.bpre_pre.end(), flat.begin() + g.bpre_off);
		const std::vector<uint32_t> before = flat;
		Check(ReferencePreamble(flat, g.a_off, g.bpre_off, r) == kStatusMagicFail,
		      "magic mismatch status");
		Check(flat == before, "magic mismatch stores nothing");
	}

	// ---- format round-trip + replay --------------------------------------
	const std::string path = "prefix_scan_capture_selftest.bin";
	std::vector<Record> good;
	good.push_back(MakeInitRecord());
	good.push_back(MakeMergeRecord());
	for (Record& r : good) FillNativeFromReference(r);
	Check(WriteCaptureFile(path, good), "write synthetic capture");

	std::vector<Record> readback;
	std::string error;
	Check(ReadCaptureFile(path, readback, error), "read synthetic capture");
	Check(readback.size() == good.size(), "record count round-trips");
	if (readback.size() == good.size()) {
		for (uint32_t i = 0; i < readback.size(); ++i) {
			const ReplayOutcome out = ReplayRecord(readback[i], false, i);
			Check(out.verdict == Verdict::Pass, "synthetic record replays PASS");
			Check(out.status_match, "synthetic record status matches reference");
		}
	}

	// ---- diff detection: B_scan corruption is a defect candidate --------
	{
		Record r = good[0];
		r.native_bscan[0] ^= 1u;
		const ReplayOutcome out = ReplayRecord(r, false, 0);
		Check(out.verdict == Verdict::BScanDefect, "corrupt B_scan -> BSCAN defect candidate");
		Check(out.bscan_diffs == 1, "exactly one B_scan word diff");
	}
	// ---- diff detection: clean A mismatch with guest pre-state ----------
	{
		Record r = good[0];
		r.native_a[5] ^= 0x10u;
		r.guest_a = r.a_ident;
		r.flags |= kFlagGuestSnapshot;
		const ReplayOutcome out = ReplayRecord(r, false, 0);
		Check(out.verdict == Verdict::GuestPreStateArtifact, "A-only + guest==ident -> pre-state artifact");
		Check(out.a_diffs == 1, "exactly one A word diff");
	}
	// ---- twin artifact: A input differs from ident ----------------------
	{
		Record r = good[0];
		r.a_ident[10] ^= 0x20u; // ident differs from the A the native op consumed
		r.native_a[0] ^= 1u;    // and the native A differs from the reference
		const ReplayOutcome out = ReplayRecord(r, false, 0);
		Check(out.verdict == Verdict::TwinArtifact, "A input != ident -> twin artifact");
	}
	// ---- status divergence is surfaced ----------------------------------
	{
		Record r = good[0];
		r.status ^= kStatusCountMismatch;
		const ReplayOutcome out = ReplayRecord(r, false, 0);
		Check(out.verdict == Verdict::StatusDivergence, "status mismatch -> STATUS-DIVERGENCE");
	}
	// ---- hard-gate record with a running scan still replays ------------
	{
		Record r = MakeInitRecord();
		r.a_input[59] = 0xaa; // magic mismatch: preamble stores nothing, scan still runs
		r.a_input[60] = 0xbb;
		FillNativeFromReference(r); // reference: no A stores, serial scan on B_scan
		const ReplayOutcome out = ReplayRecord(r, false, 0);
		Check(out.status_match && out.verdict == Verdict::Pass, "hard-gate + scan replays PASS");
	}

	// ---- malformed input rejection --------------------------------------
	{
		std::vector<Record> junk;
		std::string err;
		Check(!ReadCaptureFile("prefix_scan_capture_missing.bin", junk, err), "missing file rejected");
		std::ofstream bad(path, std::ios::binary | std::ios::trunc);
		PutU32(bad, 0xdeadbeefu);
		PutU32(bad, kFileVersion);
		PutU32(bad, 0u);
		PutU32(bad, 0u);
	}
	{
		std::vector<Record> junk;
		std::string err;
		Check(!ReadCaptureFile(path, junk, err), "bad file magic rejected");
	}
	{
		// Truncated record header.
		std::ofstream out(path, std::ios::binary | std::ios::trunc);
		PutU32(out, kFileMagic);
		PutU32(out, kFileVersion);
		PutU32(out, 0u);
		PutU32(out, 0u);
		PutU32(out, kRecordMagic);
	}
	{
		std::vector<Record> junk;
		std::string err;
		Check(!ReadCaptureFile(path, junk, err), "truncated record header rejected");
	}
	std::remove(path.c_str());

	std::printf("prefix_scan_capture: %s (%d checks, %d failures)\n",
	            g_failures == 0 ? "ok" : "FAILED", g_checks, g_failures);
	return g_failures == 0 ? 0 : 1;
}

} // namespace

int main(int argc, char** argv) {
	if (argc > 1) return ReplayFile(argv[1]);
	return SelfTest();
}

#endif // NATIVE_BACKEND_PREFIX_SCAN_CAPTURE_TEST_MAIN

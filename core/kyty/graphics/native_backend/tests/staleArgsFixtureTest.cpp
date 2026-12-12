// ACCEL-FIXTURE-STALE: host-only regression fixture for the blocked class
// "indirect dispatch executes on stale args" (audit section 5.3: runaway
// indirect/indirect-threads dispatches released while their args/SRT data
// had no execution-proven writer for the generation they consume).
//
// No game, no GPU, no Vulkan: a pure host model of the producer/consumer
// contract behind the FB3C freshness gates (P1-P11) in renderCompute.cpp.
//
// Contract modelled here (deliberately stricter/cleaner than tick windows):
//   * every consumed range carries (required_generation, current_generation,
//     completed_generation, completed_tick);
//   * a dispatch may release only when, for EVERY required range,
//     completed_generation == required_generation == current_generation
//     and the producer of that generation completed (not skipped);
//   * tick recency/age alone neither releases nor vetoes: a recent stamp
//     from an incomplete/skipped producer still blocks, and an old but
//     generation-correct completion still releases;
//   * cpu-written args are excluded from the requirement only for the
//     args range itself (FB3C-P11); bound SRT/read ranges stay required;
//   * the cpu_args no-evidence pass (P11-REVIEW) fires only when the
//     snapshot is literally the single args range (total == 1); a
//     write-only/DMA range in the snapshot makes required==0 mean
//     "unattributable", not "nothing to prove" -- fail closed.
//
// The fixture demonstrates the contract twice: a naive timestamp-only
// checker (max stamp over the snapshot within a window -- the pre-P9
// shape) is shown to give the WRONG verdict on the discriminating cases,
// while the generation+completion checker matches the expected verdict
// on every case. All vectors are synthetic; no captured/game bytes.
//
// The whole file is guarded by NATIVE_BACKEND_STALE_ARGS_FIXTURE_TEST_MAIN
// because core/kyty/CMakeLists.txt globs graphics/**/*.cpp into kyty_gpu:
// without the guard this TU would put a second main() into the library.
// The standalone tests/CMakeLists.txt defines the macro for this target,
// mirroring prefixScanTest.cpp.

#ifdef NATIVE_BACKEND_STALE_ARGS_FIXTURE_TEST_MAIN

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <vector>

namespace {

int g_checks   = 0;
int g_failures = 0;

void Check(bool ok, const char* what) {
	++g_checks;
	if (!ok) {
		++g_failures;
		std::fprintf(stderr, "native_backend_stale_args_fixture: FAIL: %s\n", what);
	}
}

// One consumed range in a consumer snapshot. Generations are synthetic
// 1-based counters (0 = generation never submitted).
struct RangeInfo {
	const char* name                = "?"; // synthetic label only
	uint64_t    addr                = 0;   // synthetic range id/address
	uint64_t    size                = 0;
	uint64_t    required_generation = 0; // generation the captured descriptor needs
	uint64_t    current_generation  = 0; // latest generation the producer intends
	uint64_t    completed_generation = 0; // latest generation with proven completion
	uint64_t    completed_tick      = 0; // tick of that completion (0 = none proven)
	uint64_t    last_stamp_tick     = 0; // latest submit/upload/cpu stamp, proven or not
	bool        producer_skipped    = false; // producer for required_generation was skipped
	bool        cpu_written         = false;
	bool        is_args             = false;
	bool        excluded            = false; // write-only / DMA / extended: in snapshot, not required
};

struct Snapshot {
	std::vector<RangeInfo> ranges;
	bool                   cpu_args = false;
	uint64_t               now_tick = 0;
	uint64_t               window_ticks = 0; // naive checker only; correct checker ignores age
};

enum class Verdict {
	Release,                    // all required ranges proven for the required generation
	ReleaseCpuArgsNoEvidence,   // P11-REVIEW total==1 edge: only the cpu-written args range exists
	BlockSkippedProducer,       // producer of the required generation was skipped
	BlockIncomplete,            // no proven completion at all for a required range
	BlockStaleGeneration,       // completed/current generation != required generation
	BlockMissingRequirement,    // required set empty but snapshot is not the total==1 cpu-args edge
	BlockTimestampOnly,         // naive checker only
};

const char* VerdictName(Verdict v) {
	switch (v) {
		case Verdict::Release: return "release";
		case Verdict::ReleaseCpuArgsNoEvidence: return "release-cpu-args-no-evidence";
		case Verdict::BlockSkippedProducer: return "block-skipped-producer";
		case Verdict::BlockIncomplete: return "block-incomplete";
		case Verdict::BlockStaleGeneration: return "block-stale-generation";
		case Verdict::BlockMissingRequirement: return "block-missing-requirement";
		case Verdict::BlockTimestampOnly: return "block-timestamp";
	}
	return "?";
}

bool IsRelease(Verdict v) {
	return v == Verdict::Release || v == Verdict::ReleaseCpuArgsNoEvidence;
}

// Correct checker: generation + completion, all required ranges, age-blind.
Verdict CorrectChecker(const Snapshot& snap) {
	std::vector<const RangeInfo*> required;
	for (const RangeInfo& range : snap.ranges) {
		if (range.excluded) continue; // write-only/DMA/extended: counted in total, never required
		if (snap.cpu_args && range.is_args) continue; // P11: only the args range itself is excluded
		required.push_back(&range);
	}
	if (required.empty()) {
		// P11-REVIEW: required==0 passes only for the literally-single
		// cpu-written args range. Any other snapshot range (write-only,
		// DMA, extended) can be read through BDA, so absence of an
		// attributable required range is a block, never a silent release.
		if (snap.cpu_args && snap.ranges.size() == 1 && snap.ranges.front().is_args &&
		    snap.ranges.front().cpu_written) {
			return Verdict::ReleaseCpuArgsNoEvidence;
		}
		return Verdict::BlockMissingRequirement;
	}
	for (const RangeInfo* range : required) {
		if (range->producer_skipped) return Verdict::BlockSkippedProducer;
		if (range->completed_tick == 0) return Verdict::BlockIncomplete; // recent stamps do not count
		if (range->completed_generation != range->required_generation)
			return Verdict::BlockStaleGeneration; // older leftover, or producer ran past the capture
		if (range->current_generation != range->required_generation)
			return Verdict::BlockStaleGeneration; // generation advanced after descriptor capture
		// Age of completed_tick is deliberately NOT consulted: an old,
		// generation-correct completion is still the data the consumer
		// captured, and a fresh tick proves nothing about generation.
	}
	return Verdict::Release;
}

// Naive checker: timestamp-only breadth (pre-P9/P10 shape). Releases iff
// the newest stamp anywhere in the snapshot is within the window,
// regardless of generation, completion, skipped producers, range class,
// or which ranges are actually required.
Verdict NaiveTimestampChecker(const Snapshot& snap) {
	uint64_t newest = 0;
	for (const RangeInfo& range : snap.ranges) newest = std::max(newest, range.last_stamp_tick);
	if (newest != 0 && newest <= snap.now_tick && snap.now_tick - newest <= snap.window_ticks)
		return Verdict::Release;
	return Verdict::BlockTimestampOnly;
}

// ---- synthetic range builders ------------------------------------------

RangeInfo MakeArgs(uint64_t required, uint64_t current, uint64_t completed, uint64_t completed_tick,
                   uint64_t stamp) {
	RangeInfo r;
	r.name = "args"; r.addr = 0x1000; r.size = 16;
	r.required_generation = required; r.current_generation = current;
	r.completed_generation = completed; r.completed_tick = completed_tick;
	r.last_stamp_tick = stamp; r.is_args = true;
	return r;
}

RangeInfo MakeSrt(uint64_t required, uint64_t current, uint64_t completed, uint64_t completed_tick,
                  uint64_t stamp) {
	RangeInfo r;
	r.name = "srt"; r.addr = 0x2000; r.size = 256;
	r.required_generation = required; r.current_generation = current;
	r.completed_generation = completed; r.completed_tick = completed_tick;
	r.last_stamp_tick = stamp;
	return r;
}

RangeInfo MakeCpuArgs(uint64_t stamp) {
	RangeInfo r = MakeArgs(1, 1, 0, 0, stamp); // CPU-written: no GPU completion exists, by design
	r.cpu_written = true;
	return r;
}

RangeInfo MakeWriteOnly(uint64_t stamp, uint64_t completed_tick) {
	RangeInfo r;
	r.name = "write-only"; r.addr = 0x3000; r.size = 64;
	r.required_generation = 3; r.current_generation = 3; r.completed_generation = 3;
	r.completed_tick = completed_tick; r.last_stamp_tick = stamp; r.excluded = true;
	return r;
}

Snapshot Snap(std::vector<RangeInfo> ranges, bool cpu_args = false) {
	Snapshot s;
	s.ranges = ranges; s.cpu_args = cpu_args;
	s.now_tick = 100000; s.window_ticks = 4096;
	return s;
}

struct Case {
	const char* id;
	const char* shape;
	Snapshot    snap;
	Verdict     expected;       // correct-checker verdict
	bool        naive_differs;  // true: naive checker must give the opposite release/block answer
};

} // namespace

int main() {
	constexpr uint64_t kNow    = 100000;
	constexpr uint64_t kRecent = 99900; // inside the naive window
	constexpr uint64_t kAncient = 1000; // far outside the naive window

	std::vector<Case> cases;

	// Happy path: both ranges generation-correct and completed recently.
	cases.push_back({"happy-recent-complete", "args+SRT completed at required generation",
	                 Snap({MakeArgs(5, 5, 5, kRecent, kRecent), MakeSrt(5, 5, 5, kRecent, kRecent)}),
	                 Verdict::Release, false});

	// Old-but-complete correct generation must PASS (age is not a veto);
	// the timestamp-only checker false-blocks it.
	cases.push_back({"old-but-complete-correct", "completed at required generation, ancient tick",
	                 Snap({MakeArgs(5, 5, 5, kAncient, kAncient), MakeSrt(5, 5, 5, kAncient, kAncient)}),
	                 Verdict::Release, true});

	// Recent-but-incomplete must be REJECTED: the required generation was
	// submitted (fresh stamp) but only the previous generation completed.
	cases.push_back({"recent-but-incomplete-args", "fresh submit stamp, required gen not completed",
	                 Snap({MakeArgs(6, 6, 5, kRecent, kRecent + 90), MakeSrt(6, 6, 6, kRecent, kRecent)}),
	                 Verdict::BlockStaleGeneration, true});

	// (a) Args written by a skipped producer: the stamp looks fresh, the
	// required generation never executed -> blocked/deferred, never released.
	{
		RangeInfo args = MakeArgs(7, 7, 6, kRecent, kRecent + 80);
		args.producer_skipped = true;
		cases.push_back({"skipped-producer-args", "(a) skipped producer, fresh stamp",
		                 Snap({args, MakeSrt(7, 7, 7, kRecent, kRecent)}),
		                 Verdict::BlockSkippedProducer, true});
	}

	// (b) Producer completed for the args range but not the SRT range:
	// all-range conjunction blocks even though one range is fresh/proven
	// (the max-over-ranges failure shape).
	cases.push_back({"args-complete-srt-incomplete", "(b) args proven, SRT required gen incomplete",
	                 Snap({MakeArgs(6, 6, 6, kRecent, kRecent), MakeSrt(6, 6, 5, kRecent, kRecent + 90)}),
	                 Verdict::BlockStaleGeneration, true});

	// Never-written args: no stamp, no completion anywhere for that range.
	cases.push_back({"never-written-args", "args has no stamp and no completion",
	                 Snap({MakeArgs(1, 1, 0, 0, 0), MakeSrt(1, 1, 1, kRecent, kRecent)}),
	                 Verdict::BlockIncomplete, true});

	// (c) Generation advanced after the consumer captured its descriptor:
	// the producer has already completed the NEXT generation, so the
	// captured generation is stale relative to the completed data.
	cases.push_back({"gen-advanced-after-capture-completed", "(c) captured gen 5, completed gen 6",
	                 Snap({MakeArgs(5, 6, 6, kRecent + 90, kRecent + 90), MakeSrt(5, 5, 5, kRecent, kRecent)}),
	                 Verdict::BlockStaleGeneration, true});

	// (c, pending variant): generation advanced, next generation not yet
	// completed -- captured descriptor no longer names the current data.
	cases.push_back({"gen-advanced-after-capture-pending", "(c) captured gen 5, current gen 6 pending",
	                 Snap({MakeArgs(5, 6, 5, kRecent, kRecent + 95), MakeSrt(5, 5, 5, kRecent, kRecent)}),
	                 Verdict::BlockStaleGeneration, true});

	// P11 shape, released side: cpu-written args excluded for the args
	// range itself, SRT proven at the required generation -> release.
	cases.push_back({"cpu-args-srt-complete", "P11: cpu args excluded, SRT proven",
	                 Snap({MakeCpuArgs(kRecent + 90), MakeSrt(6, 6, 6, kRecent, kRecent)}, true),
	                 Verdict::Release, false});

	// P11 shape, blocked side (run-6820 shape): cpu-written args excluded,
	// but the SRT the shader still reads is incomplete -> blocked. The
	// cpu_args flag must not disarm the whole gate.
	cases.push_back({"cpu-args-srt-incomplete", "P11: cpu args excluded, SRT incomplete",
	                 Snap({MakeCpuArgs(kRecent + 90), MakeSrt(6, 6, 5, kRecent, kRecent + 90)}, true),
	                 Verdict::BlockStaleGeneration, true});

	// P11 shape, skipped-SRT side: cpu args fine, SRT producer skipped.
	{
		RangeInfo srt = MakeSrt(6, 6, 5, kRecent, kRecent + 90);
		srt.producer_skipped = true;
		cases.push_back({"cpu-args-srt-skipped", "P11: cpu args excluded, SRT producer skipped",
		                 Snap({MakeCpuArgs(kRecent + 90), srt}, true),
		                 Verdict::BlockSkippedProducer, true});
	}

	// (d) P11-REVIEW total==1 edge, pass side: snapshot is literally only
	// the cpu-written args range; nothing else exists to prove.
	cases.push_back({"cpu-args-only-total1", "(d) total==1: only the cpu-written args range",
	                 Snap({MakeCpuArgs(kRecent + 90)}, true),
	                 Verdict::ReleaseCpuArgsNoEvidence, false});

	// (d) P11-REVIEW total==1 edge, blocked side: a write-only range is
	// also in the snapshot (total==2, required==0). required==0 here is
	// NOT "args-only" -- the extra range may be read via BDA -- so the
	// no-evidence pass must not fire and the consumer blocks.
	cases.push_back({"cpu-args-writeonly-total2", "(d) total==2: write-only range present, required==0",
	                 Snap({MakeCpuArgs(kRecent + 90), MakeWriteOnly(kRecent + 90, kRecent + 90)}, true),
	                 Verdict::BlockMissingRequirement, true});

	// No cpu_args and no required ranges at all (only an excluded range):
	// unattributable evidence must fail closed, never silently release.
	cases.push_back({"only-excluded-range", "no required ranges, snapshot has only write-only",
	                 Snap({MakeWriteOnly(kRecent, kRecent)}),
	                 Verdict::BlockMissingRequirement, true});

	for (const Case& c : cases) {
		const Verdict correct = CorrectChecker(c.snap);
		const Verdict naive   = NaiveTimestampChecker(c.snap);
		std::printf("case %-38s correct=%-28s expected=%-28s naive=%-28s naive_differs=%d\n", c.id,
		            VerdictName(correct), VerdictName(c.expected), VerdictName(naive),
		            IsRelease(naive) != IsRelease(correct) ? 1 : 0);
		Check(correct == c.expected, c.id);
		if (c.naive_differs) {
			Check(IsRelease(naive) != IsRelease(correct), c.id);
		} else {
			Check(IsRelease(naive) == IsRelease(correct), c.id);
		}
	}

	// Recency-irrelevance properties, mutated directly:
	// 1) same generations, tick age ancient -> correct verdict unchanged.
	{
		Snapshot aged = Snap({MakeArgs(5, 5, 5, kRecent, kRecent), MakeSrt(5, 5, 5, kRecent, kRecent)});
		for (RangeInfo& r : aged.ranges) { r.completed_tick = 1; r.last_stamp_tick = 1; }
		Check(CorrectChecker(aged) == Verdict::Release, "property: ancient tick does not veto correct generation");
		Check(!IsRelease(NaiveTimestampChecker(aged)), "property: naive timestamp checker false-blocks ancient tick");
	}
	// 2) same stamps fresh, completion removed -> correct verdict flips to
	//    block regardless of recency.
	{
		Snapshot fresh_incomplete =
		    Snap({MakeArgs(6, 6, 5, kNow, kNow), MakeSrt(6, 6, 6, kNow, kNow)});
		Check(CorrectChecker(fresh_incomplete) == Verdict::BlockStaleGeneration,
		      "property: fresh stamp does not release incomplete generation");
		Check(IsRelease(NaiveTimestampChecker(fresh_incomplete)),
		      "property: naive timestamp checker false-releases fresh incomplete generation");
	}
	// 3) now/window movement alone never changes the correct verdict.
	{
		Snapshot s = cases.front().snap;
		s.now_tick = kNow + 1000000;
		Check(CorrectChecker(s) == Verdict::Release, "property: correct checker ignores now/window entirely");
	}

	std::printf("native_backend_stale_args_fixture: %s (%d checks, %d failures)\n",
	            g_failures == 0 ? "ok" : "FAILED", g_checks, g_failures);
	return g_failures == 0 ? 0 : 1;
}

#endif // NATIVE_BACKEND_STALE_ARGS_FIXTURE_TEST_MAIN

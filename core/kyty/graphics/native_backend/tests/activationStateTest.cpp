// Host-only unit tests for the ACTIVATION activation state machine +
// persistent validation record (graphics/native_backend/activation/).
// GPU-free, renderer-free: pure host logic.
//
// Guarded by NATIVE_BACKEND_ACTIVATION_TEST_MAIN: core/kyty/CMakeLists.txt
// globs graphics/**/*.cpp into kyty_gpu, so without the guard this TU
// would add a main() there. The standalone tests/CMakeLists.txt defines
// the macro for this target.
//
// CMake registration snippet for tests/CMakeLists.txt (NOT applied by
// this workstream -- the integrator adds it when wiring the record):
//
//   add_executable(native_backend_activation_tests
//       activationStateTest.cpp
//       ../activation/ActivationRecord.cpp)
//   target_include_directories(native_backend_activation_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../../..")
//   target_compile_definitions(native_backend_activation_tests PRIVATE NATIVE_BACKEND_ACTIVATION_TEST_MAIN=1)
//   target_compile_features(native_backend_activation_tests PRIVATE cxx_std_20)
//   add_test(NAME native_backend_activation COMMAND native_backend_activation_tests)
//   set_tests_properties(native_backend_activation PROPERTIES
//       PASS_REGULAR_EXPRESSION "native_backend_activation: ok"
//       FAIL_REGULAR_EXPRESSION "FAILED")

#ifdef NATIVE_BACKEND_ACTIVATION_TEST_MAIN

#include "graphics/native_backend/activation/ActivationRecord.hpp"

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

using namespace Libs::Graphics::NativeBackend::Activation;

static int g_pass = 0, g_fail = 0;
#define CHECK(cond, ...)                                                                                                \
	do {                                                                                                                \
		if (cond) {                                                                                                     \
			++g_pass;                                                                                                 \
		} else {                                                                                                      \
			++g_fail;                                                                                                 \
			std::printf("FAIL %s:%d: ", __FILE__, __LINE__);                                                           \
			std::printf(__VA_ARGS__);                                                                                   \
			std::printf("\n");                                                                                        \
		}                                                                                                               \
	} while (0)

static ActivationIdentity MakeIdentity(uint32_t branch) {
	ActivationIdentity id;
	id.executable.masked_hash       = 0x817d9d2f8e73938dull;
	id.executable.masked_size_bytes = 0x00c00000ull;
	id.executable.scheme            = "masked-segments-v1";
	id.implementation.impl_id       = "prefixscan";
	id.implementation.impl_version  = 3;
	id.implementation.impl_digest   = "digest-1";
	id.shape.shader_hash            = 0x817d9d2f8e73938dull;
	id.shape.branch                 = branch;
	uint32_t key                    = 0;
	const bool ok = MakePrestatusShapeKey(branch, 0, 1, 4, &key);
	(void)ok;
	id.shape.shape_key  = key;
	id.shape.shape_detail = branch == 0 ? "branch=init;a=0;bpre=1;bscan=4" : "branch=merge;a=0;bpre=1;bscan=4";
	id.device.vendor_id     = 0x1002;
	id.device.device_id     = 0x67df;
	id.device.device_name   = "Radeon RX 480";
	id.device.driver_string = "RADV 24.1";
	id.device.subgroup_size = 64;
	return id;
}

static ActivationRecord MakeRecord(EvidenceMode mode, uint32_t branch, uint64_t tick) {
	return ActivationRecord(MakeIdentity(branch), mode, ActivationThresholds{}, tick);
}

// Feed `n` own-shape prestatus-ok samples; returns next tick.
static uint64_t FeedPrestatusOk(ActivationRecord& rec, int n, uint64_t tick) {
	const auto& shape = rec.identity().shape;
	for (int i = 0; i < n; ++i) {
		CHECK(rec.RecordPrestatusOk(shape.branch, shape.shape_key, tick), "prestatus-ok sample %d accepted", i);
		++tick;
	}
	return tick;
}

static ActivationRecord MakeValidatedRecord(uint64_t tick0) {
	ActivationRecord rec = MakeRecord(EvidenceMode::Validated, /*branch=*/0, tick0);
	uint64_t         tick = FeedPrestatusOk(rec, 8, tick0 + 10);
	for (int i = 0; i < 8; ++i) {
		CHECK(rec.RecordValidatedOk(tick), "validated sample %d accepted", i);
		++tick;
	}
	CHECK(rec.state() == ActivationState::Validated, "record promoted to Validated, state=%s",
	      ActivationStateName(rec.state()));
	return rec;
}

static bool ReplaceOnce(std::string& text, const std::string& from, const std::string& to) {
	const size_t pos = text.find(from);
	if (pos == std::string::npos) {
		return false;
	}
	text.replace(pos, from.size(), to);
	return true;
}

// ---------------- identity binding ----------------

static void TestIdentityBinding() {
	const ActivationIdentity base = MakeIdentity(0);
	CHECK(base.IsComplete(), "base identity complete");
	CHECK(MakeIdentity(0) == base, "identical identities equal");
	// Masked fingerprint is RA-independent by construction: the record
	// carries no runtime address, so two loads of the same image (any
	// base) produce equal fingerprints and compare as a match...
	{
		ActivationIdentity other_load = base; // same masked hash, "loaded elsewhere"
		CHECK(CompareIdentity(base, other_load) == IdentityMismatch::None,
		      "same masked fingerprint matches regardless of load address");
	}
	// ...while a different masked image never matches.
	{
		ActivationIdentity c = base;
		c.executable.masked_hash ^= 0x1ull;
		CHECK(CompareIdentity(base, c) == IdentityMismatch::Executable, "exec masked_hash mismatch classified");
		c = base;
		c.executable.scheme = "masked-segments-v2";
		CHECK(CompareIdentity(base, c) == IdentityMismatch::Executable, "exec scheme mismatch classified");
		c = base;
		c.executable.masked_size_bytes += 0x1000;
		CHECK(CompareIdentity(base, c) == IdentityMismatch::Executable, "exec size mismatch classified");
		c = base;
		c.executable.masked_hash = 0;
		CHECK(!c.IsComplete(), "zero masked hash is incomplete (bare/empty fingerprint rejected)");
		CHECK(CompareIdentity(base, c) == IdentityMismatch::Incomplete, "incomplete candidate classified incomplete");
	}
	{
		ActivationIdentity c = base;
		c.implementation.impl_version = 4;
		CHECK(CompareIdentity(base, c) == IdentityMismatch::Implementation, "impl version mismatch classified");
		c = base;
		c.implementation.impl_id = "other-module";
		CHECK(CompareIdentity(base, c) == IdentityMismatch::Implementation, "impl id mismatch classified");
		c = base;
		c.implementation.impl_digest = "digest-2";
		CHECK(CompareIdentity(base, c) == IdentityMismatch::Implementation, "impl digest mismatch classified");
		c = base;
		c.implementation.impl_version = 0;
		CHECK(CompareIdentity(base, c) == IdentityMismatch::Incomplete, "impl version 0 incomplete");
	}
	{
		// A2 core: branch is part of the binding. init evidence must
		// never activate merge.
		CHECK(CompareIdentity(base, MakeIdentity(1)) == IdentityMismatch::Branch, "branch mismatch classified");
		ActivationIdentity c = base;
		++c.shape.shape_key;
		CHECK(CompareIdentity(base, c) == IdentityMismatch::Shape, "shape_key mismatch classified");
		c = base;
		c.shape.shape_detail = "branch=init;a=1;bpre=1;bscan=4";
		CHECK(CompareIdentity(base, c) == IdentityMismatch::Shape, "shape_detail mismatch classified");
		c = base;
		c.shape.shader_hash ^= 0x1ull;
		CHECK(CompareIdentity(base, c) == IdentityMismatch::Shape, "shader hash mismatch classified");
	}
	{
		ActivationIdentity c = base;
		c.device.vendor_id = 0x10de;
		CHECK(CompareIdentity(base, c) == IdentityMismatch::Device, "device vendor mismatch classified");
		c = base;
		c.device.device_id = 0x67e0;
		CHECK(CompareIdentity(base, c) == IdentityMismatch::Device, "device id mismatch classified");
		c = base;
		c.device.driver_string = "RADV 25.0";
		CHECK(CompareIdentity(base, c) == IdentityMismatch::Device, "driver string mismatch classified");
		c = base;
		c.device.device_name = "Radeon RX 580";
		CHECK(CompareIdentity(base, c) == IdentityMismatch::Device, "device name mismatch classified");
		c = base;
		c.device.subgroup_size = 32;
		CHECK(CompareIdentity(base, c) == IdentityMismatch::Device, "subgroup mismatch classified");
		c = base;
		c.device.driver_string.clear();
		CHECK(CompareIdentity(base, c) == IdentityMismatch::Incomplete, "empty driver string incomplete");
	}
	// Prestatus shape-key encoding mirrors renderCompute.cpp.
	{
		uint32_t key = 0xdead;
		CHECK(MakePrestatusShapeKey(0, 0, 1, 4, &key) && key == 34, "init shape key = 34, got %u", key);
		CHECK(MakePrestatusShapeKey(1, 0, 1, 4, &key) && key == 74, "merge shape key = 74, got %u", key);
		CHECK(MakePrestatusShapeKey(1, 1, 3, 0, &key) && key == 40 + (0 * 4 + 3) * 2 + 1, "shape key formula");
		CHECK(!MakePrestatusShapeKey(2, 0, 0, 0, &key), "branch tier out of range rejected");
		CHECK(!MakePrestatusShapeKey(0, 2, 0, 0, &key), "a_tier out of range rejected");
		CHECK(!MakePrestatusShapeKey(0, 0, 4, 0, &key), "bpre_tier out of range rejected");
		CHECK(!MakePrestatusShapeKey(0, 0, 0, 5, &key), "bscan_tier out of range rejected");
		CHECK(!MakePrestatusShapeKey(0, 0, 0, 0, nullptr), "null out rejected");
	}
}

// ---------------- state machine ----------------

static void TestStateMachine() {
	// Incomplete identity: samples rejected, stays Unvalidated.
	{
		ActivationRecord rec; // default: incomplete
		CHECK(rec.state() == ActivationState::Unvalidated, "default record Unvalidated");
		CHECK(!rec.RecordValidatedOk(10), "incomplete record rejects validated sample");
		CHECK(rec.state() == ActivationState::Unvalidated && rec.validated() == 0,
		      "incomplete record unchanged after rejected sample");
		CHECK(rec.TryActivate(MakeIdentity(0), 11) == ActivationAttempt::RejectedIncompleteIdentity,
		      "incomplete record cannot activate");
		CHECK(rec.state() == ActivationState::Unvalidated, "still Unvalidated after rejected activation");
	}
	// Accruing -> Validated only at thresholds with 0 mismatches
	// (validated mode; prestatus is the second necessary condition).
	{
		ActivationRecord rec = MakeRecord(EvidenceMode::Validated, 0, 100);
		CHECK(rec.state() == ActivationState::Unvalidated, "fresh record Unvalidated");
		CHECK(rec.RecordValidatedOk(101), "first validated sample accepted");
		CHECK(rec.state() == ActivationState::Accruing, "first sample moves to Accruing");
		for (int i = 0; i < 7; ++i) {
			CHECK(rec.RecordValidatedOk(102 + i), "validated sample %d accepted", i + 2);
		}
		CHECK(rec.validated() == 8, "validated=8 accrued");
		CHECK(rec.state() == ActivationState::Accruing,
		      "validated>=8 but prestatus never sampled (consec_ok=0) stays Accruing");
		CHECK(!rec.EvidenceSufficient(), "evidence insufficient without prestatus");
		CHECK(rec.TryActivate(MakeIdentity(0), 120) == ActivationAttempt::RejectedNotValidated,
		      "Accruing record cannot activate");
		CHECK(rec.state() == ActivationState::Accruing, "rejected activation leaves Accruing unchanged");
		const uint64_t tick = FeedPrestatusOk(rec, 7, 130);
		CHECK(rec.state() == ActivationState::Accruing, "prestatus 7 < K=8 still Accruing");
		CHECK(rec.RecordPrestatusOk(rec.identity().shape.branch, rec.identity().shape.shape_key, tick),
		      "8th prestatus sample accepted");
		CHECK(rec.state() == ActivationState::Validated, "prestatus reaches K -> Validated");
		CHECK(rec.validated_tick() == tick, "validated_tick stamped");
		CHECK(rec.EvidenceSufficient(), "evidence sufficient at Validated");
	}
	// Validated -> Active only for exact identity+shape+device+branch.
	{
		ActivationRecord rec = MakeValidatedRecord(200);
		CHECK(rec.TryActivate(MakeIdentity(1), 300) == ActivationAttempt::RejectedIdentityMismatch,
		      "merge candidate rejected for init record (A2)");
		CHECK(rec.state() == ActivationState::Validated, "branch mismatch leaves state Validated");
		ActivationIdentity dev = MakeIdentity(0);
		dev.device.driver_string = "RADV 99";
		CHECK(rec.TryActivate(dev, 301) == ActivationAttempt::RejectedIdentityMismatch,
		      "device mismatch rejected");
		CHECK(rec.state() == ActivationState::Validated, "device mismatch leaves state Validated");
		ActivationIdentity impl = MakeIdentity(0);
		++impl.implementation.impl_version;
		CHECK(rec.TryActivate(impl, 302) == ActivationAttempt::RejectedIdentityMismatch, "impl mismatch rejected");
		ActivationIdentity exec = MakeIdentity(0);
		exec.executable.masked_hash ^= 0x2ull;
		CHECK(rec.TryActivate(exec, 303) == ActivationAttempt::RejectedIdentityMismatch, "exec mismatch rejected");
		CHECK(rec.state() == ActivationState::Validated, "all mismatches leave state unchanged");
		CHECK(rec.CanActivate(MakeIdentity(0)), "matching candidate CanActivate");
		CHECK(rec.TryActivate(MakeIdentity(0), 310) == ActivationAttempt::Activated, "matching candidate activates");
		CHECK(rec.state() == ActivationState::Active && rec.activated_tick() == 310, "Active with tick stamped");
		CHECK(rec.TryActivate(MakeIdentity(0), 320) == ActivationAttempt::AlreadyActive, "re-activation idempotent");
		CHECK(rec.activated_tick() == 310, "activated_tick preserved on idempotent activation");
	}
	// Mismatch on an Unvalidated record: candidate rejected, stays Unvalidated.
	{
		ActivationRecord rec = MakeRecord(EvidenceMode::Validated, 0, 400);
		CHECK(rec.TryActivate(MakeIdentity(1), 401) == ActivationAttempt::RejectedIdentityMismatch,
		      "unvalidated record: branch mismatch rejected");
		CHECK(rec.state() == ActivationState::Unvalidated, "unvalidated record stays Unvalidated after mismatch");
		CHECK(!rec.RecordValidatedOkFor(MakeIdentity(1), 402), "identity-checked sample with wrong branch rejected");
		CHECK(rec.validated() == 0 && rec.state() == ActivationState::Unvalidated,
		      "rejected identity-checked sample changes nothing");
		CHECK(rec.RecordValidatedOkFor(MakeIdentity(0), 403), "identity-checked sample with matching candidate accepted");
		CHECK(rec.validated() == 1 && rec.state() == ActivationState::Accruing, "accepted sample accrued");
	}
	// validated_mismatch > 0 -> Revoked (sticky), then explicit reset only.
	{
		ActivationThresholds th;
		th.validated_min            = 2;
		th.prestatus_gate_enabled   = false;
		ActivationRecord rec(MakeIdentity(0), EvidenceMode::Validated, th, 500);
		CHECK(rec.RecordValidatedOk(501) && rec.RecordValidatedOk(502), "two validated samples accepted");
		CHECK(rec.state() == ActivationState::Validated, "promoted at validated_min=2 (prestatus gate off)");
		CHECK(rec.TryActivate(MakeIdentity(0), 503) == ActivationAttempt::Activated, "activated before mismatch");
		CHECK(rec.RecordValidatedMismatch(504), "validated mismatch accepted (recorded)");
		CHECK(rec.state() == ActivationState::Revoked, "validated_mismatch -> Revoked");
		CHECK(rec.validated_mismatch() == 1 && rec.revoked_tick() == 504 && rec.activated_tick() == 0,
		      "revocation recorded, activation cleared");
		CHECK(rec.revoke_reason() == "validated-mismatch", "revoke reason recorded");
		CHECK(!rec.RecordValidatedOk(505), "Revoked record rejects further samples (sticky)");
		CHECK(rec.validated() == 2, "rejected sample does not accrue");
		CHECK(rec.TryActivate(MakeIdentity(0), 506) == ActivationAttempt::RejectedRevoked,
		      "Revoked record cannot activate");
		CHECK(rec.ResetForReaccrual(507), "explicit reset allowed from Revoked");
		CHECK(rec.state() == ActivationState::Accruing && rec.validated() == 0 && rec.validated_mismatch() == 0 &&
		          rec.revoked_tick() == 0 && rec.revoke_reason().empty(),
		      "reset zeroes evidence and moves to Accruing");
		CHECK(!rec.ResetForReaccrual(508), "reset refused unless Revoked");
		CHECK(rec.RecordValidatedOk(509) && rec.RecordValidatedOk(510), "re-accrual after reset");
		CHECK(rec.state() == ActivationState::Validated, "re-accrued to Validated after reset");
	}
	// Real shadow mismatch -> Revoked from Active.
	{
		ActivationRecord rec = MakeValidatedRecord(600);
		CHECK(rec.TryActivate(MakeIdentity(0), 650) == ActivationAttempt::Activated, "activated");
		CHECK(rec.RecordShadowRealMismatch(651), "real mismatch recorded");
		CHECK(rec.state() == ActivationState::Revoked && rec.shadow_real_mismatched() == 1 &&
		          rec.revoke_reason() == "shadow-real-mismatch",
		      "real mismatch revokes Active record");
	}
	// Prestatus fail: demotes (not Revoke); other-shape fail does not demote.
	{
		ActivationRecord rec = MakeValidatedRecord(700);
		CHECK(rec.TryActivate(MakeIdentity(0), 750) == ActivationAttempt::Activated, "activated");
		const uint32_t br = rec.identity().shape.branch;
		const uint32_t sk = rec.identity().shape.shape_key;
		CHECK(rec.RecordPrestatusFail(1 - br, sk + 1, 751), "other-shape prestatus fail recorded");
		CHECK(rec.state() == ActivationState::Active, "other-shape prestatus fail does not demote");
		CHECK(rec.RecordPrestatusFail(br, sk, 752), "own-shape prestatus fail recorded");
		CHECK(rec.state() == ActivationState::Accruing, "own-shape prestatus fail demotes Active -> Accruing");
		CHECK(rec.PrestatusConsecOk(br, sk) == 0 && rec.PrestatusFailCount(br, sk) == 1,
		      "own-shape consec reset, fail counted");
		CHECK(rec.RecordPrestatusOk(br, sk, 753), "prestatus re-accrual starts");
		FeedPrestatusOk(rec, 7, 760);
		CHECK(rec.state() == ActivationState::Validated, "prestatus re-accrual re-promotes to Validated");
	}
	// Per-shape prestatus starts at 0 for never-sampled shapes.
	{
		ActivationRecord rec = MakeRecord(EvidenceMode::Validated, 0, 800);
		CHECK(rec.PrestatusConsecOk(0, rec.identity().shape.shape_key) == 0, "own shape starts at consec_ok=0");
		CHECK(rec.PrestatusConsecOk(1, 74) == 0, "never-sampled merge shape consec_ok=0");
		CHECK(rec.PrestatusFailCount(1, 74) == 0, "never-sampled shape fail=0");
	}
	// Strict promotion: 64 clean compares + prestatus K.
	{
		ActivationRecord rec = MakeRecord(EvidenceMode::Strict, 0, 900);
		FeedPrestatusOk(rec, 8, 910);
		for (int i = 0; i < 63; ++i) {
			CHECK(rec.RecordShadowOk(930 + i, false), "strict clean compare %d", i);
		}
		CHECK(rec.state() == ActivationState::Accruing, "strict: 63 compares not enough");
		CHECK(rec.RecordShadowOk(1000, false), "64th clean compare accepted");
		CHECK(rec.state() == ActivationState::Validated, "strict: compared>=64 + prestatus -> Validated");
		// Artifact samples never count as compared_ok (renderCompute parity).
		ActivationRecord art = MakeRecord(EvidenceMode::ArtifactTolerant, 0, 1100);
		for (int i = 0; i < 64; ++i) {
			CHECK(art.RecordShadowOk(1110 + i, true), "artifact sample %d", i);
		}
		CHECK(art.shadow_artifact() == 64 && art.shadow_compared_ok() == 0,
		      "artifact samples counted separately from compared_ok");
		FeedPrestatusOk(art, 8, 1200);
		CHECK(art.state() == ActivationState::Accruing, "artifact-tolerant: artifacts alone insufficient (ok bar stands)");
		for (int i = 0; i < 64; ++i) {
			CHECK(art.RecordShadowOk(1300 + i, false), "artifact-mode clean compare %d", i);
		}
		CHECK(art.state() == ActivationState::Validated, "artifact-tolerant: 64 ok + 64 artifact + prestatus -> Validated");
	}
	// TickSource abstraction.
	{
		ManualTickSource ticks(5000);
		ActivationRecord rec = MakeRecord(EvidenceMode::Validated, 0, ticks.Now());
		CHECK(rec.RecordValidatedOk(ticks), "TickSource overload accepted");
		CHECK(rec.updated_tick() == 5000, "tick stamped from TickSource");
		ticks.Advance(7);
		CHECK(rec.RecordPrestatusOk(rec.identity().shape.branch, rec.identity().shape.shape_key, ticks),
		      "TickSource prestatus overload accepted");
		CHECK(rec.updated_tick() == 5007 && rec.created_tick() == 5000, "ticks track ManualTickSource");
	}
	// Explicit Revoke() + reset round trip on counters.
	{
		ActivationRecord rec = MakeRecord(EvidenceMode::Validated, 0, 2000);
		CHECK(rec.RecordValidatedOk(2001), "sample before explicit revoke");
		rec.Revoke(2002, "operator-revoke");
		CHECK(rec.state() == ActivationState::Revoked && rec.revoke_reason() == "operator-revoke", "explicit revoke");
		CHECK(rec.ResetForReaccrual(2003) && rec.validated() == 0, "reset after explicit revoke");
	}
}

// ---------------- routing truth table (PREFIX-ACT3) ----------------

static RoutingInput BaseRouting() {
	RoutingInput in;
	in.shadow_enabled         = true;
	in.replace_enabled        = true;
	in.evidence_mode          = EvidenceMode::Validated;
	in.sample_stride          = 64;
	in.dispatch_index         = 65; // unsampled at stride 64
	in.validated              = 9;
	in.validated_mismatch     = 0;
	in.shadow_real_mismatched = 0;
	in.prestatus_consec_ok    = 8;
	return in;
}

static const char* RouteName(DispatchRoute r) {
	switch (r) {
		case DispatchRoute::Guest: return "guest";
		case DispatchRoute::Shadow: return "shadow";
		case DispatchRoute::Replace: return "replace";
	}
	return "guest";
}

static void CheckRoute(const char* name, const RoutingInput& in, DispatchRoute want) {
	const RoutingDecision d = DecideDispatchRoute(in);
	std::printf("  route %-52s -> %s (%s)\n", name, RouteName(d.route), d.reason.c_str());
	CHECK(d.route == want, "route case '%s': got %s want %s", name, RouteName(d.route), RouteName(want));
}

static void TestRoutingTruthTable() {
	// Historical stride-1 deadlock (run 6818: validated=9, replaced=0):
	// pre-ACT3 every dispatch was sampled_shadow so none could replace.
	// ACT3 reroutes gate-open sampled dispatches to Replace.
	{
		RoutingInput in = BaseRouting();
		in.sample_stride = 1;
		in.dispatch_index = 0;
		const RoutingDecision d = DecideDispatchRoute(in);
		CHECK(d.sampled_by_stride && d.gate_open_at_entry && !d.sampled_shadow && d.replace_candidate,
		      "stride-1 ACT3: sampled but gate open -> not shadow, is replace candidate");
		CHECK(d.route == DispatchRoute::Replace, "stride-1 deadlock resolved: validated=9 routes to Replace");
		std::printf("  route %-52s -> %s (%s)\n", "stride1 validated=9 prestatus-ok (6818 case)", RouteName(d.route),
		            d.reason.c_str());
	}
	{
		RoutingInput in = BaseRouting();
		in.sample_stride = 1;
		in.dispatch_index = 0;
		in.validated = 7;
		CheckRoute("stride1 validated=7 (gate closed) -> shadow", in, DispatchRoute::Shadow);
	}
	// ACT3-documented edge: shape never sampled -> prestatus consec_ok=0
	// -> the rerouted replace candidate dies at the prestatus arm -> Guest
	// (and is NOT shadow-sampled on that dispatch).
	{
		RoutingInput in = BaseRouting();
		in.sample_stride = 1;
		in.dispatch_index = 0;
		in.prestatus_consec_ok = 0;
		const RoutingDecision d = DecideDispatchRoute(in);
		CHECK(!d.sampled_shadow && d.replace_candidate && !d.prestatus_gate_passed,
		      "never-sampled shape: rerouted to replace candidate, blocked by prestatus");
		CHECK(d.route == DispatchRoute::Guest && d.reason == "prestatus-gate",
		      "never-sampled shape -> Guest (prestatus-gate)");
		std::printf("  route %-52s -> %s (%s)\n", "stride1 validated=9 prestatus=0 (never sampled)", RouteName(d.route),
		            d.reason.c_str());
	}
	{
		RoutingInput in = BaseRouting();
		in.prestatus_gate_enabled = false;
		in.prestatus_consec_ok = 0;
		in.sample_stride = 1;
		in.dispatch_index = 0;
		CheckRoute("prestatus gate disabled (legacy env0), prestatus=0 -> replace", in, DispatchRoute::Replace);
	}
	{
		RoutingInput in = BaseRouting();
		in.dispatch_index = 64; // sampled at stride 64
		in.validated = 0;
		CheckRoute("stride64 sampled, gate closed -> shadow", in, DispatchRoute::Shadow);
	}
	{
		RoutingInput in = BaseRouting();
		CheckRoute("stride64 unsampled validated=9 -> replace (gate open)", in, DispatchRoute::Replace);
	}
	{
		RoutingInput in = BaseRouting();
		in.validated = 8;
		CheckRoute("validated exactly 8 unsampled -> replace", in, DispatchRoute::Replace);
		in.validated = 7;
		CheckRoute("validated 7 unsampled -> guest (evidence gate)", in, DispatchRoute::Guest);
	}
	{
		RoutingInput in = BaseRouting();
		in.validated_mismatch = 1;
		CheckRoute("validated_mismatch=1 unsampled -> guest", in, DispatchRoute::Guest);
		in.dispatch_index = 64;
		CheckRoute("validated_mismatch=1 sampled -> shadow (gate closed)", in, DispatchRoute::Shadow);
	}
	{
		RoutingInput in = BaseRouting();
		in.shadow_real_mismatched = 1;
		CheckRoute("real_mismatch=1 validated mode unsampled -> guest", in, DispatchRoute::Guest);
	}
	// Strict mode: ACT3 gate never opens; sampled dispatches stay Shadow
	// even with sufficient evidence; unsampled replace on compared>=64.
	{
		RoutingInput in = BaseRouting();
		in.evidence_mode = EvidenceMode::Strict;
		in.shadow_compared_ok = 64;
		in.validated = 99; // validated evidence irrelevant in strict mode
		in.dispatch_index = 65;
		const RoutingDecision d = DecideDispatchRoute(in);
		CHECK(!d.gate_open_at_entry, "strict mode never opens ACT3 gate");
		CHECK(d.route == DispatchRoute::Replace, "strict unsampled compared=64 -> replace");
		in.dispatch_index = 64;
		CheckRoute("strict sampled compared=64 -> shadow (gate stays closed)", in, DispatchRoute::Shadow);
		in.dispatch_index = 65;
		in.shadow_compared_ok = 63;
		CheckRoute("strict unsampled compared=63 -> guest", in, DispatchRoute::Guest);
	}
	{
		RoutingInput in = BaseRouting();
		in.evidence_mode = EvidenceMode::ArtifactTolerant;
		in.shadow_compared_ok = 64;
		in.shadow_artifact = 63;
		CheckRoute("artifact-tolerant artifact=63 -> guest", in, DispatchRoute::Guest);
		in.shadow_artifact = 64;
		CheckRoute("artifact-tolerant artifact=64 compared=64 -> replace", in, DispatchRoute::Replace);
	}
	{
		RoutingInput in = BaseRouting();
		in.replace_enabled = false;
		in.dispatch_index = 64;
		CheckRoute("replace off, sampled -> shadow", in, DispatchRoute::Shadow);
		in.dispatch_index = 65;
		const RoutingDecision d = DecideDispatchRoute(in);
		CHECK(!d.gate_open_at_entry && d.route == DispatchRoute::Guest, "replace off closes ACT3 gate -> guest unsampled");
	}
	{
		RoutingInput in = BaseRouting();
		in.shadow_enabled = false;
		in.dispatch_index = 0; // would be sampled if shadow were on
		const RoutingDecision d = DecideDispatchRoute(in);
		CHECK(!d.sampled_by_stride && d.gate_open_at_entry && d.route == DispatchRoute::Replace,
		      "shadow off: no sampling, gate-open validated evidence still replaces");
	}
	{
		RoutingInput in = BaseRouting();
		in.shadow_enabled = false;
		in.replace_enabled = false;
		CheckRoute("both off -> guest", in, DispatchRoute::Guest);
	}
	{
		RoutingInput in = BaseRouting();
		in.sample_stride = 0; // fail-safe guard: never sampled
		in.dispatch_index = 0;
		const RoutingDecision d = DecideDispatchRoute(in);
		CHECK(!d.sampled_by_stride, "stride 0 never samples (guard)");
		CHECK(d.route == DispatchRoute::Replace, "stride 0 + evidence -> replace candidate path");
	}
	{
		RoutingInput in = BaseRouting();
		in.identity_rejected = true;
		in.dispatch_index = 64;
		CheckRoute("identity rejected, sampled -> shadow (collect evidence)", in, DispatchRoute::Shadow);
		in.dispatch_index = 65;
		const RoutingDecision d = DecideDispatchRoute(in);
		CHECK(!d.gate_open_at_entry && d.route == DispatchRoute::Guest && d.reason == "identity-rejected",
		      "identity rejected unsampled -> guest, gate closed");
	}
	{
		// Active-record routing (wiring-site behaviour): record_active
		// opens the gate even in a mode whose ACT3 hint stays closed.
		RoutingInput in = BaseRouting();
		in.evidence_mode = EvidenceMode::Strict;
		in.shadow_compared_ok = 0;
		in.record_active = true;
		in.sample_stride = 1;
		in.dispatch_index = 0;
		CheckRoute("Active record, stride1 -> replace", in, DispatchRoute::Replace);
		in.prestatus_consec_ok = 0;
		CheckRoute("Active record, prestatus=0 -> guest (arm still checks)", in, DispatchRoute::Guest);
	}
	// RoutingInputFromRecord integration: identity, branch (A2), revoked.
	{
		ActivationRecord rec = MakeValidatedRecord(3000);
		CHECK(rec.TryActivate(MakeIdentity(0), 3100) == ActivationAttempt::Activated, "record active for routing");
		{
			RoutingInput in = RoutingInputFromRecord(rec, MakeIdentity(0), true, true, 1, 0);
			CheckRoute("record Active init, stride1 matching -> replace", in, DispatchRoute::Replace);
		}
		{
			RoutingInput in = RoutingInputFromRecord(rec, MakeIdentity(1), true, true, 1, 0);
			CHECK(in.identity_rejected, "merge candidate identity-rejected against init record");
			CheckRoute("record init-only, merge candidate sampled -> shadow", in, DispatchRoute::Shadow);
			RoutingInput in2 = RoutingInputFromRecord(rec, MakeIdentity(1), true, true, 64, 65);
			CheckRoute("record init-only, merge candidate unsampled -> guest (A2 fallback)", in2, DispatchRoute::Guest);
		}
		{
			ActivationIdentity dev = MakeIdentity(0);
			dev.device.device_name = "Other GPU";
			RoutingInput in = RoutingInputFromRecord(rec, dev, true, true, 64, 65);
			CheckRoute("record Active, device mismatch unsampled -> guest", in, DispatchRoute::Guest);
		}
		{
			ActivationRecord revoked = MakeValidatedRecord(4000);
			CHECK(revoked.RecordValidatedMismatch(4100), "revoke record for routing test");
			CHECK(revoked.state() == ActivationState::Revoked, "record revoked");
			RoutingInput in = RoutingInputFromRecord(revoked, MakeIdentity(0), true, true, 64, 65);
			CHECK(in.validated == 0 && !in.record_active, "revoked record contributes no replace evidence");
			CheckRoute("revoked record unsampled -> guest", in, DispatchRoute::Guest);
		}
		{
			// Validated (not yet Active) record still routes via counters.
			ActivationRecord val = MakeValidatedRecord(5000);
			RoutingInput in = RoutingInputFromRecord(val, MakeIdentity(0), true, true, 64, 65);
			CheckRoute("record Validated unsampled -> replace (evidence arm)", in, DispatchRoute::Replace);
		}
	}
}

// ---------------- persistence ----------------

static void TestPersistence() {
	// Round-trip an Active record with escapable strings and extra shapes.
	{
		ActivationIdentity id = MakeIdentity(0);
		id.device.device_name   = "GPU \"X\" \\ test\nline\t\x01";
		id.device.driver_string = "drv\\v1 \"beta\"";
		ActivationRecord rec(id, EvidenceMode::Validated, ActivationThresholds{}, 6000);
		CHECK(rec.RecordPrestatusOk(0, rec.identity().shape.shape_key, 6001), "own prestatus 1");
		// Sorted insertion (branch 0 before branch 1) so the in-memory
		// vector order matches the sorted serialized encoding.
		uint64_t tick = FeedPrestatusOk(rec, 7, 6002); // own shape consec = 8 total
		CHECK(rec.RecordPrestatusOk(1, 74, tick), "other-shape prestatus recorded");
		++tick;
		for (int i = 0; i < 8; ++i) {
			CHECK(rec.RecordValidatedOk(tick), "validated sample %d", i);
			++tick;
		}
		CHECK(rec.state() == ActivationState::Validated, "round-trip subject Validated");
		CHECK(rec.TryActivate(id, tick) == ActivationAttempt::Activated, "round-trip subject Active");
		const std::string line = rec.Serialize();
		CHECK(line.find('\n') == std::string::npos, "single record serializes to one line");
		CHECK(line.rfind("{\"schema_version\":1,", 0) == 0, "record starts with schema_version=1");
		ActivationRecord back;
		std::string      err;
		CHECK(ActivationRecord::Deserialize(line, back, &err), "deserialize round-trip accepted (err=%s)", err.c_str());
		CHECK(back == rec, "round-trip equality (identity, counters, prestatus, ticks, state)");
		CHECK(back.identity().device.device_name == id.device.device_name, "escaped device name survives");
		CHECK(back.PrestatusConsecOk(1, 74) == 1, "other-shape prestatus survives");
		CHECK(back.CanActivate(id), "deserialized Active record still CanActivate for matching identity");
		// Double round-trip is stable.
		CHECK(back.Serialize() == line, "serialize(deserialize(x)) == x");
	}
	// JSON-lines set round-trip.
	{
		ActivationRecord a = MakeValidatedRecord(7000);
		ActivationRecord b = MakeRecord(EvidenceMode::Strict, 1, 7100);
		CHECK(b.RecordShadowOk(7101, false), "second record sample");
		const std::vector<ActivationRecord> records{a, b};
		const std::string text = SerializeActivationRecords(records);
		std::vector<ActivationRecord> out;
		std::string err;
		CHECK(ParseActivationRecords(text, out, &err), "JSON-lines parse accepted (err=%s)", err.c_str());
		CHECK(out.size() == 2 && out[0] == a && out[1] == b, "JSON-lines round-trip equality");
	}
	// Corrupted / truncated input rejected safely, `out` untouched.
	{
		ActivationRecord good = MakeValidatedRecord(8000);
		CHECK(good.TryActivate(MakeIdentity(0), 8100) == ActivationAttempt::Activated, "corruption subject Active");
		const std::string line = good.Serialize();
		const ActivationRecord sentinel = MakeRecord(EvidenceMode::Strict, 1, 4242);

		auto expect_reject = [&](const std::string& bad, const char* what) {
			ActivationRecord out = sentinel;
			std::string      err;
			CHECK(!ActivationRecord::Deserialize(bad, out, &err), "rejected: %s (err=%s)", what, err.c_str());
			CHECK(out == sentinel, "out untouched on rejection: %s", what);
		};

		expect_reject("", "empty input");
		expect_reject(line.substr(0, line.size() / 2), "truncated line");
		expect_reject(line.substr(0, line.size() - 1), "missing closing brace");
		expect_reject(line + " garbage", "trailing garbage");
		expect_reject("{}", "empty object (missing fields)");
		expect_reject("not json", "non-JSON input");
		expect_reject("[1,2,3]", "array instead of object");
		{
			std::string bad = line;
			CHECK(ReplaceOnce(bad, "\"schema_version\":1", "\"schema_version\":2"), "schema tamper applied");
			expect_reject(bad, "unsupported schema_version");
		}
		{
			std::string bad = line;
			CHECK(ReplaceOnce(bad, "\"state\":\"active\"", "\"state\":\"bogus\""), "state tamper applied");
			expect_reject(bad, "unknown state");
		}
		{
			std::string bad = line;
			CHECK(ReplaceOnce(bad, "\"evidence_mode\":\"validated\"", "\"evidence_mode\":\"lax\""), "mode tamper applied");
			expect_reject(bad, "unknown evidence_mode");
		}
		{
			std::string bad = line;
			CHECK(ReplaceOnce(bad, "\"validated\":8", "\"validated\":-1"), "negative tamper applied");
			expect_reject(bad, "negative number");
		}
		{
			std::string bad = line;
			CHECK(ReplaceOnce(bad, "\"validated\":8", "\"validated\":18446744073709551616"), "overflow tamper applied");
			expect_reject(bad, "u64 overflow");
		}
		{
			std::string bad = line;
			CHECK(ReplaceOnce(bad, "\"validated\":8", "\"validated\":8.5"), "float tamper applied");
			expect_reject(bad, "float number");
		}
		{
			std::string bad = line;
			CHECK(ReplaceOnce(bad, "\"validated_mismatch\":0", "\"validated_mismatch\":1"), "mismatch tamper applied");
			expect_reject(bad, "Active record carrying a mismatch (inconsistent)");
		}
		{
			std::string bad = line;
			CHECK(ReplaceOnce(bad, "\"validated\":8,", "\"validated\":8,\"validated\":8,"), "duplicate tamper applied");
			expect_reject(bad, "duplicate key");
		}
		{
			std::string bad = line;
			const size_t pos = bad.find("\"prestatus\":\"");
			CHECK(pos != std::string::npos, "prestatus field located");
			bad.replace(pos, std::string("\"prestatus\":\"").size(), "\"prestatus\":\"0/34/oops/0");
			expect_reject(bad, "malformed prestatus entry");
		}
		{
			// One bad line poisons the whole JSON-lines parse.
			std::string text = line + "\n" + line.substr(0, 20) + "\n";
			std::vector<ActivationRecord> out{sentinel};
			std::string err;
			CHECK(!ParseActivationRecords(text, out, &err), "JSON-lines: truncated second line rejected (err=%s)", err.c_str());
			CHECK(out.size() == 1 && out[0] == sentinel, "JSON-lines out untouched on failure");
		}
	}
}

int main() {
	std::printf("activationStateTest: state machine\n");
	TestIdentityBinding();
	TestStateMachine();
	std::printf("activationStateTest: PREFIX-ACT3 routing truth table\n");
	TestRoutingTruthTable();
	std::printf("activationStateTest: persistence\n");
	TestPersistence();
	std::printf("activationStateTest: pass=%d fail=%d\n", g_pass, g_fail);
	if (g_fail == 0) {
		std::printf("native_backend_activation: ok\n");
		return 0;
	}
	std::printf("native_backend_activation: FAILED\n");
	return 1;
}

#endif // NATIVE_BACKEND_ACTIVATION_TEST_MAIN

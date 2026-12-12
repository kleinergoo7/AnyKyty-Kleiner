#pragma once

// ACTIVATION (Workstream ACTIVATION): pure host-logic activation state
// machine + persistent validation record for native replacement modules
// (first consumer: prefix-scan, audit 05-blockers.md SS5.2 / PREFIX-ACT3).
// No Vulkan, no renderer, no GPU: evidence collection is separated from
// runtime activation, and evidence survives process restarts as a
// serialized record instead of process-lifetime statics.
//
// STATE MACHINE (text diagram):
//
//     first clean sample          evidence thresholds met AND
//   Unvalidated ----------> Accruing   prestatus gate (own shape) met
//        ^   ^                     |                    |
//        |   | RESET (explicit,    v                    v
//        |   |  Revoked only)   Accruing ---------> Validated
//        |   |                     ^                    |
//        |   |                     | prestatus fail     | TryActivate(candidate)
//        |   +---------------------+   (demote, not     | identity EXACTLY matches
//        |                             a mismatch)      v
//        |                                            Active
//        |                                              |
//        +---- any validated_mismatch / real mismatch,
//              from Accruing/Validated/Active ------> Revoked (sticky)
//
//   Revoked is terminal until ResetForReaccrual(): samples on a Revoked
//   record are rejected (no silent re-accrual, no threshold flapping).
//   ResetForReaccrual zeroes ALL evidence counters and per-shape
//   prestatus, then moves to Accruing. It is an explicit operator /
//   integrator decision and is logged by the caller (next round).
//
// IDENTITY BINDING: a record is bound at creation to an
// ActivationIdentity = { executable fingerprint, implementation
// revision, input shape, device config }. Activation requires an EXACT
// match on every component (see CompareIdentity). In particular:
//   * executable fingerprint is a MASKED hash/identity over executable
//     segments with load relocations masked out (scheme string says
//     which masking was used) -- NEVER a bare runtime address (RA):
//     two loads of the same image at different bases have the same
//     fingerprint and MUST activate; a different image MUST NOT.
//   * input shape includes the branch: evidence sampled on branch=init
//     can never activate branch=merge for the same shader hash (A2:
//     unvalidated branches stay on the guest fallback).
//   * a candidate that mismatches on ANY component is rejected;
//     TryActivate on a rejected candidate leaves the record state
//     unchanged (an Unvalidated record stays Unvalidated).
//
// EVIDENCE COUNTERS (mirroring the renderCompute.cpp statics they will
// replace next round): validated / validated_mismatch (validated mode:
// CPU-reference vs GPU agreement), shadow_compared_ok (clean ok
// compares), shadow_artifact (artifact-classified samples; NOT counted
// as compared_ok, exactly as in renderCompute.cpp), shadow_real_
// mismatched, and per-shape prestatus {consec_ok, fail_count} keyed by
// (branch, shape_key). Promotion thresholds mirror PREFIX-ACT2 /
// PREFIX-VALIDATE: strict compared>=64; artifact-tolerant
// compared>=64 && artifact>=64; validated validated>=8 &&
// validated_mismatch==0; in all modes real mismatches must be 0 and
// the per-shape prestatus gate (consec_ok >= K, default K=8) must pass
// for the record's OWN shape unless explicitly disabled.
//
// THREADING / RENDERING WIRING (next round -- NOT done here, by design):
// the integrator in renderCompute.cpp PrefixScanSite will, in order:
//   1. Build the candidate ActivationIdentity per dispatch: masked
//      executable fingerprint (segments, relocations masked -- not the
//      RA), impl id/version constants of the prefix-scan module,
//      shader hash + branch/shape key (MakePrestatusShapeKey), and the
//      VkPhysicalDeviceProperties vendor/device id + deviceName +
//      driverVersion string as the device config. Ticks come from the
//      scheduler via a TickSource adapter (ManualTickSource shows the
//      shape; a scheduler-backed one replaces it at the wiring site).
//   2. Look up the persisted ActivationRecord for that identity
//      (replacing the process-lifetime statics scan_validated,
//      scan_validated_mismatch, scan_shadow_* and
//      prestatus_consec_ok[80] as the source of truth; they may remain
//      as throttled-log mirrors during transition). A lookup miss or an
//      identity mismatch means: no record evidence for this dispatch.
//   3. Route with RoutingInputFromRecord() + DecideDispatchRoute()
//      (the PREFIX-ACT3 truth table below, executable in this header's
//      routing functions). Shadow-sampled dispatches feed the record:
//      RecordValidatedOk / RecordValidatedMismatch on validated
//      compares, RecordShadowOk(artifact) / RecordShadowRealMismatch
//      on shadow compares, RecordPrestatusOk/Fail per sampled shape.
//   4. Persist: Serialize() the record whenever it transitions
//      (Validated, Active, Revoked) or is reset, appending one JSON
//      line per record to the record store; load with
//      ParseActivationRecords() at startup and reject (Guest fallback)
//      any record whose identity does not match the current candidate.
// This round deliberately does NOT touch renderCompute.cpp.

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace Libs::Graphics::NativeBackend::Activation {

enum class ActivationState : uint32_t {
	Unvalidated = 0,
	Accruing    = 1,
	Validated   = 2,
	Active      = 3,
	Revoked     = 4,
};

enum class EvidenceMode : uint32_t {
	Strict           = 0,
	ArtifactTolerant = 1,
	Validated        = 2,
};

const char* ActivationStateName(ActivationState state);
bool        ParseActivationState(std::string_view text, ActivationState* out);
const char* EvidenceModeName(EvidenceMode mode);
bool        ParseEvidenceMode(std::string_view text, EvidenceMode* out);

// Mirrors renderCompute.cpp's prestatus shape encoding:
//   shape = branch*40 + ((bscan_tier*4) + bpre_tier)*2 + a_tier
// with branch in [0,2), a_tier in [0,2), bpre_tier in [0,4),
// bscan_tier in [0,5). Returns false (and does not write *out) on any
// out-of-range tier.
bool MakePrestatusShapeKey(uint32_t branch, uint32_t a_tier, uint32_t bpre_tier, uint32_t bscan_tier,
                           uint32_t* out);

// Masked executable fingerprint. `masked_hash` is a hash over the
// executable's segments with load-time relocations masked out, so it is
// identical across loads at different bases; a bare runtime address is
// explicitly not a valid value for this field (the integrator computes
// the masked hash next round; this record only binds/compares it).
struct ExecutableFingerprint {
	uint64_t    masked_hash       = 0;
	uint64_t    masked_size_bytes = 0;
	std::string scheme; // e.g. "masked-segments-v1"

	bool IsComplete() const { return masked_hash != 0 && masked_size_bytes != 0 && !scheme.empty(); }
	bool operator==(const ExecutableFingerprint& o) const {
		return masked_hash == o.masked_hash && masked_size_bytes == o.masked_size_bytes && scheme == o.scheme;
	}
	bool operator!=(const ExecutableFingerprint& o) const { return !(*this == o); }
};

struct ImplementationRevision {
	std::string impl_id; // e.g. "prefixscan"
	uint32_t    impl_version = 0;
	std::string impl_digest; // optional extra binding (shader-module digest etc.)

	bool IsComplete() const { return !impl_id.empty() && impl_version != 0; }
	bool operator==(const ImplementationRevision& o) const {
		return impl_id == o.impl_id && impl_version == o.impl_version && impl_digest == o.impl_digest;
	}
	bool operator!=(const ImplementationRevision& o) const { return !(*this == o); }
};

struct InputShapeIdentity {
	uint64_t    shader_hash  = 0;
	uint32_t    branch       = 0; // 0 = init, 1 = merge (prefix-scan); part of the binding
	uint32_t    shape_key    = 0; // MakePrestatusShapeKey(...) for prefix-scan
	std::string shape_detail;     // human-readable tier breakdown, part of the binding

	bool IsComplete() const { return shader_hash != 0 && branch <= 1 && !shape_detail.empty(); }
	bool operator==(const InputShapeIdentity& o) const {
		return shader_hash == o.shader_hash && branch == o.branch && shape_key == o.shape_key &&
		       shape_detail == o.shape_detail;
	}
	bool operator!=(const InputShapeIdentity& o) const { return !(*this == o); }
};

struct DeviceConfigIdentity {
	uint32_t    vendor_id     = 0;
	uint32_t    device_id     = 0;
	std::string device_name;    // VkPhysicalDeviceProperties::deviceName
	std::string driver_string;  // driver version/branch string
	uint32_t    subgroup_size = 0;

	bool IsComplete() const { return !device_name.empty() && !driver_string.empty(); }
	bool operator==(const DeviceConfigIdentity& o) const {
		return vendor_id == o.vendor_id && device_id == o.device_id && device_name == o.device_name &&
		       driver_string == o.driver_string && subgroup_size == o.subgroup_size;
	}
	bool operator!=(const DeviceConfigIdentity& o) const { return !(*this == o); }
};

struct ActivationIdentity {
	ExecutableFingerprint   executable;
	ImplementationRevision  implementation;
	InputShapeIdentity      shape;
	DeviceConfigIdentity    device;

	bool IsComplete() const {
		return executable.IsComplete() && implementation.IsComplete() && shape.IsComplete() && device.IsComplete();
	}
	bool operator==(const ActivationIdentity& o) const {
		return executable == o.executable && implementation == o.implementation && shape == o.shape &&
		       device == o.device;
	}
	bool operator!=(const ActivationIdentity& o) const { return !(*this == o); }
};

// First-mismatch classification for a stored identity vs a candidate.
// Order is deliberate: incompleteness first (fail closed, no partial
// credit), then executable, implementation, branch, shape, device.
enum class IdentityMismatch : uint32_t {
	None          = 0,
	Incomplete    = 1,
	Executable    = 2,
	Implementation = 3,
	Branch        = 4,
	Shape         = 5,
	Device        = 6,
};

const char* IdentityMismatchName(IdentityMismatch mismatch);
IdentityMismatch CompareIdentity(const ActivationIdentity& stored, const ActivationIdentity& candidate);

struct ActivationThresholds {
	uint64_t validated_min           = 8;  // PREFIX-VALIDATE bar
	uint64_t compared_min            = 64; // strict / artifact-tolerant ok bar
	uint64_t artifact_min            = 64; // artifact-tolerant artifact bar
	uint64_t prestatus_k             = 8;  // PRESTATUS-GATE K
	bool     prestatus_gate_enabled  = true;

	bool operator==(const ActivationThresholds& o) const {
		return validated_min == o.validated_min && compared_min == o.compared_min &&
		       artifact_min == o.artifact_min && prestatus_k == o.prestatus_k &&
		       prestatus_gate_enabled == o.prestatus_gate_enabled;
	}
	bool operator!=(const ActivationThresholds& o) const { return !(*this == o); }
};

struct ShapePrestatusEvidence {
	uint32_t branch     = 0;
	uint32_t shape_key  = 0;
	uint64_t consec_ok  = 0;
	uint64_t fail_count = 0;

	bool operator==(const ShapePrestatusEvidence& o) const {
		return branch == o.branch && shape_key == o.shape_key && consec_ok == o.consec_ok &&
		       fail_count == o.fail_count;
	}
	bool operator!=(const ShapePrestatusEvidence& o) const { return !(*this == o); }
};

// Tick abstraction: the record never reads a clock itself. Mutations
// take an explicit tick; the TickSource overloads adapt any source
// (scheduler tick next round, ManualTickSource in tests).
class TickSource {
public:
	virtual ~TickSource() = default;
	virtual uint64_t Now() const = 0;
};

class ManualTickSource final : public TickSource {
public:
	explicit ManualTickSource(uint64_t tick = 0) : tick_(tick) {}
	uint64_t Now() const override { return tick_; }
	void     Set(uint64_t tick) { tick_ = tick; }
	uint64_t Advance(uint64_t delta = 1) { tick_ += delta; return tick_; }

private:
	uint64_t tick_;
};

enum class ActivationAttempt : uint32_t {
	Activated                   = 0,
	AlreadyActive               = 1,
	RejectedIncompleteIdentity  = 2,
	RejectedIdentityMismatch    = 3,
	RejectedNotValidated        = 4,
	RejectedRevoked             = 5,
};

const char* ActivationAttemptName(ActivationAttempt attempt);

// One persistent validation record, bound to one ActivationIdentity
// (hence to one input shape: prestatus evidence for other shapes may be
// stored in the same record file set, but only the entry matching the
// record's own (branch, shape_key) gates promotion/activation).
class ActivationRecord {
public:
	ActivationRecord() = default; // Unvalidated, incomplete identity, strict mode
	ActivationRecord(ActivationIdentity identity, EvidenceMode mode, ActivationThresholds thresholds, uint64_t tick);

	const ActivationIdentity&   identity() const { return identity_; }
	ActivationState             state() const { return state_; }
	EvidenceMode                evidence_mode() const { return mode_; }
	const ActivationThresholds& thresholds() const { return thresholds_; }
	uint64_t                    validated() const { return validated_; }
	uint64_t                    validated_mismatch() const { return validated_mismatch_; }
	uint64_t                    shadow_compared_ok() const { return shadow_compared_ok_; }
	uint64_t                    shadow_artifact() const { return shadow_artifact_; }
	uint64_t                    shadow_real_mismatched() const { return shadow_real_mismatched_; }
	uint64_t                    created_tick() const { return created_tick_; }
	uint64_t                    updated_tick() const { return updated_tick_; }
	uint64_t                    validated_tick() const { return validated_tick_; }
	uint64_t                    activated_tick() const { return activated_tick_; }
	uint64_t                    revoked_tick() const { return revoked_tick_; }
	const std::string&          revoke_reason() const { return revoke_reason_; }
	const std::vector<ShapePrestatusEvidence>& prestatus_by_shape() const { return prestatus_; }

	uint64_t PrestatusConsecOk(uint32_t branch, uint32_t shape_key) const;
	uint64_t PrestatusFailCount(uint32_t branch, uint32_t shape_key) const;

	// Evidence recording. Each returns true iff the sample was accepted
	// (complete identity, record not Revoked). Samples on an incomplete
	// record are rejected with no state change (stays Unvalidated);
	// samples on a Revoked record are rejected (sticky, see diagram).
	bool RecordValidatedOk(uint64_t tick);
	bool RecordValidatedMismatch(uint64_t tick);
	// artifact=true mirrors renderCompute.cpp: artifact samples increment
	// shadow_artifact only, never shadow_compared_ok.
	bool RecordShadowOk(uint64_t tick, bool artifact);
	bool RecordShadowRealMismatch(uint64_t tick);
	bool RecordPrestatusOk(uint32_t branch, uint32_t shape_key, uint64_t tick);
	bool RecordPrestatusFail(uint32_t branch, uint32_t shape_key, uint64_t tick);

	bool RecordValidatedOk(const TickSource& ticks) { return RecordValidatedOk(ticks.Now()); }
	bool RecordValidatedMismatch(const TickSource& ticks) { return RecordValidatedMismatch(ticks.Now()); }
	bool RecordShadowOk(const TickSource& ticks, bool artifact) { return RecordShadowOk(ticks.Now(), artifact); }
	bool RecordShadowRealMismatch(const TickSource& ticks) { return RecordShadowRealMismatch(ticks.Now()); }
	bool RecordPrestatusOk(uint32_t branch, uint32_t shape_key, const TickSource& ticks) {
		return RecordPrestatusOk(branch, shape_key, ticks.Now());
	}
	bool RecordPrestatusFail(uint32_t branch, uint32_t shape_key, const TickSource& ticks) {
		return RecordPrestatusFail(branch, shape_key, ticks.Now());
	}

	// Identity-checked sample recording: a mismatching candidate is
	// rejected with no counter/state change.
	bool RecordValidatedOkFor(const ActivationIdentity& candidate, uint64_t tick);

	bool MatchesIdentity(const ActivationIdentity& candidate) const {
		return CompareIdentity(identity_, candidate) == IdentityMismatch::None;
	}
	// True iff this record may currently activate for `candidate`:
	// complete identity, exact match, state Validated/Active, evidence
	// (incl. own-shape prestatus) still sufficient.
	bool CanActivate(const ActivationIdentity& candidate) const;
	// Validated -> Active, only on an exact identity match. Any
	// mismatch/incompleteness/not-validated/revoked outcome leaves the
	// record state unchanged.
	ActivationAttempt TryActivate(const ActivationIdentity& candidate, uint64_t tick);
	ActivationAttempt TryActivate(const ActivationIdentity& candidate, const TickSource& ticks) {
		return TryActivate(candidate, ticks.Now());
	}

	// Explicit revocation (integrator decision; sample mismatches call
	// the same internal path). No-op on an already-Revoked record.
	void Revoke(uint64_t tick, const std::string& reason);
	// The ONLY way out of Revoked: zeroes all evidence + prestatus and
	// moves to Accruing. Returns false unless currently Revoked.
	bool ResetForReaccrual(uint64_t tick);

	// Mode evidence bar + 0 real mismatches + own-shape prestatus gate.
	bool EvidenceSufficient() const;

	// Persistence: one flat JSON object on a single line (schema v1,
	// see ActivationRecord.cpp for the field list). Deserialize is
	// strict: truncated/corrupted/duplicate-key/unknown-state input is
	// rejected with *error set and `out` untouched.
	std::string Serialize() const;
	static bool Deserialize(std::string_view line, ActivationRecord& out, std::string* error = nullptr);

	bool operator==(const ActivationRecord& o) const;
	bool operator!=(const ActivationRecord& o) const { return !(*this == o); }

private:
	bool AcceptSample(uint64_t tick); // complete && !Revoked; stamps updated_tick_
	void Touch(uint64_t tick) { updated_tick_ = tick; }
	void RevokeInternal(uint64_t tick, const std::string& reason);
	void EvaluatePromotion(uint64_t tick);
	void DemoteToAccruing(); // prestatus fail on own shape: Validated/Active -> Accruing
	ShapePrestatusEvidence* FindOrCreatePrestatus(uint32_t branch, uint32_t shape_key);
	const ShapePrestatusEvidence* FindPrestatus(uint32_t branch, uint32_t shape_key) const;
	bool IsOwnShape(uint32_t branch, uint32_t shape_key) const {
		return branch == identity_.shape.branch && shape_key == identity_.shape.shape_key;
	}

	ActivationIdentity           identity_{};
	ActivationState              state_ = ActivationState::Unvalidated;
	EvidenceMode                 mode_  = EvidenceMode::Strict;
	ActivationThresholds         thresholds_{};
	uint64_t                     validated_              = 0;
	uint64_t                     validated_mismatch_     = 0;
	uint64_t                     shadow_compared_ok_     = 0;
	uint64_t                     shadow_artifact_        = 0;
	uint64_t                     shadow_real_mismatched_ = 0;
	std::vector<ShapePrestatusEvidence> prestatus_;
	uint64_t                     created_tick_   = 0;
	uint64_t                     updated_tick_   = 0;
	uint64_t                     validated_tick_ = 0;
	uint64_t                     activated_tick_ = 0;
	uint64_t                     revoked_tick_   = 0;
	std::string                  revoke_reason_;
};

// ---- PREFIX-ACT3 routing truth table (pure host logic) ----
//
// Reproduces renderCompute.cpp:2804-2839 (entry routing) plus the
// replace-arm re-checks at :4442-4542, as a pure function:
//
//   sampled_by_stride   = shadow_enabled && stride>0 && index%stride==0
//   gate_open_at_entry  = replace_enabled && mode==Validated &&
//                         validated>=validated_min && validated_mismatch==0
//                         (ACT3 routing hint ONLY; strict mode never opens
//                          it, so strict behaviour is unchanged)
//                         OR (record_active && replace_enabled) when the
//                         input came from an Active record (next-round
//                         wiring; see RoutingInputFromRecord)
//   sampled_shadow      = sampled_by_stride && !gate_open_at_entry
//   replace_candidate   = replace_enabled && (!sampled_shadow || gate_open)
//
// A replace candidate then faces the arm re-checks, failing to Guest:
//   evidence: strict compared>=compared_min;
//             artifact compared>=compared_min && artifact>=artifact_min;
//             validated validated>=validated_min && validated_mismatch==0
//             (an Active record satisfies the evidence bar as a whole);
//             AND shadow_real_mismatched==0 in every mode.
//   prestatus: if enabled, consec_ok for THIS dispatch's shape >= prestatus_k
//             (a never-sampled shape has consec_ok==0 and fails closed).
// identity_rejected (record lookup produced no usable record for this
// candidate) forces gate_open=false and evidence failure: sampled
// dispatches stay Shadow (they collect evidence), the rest are Guest.
enum class DispatchRoute : uint32_t {
	Guest   = 0,
	Shadow  = 1,
	Replace = 2,
};

struct RoutingInput {
	bool     shadow_enabled       = false;
	bool     replace_enabled      = false;
	bool     identity_rejected    = false;
	bool     record_active        = false; // input derived from an Active, matching record
	EvidenceMode evidence_mode    = EvidenceMode::Strict;
	uint64_t sample_stride        = 64;
	uint64_t dispatch_index       = 0;
	// Evidence snapshot (record counters, or the live statics today):
	uint64_t validated            = 0;
	uint64_t validated_mismatch   = 0;
	uint64_t shadow_compared_ok   = 0;
	uint64_t shadow_artifact      = 0;
	uint64_t shadow_real_mismatched = 0;
	// Per-shape prestatus for THIS dispatch's shape:
	uint64_t prestatus_consec_ok  = 0;
	uint64_t prestatus_k          = 8;
	bool     prestatus_gate_enabled = true;
	// Bars (mirror ActivationThresholds defaults):
	uint64_t validated_min        = 8;
	uint64_t compared_min         = 64;
	uint64_t artifact_min         = 64;
};

struct RoutingDecision {
	DispatchRoute route              = DispatchRoute::Guest;
	bool          sampled_by_stride  = false;
	bool          gate_open_at_entry = false;
	bool          sampled_shadow     = false;
	bool          replace_candidate  = false;
	bool          evidence_gate_passed   = false;
	bool          prestatus_gate_passed  = false;
	std::string   reason;
};

RoutingDecision DecideDispatchRoute(const RoutingInput& input);

// Build a RoutingInput from a record + candidate identity (the intended
// wiring-site helper): identity mismatch/incompleteness => identity_
// rejected outcome (no replace evidence); Revoked => validated evidence
// zeroed (a revoked record can never route to Replace); Active+match =>
// record_active. Prestatus consec_ok is read for the CANDIDATE's shape.
RoutingInput RoutingInputFromRecord(const ActivationRecord& record, const ActivationIdentity& candidate,
                                    bool shadow_enabled, bool replace_enabled, uint64_t sample_stride,
                                    uint64_t dispatch_index);

// JSON-lines persistence for a set of records (one Serialize() line per
// record, '\n'-terminated). Parse rejects the whole text on any bad
// line (fail-closed: a partially loaded store must never activate).
std::string SerializeActivationRecords(const std::vector<ActivationRecord>& records);
bool        ParseActivationRecords(std::string_view text, std::vector<ActivationRecord>& out,
                                   std::string* error = nullptr);

} // namespace Libs::Graphics::NativeBackend::Activation

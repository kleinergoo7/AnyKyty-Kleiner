#include "graphics/native_backend/activation/ActivationRecord.hpp"

#include <algorithm>
#include <cctype>
#include <limits>
#include <utility>
#include <vector>

namespace Libs::Graphics::NativeBackend::Activation {

const char* ActivationStateName(ActivationState state) {
	switch (state) {
		case ActivationState::Unvalidated: return "unvalidated";
		case ActivationState::Accruing: return "accruing";
		case ActivationState::Validated: return "validated";
		case ActivationState::Active: return "active";
		case ActivationState::Revoked: return "revoked";
	}
	return "unvalidated";
}

bool ParseActivationState(std::string_view text, ActivationState* out) {
	if (out == nullptr) {
		return false;
	}
	if (text == "unvalidated") { *out = ActivationState::Unvalidated; return true; }
	if (text == "accruing") { *out = ActivationState::Accruing; return true; }
	if (text == "validated") { *out = ActivationState::Validated; return true; }
	if (text == "active") { *out = ActivationState::Active; return true; }
	if (text == "revoked") { *out = ActivationState::Revoked; return true; }
	return false;
}

const char* EvidenceModeName(EvidenceMode mode) {
	switch (mode) {
		case EvidenceMode::Strict: return "strict";
		case EvidenceMode::ArtifactTolerant: return "artifact-tolerant";
		case EvidenceMode::Validated: return "validated";
	}
	return "strict";
}

bool ParseEvidenceMode(std::string_view text, EvidenceMode* out) {
	if (out == nullptr) {
		return false;
	}
	if (text == "strict") { *out = EvidenceMode::Strict; return true; }
	if (text == "artifact-tolerant") { *out = EvidenceMode::ArtifactTolerant; return true; }
	if (text == "validated") { *out = EvidenceMode::Validated; return true; }
	return false;
}

bool MakePrestatusShapeKey(uint32_t branch, uint32_t a_tier, uint32_t bpre_tier, uint32_t bscan_tier,
                           uint32_t* out) {
	if (out == nullptr || branch > 1 || a_tier > 1 || bpre_tier > 3 || bscan_tier > 4) {
		return false;
	}
	*out = branch * 40u + ((bscan_tier * 4u) + bpre_tier) * 2u + a_tier;
	return true;
}

const char* IdentityMismatchName(IdentityMismatch mismatch) {
	switch (mismatch) {
		case IdentityMismatch::None: return "none";
		case IdentityMismatch::Incomplete: return "incomplete";
		case IdentityMismatch::Executable: return "executable";
		case IdentityMismatch::Implementation: return "implementation";
		case IdentityMismatch::Branch: return "branch";
		case IdentityMismatch::Shape: return "shape";
		case IdentityMismatch::Device: return "device";
	}
	return "incomplete";
}

IdentityMismatch CompareIdentity(const ActivationIdentity& stored, const ActivationIdentity& candidate) {
	if (!stored.IsComplete() || !candidate.IsComplete()) {
		return IdentityMismatch::Incomplete;
	}
	if (stored.executable != candidate.executable) {
		return IdentityMismatch::Executable;
	}
	if (stored.implementation != candidate.implementation) {
		return IdentityMismatch::Implementation;
	}
	if (stored.shape.branch != candidate.shape.branch) {
		return IdentityMismatch::Branch;
	}
	if (stored.shape != candidate.shape) {
		return IdentityMismatch::Shape;
	}
	if (stored.device != candidate.device) {
		return IdentityMismatch::Device;
	}
	return IdentityMismatch::None;
}

const char* ActivationAttemptName(ActivationAttempt attempt) {
	switch (attempt) {
		case ActivationAttempt::Activated: return "activated";
		case ActivationAttempt::AlreadyActive: return "already-active";
		case ActivationAttempt::RejectedIncompleteIdentity: return "rejected-incomplete-identity";
		case ActivationAttempt::RejectedIdentityMismatch: return "rejected-identity-mismatch";
		case ActivationAttempt::RejectedNotValidated: return "rejected-not-validated";
		case ActivationAttempt::RejectedRevoked: return "rejected-revoked";
	}
	return "rejected-incomplete-identity";
}

// ---- ActivationRecord ----

ActivationRecord::ActivationRecord(ActivationIdentity identity, EvidenceMode mode,
                                   ActivationThresholds thresholds, uint64_t tick)
    : identity_(std::move(identity)), mode_(mode), thresholds_(thresholds), created_tick_(tick),
      updated_tick_(tick) {}

uint64_t ActivationRecord::PrestatusConsecOk(uint32_t branch, uint32_t shape_key) const {
	const ShapePrestatusEvidence* entry = FindPrestatus(branch, shape_key);
	return entry != nullptr ? entry->consec_ok : 0;
}

uint64_t ActivationRecord::PrestatusFailCount(uint32_t branch, uint32_t shape_key) const {
	const ShapePrestatusEvidence* entry = FindPrestatus(branch, shape_key);
	return entry != nullptr ? entry->fail_count : 0;
}

const ShapePrestatusEvidence* ActivationRecord::FindPrestatus(uint32_t branch, uint32_t shape_key) const {
	for (const auto& e : prestatus_) {
		if (e.branch == branch && e.shape_key == shape_key) {
			return &e;
		}
	}
	return nullptr;
}

ShapePrestatusEvidence* ActivationRecord::FindOrCreatePrestatus(uint32_t branch, uint32_t shape_key) {
	for (auto& e : prestatus_) {
		if (e.branch == branch && e.shape_key == shape_key) {
			return &e;
		}
	}
	prestatus_.push_back(ShapePrestatusEvidence{branch, shape_key, 0, 0});
	return &prestatus_.back();
}

bool ActivationRecord::AcceptSample(uint64_t tick) {
	if (!identity_.IsComplete() || state_ == ActivationState::Revoked) {
		return false;
	}
	Touch(tick);
	return true;
}

void ActivationRecord::RevokeInternal(uint64_t tick, const std::string& reason) {
	state_          = ActivationState::Revoked;
	validated_tick_ = 0;
	activated_tick_ = 0;
	revoked_tick_   = tick;
	revoke_reason_  = reason;
	Touch(tick);
	// A revoked record proves nothing about prestatus any more.
	for (auto& e : prestatus_) {
		if (IsOwnShape(e.branch, e.shape_key)) {
			e.consec_ok = 0;
		}
	}
}

void ActivationRecord::DemoteToAccruing() {
	if (state_ == ActivationState::Validated || state_ == ActivationState::Active) {
		state_          = ActivationState::Accruing;
		validated_tick_ = 0;
		activated_tick_ = 0;
	}
}

bool ActivationRecord::EvidenceSufficient() const {
	if (!identity_.IsComplete() || shadow_real_mismatched_ != 0) {
		return false;
	}
	bool mode_ok = false;
	switch (mode_) {
		case EvidenceMode::Strict:
			mode_ok = shadow_compared_ok_ >= thresholds_.compared_min;
			break;
		case EvidenceMode::ArtifactTolerant:
			mode_ok = shadow_compared_ok_ >= thresholds_.compared_min &&
			          shadow_artifact_ >= thresholds_.artifact_min;
			break;
		case EvidenceMode::Validated:
			mode_ok = validated_ >= thresholds_.validated_min && validated_mismatch_ == 0;
			break;
	}
	if (!mode_ok) {
		return false;
	}
	if (thresholds_.prestatus_gate_enabled &&
	    PrestatusConsecOk(identity_.shape.branch, identity_.shape.shape_key) < thresholds_.prestatus_k) {
		return false;
	}
	return true;
}

void ActivationRecord::EvaluatePromotion(uint64_t tick) {
	if ((state_ == ActivationState::Unvalidated || state_ == ActivationState::Accruing) && EvidenceSufficient()) {
		state_          = ActivationState::Validated;
		validated_tick_ = tick;
	}
}

bool ActivationRecord::RecordValidatedOk(uint64_t tick) {
	if (!AcceptSample(tick)) {
		return false;
	}
	++validated_;
	if (state_ == ActivationState::Unvalidated) {
		state_ = ActivationState::Accruing;
	}
	EvaluatePromotion(tick);
	return true;
}

bool ActivationRecord::RecordValidatedMismatch(uint64_t tick) {
	if (!AcceptSample(tick)) {
		return false;
	}
	++validated_mismatch_;
	RevokeInternal(tick, "validated-mismatch");
	return true;
}

bool ActivationRecord::RecordValidatedOkFor(const ActivationIdentity& candidate, uint64_t tick) {
	if (!MatchesIdentity(candidate)) {
		return false;
	}
	return RecordValidatedOk(tick);
}

bool ActivationRecord::RecordShadowOk(uint64_t tick, bool artifact) {
	if (!AcceptSample(tick)) {
		return false;
	}
	if (artifact) {
		++shadow_artifact_;
	} else {
		++shadow_compared_ok_;
	}
	if (state_ == ActivationState::Unvalidated) {
		state_ = ActivationState::Accruing;
	}
	EvaluatePromotion(tick);
	return true;
}

bool ActivationRecord::RecordShadowRealMismatch(uint64_t tick) {
	if (!AcceptSample(tick)) {
		return false;
	}
	++shadow_real_mismatched_;
	RevokeInternal(tick, "shadow-real-mismatch");
	return true;
}

bool ActivationRecord::RecordPrestatusOk(uint32_t branch, uint32_t shape_key, uint64_t tick) {
	if (!AcceptSample(tick)) {
		return false;
	}
	ShapePrestatusEvidence* entry = FindOrCreatePrestatus(branch, shape_key);
	++entry->consec_ok;
	if (state_ == ActivationState::Unvalidated && IsOwnShape(branch, shape_key)) {
		state_ = ActivationState::Accruing;
	}
	EvaluatePromotion(tick);
	return true;
}

bool ActivationRecord::RecordPrestatusFail(uint32_t branch, uint32_t shape_key, uint64_t tick) {
	if (!AcceptSample(tick)) {
		return false;
	}
	ShapePrestatusEvidence* entry = FindOrCreatePrestatus(branch, shape_key);
	entry->consec_ok = 0;
	++entry->fail_count;
	if (IsOwnShape(branch, shape_key)) {
		// Prestatus is a preamble-health signal, not an output mismatch:
		// demote to Accruing (re-accrual possible), do NOT Revoke.
		DemoteToAccruing();
	}
	return true;
}

bool ActivationRecord::CanActivate(const ActivationIdentity& candidate) const {
	if (!MatchesIdentity(candidate)) {
		return false;
	}
	if (state_ != ActivationState::Validated && state_ != ActivationState::Active) {
		return false;
	}
	return EvidenceSufficient();
}

ActivationAttempt ActivationRecord::TryActivate(const ActivationIdentity& candidate, uint64_t tick) {
	if (!identity_.IsComplete() || !candidate.IsComplete()) {
		return ActivationAttempt::RejectedIncompleteIdentity;
	}
	if (CompareIdentity(identity_, candidate) != IdentityMismatch::None) {
		return ActivationAttempt::RejectedIdentityMismatch;
	}
	if (state_ == ActivationState::Revoked) {
		return ActivationAttempt::RejectedRevoked;
	}
	if (state_ == ActivationState::Active) {
		return ActivationAttempt::AlreadyActive;
	}
	if (state_ != ActivationState::Validated || !EvidenceSufficient()) {
		return ActivationAttempt::RejectedNotValidated;
	}
	state_          = ActivationState::Active;
	activated_tick_ = tick;
	Touch(tick);
	return ActivationAttempt::Activated;
}

void ActivationRecord::Revoke(uint64_t tick, const std::string& reason) {
	if (state_ == ActivationState::Revoked) {
		return;
	}
	RevokeInternal(tick, reason.empty() ? std::string("revoked") : reason);
}

bool ActivationRecord::ResetForReaccrual(uint64_t tick) {
	if (state_ != ActivationState::Revoked) {
		return false;
	}
	validated_              = 0;
	validated_mismatch_     = 0;
	shadow_compared_ok_     = 0;
	shadow_artifact_        = 0;
	shadow_real_mismatched_ = 0;
	prestatus_.clear();
	validated_tick_ = 0;
	activated_tick_ = 0;
	revoked_tick_   = 0;
	revoke_reason_.clear();
	state_ = ActivationState::Accruing;
	Touch(tick);
	return true;
}

bool ActivationRecord::operator==(const ActivationRecord& o) const {
	return identity_ == o.identity_ && state_ == o.state_ && mode_ == o.mode_ && thresholds_ == o.thresholds_ &&
	       validated_ == o.validated_ && validated_mismatch_ == o.validated_mismatch_ &&
	       shadow_compared_ok_ == o.shadow_compared_ok_ && shadow_artifact_ == o.shadow_artifact_ &&
	       shadow_real_mismatched_ == o.shadow_real_mismatched_ && prestatus_ == o.prestatus_ &&
	       created_tick_ == o.created_tick_ && updated_tick_ == o.updated_tick_ &&
	       validated_tick_ == o.validated_tick_ && activated_tick_ == o.activated_tick_ &&
	       revoked_tick_ == o.revoked_tick_ && revoke_reason_ == o.revoke_reason_;
}

// ---- Persistence (flat JSON, one object per line, schema v1) ----
//
// {"schema_version":1,"exec_scheme":S,"exec_masked_hash":N,
//  "exec_masked_size":N,"impl_id":S,"impl_version":N,"impl_digest":S,
//  "shader_hash":N,"branch":N,"shape_key":N,"shape_detail":S,
//  "device_vendor_id":N,"device_id":N,"device_name":S,
//  "driver_string":S,"device_subgroup_size":N,
//  "evidence_mode":S,"state":S,
//  "validated_min":N,"compared_min":N,"artifact_min":N,"prestatus_k":N,
//  "prestatus_gate_enabled":true|false,
//  "validated":N,"validated_mismatch":N,"shadow_compared_ok":N,
//  "shadow_artifact":N,"shadow_real_mismatched":N,
//  "created_tick":N,"updated_tick":N,"validated_tick":N,
//  "activated_tick":N,"revoked_tick":N,"revoke_reason":S,
//  "prestatus":"branch/shape/consec/fail;..."}
// All numbers are unsigned decimal; strings are JSON-escaped. The
// parser below is strict (stdlib only, hand-rolled): duplicate keys,
// trailing garbage, negative/float/overflowing numbers, unknown
// state/mode names, and truncated input are all rejected.

namespace {

void AppendEscaped(std::string& out, std::string_view text) {
	static constexpr char kHex[] = "0123456789abcdef";
	out.push_back('"');
	for (const char ch : text) {
		const auto c = static_cast<unsigned char>(ch);
		switch (c) {
			case '"': out += "\\\""; break;
			case '\\': out += "\\\\"; break;
			case '\b': out += "\\b"; break;
			case '\f': out += "\\f"; break;
			case '\n': out += "\\n"; break;
			case '\r': out += "\\r"; break;
			case '\t': out += "\\t"; break;
			default:
				if (c < 0x20) {
					out += "\\u00";
					out.push_back(kHex[c >> 4]);
					out.push_back(kHex[c & 0xF]);
				} else {
					out.push_back(ch);
				}
				break;
		}
	}
	out.push_back('"');
}

void AppendFieldStr(std::string& out, bool first, const char* key, std::string_view value) {
	if (!first) {
		out.push_back(',');
	}
	AppendEscaped(out, key);
	out.push_back(':');
	AppendEscaped(out, value);
}

void AppendFieldNum(std::string& out, bool first, const char* key, uint64_t value) {
	if (!first) {
		out.push_back(',');
	}
	AppendEscaped(out, key);
	out.push_back(':');
	out += std::to_string(value);
}

struct JsonValue {
	enum class Type { String, Number, Bool } type = Type::String;
	std::string str;
	uint64_t    num = 0;
	bool        boolean = false;
};

struct FlatParser {
	std::string_view text;
	size_t           pos = 0;
	std::string*     error = nullptr;

	bool Fail(const char* what) {
		if (error != nullptr) {
			*error = std::string(what) + " at offset " + std::to_string(pos);
		}
		return false;
	}

	void SkipWs() {
		while (pos < text.size() && (text[pos] == ' ' || text[pos] == '\t' || text[pos] == '\r' || text[pos] == '\n')) {
			++pos;
		}
	}

	bool Consume(char c) {
		SkipWs();
		if (pos < text.size() && text[pos] == c) {
			++pos;
			return true;
		}
		return false;
	}

	bool ParseString(std::string& out) {
		SkipWs();
		if (pos >= text.size() || text[pos] != '"') {
			return Fail("expected string");
		}
		++pos;
		out.clear();
		while (pos < text.size()) {
			const char c = text[pos++];
			if (c == '"') {
				return true;
			}
			if (c == '\\') {
				if (pos >= text.size()) {
					return Fail("truncated escape");
				}
				const char e = text[pos++];
				switch (e) {
					case '"': out.push_back('"'); break;
					case '\\': out.push_back('\\'); break;
					case '/': out.push_back('/'); break;
					case 'b': out.push_back('\b'); break;
					case 'f': out.push_back('\f'); break;
					case 'n': out.push_back('\n'); break;
					case 'r': out.push_back('\r'); break;
					case 't': out.push_back('\t'); break;
					case 'u': {
						if (pos + 4 > text.size()) {
							return Fail("truncated unicode escape");
						}
						uint32_t cp = 0;
						for (int i = 0; i < 4; ++i) {
							const char h = text[pos++];
							cp <<= 4;
							if (h >= '0' && h <= '9') { cp |= static_cast<uint32_t>(h - '0'); }
							else if (h >= 'a' && h <= 'f') { cp |= static_cast<uint32_t>(h - 'a' + 10); }
							else if (h >= 'A' && h <= 'F') { cp |= static_cast<uint32_t>(h - 'A' + 10); }
							else { return Fail("bad unicode escape"); }
						}
						if (cp > 0x7F) {
							return Fail("unsupported unicode escape (writer emits \\u00XX only)");
						}
						out.push_back(static_cast<char>(cp));
						break;
					}
					default: return Fail("bad escape");
				}
				continue;
			}
			if (static_cast<unsigned char>(c) < 0x20) {
				return Fail("control character in string");
			}
			out.push_back(c);
		}
		return Fail("unterminated string");
	}

	bool ParseNumber(uint64_t& out) {
		SkipWs();
		if (pos >= text.size() || !std::isdigit(static_cast<unsigned char>(text[pos]))) {
			return Fail("expected unsigned number");
		}
		uint64_t value = 0;
		while (pos < text.size() && std::isdigit(static_cast<unsigned char>(text[pos]))) {
			const uint64_t digit = static_cast<uint64_t>(text[pos++] - '0');
			if (value > (std::numeric_limits<uint64_t>::max() - digit) / 10) {
				return Fail("number overflow");
			}
			value = value * 10 + digit;
		}
		if (pos < text.size() && (text[pos] == '.' || text[pos] == 'e' || text[pos] == 'E' || text[pos] == '-' ||
		                          text[pos] == '+')) {
			return Fail("non-integer number rejected");
		}
		out = value;
		return true;
	}

	bool ParseValue(JsonValue& out) {
		SkipWs();
		if (pos >= text.size()) {
			return Fail("truncated value");
		}
		if (text[pos] == '"') {
			out.type = JsonValue::Type::String;
			return ParseString(out.str);
		}
		if (text.substr(pos, 4) == "true") {
			out.type = JsonValue::Type::Bool;
			out.boolean = true;
			pos += 4;
			return true;
		}
		if (text.substr(pos, 5) == "false") {
			out.type = JsonValue::Type::Bool;
			out.boolean = false;
			pos += 5;
			return true;
		}
		if (std::isdigit(static_cast<unsigned char>(text[pos]))) {
			out.type = JsonValue::Type::Number;
			return ParseNumber(out.num);
		}
		return Fail("unsupported value");
	}

	bool ParseObject(std::vector<std::pair<std::string, JsonValue>>& fields) {
		if (!Consume('{')) {
			return Fail("expected '{'");
		}
		if (Consume('}')) {
			return true;
		}
		while (true) {
			std::string key;
			if (!ParseString(key)) {
				return false;
			}
			for (const auto& f : fields) {
				if (f.first == key) {
					return Fail("duplicate key");
				}
			}
			if (!Consume(':')) {
				return Fail("expected ':'");
			}
			JsonValue value;
			if (!ParseValue(value)) {
				return false;
			}
			fields.emplace_back(std::move(key), std::move(value));
			if (Consume(',')) {
				continue;
			}
			if (Consume('}')) {
				return true;
			}
			return Fail("expected ',' or '}'");
		}
	}

	bool AtEnd() {
		SkipWs();
		return pos >= text.size();
	}
};

const JsonValue* FindField(const std::vector<std::pair<std::string, JsonValue>>& fields, const char* key) {
	for (const auto& f : fields) {
		if (f.first == key) {
			return &f.second;
		}
	}
	return nullptr;
}

bool GetString(const std::vector<std::pair<std::string, JsonValue>>& fields, const char* key, std::string& out,
               std::string* error) {
	const JsonValue* v = FindField(fields, key);
	if (v == nullptr || v->type != JsonValue::Type::String) {
		if (error != nullptr) { *error = std::string("missing/non-string field: ") + key; }
		return false;
	}
	out = v->str;
	return true;
}

bool GetNumber(const std::vector<std::pair<std::string, JsonValue>>& fields, const char* key, uint64_t& out,
               std::string* error) {
	const JsonValue* v = FindField(fields, key);
	if (v == nullptr || v->type != JsonValue::Type::Number) {
		if (error != nullptr) { *error = std::string("missing/non-number field: ") + key; }
		return false;
	}
	out = v->num;
	return true;
}

bool GetU32(const std::vector<std::pair<std::string, JsonValue>>& fields, const char* key, uint32_t& out,
            std::string* error) {
	uint64_t v = 0;
	if (!GetNumber(fields, key, v, error)) {
		return false;
	}
	if (v > std::numeric_limits<uint32_t>::max()) {
		if (error != nullptr) { *error = std::string("field out of u32 range: ") + key; }
		return false;
	}
	out = static_cast<uint32_t>(v);
	return true;
}

bool GetBool(const std::vector<std::pair<std::string, JsonValue>>& fields, const char* key, bool& out,
             std::string* error) {
	const JsonValue* v = FindField(fields, key);
	if (v == nullptr || v->type != JsonValue::Type::Bool) {
		if (error != nullptr) { *error = std::string("missing/non-bool field: ") + key; }
		return false;
	}
	out = v->boolean;
	return true;
}

bool ParseU64Strict(std::string_view token, uint64_t& out) {
	if (token.empty()) {
		return false;
	}
	uint64_t value = 0;
	for (const char c : token) {
		if (!std::isdigit(static_cast<unsigned char>(c))) {
			return false;
		}
		const uint64_t digit = static_cast<uint64_t>(c - '0');
		if (value > (std::numeric_limits<uint64_t>::max() - digit) / 10) {
			return false;
		}
		value = value * 10 + digit;
	}
	out = value;
	return true;
}

bool ParsePrestatusField(std::string_view text, std::vector<ShapePrestatusEvidence>& out, std::string* error) {
	out.clear();
	if (text.empty()) {
		return true;
	}
	size_t begin = 0;
	while (begin < text.size()) {
		const size_t semi = text.find(';', begin);
		const std::string_view entry =
		    text.substr(begin, semi == std::string_view::npos ? std::string_view::npos : semi - begin);
		uint64_t parts[4] = {0, 0, 0, 0};
		size_t   part_begin = 0;
		int      part_index = 0;
		bool     ok = true;
		while (ok) {
			const size_t slash = entry.find('/', part_begin);
			const std::string_view tok =
			    entry.substr(part_begin, slash == std::string_view::npos ? std::string_view::npos : slash - part_begin);
			if (part_index >= 4 || !ParseU64Strict(tok, parts[part_index])) {
				ok = false;
				break;
			}
			++part_index;
			if (slash == std::string_view::npos) {
				break;
			}
			part_begin = slash + 1;
		}
		if (!ok || part_index != 4 || parts[0] > std::numeric_limits<uint32_t>::max() ||
		    parts[1] > std::numeric_limits<uint32_t>::max()) {
			if (error != nullptr) { *error = "malformed prestatus entry"; }
			return false;
		}
		const ShapePrestatusEvidence ev{static_cast<uint32_t>(parts[0]), static_cast<uint32_t>(parts[1]), parts[2],
		                                parts[3]};
		for (const auto& existing : out) {
			if (existing.branch == ev.branch && existing.shape_key == ev.shape_key) {
				if (error != nullptr) { *error = "duplicate prestatus entry"; }
				return false;
			}
		}
		out.push_back(ev);
		if (semi == std::string_view::npos) {
			break;
		}
		begin = semi + 1;
		if (begin >= text.size()) {
			if (error != nullptr) { *error = "trailing ';' in prestatus field"; }
			return false;
		}
	}
	return true;
}

std::string EncodePrestatusField(const std::vector<ShapePrestatusEvidence>& entries) {
	std::vector<ShapePrestatusEvidence> sorted = entries;
	std::sort(sorted.begin(), sorted.end(), [](const ShapePrestatusEvidence& a, const ShapePrestatusEvidence& b) {
		return a.branch != b.branch ? a.branch < b.branch : a.shape_key < b.shape_key;
	});
	std::string out;
	bool        first = true;
	for (const auto& e : sorted) {
		if (!first) {
			out.push_back(';');
		}
		first = false;
		out += std::to_string(e.branch);
		out.push_back('/');
		out += std::to_string(e.shape_key);
		out.push_back('/');
		out += std::to_string(e.consec_ok);
		out.push_back('/');
		out += std::to_string(e.fail_count);
	}
	return out;
}

} // namespace

std::string ActivationRecord::Serialize() const {
	std::string out;
	out.reserve(512);
	out.push_back('{');
	bool first = true;
	auto num = [&](const char* key, uint64_t value) {
		AppendFieldNum(out, first, key, value);
		first = false;
	};
	auto str = [&](const char* key, std::string_view value) {
		AppendFieldStr(out, first, key, value);
		first = false;
	};
	num("schema_version", 1);
	str("exec_scheme", identity_.executable.scheme);
	num("exec_masked_hash", identity_.executable.masked_hash);
	num("exec_masked_size", identity_.executable.masked_size_bytes);
	str("impl_id", identity_.implementation.impl_id);
	num("impl_version", identity_.implementation.impl_version);
	str("impl_digest", identity_.implementation.impl_digest);
	num("shader_hash", identity_.shape.shader_hash);
	num("branch", identity_.shape.branch);
	num("shape_key", identity_.shape.shape_key);
	str("shape_detail", identity_.shape.shape_detail);
	num("device_vendor_id", identity_.device.vendor_id);
	num("device_id", identity_.device.device_id);
	str("device_name", identity_.device.device_name);
	str("driver_string", identity_.device.driver_string);
	num("device_subgroup_size", identity_.device.subgroup_size);
	str("evidence_mode", EvidenceModeName(mode_));
	str("state", ActivationStateName(state_));
	num("validated_min", thresholds_.validated_min);
	num("compared_min", thresholds_.compared_min);
	num("artifact_min", thresholds_.artifact_min);
	num("prestatus_k", thresholds_.prestatus_k);
	out.push_back(',');
	AppendEscaped(out, "prestatus_gate_enabled");
	out.push_back(':');
	out += thresholds_.prestatus_gate_enabled ? "true" : "false";
	first = false;
	num("validated", validated_);
	num("validated_mismatch", validated_mismatch_);
	num("shadow_compared_ok", shadow_compared_ok_);
	num("shadow_artifact", shadow_artifact_);
	num("shadow_real_mismatched", shadow_real_mismatched_);
	num("created_tick", created_tick_);
	num("updated_tick", updated_tick_);
	num("validated_tick", validated_tick_);
	num("activated_tick", activated_tick_);
	num("revoked_tick", revoked_tick_);
	str("revoke_reason", revoke_reason_);
	str("prestatus", EncodePrestatusField(prestatus_));
	out.push_back('}');
	return out;
}

bool ActivationRecord::Deserialize(std::string_view line, ActivationRecord& out, std::string* error) {
	FlatParser parser{line, 0, error};
	std::vector<std::pair<std::string, JsonValue>> fields;
	if (!parser.ParseObject(fields) || !parser.AtEnd()) {
		if (error != nullptr && error->empty()) {
			*error = "trailing garbage after record";
		}
		return false;
	}
	uint64_t schema_version = 0;
	if (!GetNumber(fields, "schema_version", schema_version, error) || schema_version != 1) {
		if (error != nullptr && schema_version != 1) { *error = "unsupported schema_version"; }
		return false;
	}
	ActivationRecord rec;
	auto fail = [&](const char* what) {
		if (error != nullptr) { *error = what; }
		return false;
	};
	std::string state_text;
	std::string mode_text;
	std::string prestatus_text;
	if (!GetString(fields, "exec_scheme", rec.identity_.executable.scheme, error) ||
	    !GetNumber(fields, "exec_masked_hash", rec.identity_.executable.masked_hash, error) ||
	    !GetNumber(fields, "exec_masked_size", rec.identity_.executable.masked_size_bytes, error) ||
	    !GetString(fields, "impl_id", rec.identity_.implementation.impl_id, error) ||
	    !GetU32(fields, "impl_version", rec.identity_.implementation.impl_version, error) ||
	    !GetString(fields, "impl_digest", rec.identity_.implementation.impl_digest, error) ||
	    !GetNumber(fields, "shader_hash", rec.identity_.shape.shader_hash, error) ||
	    !GetU32(fields, "branch", rec.identity_.shape.branch, error) ||
	    !GetU32(fields, "shape_key", rec.identity_.shape.shape_key, error) ||
	    !GetString(fields, "shape_detail", rec.identity_.shape.shape_detail, error) ||
	    !GetU32(fields, "device_vendor_id", rec.identity_.device.vendor_id, error) ||
	    !GetU32(fields, "device_id", rec.identity_.device.device_id, error) ||
	    !GetString(fields, "device_name", rec.identity_.device.device_name, error) ||
	    !GetString(fields, "driver_string", rec.identity_.device.driver_string, error) ||
	    !GetU32(fields, "device_subgroup_size", rec.identity_.device.subgroup_size, error) ||
	    !GetString(fields, "evidence_mode", mode_text, error) || !GetString(fields, "state", state_text, error) ||
	    !GetNumber(fields, "validated_min", rec.thresholds_.validated_min, error) ||
	    !GetNumber(fields, "compared_min", rec.thresholds_.compared_min, error) ||
	    !GetNumber(fields, "artifact_min", rec.thresholds_.artifact_min, error) ||
	    !GetNumber(fields, "prestatus_k", rec.thresholds_.prestatus_k, error)) {
		return false;
	}
	// prestatus_gate_enabled: accept the JSON bool the schema documents.
	{
		const JsonValue* v = FindField(fields, "prestatus_gate_enabled");
		if (v != nullptr && v->type == JsonValue::Type::Bool) {
			rec.thresholds_.prestatus_gate_enabled = v->boolean;
		} else {
			return fail("missing/non-bool field: prestatus_gate_enabled");
		}
	}
	if (!ParseEvidenceMode(mode_text, &rec.mode_)) {
		return fail("unknown evidence_mode");
	}
	if (!ParseActivationState(state_text, &rec.state_)) {
		return fail("unknown state");
	}
	if (!GetNumber(fields, "validated", rec.validated_, error) ||
	    !GetNumber(fields, "validated_mismatch", rec.validated_mismatch_, error) ||
	    !GetNumber(fields, "shadow_compared_ok", rec.shadow_compared_ok_, error) ||
	    !GetNumber(fields, "shadow_artifact", rec.shadow_artifact_, error) ||
	    !GetNumber(fields, "shadow_real_mismatched", rec.shadow_real_mismatched_, error) ||
	    !GetNumber(fields, "created_tick", rec.created_tick_, error) ||
	    !GetNumber(fields, "updated_tick", rec.updated_tick_, error) ||
	    !GetNumber(fields, "validated_tick", rec.validated_tick_, error) ||
	    !GetNumber(fields, "activated_tick", rec.activated_tick_, error) ||
	    !GetNumber(fields, "revoked_tick", rec.revoked_tick_, error) ||
	    !GetString(fields, "revoke_reason", rec.revoke_reason_, error) ||
	    !GetString(fields, "prestatus", prestatus_text, error)) {
		return false;
	}
	if (!ParsePrestatusField(prestatus_text, rec.prestatus_, error)) {
		return false;
	}
	// Consistency: a Validated/Active record cannot carry mismatches --
	// such a line is corrupted (or hand-edited) and must fail closed.
	if ((rec.state_ == ActivationState::Validated || rec.state_ == ActivationState::Active) &&
	    (rec.validated_mismatch_ != 0 || rec.shadow_real_mismatched_ != 0)) {
		return fail("inconsistent record: Validated/Active with mismatches");
	}
	out = std::move(rec);
	return true;
}

std::string SerializeActivationRecords(const std::vector<ActivationRecord>& records) {
	std::string out;
	for (const auto& r : records) {
		out += r.Serialize();
		out.push_back('\n');
	}
	return out;
}

bool ParseActivationRecords(std::string_view text, std::vector<ActivationRecord>& out, std::string* error) {
	std::vector<ActivationRecord> parsed;
	size_t                        begin = 0;
	while (begin < text.size()) {
		size_t end = text.find('\n', begin);
		if (end == std::string_view::npos) {
			end = text.size();
		}
		std::string_view line = text.substr(begin, end - begin);
		// Skip blank lines (including a trailing newline's empty tail).
		bool blank = true;
		for (const char c : line) {
			if (c != ' ' && c != '\t' && c != '\r') {
				blank = false;
				break;
			}
		}
		if (!blank) {
			ActivationRecord rec;
			if (!ActivationRecord::Deserialize(line, rec, error)) {
				return false;
			}
			parsed.push_back(std::move(rec));
		}
		begin = end + 1;
	}
	out = std::move(parsed);
	return true;
}

// ---- Routing (PREFIX-ACT3 truth table) ----

RoutingDecision DecideDispatchRoute(const RoutingInput& input) {
	RoutingDecision d;
	d.sampled_by_stride = input.shadow_enabled && input.sample_stride > 0 &&
	                      (input.dispatch_index % input.sample_stride == 0);
	const bool validated_gate = input.replace_enabled && input.evidence_mode == EvidenceMode::Validated &&
	                            input.validated >= input.validated_min && input.validated_mismatch == 0;
	d.gate_open_at_entry = !input.identity_rejected &&
	                       ((validated_gate) || (input.replace_enabled && input.record_active));
	d.sampled_shadow    = d.sampled_by_stride && !d.gate_open_at_entry;
	d.replace_candidate = input.replace_enabled && (!d.sampled_shadow || d.gate_open_at_entry);

	// Evidence arm (renderCompute.cpp:4476-4502), mode-specific bar plus
	// the common 0-real-mismatch conjunct. An Active record satisfies
	// the bar as a whole. Identity-rejected inputs always fail here.
	bool mode_ok = false;
	if (!input.identity_rejected) {
		switch (input.evidence_mode) {
			case EvidenceMode::Strict:
				mode_ok = input.shadow_compared_ok >= input.compared_min;
				break;
			case EvidenceMode::ArtifactTolerant:
				mode_ok = input.shadow_compared_ok >= input.compared_min &&
				          input.shadow_artifact >= input.artifact_min;
				break;
			case EvidenceMode::Validated:
				mode_ok = input.validated >= input.validated_min && input.validated_mismatch == 0;
				break;
		}
		if (input.record_active) {
			mode_ok = true;
		}
	}
	d.evidence_gate_passed = mode_ok && input.shadow_real_mismatched == 0 && !input.identity_rejected;

	// Prestatus arm (renderCompute.cpp:4520-4542). Disabled gate passes.
	d.prestatus_gate_passed = !input.prestatus_gate_enabled || input.prestatus_consec_ok >= input.prestatus_k;

	if (d.sampled_shadow) {
		d.route  = DispatchRoute::Shadow;
		d.reason = "sampled-shadow";
		return d;
	}
	if (d.replace_candidate) {
		if (!d.evidence_gate_passed) {
			d.route  = DispatchRoute::Guest;
			d.reason = input.identity_rejected ? "identity-rejected" : "evidence-gate";
			return d;
		}
		if (!d.prestatus_gate_passed) {
			d.route  = DispatchRoute::Guest;
			d.reason = "prestatus-gate";
			return d;
		}
		d.route  = DispatchRoute::Replace;
		d.reason = d.gate_open_at_entry ? "replace-gate-open" : "replace-evidence";
		return d;
	}
	d.route  = DispatchRoute::Guest;
	d.reason = "guest";
	return d;
}

RoutingInput RoutingInputFromRecord(const ActivationRecord& record, const ActivationIdentity& candidate,
                                    bool shadow_enabled, bool replace_enabled, uint64_t sample_stride,
                                    uint64_t dispatch_index) {
	RoutingInput in;
	in.shadow_enabled  = shadow_enabled;
	in.replace_enabled = replace_enabled;
	in.sample_stride   = sample_stride;
	in.dispatch_index  = dispatch_index;
	in.evidence_mode   = record.evidence_mode();
	in.validated_min   = record.thresholds().validated_min;
	in.compared_min    = record.thresholds().compared_min;
	in.artifact_min    = record.thresholds().artifact_min;
	in.prestatus_k     = record.thresholds().prestatus_k;
	in.prestatus_gate_enabled = record.thresholds().prestatus_gate_enabled;
	in.prestatus_consec_ok =
	    record.PrestatusConsecOk(candidate.shape.branch, candidate.shape.shape_key);

	const IdentityMismatch mismatch = CompareIdentity(record.identity(), candidate);
	if (mismatch != IdentityMismatch::None) {
		in.identity_rejected = true;
		return in;
	}
	in.identity_rejected = false;
	in.record_active     = record.state() == ActivationState::Active;
	in.validated         = record.validated();
	in.validated_mismatch = record.validated_mismatch();
	in.shadow_compared_ok = record.shadow_compared_ok();
	in.shadow_artifact    = record.shadow_artifact();
	in.shadow_real_mismatched = record.shadow_real_mismatched();
	if (record.state() == ActivationState::Revoked) {
		// A revoked record can never route to Replace. Zeroing the
		// positive validated evidence (real mismatches are left in
		// place and also fail the arm) makes the failure explicit even
		// for a hand-edited record line with stale positives.
		in.validated = 0;
		in.record_active = false;
	}
	return in;
}

} // namespace Libs::Graphics::NativeBackend::Activation

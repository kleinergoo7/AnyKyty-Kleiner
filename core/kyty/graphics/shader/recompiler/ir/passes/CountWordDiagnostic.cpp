#include "graphics/shader/recompiler/ir/passes/CountWordDiagnostic.h"

#include <algorithm>
#include <cstdlib>
#include <iterator>
#include <unordered_set>
#include <vector>

#include <fmt/format.h>

namespace Libs::Graphics::ShaderRecompiler::IR {
namespace {

size_t BlockAt(const Program& program, const Block* block) {
	return static_cast<size_t>(std::ranges::find(program.blocks, block) - program.blocks.begin());
}

bool InsideLoop(const Program& program, const Block* block, size_t first, size_t last) {
	if (block == nullptr || std::ranges::find(program.blocks, block) == program.blocks.end()) return false;
	const auto at = BlockAt(program, block);
	return at >= first && at <= last;
}

// Only follow value-preserving plumbing. The count loop's bound is
// SubgroupUMax -> Select -> ShiftRight -> Select -> CompositeExtract ->
// ImageRead, so this reaches the texel read that produces the range word.
bool Transparent(ValueOpcode opcode) {
	switch (opcode) {
		case ValueOpcode::SelectU32:
		case ValueOpcode::UMin32:
		case ValueOpcode::UMax32:
		case ValueOpcode::SubgroupUMinU32:
		case ValueOpcode::SubgroupUMaxU32:
		case ValueOpcode::BitwiseAnd32:
		case ValueOpcode::BitwiseOr32:
		case ValueOpcode::ShiftRightLogical32:
		case ValueOpcode::ShiftLeftLogical32:
		case ValueOpcode::CompositeExtractU32x2:
		case ValueOpcode::CompositeExtractU32x3:
		case ValueOpcode::CompositeExtractU32x4:
		case ValueOpcode::ReadFirstLane:
		case ValueOpcode::ReadLane:
		case ValueOpcode::DppMoveU32:
		case ValueOpcode::DppUpdateU32:
		case ValueOpcode::ConvertU32U16:
		case ValueOpcode::ConvertU16U32:
		case ValueOpcode::BitCastU32F32:
		case ValueOpcode::BitCastF32U32: return true;
		default: return false;
	}
}

const Inst* FindImageReadSource(Value value) {
	std::vector<Value>       pending {value};
	std::unordered_set<const Inst*> visited;
	for (size_t steps = 0; !pending.empty() && steps < 256; ++steps) {
		const auto current = pending.back().Resolve();
		pending.pop_back();
		const auto* inst = current.TryInstruction();
		if (inst == nullptr || !visited.insert(inst).second) continue;
		if (inst->GetOpcode() == ValueOpcode::ImageRead) return inst;
		if (!Transparent(inst->GetOpcode())) continue;
		for (size_t index = 0; index < inst->NumArgs(); ++index) {
			const auto arg = inst->Arg(index).Resolve();
			if (arg.TryInstruction() != nullptr) pending.push_back(arg);
		}
	}
	return nullptr;
}

} // namespace

bool CountWordDiagnosticsRequested() {
	static const bool requested = [] {
		const char* value = std::getenv("KYTY_DIAG_COUNT_WORD");
		return value != nullptr && value[0] != '\0' && value[0] != '0';
	}();
	return requested;
}

CountWordDiagnostics InstrumentCountWordDiagnostics(Program& program, bool observe) {
	CountWordDiagnostics diagnostics;
	// Validation is always applied to count-image loops; observation marks are
	// only emitted when the diagnostic env is set.

	struct Pending {
		Block*  placement = nullptr;
		Inst*   comparison = nullptr;
		Value   bound;
		Value   start;
		CountWordSite site;
	};
	std::vector<Pending> pending;

	for (auto* header: program.blocks) {
		const auto& term = header->terminator;
		if (!term.loop_header || term.continue_block == nullptr || term.merge_block == nullptr) continue;
		const auto first = BlockAt(program, header);
		const auto last  = BlockAt(program, term.continue_block);
		if (first >= program.blocks.size() || last >= program.blocks.size() || last <= first) continue;

		std::unordered_set<const Inst*> visited;
		for (size_t at = first; at <= last; ++at) {
			for (auto& inst: *program.blocks[at]) {
				Value induction;
				Value bound;
				switch (inst.GetOpcode()) {
					case ValueOpcode::ULessThanEqual32:
					case ValueOpcode::SLessThanEqual32:
						induction = inst.Arg(0);
						bound     = inst.Arg(1);
						break;
					case ValueOpcode::UGreaterThanEqual32:
					case ValueOpcode::SGreaterThanEqual32:
						induction = inst.Arg(1);
						bound     = inst.Arg(0);
						break;
					default: continue;
				}
				const auto* phi = induction.Resolve().TryInstruction();
				if (phi == nullptr || phi->GetOpcode() != ValueOpcode::Phi || phi->Parent() != header) continue;
				if (!visited.insert(phi).second) continue;

				Value  start;
				Block* start_block = nullptr;
				for (size_t index = 0; index < phi->NumPhiBlocks(); ++index) {
					auto* pred = phi->PhiBlock(index);
					if (pred == nullptr || std::ranges::find(program.blocks, pred) == program.blocks.end()) continue;
					// The entry operand comes from a block before the header; the back
					// edge can sit after continue_block (a synthetic latch successor),
					// so `inside [first,last]` alone would misclassify it.
					if (BlockAt(program, pred) >= first) continue;
					start       = phi->Arg(index);
					start_block = pred;
					break;
				}
				if (start.IsEmpty()) continue;

				const auto* bound_inst = bound.Resolve().TryInstruction();
				if (bound_inst != nullptr && InsideLoop(program, bound_inst->Parent(), first, last)) continue;
				// The phi's non-loop predecessor is the preheader: both the bound and
				// the start reach the header through it, so the observation runs once
				// per invocation instead of once per iteration.
				Block* placement = start_block;
				if (placement == nullptr || InsideLoop(program, placement, first, last)) continue;

				// Record where the bound came from, if it is still traceable to an
				// image read after the earlier IR passes.
				CountWordSite site;
				site.block            = placement->id;
				site.comparison_block = program.blocks[at]->id;
				const auto* source    = FindImageReadSource(bound);
				if (source == nullptr) source = FindImageReadSource(start);
				if (source != nullptr && source->Flags<MemoryFlags>().index < program.memory_info.size()) {
					const auto flags   = source->Flags<MemoryFlags>();
					const auto& memory = program.memory_info[flags.index];
					site.source_pc     = flags.pc;
					site.resource      = memory.resource;
					site.traced_image  = memory.kind == ResourceKind::Image;
					if (memory.resource < program.info.images.size()) {
						const auto& image   = program.info.images[memory.resource];
						site.descriptor_index = image.descriptor_index;
						site.first_use_pc     = image.first_use_pc;
						site.dimension        = static_cast<uint32_t>(image.dimension);
						site.format           = static_cast<uint32_t>(image.conversion_format);
					}
				}
				if (bound_inst != nullptr) site.bound_pc = bound_inst->Parent()->start_pc;

				// Only count-shaped loops: the bound either traces back to an image
				// texel or is an unsigned max reduction. This keeps unrelated `<=`
				// comparisons in the same shader out of the observation.
				const bool max_like = bound_inst != nullptr &&
				                      (bound_inst->GetOpcode() == ValueOpcode::SubgroupUMaxU32 ||
				                       bound_inst->GetOpcode() == ValueOpcode::UMax32);
				if (!site.traced_image && !max_like) continue;
				pending.push_back({placement, &inst, bound, start, site});
			}
		}
	}

	for (auto& entry: pending) {
		// The producer clamps both halves to <= 11, so a range word outside
		// [0, 11] is invalid data (stale/aliased/misread), not a legitimate
		// bound. Keep the guest's condition, but AND it with the validity of
		// the observed start/bound. A valid range is unchanged; an invalid one
		// exits the loop instead of running 65,536 times. This is data
		// validation, not an iteration cap.
		if (entry.bound.GetType() == Type::U32 && entry.start.GetType() == Type::U32) {
			auto& preheader = *entry.placement;
			const auto bound_ok = Value(&preheader.AppendNewInst(
			    ValueOpcode::ULessThanEqual32, {entry.bound, Value(CountWordMaxPlane)}));
			const auto start_ok = Value(&preheader.AppendNewInst(
			    ValueOpcode::ULessThanEqual32, {entry.start, Value(CountWordMaxPlane)}));
			const auto valid = Value(&preheader.AppendNewInst(
			    ValueOpcode::LogicalAnd, {bound_ok, start_ok}));
			auto& block = *entry.comparison->Parent();
			auto  at    = std::ranges::find_if(block, [&](const Inst& inst) { return &inst == entry.comparison; });
			if (at != block.end()) {
				auto& guarded = *block.PrependNewInst(
				    std::next(at), ValueOpcode::LogicalAnd, {Value(entry.comparison), valid});
				std::vector<Use> uses(entry.comparison->Uses().begin(), entry.comparison->Uses().end());
				for (const auto& use: uses) {
					if (use.user != &guarded) use.user->SetArg(use.operand, Value(&guarded));
				}
				// Block conditions are not instruction operands, so they are not
				// in the comparison's use list.
				for (auto* candidate: program.blocks) {
					if (candidate->condition == Value(entry.comparison)) candidate->condition = Value(&guarded);
					if (candidate->indirect_target == Value(entry.comparison)) {
						candidate->indirect_target = Value(&guarded);
					}
				}
				entry.site.validated = true;
				++diagnostics.validated_sites;
			}
		}
		if (observe) {
			entry.placement->AppendNewInst(ValueOpcode::CountWordMark, {entry.bound, entry.start});
			++diagnostics.sites;
			diagnostics.details.push_back(entry.site);
		}
	}
	program.count_word_diagnostics = diagnostics.sites;
	return diagnostics;
}

const char* CountWordHackName() {
	return "count-word diagnostic at a consumer loop";
}

std::string FormatCountWordDetail(uint32_t word, uint32_t not_start, uint32_t limit) {
	const uint32_t high       = word >> 16u;
	const uint32_t low        = word & 0xffffu;
	const uint32_t start      = (~not_start) & 0xffffu;
	const uint64_t iterations = high >= start ? uint64_t {high} - start + 1u : 0u;
	// (high = 0, low = 0xffff) is the reduction's no-active-range state, not a
	// malformed texel.
	const bool empty   = high == 0u && low == 0xffffu;
	const bool invalid = !empty && !CountWordRangeValid(low, high);
	return fmt::format("count range word=0x{:08x} low16={} high16={} start={} bound={} iterations={} limit={}{}",
	                   word, low, high, start, high, iterations, limit,
	                   empty     ? " (no active range lane)"
	                   : invalid ? " INVALID (a correct producer clamps both halves to <=11)"
	                             : "");
}

} // namespace Libs::Graphics::ShaderRecompiler::IR

#include "graphics/shader/recompiler/ir/passes/CountWordDiagnostic.h"

#include <cstdio>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace {

using namespace Libs::Graphics::ShaderRecompiler;
using namespace IR;
using Op = ValueOpcode;

void Link(Block& from, Block& to) {
	from.terminator.kind       = CFG::TerminatorKind::Branch;
	from.terminator.true_block = &to;
	from.AddBranch(&to);
}

// The count loop's shape: a header phi compared with `induction <= bound`, a
// latch that increments it, and the start/bound values defined in the entry.
struct Fixture {
	Program program;
	Value   start;
	Value   bound;
	Inst*   compare = nullptr;
	Inst*   phi     = nullptr;
};

Fixture MakeProgram() {
	Fixture fixture;
	auto& program = fixture.program;
	for (uint32_t id = 0; id < 5; ++id) {
		auto& block = *program.block_storage.emplace_back(std::make_unique<Block>());
		block.id    = id;
		program.blocks.push_back(&block);
	}
	auto& entry  = *program.blocks[0];
	auto& header = *program.blocks[1];
	auto& test   = *program.blocks[2];
	auto& latch  = *program.blocks[3];
	auto& merge  = *program.blocks[4];

	fixture.start = Value(&entry.AppendNewInst(Op::GetUserData, {Value(static_cast<ScalarReg>(0u))}));
	// The real count loop's bound is a SubgroupUMax of the high half; keep the
	// same shape so the count-loop filter accepts this fixture.
	const auto raw_bound = Value(&entry.AppendNewInst(Op::GetUserData, {Value(static_cast<ScalarReg>(1u))}));
	fixture.bound         = Value(&entry.AppendNewInst(Op::SubgroupUMaxU32, {raw_bound}));

	Link(entry, header);
	Link(header, test);
	Link(latch, header);
	header.terminator.loop_header    = true;
	header.terminator.merge_block    = &merge;
	header.terminator.continue_block = &latch;

	auto& phi = header.AppendNewInst(Op::Phi, {}, static_cast<uint64_t>(Type::U32));
	phi.AddPhiOperand(&entry, fixture.start);
	fixture.phi = &phi;

	auto& compare = test.AppendNewInst(Op::ULessThanEqual32, {Value(&phi), fixture.bound});
	fixture.compare = &compare;
	test.terminator.kind        = CFG::TerminatorKind::ConditionalBranch;
	test.terminator.true_block  = &latch;
	test.terminator.false_block = &merge;
	test.condition              = Value(&compare);
	test.AddBranch(&latch);
	test.AddBranch(&merge);

	const auto next = Value(&latch.AppendNewInst(Op::IAdd32, {Value(&phi), Value(1u)}));
	phi.AddPhiOperand(&latch, next);
	merge.AppendNewInst(Op::ReferenceU32, {Value(&next)});
	return fixture;
}

const Inst* FindMark(const Program& program) {
	for (const auto* block: program.blocks) {
		for (const auto& inst: *block) {
			if (inst.GetOpcode() == Op::CountWordMark) return &inst;
		}
	}
	return nullptr;
}

int failures = 0;

void Check(bool condition, const char* what) {
	if (condition) return;
	if (++failures <= 16) std::printf("count-word-diagnostic: FAILED, %s\n", what);
}

} // namespace

bool TestCountWordDiagnostic() {
	using IR::FormatCountWordDetail;

	const auto valid = FormatCountWordDetail(0x000b0000u, ~uint32_t {0}, 16384u);
	Check(valid.find("word=0x000b0000") != std::string::npos, "formatting keeps the raw word");
	Check(valid.find("low16=0") != std::string::npos && valid.find("high16=11") != std::string::npos,
	      "formatting splits the two halves");
	Check(valid.find("iterations=12") != std::string::npos, "formatting derives the iteration count");
	Check(valid.find("INVALID") == std::string::npos, "a <=11 range word is not labelled invalid");

	const auto invalid = FormatCountWordDetail(0x40000000u, ~uint32_t {0}, 16384u);
	Check(invalid.find("high16=16384") != std::string::npos, "formatting reports the invalid high half");
	Check(invalid.find("iterations=16385") != std::string::npos, "formatting reports the invalid iteration count");
	Check(invalid.find("INVALID") != std::string::npos, "a >11 range word is labelled invalid");
	Check(!IR::CountWordMarkObserved(0u), "a zero start dword is not an observed mark");
	Check(IR::CountWordMarkObserved(0xffff0000u), "a written ~start dword is an observed mark");
	Check(IR::CountWordMarkObserved(0xffffffffu), "~0 marks a start of zero as observed");
	Check(IR::CountWordRangeValid(0u, 11u) && IR::CountWordRangeValid(11u, 0u),
	      "the producer's <=11 range is accepted");
	Check(!IR::CountWordRangeValid(0u, 0xffffu), "high16=0xffff is rejected as invalid data");
	Check(!IR::CountWordRangeValid(0xffffu, 0u), "low16=0xffff is rejected as invalid data");
	Check(!IR::CountWordRangeValid(12u, 0u), "low16=12 is outside the producer's range");

	// Disabled: the pass must be a strict no-op, byte for byte.
	{
		auto fixture = MakeProgram();
		const auto before = ProgramToString(fixture.program);
		const auto result = InstrumentCountWordDiagnostics(fixture.program, false);
		Check(result.sites == 0, "disabled inserts no site");
		Check(fixture.program.count_word_diagnostics == 0, "disabled leaves the program flag at zero");
		Check(FindMark(fixture.program) == nullptr, "disabled inserts no CountWordMark");
		Check(ProgramToString(fixture.program) == before, "disabled leaves the IR unchanged");
	}

	// Enabled: one observation site, and the loop itself is untouched.
	{
		auto fixture = MakeProgram();
		const auto before_phi = fixture.phi->NumArgs();
		const auto before_cmp = fixture.compare->Arg(0);
		const auto result     = InstrumentCountWordDiagnostics(fixture.program, true);
		Check(result.sites == 1, "enabled inserts exactly one site");
		Check(result.details.size() == 1, "enabled records one site detail");
		Check(fixture.program.count_word_diagnostics == 1, "enabled sets the program flag");
		Check(fixture.program.loop_guards == 0, "the diagnostic does not install a loop guard");

		const auto* mark = FindMark(fixture.program);
		Check(mark != nullptr, "enabled inserts a CountWordMark");
		if (mark != nullptr) {
			Check(mark->NumArgs() == 2, "the mark carries start and bound");
			Check(mark->Arg(0) == fixture.bound, "the mark observes the bound operand");
			Check(mark->Arg(1) == fixture.start, "the mark observes the start operand");
		}
		Check(fixture.compare->Arg(0) == before_cmp, "the loop comparison induction is unchanged");
		Check(fixture.compare->Arg(1) == fixture.bound, "the loop comparison bound is unchanged");
		Check(fixture.phi->NumArgs() == before_phi, "the loop phi keeps both operands");
		Check(fixture.phi->Arg(0) == fixture.start, "the loop start value is unchanged");
		const auto* condition = fixture.program.blocks[2]->condition.TryInstruction();
		Check(condition != nullptr && condition->GetOpcode() == Op::LogicalAnd,
		      "the loop condition is ANDed with the producer-range validation");
		if (condition != nullptr) {
			const auto left  = condition->Arg(0).Resolve().TryInstruction();
			const auto right = condition->Arg(1).Resolve().TryInstruction();
			Check((left == fixture.compare) != (right == fixture.compare),
			      "the validation keeps the original comparison as one operand");
		}
	}

	return failures == 0;
}

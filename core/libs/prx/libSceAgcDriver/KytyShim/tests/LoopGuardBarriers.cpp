#include "graphics/shader/recompiler/ir/passes/LoopGuard.h"

#include <memory>
#include <string_view>
#include <vector>

namespace {

using namespace Libs::Graphics::ShaderRecompiler;
using namespace IR;
using Op = ValueOpcode;

constexpr uint32_t Limit = 16;

std::vector<Block*> MakeBlocks(Program& program, uint32_t count) {
	std::vector<Block*> blocks;
	for (uint32_t id = 0; id < count; ++id) {
		auto& block = *program.block_storage.emplace_back(std::make_unique<Block>());
		block.id = id;
		program.blocks.push_back(&block);
		blocks.push_back(&block);
	}
	return blocks;
}

void Link(Block& from, Block& to) {
	from.terminator.kind = CFG::TerminatorKind::Branch;
	from.terminator.true_block = &to;
	from.AddBranch(&to);
}

void Leave(Block& from, Block& stay, Block& merge, Value condition) {
	Link(from, stay);
	from.terminator.kind = CFG::TerminatorKind::ConditionalBranch;
	from.terminator.false_block = &merge;
	from.AddBranch(&merge);
	from.condition = condition;
}

void Loop(Block& before, Block& header, Block& test, Block& latch, Block& merge) {
	Link(header, test);
	Link(latch, header);
	header.terminator.loop_header = true;
	header.terminator.merge_block = &merge;
	header.terminator.continue_block = &latch;
	auto& cursor = header.AppendNewInst(Op::Phi, {}, static_cast<uint64_t>(Type::U32));
	cursor.AddPhiOperand(&before, Value(0u));
	cursor.AddPhiOperand(&latch, Value(&latch.AppendNewInst(Op::IAdd32, {Value(&cursor), Value(1u)})));
	Leave(test, latch, merge, Value(&test.AppendNewInst(Op::INotEqual32, {Value(&cursor), Value(5u)})));
}

bool Refused(const LoopGuards& guards, uint32_t header) {
	for (const auto& [id, reason]: guards.refusals) {
		if (id == header && std::string_view(reason).find("barrier") != std::string_view::npos) return true;
	}
	return false;
}

bool BarrierAfterMerge() {
	Program program;
	const auto b = MakeBlocks(program, 6);
	Link(*b[0], *b[1]);
	Loop(*b[0], *b[1], *b[2], *b[3], *b[4]);
	Link(*b[4], *b[5]);
	b[5]->AppendNewInst(Op::Barrier);
	const auto guards = GuardComputeLoops(program, Limit, true, {});
	return guards.guarded == 1 && guards.unguarded == 0;
}

bool BarrierInBody() {
	Program program;
	const auto b = MakeBlocks(program, 5);
	Link(*b[0], *b[1]);
	Loop(*b[0], *b[1], *b[2], *b[3], *b[4]);
	b[3]->AppendNewInst(Op::Barrier);
	b[4]->AppendNewInst(Op::Barrier);
	const auto guards = GuardComputeLoops(program, Limit, true, {});
	return guards.guarded == 0 && guards.unguarded == 1 && Refused(guards, 1);
}

bool BarrierInOuterBody() {
	Program program;
	const auto b = MakeBlocks(program, 9);
	Link(*b[0], *b[1]);
	Link(*b[1], *b[2]);
	b[2]->AppendNewInst(Op::Barrier);
	Link(*b[2], *b[3]);
	Loop(*b[2], *b[3], *b[4], *b[5], *b[6]);
	Link(*b[7], *b[1]);
	b[1]->terminator.loop_header = true;
	b[1]->terminator.merge_block = b[8];
	b[1]->terminator.continue_block = b[7];
	auto& turns = b[1]->AppendNewInst(Op::Phi, {}, static_cast<uint64_t>(Type::U32));
	turns.AddPhiOperand(b[0], Value(0u));
	turns.AddPhiOperand(b[7], Value(&b[7]->AppendNewInst(Op::IAdd32, {Value(&turns), Value(1u)})));
	Leave(*b[6], *b[7], *b[8], Value(&b[6]->AppendNewInst(Op::INotEqual32, {Value(&turns), Value(3u)})));
	const auto guards = GuardComputeLoops(program, Limit, true, {});
	return guards.guarded == 1 && guards.unguarded == 1 && Refused(guards, 1) && !Refused(guards, 3);
}

}

bool TestLoopGuardBarriers() {
	return BarrierAfterMerge() && BarrierInBody() && BarrierInOuterBody();
}

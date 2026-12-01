#include "graphics/shader/recompiler/backend/spirv/SpirvEmitter.h"

#include "common/logging/log.h"

#include <algorithm>
#include <atomic>
#include <string>
#include <spirv-tools/libspirv.hpp>
#include <spirv/unified1/spirv.hpp>

namespace Libs::Graphics::ShaderRecompiler::Spirv {
namespace {

enum class Section { Header, Entry, Name, Annotation, Declaration, Function };

struct Instruction {
	uint32_t offset;
	uint32_t ids;
	uint32_t result;
	uint32_t function;
	uint16_t words;
	uint16_t id_count;
	spv::Op opcode;
	Section section;
};

struct Module {
	const std::vector<uint32_t>& words;
	std::vector<Instruction> instructions;
	std::vector<uint16_t> id_offsets;
	std::vector<uint32_t> definitions;
	std::vector<uint32_t> function_ends;
	uint32_t offset = 5;
	uint32_t function = 0;
	std::string failure;

	explicit Module(const std::vector<uint32_t>& source)
	    : words(source), definitions(source[3]), function_ends(source[3]) {}

	std::span<const uint16_t> IdOffsets(const Instruction& inst) const {
		return std::span<const uint16_t>(id_offsets).subspan(inst.ids, inst.id_count);
	}

	uint32_t Word(const Instruction& inst, uint16_t index) const { return words[inst.offset + index]; }

	static spv_result_t ParseInstruction(void* data, const spv_parsed_instruction_t* parsed) {
		auto& module = *static_cast<Module*>(data);
		const auto opcode = static_cast<spv::Op>(parsed->opcode);
		const auto result = parsed->result_id;
		const auto index = static_cast<uint32_t>(module.instructions.size());
		if (opcode == spv::OpFunction) module.function = result;
		auto section = Section::Header;
		if (module.function != 0) {
			section = Section::Function;
		} else if (opcode == spv::OpEntryPoint) {
			section = Section::Entry;
		} else if (opcode == spv::OpName || opcode == spv::OpMemberName) {
			section = Section::Name;
		} else if (opcode == spv::OpDecorate || opcode == spv::OpMemberDecorate ||
		           opcode == spv::OpDecorateString || opcode == spv::OpMemberDecorateString) {
			section = Section::Annotation;
		} else if (result != 0 && opcode != spv::OpExtInstImport && opcode != spv::OpString) {
			section = Section::Declaration;
		}
		if (opcode == spv::OpTypeForwardPointer || opcode == spv::OpDecorationGroup ||
		    opcode == spv::OpDecorateId) {
			module.failure = "unsupported opcode " + std::to_string(parsed->opcode) + " at word " +
			                 std::to_string(module.offset);
			return SPV_UNSUPPORTED;
		}
		const auto ids = static_cast<uint32_t>(module.id_offsets.size());
		for (uint16_t i = 0; i < parsed->num_operands; i++) {
			const auto& operand = parsed->operands[i];
			if (operand.type >= SPV_OPERAND_TYPE_ID && operand.type <= SPV_OPERAND_TYPE_SCOPE_ID) {
				if (parsed->words[operand.offset] >= module.definitions.size()) {
					module.failure = "id " + std::to_string(parsed->words[operand.offset]) + " out of bound " +
					                 std::to_string(module.definitions.size()) + " at word " + std::to_string(module.offset);
					return SPV_ERROR_INVALID_ID;
				}
				module.id_offsets.push_back(operand.offset);
			}
		}
		module.instructions.push_back({module.offset, ids, result, module.function, parsed->num_words,
		                               static_cast<uint16_t>(module.id_offsets.size() - ids), opcode, section});
		module.offset += parsed->num_words;
		if (result != 0) module.definitions[result] = index + 1;
		if (opcode == spv::OpFunctionEnd) {
			module.function_ends[module.function] = index + 1;
			module.function = 0;
		}
		return SPV_SUCCESS;
	}
};

}

bool Canonicalize(std::vector<uint32_t>& words) {
	if (words.size() < 5) return false;
	thread_local const spvtools::Context context(SPV_ENV_UNIVERSAL_1_6);
	Module module(words);
	spv_diagnostic diagnostic = nullptr;
	const auto parsed = spvBinaryParse(context.CContext(), &module, words.data(), words.size(), nullptr,
	                                   Module::ParseInstruction, &diagnostic);
	if (parsed != SPV_SUCCESS) {
		static std::atomic_flag reported;
		if (!reported.test_and_set(std::memory_order_relaxed)) {
			std::string reason = module.failure;
			if (diagnostic != nullptr && diagnostic->error != nullptr) reason = diagnostic->error;
			if (reason.empty()) reason = "parser result " + std::to_string(parsed);
			LOGF("ShaderRecompiler cannot canonicalize SPIR-V, later parse failures are not reported: %s\n",
			     reason.c_str());
		}
		spvDiagnosticDestroy(diagnostic);
		return false;
	}
	spvDiagnosticDestroy(diagnostic);

	std::vector<bool> live_functions(module.definitions.size());
	std::vector<uint32_t> pending;
	const auto use_function = [&](uint32_t id) {
		if (!live_functions[id]) {
			live_functions[id] = true;
			pending.push_back(id);
		}
	};
	for (const auto& inst: module.instructions) {
		if (inst.section == Section::Entry) use_function(module.Word(inst, 2));
	}
	while (!pending.empty()) {
		const auto id = pending.back();
		pending.pop_back();
		if (module.function_ends[id] == 0) return false;
		for (uint32_t i = module.definitions[id] - 1; i < module.function_ends[id]; i++) {
			const auto& inst = module.instructions[i];
			if (inst.opcode == spv::OpFunctionCall) use_function(module.Word(inst, 3));
		}
	}

	std::vector<bool> used(module.definitions.size());
	std::vector<uint32_t> declarations;
	const auto use = [&](auto&& self, uint32_t id) -> void {
		if (used[id] || module.definitions[id] == 0) return;
		used[id] = true;
		const auto index = module.definitions[id] - 1;
		const auto& def = module.instructions[index];
		if (def.section != Section::Declaration) return;
		for (auto operand: module.IdOffsets(def)) {
			const auto dependency = module.Word(def, operand);
			if (dependency != id) self(self, dependency);
		}
		declarations.push_back(index);
	};
	for (const auto& inst: module.instructions) {
		if (inst.section == Section::Entry) {
			for (auto operand: module.IdOffsets(inst).subspan(1)) {
				const auto id = module.Word(inst, operand);
				if (module.definitions[id] == 0) return false;
				const auto& def = module.instructions[module.definitions[id] - 1];
				if (def.opcode != spv::OpVariable) return false;
				const auto storage_class = module.Word(def, 3);
				if (storage_class == spv::StorageClassInput || storage_class == spv::StorageClassOutput) use(use, id);
			}
		} else if (inst.opcode == spv::OpDecorate && inst.words >= 4 &&
		           module.Word(inst, 2) == spv::DecorationBuiltIn &&
		           module.Word(inst, 3) == spv::BuiltInWorkgroupSize) {
			use(use, module.Word(inst, 1));
		} else if ((inst.section == Section::Function && live_functions[inst.function]) ||
		           (inst.section == Section::Header && inst.result == 0)) {
			for (auto operand: module.IdOffsets(inst)) use(use, module.Word(inst, operand));
		}
	}

	std::vector<uint32_t> ids(module.definitions.size());
	uint32_t next_id = 1;
	for (const auto& inst: module.instructions) {
		if (inst.section == Section::Header && inst.result != 0 && used[inst.result]) ids[inst.result] = next_id++;
	}
	for (auto index: declarations) ids[module.instructions[index].result] = next_id++;
	for (const auto& inst: module.instructions) {
		if (inst.section == Section::Function && inst.result != 0 && live_functions[inst.function]) ids[inst.result] = next_id++;
	}

	std::vector<uint32_t> canonical(words.begin(), words.begin() + 5);
	canonical.reserve(words.size());
	canonical[3] = next_id;
	const auto append = [&](std::vector<uint32_t>& output, const Instruction& inst) {
		const auto begin = output.size();
		output.insert(output.end(), words.begin() + inst.offset, words.begin() + inst.offset + inst.words);
		for (auto operand: module.IdOffsets(inst)) output[begin + operand] = ids[module.Word(inst, operand)];
	};
	const auto append_sorted = [&](Section section) {
		std::vector<std::vector<uint32_t>> entries;
		for (const auto& inst: module.instructions) {
			if (inst.section != section || ids[module.Word(inst, 1)] == 0) continue;
			append(entries.emplace_back(), inst);
		}
		std::ranges::sort(entries);
		for (const auto& entry: entries) canonical.insert(canonical.end(), entry.begin(), entry.end());
	};
	for (const auto& inst: module.instructions) {
		if (inst.section == Section::Header && (inst.result == 0 || ids[inst.result] != 0)) {
			append(canonical, inst);
		} else if (inst.section == Section::Entry) {
			const auto begin = canonical.size();
			const auto interfaces = module.IdOffsets(inst).subspan(1);
			const auto end = interfaces.empty() ? inst.words : interfaces.front();
			canonical.insert(canonical.end(), words.begin() + inst.offset, words.begin() + inst.offset + end);
			canonical[begin + 2] = ids[module.Word(inst, 2)];
			for (auto operand: interfaces) {
				if (auto id = ids[module.Word(inst, operand)]; id != 0) canonical.push_back(id);
			}
			std::ranges::sort(std::span(canonical).subspan(begin + end));
			canonical[begin] = ((canonical.size() - begin) << spv::WordCountShift) | spv::OpEntryPoint;
		}
	}
	append_sorted(Section::Name);
	append_sorted(Section::Annotation);
	for (auto index: declarations) append(canonical, module.instructions[index]);
	for (const auto& inst: module.instructions) {
		if (inst.section == Section::Function && live_functions[inst.function]) append(canonical, inst);
	}
	words = std::move(canonical);
	return true;
}

}

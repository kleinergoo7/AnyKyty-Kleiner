#include "graphics/host_gpu/renderer/pipeline/pipelineShaderDiagnostics.h"
#include "graphics/host_gpu/renderer/pipeline/pipelineStoreTypes.h"

#include "common/emulatorConfig.h"
#include "common/file.h"
#include "common/logging/log.h"
#include "common/stringUtils.h"
#include "graphics/shader/recompiler/ShaderRecompiler.h"
#include "graphics/shader/recompiler/ir/Serialize.h"

#if defined(__unix__) || defined(__APPLE__)
#define KYTY_SPIRV_VAL_EXTERNAL 1
#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;
#endif

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <fmt/format.h>
#include <mutex>
#include <unordered_set>
#include <xxhash.h>

namespace Libs::Graphics {

#if defined(ANYPS5_KYTY)
namespace {
thread_local PipelineWorkSource t_work_source = PipelineWorkSource::Title;
}

void SetPipelineWorkSource(PipelineWorkSource source) {
	t_work_source = source;
}

const char* PipelineWorkSourceName() {
	switch (t_work_source) {
		case PipelineWorkSource::Startup: return "startup";
		case PipelineWorkSource::Promoted: return "promoted";
		case PipelineWorkSource::Async: return "async";
		case PipelineWorkSource::Title: break;
	}
	return "title";
}

void LogShaderVariantBuild(const char* stage, uint64_t shader_hash, uint32_t user_data_count,
                           const std::vector<uint32_t>& static_state, uint32_t push_data_cursor,
                           const ShaderModule& module) {
	static const unsigned detail = [] {
		const char* value = std::getenv("KYTY_SHADER_VARIANT_LOG");
		if (value != nullptr && std::strcmp(value, "1") == 0) return 1u;
		if (value != nullptr && std::strcmp(value, "2") == 0) return 2u;
		return 0u;
	}();
	if (detail == 0 || module.module == nullptr) return;

	ShaderRecompiler::IR::Writer writer;
	const auto fingerprint = [&writer](const auto& fields) {
		writer.bytes.clear();
		ShaderRecompiler::IR::IoAll(writer, fields);
		return XXH3_64bits(writer.bytes.data(), writer.bytes.size());
	};
	const auto& specialization = module.specialization;
	const auto& functions      = module.function_code;
	size_t      heap_images    = 0;
	for (size_t index = 0; index < specialization.images.size(); ++index)
		heap_images += specialization.images[index].heap && specialization.images[index].indirect_root == index;
	const auto plain_fields = module.plain != nullptr
	                              ? fmt::format(" plain_module={:016x} plain_spirv_words={}",
	                                            module.plain->id, module.plain->spirv_words)
	                              : std::string {};
	std::string key_details;
	if (detail == 2) {
		key_details = " static_words=[";
		for (size_t index = 0; index < static_state.size(); ++index) {
			if (index != 0) key_details += ',';
			key_details += fmt::format("{}:{:08x}", index, static_state[index]);
		}
		key_details += "] image_keys=[";
		for (size_t index = 0; index < specialization.images.size(); ++index) {
			if (index != 0) key_details += ',';
			key_details += fmt::format("{}:{:016x}", index, fingerprint(specialization.images[index]));
		}
		key_details += ']';
	}
	Log::WriteToConsoleAndLog(fmt::format(
	    "[kyty-variant] build stage={} shader={:016x} module={:016x} user_data_count={} "
	    "static={:016x} push_start={} push_cursor={} buffers={:016x} images={:016x} "
	    "samplers={:016x} linked_code={:016x} table={} heap_images={} spirv_words={}{}{} source={} @{}\n",
	    stage, shader_hash, module.id, user_data_count, fingerprint(static_state),
	    module.info.bindings.push_data_start_dword, push_data_cursor,
	    fingerprint(specialization.buffers), fingerprint(specialization.images),
	    fingerprint(specialization.samplers), XXH3_64bits(functions.data(), functions.size() * sizeof(uint32_t)),
	    module.info.table_mode, heap_images, module.spirv_words, plain_fields, key_details, PipelineWorkSourceName(),
	    std::chrono::steady_clock::now().time_since_epoch().count()));
}
#endif

void DumpShader(std::span<const uint32_t> words, const std::string& name) {
	if (!Config::GraphicsDebugDumpEnabled()) {
		return;
	}
	const auto path = Config::GetShaderLogFolder() / name;
	Common::File::CreateDirectories(path.parent_path());
	Common::File file(path);
	if (file.IsInvalid()) {
		const auto path_text = Common::PathToString(path);
		LOGF_COLOR(Log::Color::BrightRed, "Can't create file: %s\n", path_text.c_str());
		return;
	}
	file.Write(words.data(), words.size_bytes());
}

// Offline SPIR-V validation without linking SPIRV-Tools (Apache-2.0) into
// shipped binaries (KI-21 excision): when shader validation is enabled, the
// module is written to a temporary file and validated by an external
// `spirv-val` executable if one is available at runtime. Resolution order:
// $ANYKYTY_SPIRV_VAL (path, or bare name searched on $PATH), then `spirv-val`
// on $PATH. The executable is launched with posix_spawn and a fixed argv --
// never through a shell -- so no part of the input can inject commands. If
// no executable is found, validation is skipped and reported once in the log;
// it is never silently reported as having passed (the void API has no return
// channel, logging is the honesty mechanism). A validation failure reported
// by spirv-val remains fatal (EXIT), as the pre-excision linked validator
// was. See docs/dev/experimental/LICENSING_HARDENING.md. (The POSIX headers
// for the external runner are included at the top of this file, outside the
// namespace.)
namespace {

#if defined(KYTY_SPIRV_VAL_EXTERNAL)
bool IsExecutableFile(const std::filesystem::path& path) {
	std::error_code ec;
	return std::filesystem::is_regular_file(path, ec) && ::access(path.c_str(), X_OK) == 0;
}

std::optional<std::filesystem::path> FindOnPath(const std::string& name) {
	const char* path_env = std::getenv("PATH");
	if (path_env == nullptr) return std::nullopt;
	const std::string path_list(path_env);
	size_t            begin = 0;
	while (begin <= path_list.size()) {
		const size_t      end = path_list.find(':', begin);
		const std::string dir = path_list.substr(begin, (end == std::string::npos ? path_list.size() : end) - begin);
		const auto        candidate = std::filesystem::path(dir.empty() ? "." : dir) / name;
		if (IsExecutableFile(candidate)) return candidate;
		if (end == std::string::npos) break;
		begin = end + 1;
	}
	return std::nullopt;
}

struct SpirvValResolution {
	std::filesystem::path path;        // empty when unavailable
	bool                  env_invalid = false;
	std::string           env_value;   // set when env_invalid
};

SpirvValResolution ResolveSpirvVal() {
	SpirvValResolution resolution;
	if (const char* env = std::getenv("ANYKYTY_SPIRV_VAL"); env != nullptr && env[0] != '\0') {
		resolution.env_value = env;
		const std::filesystem::path candidate(env);
		if (candidate.has_parent_path()) {
			if (IsExecutableFile(candidate)) resolution.path = candidate;
		} else if (auto found = FindOnPath(candidate.string())) {
			resolution.path = *found;
		}
		if (resolution.path.empty()) resolution.env_invalid = true;
		return resolution;
	}
	if (auto found = FindOnPath("spirv-val")) resolution.path = *found;
	return resolution;
}

// Resolved once (magic-static): the environment is not re-read afterwards.
const SpirvValResolution& GetSpirvValResolution() {
	static const SpirvValResolution resolution = ResolveSpirvVal();
	return resolution;
}

void ReportSpirvValUnavailableOnce(const SpirvValResolution& resolution) {
	static std::atomic_flag reported;
	if (reported.test_and_set(std::memory_order_relaxed)) return;
	if (resolution.env_invalid) {
		LOGF("SPIR-V validation unavailable (ANYKYTY_SPIRV_VAL='%s' is not an executable spirv-val; "
		     "set ANYKYTY_SPIRV_VAL to a spirv-val executable or put spirv-val on PATH)\n",
		     resolution.env_value.c_str());
	} else {
		LOGF("SPIR-V validation unavailable (spirv-val not found; set ANYKYTY_SPIRV_VAL)\n");
	}
}

void ReportSpirvValLaunchFailureOnce(const std::string& detail) {
	static std::atomic_flag reported;
	if (reported.test_and_set(std::memory_order_relaxed)) return;
	LOGF("SPIR-V validation unavailable (failed to run external spirv-val: %s)\n", detail.c_str());
}
#endif // defined(KYTY_SPIRV_VAL_EXTERNAL)

} // namespace

void ValidateShaderSpirv(const char* stage, uint64_t shader_hash,
                         const std::vector<uint32_t>& spirv, bool maintenance8_enabled) {
	if (!Config::ShaderValidationEnabled()) {
		return;
	}
#if !defined(KYTY_SPIRV_VAL_EXTERNAL)
	static std::atomic_flag unsupported_reported;
	if (!unsupported_reported.test_and_set(std::memory_order_relaxed)) {
		LOGF("SPIR-V validation unavailable (external spirv-val execution unsupported on this "
		     "platform; set ANYKYTY_SPIRV_VAL on a POSIX platform)\n");
	}
	return;
#else
	const auto& resolution = GetSpirvValResolution();
	if (resolution.path.empty()) {
		ReportSpirvValUnavailableOnce(resolution);
		return;
	}

	// Write the module under the emulator's shader log folder; the file name
	// is generated here (hash + pid + counter), never derived from input.
	const auto temp_dir = Config::GetShaderLogFolder() / "spirv-val-tmp";
	std::error_code ec;
	std::filesystem::create_directories(temp_dir, ec);
	if (ec) {
		ReportSpirvValLaunchFailureOnce(fmt::format("cannot create temp dir {}: {}",
		                                            Common::PathToString(temp_dir), ec.message()));
		return;
	}
	static std::atomic<uint64_t> temp_counter;
	const auto temp_name = fmt::format("validate_{:016x}_{}_{}.spv", shader_hash,
	                                   static_cast<long long>(::getpid()), temp_counter.fetch_add(1));
	const auto temp_path = temp_dir / temp_name;
	{
		Common::File file(temp_path);
		if (file.IsInvalid()) {
			ReportSpirvValLaunchFailureOnce(
			    fmt::format("cannot create temp file {}", Common::PathToString(temp_path)));
			return;
		}
		file.Write(spirv.data(), spirv.size() * sizeof(uint32_t));
		file.Close();
	}
	const auto remove_temp = [&temp_path] {
		std::error_code ignored;
		std::filesystem::remove(temp_path, ignored);
	};

	// Fixed argv mirroring the pre-excision validator options
	// (SPV_ENV_VULKAN_1_3, uniform-buffer standard layout, optional
	// offset texture operand). All strings outlive the spawn call.
	const std::string exe      = resolution.path.string();
	const std::string input    = temp_path.string();
	const bool        allow_offset = maintenance8_enabled;
	std::vector<const char*> argv;
	argv.push_back(exe.c_str());
	argv.push_back("--target-env");
	argv.push_back("vulkan1.3");
	argv.push_back("--uniform-buffer-standard-layout");
	if (allow_offset) argv.push_back("--allow-offset-texture-operand");
	argv.push_back(input.c_str());
	argv.push_back(nullptr);

	int pipe_fds[2];
	if (::pipe2(pipe_fds, O_CLOEXEC) != 0) {
		remove_temp();
		ReportSpirvValLaunchFailureOnce(std::strerror(errno));
		return;
	}
	posix_spawn_file_actions_t actions;
	posix_spawn_file_actions_init(&actions);
	posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
	posix_spawn_file_actions_adddup2(&actions, pipe_fds[1], STDOUT_FILENO);
	posix_spawn_file_actions_adddup2(&actions, pipe_fds[1], STDERR_FILENO);
	posix_spawn_file_actions_addclose(&actions, pipe_fds[0]);
	posix_spawn_file_actions_addclose(&actions, pipe_fds[1]);

	pid_t pid = -1;
	const int spawn_rc = ::posix_spawn(&pid, exe.c_str(), &actions, nullptr,
	                                   const_cast<char* const*>(argv.data()), environ);
	posix_spawn_file_actions_destroy(&actions);
	char buffer[4096];
	std::string output;
	if (spawn_rc == 0) {
		::close(pipe_fds[1]);
		ssize_t count;
		while ((count = ::read(pipe_fds[0], buffer, sizeof(buffer))) > 0) {
			if (output.size() < 65536) output.append(buffer, static_cast<size_t>(count));
		}
		::close(pipe_fds[0]);
		int status = 0;
		while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
		}
		remove_temp();
		if (WIFEXITED(status) && WEXITSTATUS(status) == 0) {
			return;
		}
		if (output.size() > 8192) output.resize(8192);
		const std::string how = WIFEXITED(status)
		                            ? fmt::format("spirv-val exited with code {}", WEXITSTATUS(status))
		                            : fmt::format("spirv-val terminated by signal {}", WTERMSIG(status));
		EXIT("ShaderRecompiler %s SPIR-V validation failed (%s) hash=0x%016" PRIx64 ":\n%s",
		     stage, how.c_str(), shader_hash, output.c_str());
	}
	::close(pipe_fds[0]);
	::close(pipe_fds[1]);
	remove_temp();
	ReportSpirvValLaunchFailureOnce(std::strerror(spawn_rc));
	return;
#endif
}

void NoteStoreRefused(ShaderType stage, uint64_t hash,
                      const ShaderRecompiler::IR::EncodeFailure& failure) {
	using Reason = ShaderRecompiler::IR::EncodeFailure::Reason;
	static std::mutex                   mutex;
	static std::unordered_set<uint64_t> noted;
	{
		std::scoped_lock lock(mutex);
		if (!noted.insert(hash).second) {
			return;
		}
	}
	std::string why;
	switch (failure.reason) {
		case Reason::ValueType:
			why = fmt::format("a value of type 0x{:08x} has no cache encoding", failure.type);
			break;
		case Reason::UnknownInstruction:
			why = "a value refers to an instruction outside the program's plan";
			break;
		case Reason::PhiBlock: why = "a phi operand names a predecessor block"; break;
		case Reason::None: return;
	}
	const std::string_view opcode =
	    failure.in_instruction ? ShaderRecompiler::IR::ValueOpcodeName(failure.opcode)
	                           : std::string_view("none, outside the instructions");
	Log::WriteToConsoleAndLog(fmt::format(
	    "Shader cache: program 0x{:016x} ({}) is not written to the store: {} (opcode {}); the game "
	    "goes on with the program compiled in memory\n",
	    hash, ShaderRecompiler::StageName(stage), why, opcode));
}

}

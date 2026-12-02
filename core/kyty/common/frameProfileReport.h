#ifndef KYTY_COMMON_FRAME_PROFILE_REPORT_H_
#define KYTY_COMMON_FRAME_PROFILE_REPORT_H_

#include "common/frameProfile.h"

#include <array>
#include <cstdint>
#include <ctime>
#include <filesystem>
#include <limits>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace Common::FrameProfile {

struct FrameFacts {
	uint64_t                           number   = 0;
	double                             t        = 0;
	double                             wall_ms  = 0;
	double                             gpu_ms   = -1;
	double                             rss_mib  = 0;
	double                             vram_mib = 0;
	std::array<double, StageCount>     stage_ms {};
	std::array<uint64_t, CounterCount> counts {};
	const std::map<std::string, double>* stacks = nullptr;
};

struct FlameHeader {
	std::string           run;
	uint64_t              frames      = 0;
	uint64_t              open_frames = 0;
	double                wall_ms     = 0;
	std::optional<double> median_ms;
	std::optional<double> p90_ms;
	double                seconds = 0;
	std::optional<double> gpu_busy;
};

class Digest {
public:
	void Add(const FrameFacts& frame, bool partial);

	[[nodiscard]] bool     Empty() const;
	[[nodiscard]] uint64_t Frames() const;
	[[nodiscard]] uint64_t Revision() const;
	[[nodiscard]] std::map<std::string, uint64_t> Stacks() const;
	[[nodiscard]] FlameHeader                     Header(std::string_view run) const;
	[[nodiscard]] std::string                     Svg(std::string_view run) const;
	[[nodiscard]] std::string                     Folded() const;
	[[nodiscard]] std::string                     Report(std::string_view run) const;
	bool Write(const std::filesystem::path& directory) const;

private:
	struct Worst {
		uint64_t    number  = 0;
		double      wall_ms = 0;
		Stage       stage   = Stage::Other;
		double      stage_ms = 0;
	};

	uint64_t                           m_frames = 0;
	uint64_t                           m_revision = 0;
	double                             m_wall_ms = 0;
	double                             m_first_start = std::numeric_limits<double>::infinity();
	double                             m_last_end    = -std::numeric_limits<double>::infinity();
	std::vector<float>                 m_wall;
	std::vector<float>                 m_gpu;
	std::array<double, StageCount>     m_stage_ms {};
	std::array<uint64_t, CounterCount> m_counts {};
	std::map<std::string, double>      m_stacks;
	std::vector<Worst>                 m_worst;
	double                             m_rss_peak  = 0;
	double                             m_vram_peak = 0;
	bool                               m_has_pending = false;
	FrameFacts                         m_pending;
	std::map<std::string, double>      m_pending_stacks;
};

[[nodiscard]] std::string FlameSvg(const std::map<std::string, uint64_t>& stacks_us, const FlameHeader& header);

struct Target {
	bool        on        = true;
	bool        automatic = true;
	std::string folder;
};

[[nodiscard]] Target ParseTarget(const char* value);

inline constexpr uint32_t DefaultKeepRuns       = 10;
inline constexpr uint64_t DefaultRunFolderBytes = uint64_t {2} << 30u;
inline constexpr uint64_t AutomaticRotateBytes  = uint64_t {64} << 20u;

[[nodiscard]] std::filesystem::path NewRunFolder(const std::filesystem::path& root, std::time_t now);
size_t PruneRuns(const std::filesystem::path& root, uint32_t keep, uint64_t max_bytes);

}

#endif

#include "graphics/host_gpu/renderer/programProbe.h"

#include "common/assert.h"
#include "common/logging/log.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <charconv>
#include <cstdlib>
#include <filesystem>
#include <fmt/format.h>
#include <fstream>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

namespace Libs::Graphics::ProgramProbe {

namespace {

constexpr uint64_t WorldDraws = 1000;
constexpr int      NoBit      = -1;

struct Config {
	uint32_t              flips = 0;
	std::filesystem::path directory;
};

const Config& Settings() {
	static const Config config = [] {
		Config      result;
		const char* value = std::getenv("KYTY_PROGRAM_PROBE");
		if (value == nullptr || *value == '\0') return result;
		const std::string_view text(value);
		uint32_t               flips = 0;
		const auto [end, error]      = std::from_chars(text.data(), text.data() + text.size(), flips);
		if (error != std::errc {} || end != text.data() + text.size() || flips < 2 || flips > 30) {
			EXIT("KYTY_PROGRAM_PROBE must be a phase length from 2 to 30 flips, not %s\n", value);
		}
		result.flips = flips;
		if (const char* directory = std::getenv("KYTY_PRESENT_CAPTURE_DIR"); directory != nullptr && *directory != '\0') {
			result.directory = directory;
		}
		Log::WriteToConsoleAndLog(fmt::format(
		    "[kyty-probe] phases of {} flips from {}: ref, one phase per bit of the program number (draws with a depth "
		    "target whose pixel shader number has that bit set are not drawn), ref; {}\n",
		    flips, result.directory.empty() ? "the first frame of 1000 draws or more" : "the flip that finds probe.start",
		    result.directory.empty() ? "no captures" : "the frames of each phase but its first are captured"));
		return result;
	}();
	return config;
}

const std::unordered_set<uint64_t>& BlinkSet() {
	static const std::unordered_set<uint64_t> hashes = [] {
		std::unordered_set<uint64_t> result;
		const char*                  value = std::getenv("KYTY_PROGRAM_BLINK");
		if (value == nullptr || *value == '\0') return result;
		std::string_view rest(value);
		while (!rest.empty()) {
			const auto end  = rest.find_first_of(", ;");
			auto       word = rest.substr(0, end);
			rest            = end == std::string_view::npos ? std::string_view {} : rest.substr(end + 1);
			if (word.empty()) continue;
			if (word.starts_with("0x") || word.starts_with("0X")) word.remove_prefix(2);
			uint64_t hash            = 0;
			const auto [last, error] = std::from_chars(word.data(), word.data() + word.size(), hash, 16);
			if (error != std::errc {} || last != word.data() + word.size() || hash == 0) {
				EXIT("KYTY_PROGRAM_BLINK must list pixel shader hashes in hexadecimal, not %s\n", value);
			}
			result.insert(hash);
		}
		Log::WriteToConsoleAndLog(fmt::format(
		    "[kyty-blink] the draws of {} pixel shaders record no draw command on odd flips (KYTY_PROGRAM_BLINK)\n",
		    result.size()));
		return result;
	}();
	return hashes;
}

std::atomic<uint64_t> g_draws {0};
std::atomic<bool>     g_blink_odd {false};
std::atomic<bool>     g_blink_seen {false};
uint64_t              g_blink_flip = 0;
std::atomic<int>      g_bit {NoBit};
std::atomic<bool>     g_done {false};
std::atomic<uint64_t> g_dropped {0};
std::atomic<uint64_t> g_candidates {0};
uint64_t              g_flip       = 0;
uint64_t              g_phase_flip = 0;
int                   g_phase      = -1;
int                   g_bits       = 0;
bool                  g_started    = false;
std::mutex            g_numbers_mutex;
std::unordered_map<uint64_t, uint32_t> g_numbers;

std::string PhaseName(int phase) {
	if (phase <= 0 || phase > g_bits) return "ref";
	return fmt::format("bit{}", phase - 1);
}

void RequestCapture(const Config& config, uint32_t frames) {
	if (config.directory.empty()) return;
	std::ofstream request(config.directory / "capture.request", std::ios::trunc);
	request << frames << "\n";
}

bool StartFound(const Config& config, uint64_t draws) {
	if (config.directory.empty()) return draws >= WorldDraws;
	std::error_code error;
	return std::filesystem::remove(config.directory / "probe.start", error);
}

}

bool On() noexcept {
	return Settings().flips != 0 || !BlinkSet().empty();
}

void AtFlip() {
	if (!BlinkSet().empty()) {
		g_blink_flip++;
		g_blink_odd.store((g_blink_flip & 1u) != 0, std::memory_order_relaxed);
	}
	const auto& config = Settings();
	if (config.flips == 0 || g_done.load(std::memory_order_relaxed)) return;
	g_flip++;
	const auto draws = g_draws.exchange(0, std::memory_order_relaxed);
	if (!g_started) {
		if (!StartFound(config, draws)) return;
		g_started = true;
		uint32_t numbered = 0;
		{
			const std::lock_guard lock(g_numbers_mutex);
			numbered = static_cast<uint32_t>(g_numbers.size());
		}
		g_bits       = std::max(1, static_cast<int>(std::bit_width(numbered > 0 ? numbered - 1u : 0u)));
		g_phase_flip = g_flip;
		Log::WriteToConsoleAndLog(fmt::format("[kyty-probe] start at flip {} ({} draws): {} programs numbered, {} bits\n",
		                                      g_flip, draws, numbered, g_bits));
	}
	const int phase = static_cast<int>((g_flip - g_phase_flip) / config.flips);
	if (phase == g_phase) return;
	const int last = g_bits + 1;
	Log::WriteToConsoleAndLog(
	    fmt::format("[kyty-probe] phase {} ({}) from flip {}; last phase dropped {} of {} candidate draws\n", phase,
	                phase <= last ? PhaseName(phase) : "done", g_flip, g_dropped.exchange(0, std::memory_order_relaxed),
	                g_candidates.exchange(0, std::memory_order_relaxed)));
	g_phase = phase;
	if (phase > last) {
		g_bit.store(NoBit, std::memory_order_relaxed);
		g_done.store(true, std::memory_order_relaxed);
		return;
	}
	g_bit.store(phase >= 1 && phase <= g_bits ? phase - 1 : NoBit, std::memory_order_relaxed);
	RequestCapture(config, config.flips - 1);
}

bool Drop(uint64_t ps_hash, bool candidate) noexcept {
	g_draws.fetch_add(1, std::memory_order_relaxed);
	if (g_blink_odd.load(std::memory_order_relaxed) && BlinkSet().contains(ps_hash)) {
		if (!g_blink_seen.exchange(true, std::memory_order_relaxed)) {
			Log::WriteToConsoleAndLog(
			    fmt::format("[kyty-blink] first draw of ps {:016x} left out at flip {}\n", ps_hash, g_blink_flip));
		}
		return true;
	}
	if (!candidate) return false;
	g_candidates.fetch_add(1, std::memory_order_relaxed);
	const int bit = g_bit.load(std::memory_order_relaxed);
	if (bit == NoBit) return false;
	uint32_t number = 0;
	{
		const std::lock_guard lock(g_numbers_mutex);
		const auto            found = g_numbers.find(ps_hash);
		if (found == g_numbers.end()) return false;
		number = found->second;
	}
	if (((number >> static_cast<unsigned>(bit)) & 1u) == 0) return false;
	g_dropped.fetch_add(1, std::memory_order_relaxed);
	return true;
}

bool FirstSight(uint64_t ps_hash) {
	if (Settings().flips == 0 || g_done.load(std::memory_order_relaxed)) return false;
	const std::lock_guard lock(g_numbers_mutex);
	return g_numbers.emplace(ps_hash, static_cast<uint32_t>(g_numbers.size())).second;
}

uint32_t Number(uint64_t ps_hash) {
	const std::lock_guard lock(g_numbers_mutex);
	const auto            found = g_numbers.find(ps_hash);
	return found == g_numbers.end() ? UINT32_MAX : found->second;
}

}

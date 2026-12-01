#include "graphics/host_gpu/renderer/pipeline/graphicsDefects.h"

#include "common/frameProfile.h"
#include "common/logging/log.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <fmt/format.h>
#include <mutex>
#include <vector>

namespace Libs::Graphics::GraphicsDefects {

namespace {

constexpr auto   Kinds           = static_cast<size_t>(Kind::Count);
constexpr size_t MaxTranslations = 256;

std::atomic<bool>                        g_drawing {false};
std::atomic<Report>                      g_report {nullptr};
std::array<std::atomic<uint64_t>, Kinds> g_counts {};
std::array<std::atomic<uint64_t>, Kinds> g_ns {};
std::mutex                               g_translated_mutex;
std::vector<std::array<uint64_t, 2>>     g_translated;

constexpr std::array<const char*, Kinds> Names {"pr", "fs", "whole"};
constexpr std::array<std::string_view, Kinds> Causes {"DEFECT: graphics pr compiled after the first draw",
                                                      "DEFECT: graphics fs compiled after the first draw",
                                                      "DEFECT: graphics pipeline compiled after the first draw"};

uint64_t Nanoseconds(std::chrono::steady_clock::duration elapsed) {
	return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count());
}

bool FollowsTranslation(std::span<const uint64_t> modules) {
	if (modules.empty()) return false;
	const auto       listed = [&](uint64_t id) { return id != 0 && std::ranges::find(modules, id) != modules.end(); };
	std::scoped_lock lock(g_translated_mutex);
	const auto       kept  = std::ranges::remove_if(
        g_translated, [&](const std::array<uint64_t, 2>& ids) { return std::ranges::any_of(ids, listed); });
	const bool       found = kept.begin() != g_translated.end();
	g_translated.erase(kept.begin(), kept.end());
	return found;
}

void Record(Kind kind, const char* origin, uint64_t ns, uint64_t shader) {
	const auto index = static_cast<size_t>(kind);
	g_counts[index].fetch_add(1, std::memory_order_relaxed);
	g_ns[index].fetch_add(ns, std::memory_order_relaxed);
	Log::WriteToConsoleAndLog(fmt::format("[kyty-defect] graphics-compile kind={} origin={} ms={:.1f} shader={:016x}\n",
	                                      Names[index], origin != nullptr ? origin : "-",
	                                      static_cast<double>(ns) / 1e6, shader));
	if (const auto report = g_report.load(std::memory_order_acquire)) report(static_cast<uint32_t>(kind), shader);
	if (Common::FrameProfile::On()) [[unlikely]] {
		Common::FrameProfile::Count(Common::FrameProfile::Counter::GraphicsCompileDefects);
		Common::FrameProfile::Tally(Common::FrameProfile::EventKind::Defect, Common::FrameProfile::OpKind::Draw, shader,
		                           Causes[index]);
	}
}

}

void SetReport(Report report) {
	g_report.store(report, std::memory_order_release);
}

void NoteDrawing() {
	g_drawing.store(true, std::memory_order_relaxed);
}

bool Drawing() {
	return g_drawing.load(std::memory_order_relaxed);
}

void Note(Kind kind, const char* origin, std::chrono::steady_clock::duration elapsed, uint64_t shader,
          std::span<const uint64_t> modules) {
	if (!Drawing()) return;
	const auto ns = Nanoseconds(elapsed);
	if (FollowsTranslation(modules)) {
		const auto index = static_cast<size_t>(kind);
		g_ns[index].fetch_add(ns, std::memory_order_relaxed);
		Log::WriteToConsoleAndLog(
		    fmt::format("[kyty-defect] graphics-compile-after-translate kind={} origin={} ms={:.1f} shader={:016x}\n",
		                Names[index], origin != nullptr ? origin : "-", static_cast<double>(ns) / 1e6, shader));
		return;
	}
	Record(kind, origin, ns, shader);
}

void NoteTranslation(bool fragment, std::chrono::steady_clock::duration elapsed, uint64_t shader, uint64_t module,
                     uint64_t plain) {
	if (!Drawing()) return;
	{
		std::scoped_lock lock(g_translated_mutex);
		if (g_translated.size() == MaxTranslations) g_translated.erase(g_translated.begin());
		g_translated.push_back({module, plain});
	}
	Record(fragment ? Kind::FragmentShader : Kind::PreRasterization, "translate", Nanoseconds(elapsed), shader);
}

uint64_t Count(Kind kind) {
	return g_counts[static_cast<size_t>(kind)].load(std::memory_order_relaxed);
}

uint64_t Total() {
	uint64_t total = 0;
	for (const auto& count: g_counts) total += count.load(std::memory_order_relaxed);
	return total;
}

std::string Summary() {
	std::string text = fmt::format("graphics compiles after the first draw: {}", Total());
	for (size_t i = 0; i < Kinds; ++i) {
		text += fmt::format(" {} {} ({:.1f} ms)", Names[i], g_counts[i].load(std::memory_order_relaxed),
		                    static_cast<double>(g_ns[i].load(std::memory_order_relaxed)) / 1e6);
	}
	return text;
}

}

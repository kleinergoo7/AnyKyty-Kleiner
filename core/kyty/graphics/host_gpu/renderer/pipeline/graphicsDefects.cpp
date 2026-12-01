#include "graphics/host_gpu/renderer/pipeline/graphicsDefects.h"

#include "common/logging/log.h"

#include <array>
#include <atomic>
#include <fmt/format.h>

namespace Libs::Graphics::GraphicsDefects {

namespace {

constexpr auto Kinds = static_cast<size_t>(Kind::Count);

std::atomic<bool>                        g_drawing {false};
std::array<std::atomic<uint64_t>, Kinds> g_counts {};
std::array<std::atomic<uint64_t>, Kinds> g_ns {};

constexpr std::array<const char*, Kinds> Names {"pr", "fs", "whole"};

}

void NoteDrawing() {
	g_drawing.store(true, std::memory_order_relaxed);
}

bool Drawing() {
	return g_drawing.load(std::memory_order_relaxed);
}

void Note(Kind kind, const char* origin, std::chrono::steady_clock::duration elapsed, uint64_t shader) {
	if (!Drawing()) return;
	const auto index = static_cast<size_t>(kind);
	const auto ns    = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count());
	g_counts[index].fetch_add(1, std::memory_order_relaxed);
	g_ns[index].fetch_add(ns, std::memory_order_relaxed);
	Log::WriteToConsoleAndLog(fmt::format("[kyty-defect] graphics-compile kind={} origin={} ms={:.1f} shader={:016x}\n",
	                                      Names[index], origin != nullptr ? origin : "-",
	                                      static_cast<double>(ns) / 1e6, shader));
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

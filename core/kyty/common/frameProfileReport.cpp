#include "common/frameProfileReport.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <system_error>

#include <fmt/format.h>

namespace Common::FrameProfile {

namespace {

constexpr size_t   MaxSamples   = size_t {1} << 20u;
constexpr size_t   WorstCount   = 5;
constexpr double   SvgWidth     = 1200.0;
constexpr int      SvgRow       = 18;
constexpr uint64_t LiveSeconds  = 60;

uint32_t Crc32(std::string_view text) {
	static const auto table = [] {
		std::array<uint32_t, 256> out {};
		for (uint32_t index = 0; index < 256; ++index) {
			uint32_t value = index;
			for (int bit = 0; bit < 8; ++bit) value = (value & 1u) != 0 ? (value >> 1u) ^ 0xedb88320u : value >> 1u;
			out[index] = value;
		}
		return out;
	}();
	uint32_t crc = 0xffffffffu;
	for (const char c: text) crc = table[(crc ^ static_cast<unsigned char>(c)) & 0xffu] ^ (crc >> 8u);
	return crc ^ 0xffffffffu;
}

std::string Escape(std::string_view text) {
	std::string out;
	out.reserve(text.size());
	for (const char c: text) {
		if (c == '&') {
			out += "&amp;";
		} else if (c == '<') {
			out += "&lt;";
		} else if (c == '>') {
			out += "&gt;";
		} else {
			out += c;
		}
	}
	return out;
}

struct FlameNode {
	std::string                       name;
	uint64_t                          value = 0;
	std::map<std::string, FlameNode> children;
};

size_t Depth(const FlameNode& node) {
	size_t deepest = 0;
	for (const auto& [name, child]: node.children) deepest = std::max(deepest, Depth(child));
	return 1 + deepest;
}

struct Painter {
	std::string& out;
	double       scale;
	int          height;
	uint64_t     total;

	void Draw(const FlameNode& node, double x, int level) const {
		const double width = static_cast<double>(node.value) * scale;
		if (width < 0.3) return;
		const int  y     = height - (level + 1) * SvgRow;
		const auto crc   = Crc32(node.name);
		const auto label = fmt::format("{} ({:.1f} ms, {:.1f} %)", node.name, static_cast<double>(node.value) / 1000.0,
		                               100.0 * static_cast<double>(node.value) / static_cast<double>(total));
		out += fmt::format("<g><title>{}</title><rect x=\"{:.2f}\" y=\"{}\" width=\"{:.2f}\" height=\"{}\" "
		                   "fill=\"rgb({},{},{})\" rx=\"2\"/>",
		                   Escape(label), x, y, width, SvgRow - 1, 205u + crc % 50u, 80u + (crc >> 8u) % 120u,
		                   (crc >> 16u) % 55u);
		const auto chars = static_cast<size_t>(width / 7.0);
		if (chars >= 3) {
			const std::string_view text = label.size() <= chars ? std::string_view(label)
			                                                      : std::string_view(node.name).substr(0, chars);
			out += fmt::format("<text x=\"{:.2f}\" y=\"{}\">{}</text>", x + 3.0, y + SvgRow - 5, Escape(text));
		}
		out += "</g>\n";
		double offset = x;
		for (const auto& [name, child]: node.children) {
			Draw(child, offset, level + 1);
			offset += static_cast<double>(child.value) * scale;
		}
	}
};

double Percentile(std::vector<float> values, double share) {
	if (values.empty()) return 0;
	std::ranges::sort(values);
	const double rank = share * static_cast<double>(values.size() - 1);
	const auto   low  = static_cast<size_t>(std::floor(rank));
	const auto   high = std::min(low + 1, values.size() - 1);
	return static_cast<double>(values[low]) + (static_cast<double>(values[high]) - static_cast<double>(values[low])) * (rank - static_cast<double>(low));
}

double Mean(const std::vector<float>& values) {
	if (values.empty()) return 0;
	double sum = 0;
	for (const float value: values) sum += static_cast<double>(value);
	return sum / static_cast<double>(values.size());
}

bool Matches(std::string_view name) {
	const auto digit = [&](size_t at) { return at < name.size() && name[at] >= '0' && name[at] <= '9'; };
	constexpr std::string_view shape = "dddd-dd-dd_dd-dd-dd";
	if (name.size() < shape.size()) return false;
	for (size_t index = 0; index < shape.size(); ++index) {
		if (shape[index] == 'd' ? !digit(index) : name[index] != shape[index]) return false;
	}
	if (name.size() == shape.size()) return true;
	if (name[shape.size()] != '-' || name.size() == shape.size() + 1) return false;
	for (size_t index = shape.size() + 1; index < name.size(); ++index) {
		if (!digit(index)) return false;
	}
	return true;
}

uint64_t FolderBytes(const std::filesystem::path& folder) {
	uint64_t         bytes = 0;
	std::error_code  error;
	for (std::filesystem::recursive_directory_iterator it(folder, error), end; !error && it != end; it.increment(error)) {
		std::error_code size_error;
		if (it->is_regular_file(size_error)) {
			const auto size = it->file_size(size_error);
			if (!size_error) bytes += size;
		}
	}
	return bytes;
}

bool Live(const std::filesystem::path& folder) {
	std::error_code error;
	const auto      stamp = std::filesystem::last_write_time(folder / "frames.jsonl", error);
	if (error) return false;
	const auto age = std::chrono::duration_cast<std::chrono::seconds>(std::filesystem::file_time_type::clock::now() - stamp);
	return age.count() < static_cast<int64_t>(LiveSeconds);
}

bool WriteAtomic(const std::filesystem::path& path, const std::string& text) {
	auto temporary = path;
	temporary += ".tmp";
	std::FILE* file = std::fopen(temporary.string().c_str(), "wb");
	if (file == nullptr) return false;
	const bool written = std::fwrite(text.data(), 1, text.size(), file) == text.size();
	const bool closed  = std::fclose(file) == 0;
	std::error_code error;
	if (!written || !closed) {
		std::filesystem::remove(temporary, error);
		return false;
	}
	std::filesystem::rename(temporary, path, error);
	if (error) {
		std::filesystem::remove(temporary, error);
		return false;
	}
	return true;
}

}

std::string FlameSvg(const std::map<std::string, uint64_t>& stacks_us, std::string_view title) {
	FlameNode root;
	root.name = "all";
	for (const auto& [path, value]: stacks_us) {
		FlameNode* node = &root;
		node->value += value;
		size_t begin = 0;
		while (begin <= path.size()) {
			auto end = path.find(';', begin);
			if (end == std::string::npos) end = path.size();
			const auto part  = path.substr(begin, end - begin);
			auto&      child = node->children[part];
			child.name       = part;
			child.value += value;
			node = &child;
			begin = end + 1;
		}
	}
	const int    height = SvgRow * static_cast<int>(Depth(root)) + 40;
	const auto   total  = std::max<uint64_t>(root.value, 1);
	std::string  out;
	out.reserve(1u << 16u);
	out += fmt::format("<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
	                   "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"{}\" height=\"{}\" viewBox=\"0 0 {} {}\" "
	                   "font-family=\"monospace\" font-size=\"11\">\n",
	                   static_cast<int>(SvgWidth), height, static_cast<int>(SvgWidth), height);
	out += fmt::format("<rect width=\"{}\" height=\"{}\" fill=\"#fdfdf6\"/>\n", static_cast<int>(SvgWidth), height);
	out += fmt::format("<text x=\"{}\" y=\"20\" text-anchor=\"middle\" font-size=\"14\">{}</text>\n", SvgWidth / 2, Escape(title));
	const Painter painter {out, SvgWidth / static_cast<double>(total), height, total};
	painter.Draw(root, 0, 0);
	out += "</svg>\n";
	return out;
}

void Digest::Add(const FrameFacts& frame, bool partial) {
	m_revision++;
	if (partial) {
		m_has_pending = true;
		m_pending     = frame;
		m_pending.stacks = nullptr;
		m_pending_stacks.clear();
		if (frame.stacks != nullptr) m_pending_stacks = *frame.stacks;
		return;
	}
	m_has_pending = false;
	m_pending_stacks.clear();
	m_frames++;
	m_wall_ms += frame.wall_ms;
	if (m_wall.size() < MaxSamples) m_wall.push_back(static_cast<float>(frame.wall_ms));
	if (frame.gpu_ms >= 0 && m_gpu.size() < MaxSamples) m_gpu.push_back(static_cast<float>(frame.gpu_ms));
	for (size_t stage = 0; stage < StageCount; ++stage) m_stage_ms[stage] += frame.stage_ms[stage];
	for (size_t counter = 0; counter < CounterCount; ++counter) m_counts[counter] += frame.counts[counter];
	if (frame.stacks != nullptr) {
		for (const auto& [path, ms]: *frame.stacks) m_stacks[path] += ms;
	}
	m_rss_peak  = std::max(m_rss_peak, frame.rss_mib);
	m_vram_peak = std::max(m_vram_peak, frame.vram_mib);
	Worst worst;
	worst.number  = frame.number;
	worst.wall_ms = frame.wall_ms;
	for (size_t stage = 0; stage < StageCount; ++stage) {
		if (static_cast<Stage>(stage) == Stage::Idle) continue;
		if (frame.stage_ms[stage] > worst.stage_ms) {
			worst.stage    = static_cast<Stage>(stage);
			worst.stage_ms = frame.stage_ms[stage];
		}
	}
	if (m_worst.size() < WorstCount) {
		m_worst.push_back(worst);
	} else {
		auto smallest = std::ranges::min_element(m_worst, [](const Worst& a, const Worst& b) { return a.wall_ms < b.wall_ms; });
		if (smallest->wall_ms < worst.wall_ms) *smallest = worst;
	}
}

bool Digest::Empty() const {
	return m_frames == 0 && !m_has_pending;
}

uint64_t Digest::Frames() const {
	return m_frames;
}

uint64_t Digest::Revision() const {
	return m_revision;
}

std::map<std::string, uint64_t> Digest::Stacks() const {
	std::map<std::string, double> merged = m_stacks;
	for (const auto& [path, ms]: m_pending_stacks) merged[path] += ms;
	std::map<std::string, uint64_t> out;
	for (const auto& [path, ms]: merged) {
		if (ms > 0) out[path] = std::max<uint64_t>(1, static_cast<uint64_t>(std::llround(ms * 1000.0)));
	}
	return out;
}

std::string Digest::Svg(std::string_view title) const {
	return FlameSvg(Stacks(), title);
}

std::string Digest::Folded() const {
	std::string out;
	for (const auto& [path, us]: Stacks()) out += fmt::format("{} {}\n", path, us);
	return out;
}

std::string Digest::Report(std::string_view run) const {
	std::vector<std::string> out;
	const auto count = [&](Counter counter) { return m_counts[static_cast<size_t>(counter)]; };
	const auto failures = count(Counter::Skipped) + count(Counter::NullImages);
	if (failures != 0) {
		out.push_back(fmt::format("rendering: failed ({} skipped operations, {} null images); FPS does not demonstrate a rendering improvement",
		                          count(Counter::Skipped), count(Counter::NullImages)));
	} else if (m_frames == 0) {
		out.push_back("rendering: unverified (no presented frame)");
	} else {
		out.push_back("rendering: no skipped operations or null images observed; image correctness is not checked");
	}
	if (const auto unbound = count(Counter::UnboundDraws); unbound != 0) {
		out.push_back(fmt::format("{} draws without a bound framebuffer or pixel shader (not failures: nothing to render)", unbound));
	}
	const double seconds = m_wall_ms / 1000.0;
	out.push_back(fmt::format("frame profile of {}: {} frames in {:.1f} s ({:.1f} fps){}", run, m_frames, seconds,
	                          seconds > 0 ? static_cast<double>(m_frames) / seconds : 0.0,
	                          m_has_pending ? ", plus one frame still open" : ""));
	const double wall_max = m_wall.empty() ? 0.0 : static_cast<double>(*std::ranges::max_element(m_wall));
	out.push_back(fmt::format("wall_ms mean {:.3f} p50 {:.3f} p90 {:.3f} p99 {:.3f} max {:.3f}", Mean(m_wall),
	                          Percentile(m_wall, 0.5), Percentile(m_wall, 0.9), Percentile(m_wall, 0.99), wall_max));
	if (m_gpu.empty()) {
		out.push_back("gpu busy ms: no sampled frame");
	} else {
		out.push_back(fmt::format("gpu busy ms: {} frames, mean {:.3f}, p50 {:.3f}, max {:.3f}", m_gpu.size(), Mean(m_gpu),
		                          Percentile(m_gpu, 0.5), static_cast<double>(*std::ranges::max_element(m_gpu))));
	}
	std::array<double, StageCount> stages = m_stage_ms;
	for (size_t stage = 0; stage < StageCount; ++stage) {
		if (m_has_pending) stages[stage] += m_pending.stage_ms[stage];
	}
	const double wall_total = m_wall_ms + (m_has_pending ? m_pending.wall_ms : 0.0);
	std::vector<std::pair<size_t, double>> order;
	for (size_t stage = 0; stage < StageCount; ++stage) {
		if (stages[stage] >= 0.0005) order.emplace_back(stage, stages[stage]);
	}
	std::ranges::sort(order, [](const auto& a, const auto& b) { return a.second > b.second; });
	out.push_back("stage shares of wall time (flipping thread):");
	for (size_t index = 0; index < std::min<size_t>(order.size(), 12); ++index) {
		out.push_back(fmt::format("  {:<18} {:6.2f} %  {:>12.3f} ms", StageName(static_cast<Stage>(order[index].first)),
		                          wall_total > 0 ? 100.0 * order[index].second / wall_total : 0.0, order[index].second));
	}
	std::vector<std::pair<size_t, double>> waits;
	for (const auto& entry: order) {
		if (IsWait(static_cast<Stage>(entry.first))) waits.push_back(entry);
	}
	if (!waits.empty()) {
		out.push_back("named waits (flipping thread):");
		for (size_t index = 0; index < std::min<size_t>(waits.size(), 6); ++index) {
			out.push_back(fmt::format("  {:<18} {:>12.3f} ms", StageName(static_cast<Stage>(waits[index].first)), waits[index].second));
		}
	}
	std::string counts = "counts:";
	for (const auto counter: {Counter::Draws, Counter::Dispatches, Counter::Submits, Counter::Waits, Counter::GuestSubmits,
	                          Counter::GuestFlips, Counter::Skipped, Counter::NullImages, Counter::UnboundDraws, Counter::Fallbacks, Counter::Compiles}) {
		counts += fmt::format(" {} {},", CounterName(counter), count(counter));
	}
	counts.pop_back();
	out.push_back(counts);
	out.push_back(fmt::format("compiles: {} background, {:.1f} ms in the driver; translations: {}, {:.1f} ms",
	                          count(Counter::Compiles), static_cast<double>(count(Counter::CompileUs)) / 1000.0,
	                          count(Counter::Translations), static_cast<double>(count(Counter::TranslateUs)) / 1000.0));
	out.push_back(fmt::format("memory peaks: rss {:.0f} MiB, vram {:.0f} MiB", m_rss_peak, m_vram_peak));
	auto worst = m_worst;
	std::ranges::sort(worst, [](const Worst& a, const Worst& b) { return a.wall_ms > b.wall_ms; });
	out.push_back(fmt::format("worst {} frames:", worst.size()));
	for (const auto& item: worst) {
		out.push_back(fmt::format("  frame {}: {:.3f} ms, mostly {} ({:.3f} ms)", item.number, item.wall_ms, StageName(item.stage), item.stage_ms));
	}
	out.push_back("short report written by the emulator; python3 tools/frame-profile.py <this folder> writes the full one over it");
	std::string text = "```\n";
	for (const auto& line: out) {
		text += line;
		text += '\n';
	}
	return text + "```\n";
}

bool Digest::Write(const std::filesystem::path& directory) const {
	if (Empty()) return false;
	const auto run = directory.filename().string();
	bool       ok  = WriteAtomic(directory / "flame.svg", Svg(fmt::format("{}: wall time by thread and stage", run)));
	ok             = WriteAtomic(directory / "frames.folded", Folded()) && ok;
	ok             = WriteAtomic(directory / "report.md", Report(run)) && ok;
	return ok;
}

Target ParseTarget(const char* value) {
	Target target;
	if (value == nullptr) return target;
	std::string text(value);
	const auto  first = text.find_first_not_of(" \t");
	if (first == std::string::npos) return target;
	text = text.substr(first, text.find_last_not_of(" \t") - first + 1);
	std::string lower = text;
	for (auto& c: lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
	if (lower == "0" || lower == "off" || lower == "false" || lower == "no" || lower == "none") {
		target.on = false;
		return target;
	}
	if (lower == "1" || lower == "on" || lower == "true" || lower == "yes" || lower == "auto") return target;
	target.automatic = false;
	target.folder    = text;
	return target;
}

std::filesystem::path NewRunFolder(const std::filesystem::path& root, std::time_t now) {
	std::tm local {};
#ifdef _WIN32
	localtime_s(&local, &now);
#else
	localtime_r(&now, &local);
#endif
	char stamp[32] {};
	std::strftime(stamp, sizeof(stamp), "%Y-%m-%d_%H-%M-%S", &local);
	std::error_code error;
	std::filesystem::create_directories(root, error);
	for (int attempt = 1; attempt < 100; ++attempt) {
		const auto folder = root / (attempt == 1 ? std::string(stamp) : fmt::format("{}-{}", stamp, attempt));
		std::error_code created_error;
		if (std::filesystem::create_directory(folder, created_error)) return folder;
		if (created_error) break;
	}
	return {};
}

size_t PruneRuns(const std::filesystem::path& root, uint32_t keep, uint64_t max_bytes) {
	if (keep == UINT32_MAX && max_bytes == 0) return 0;
	std::vector<std::filesystem::path> runs;
	std::error_code                    error;
	for (std::filesystem::directory_iterator it(root, error), end; !error && it != end; it.increment(error)) {
		std::error_code kind_error;
		if (it->is_directory(kind_error) && Matches(it->path().filename().string())) runs.push_back(it->path());
	}
	std::ranges::sort(runs, [](const auto& a, const auto& b) { return a.filename().string() > b.filename().string(); });
	size_t removed = 0;
	const auto drop = [&](const std::filesystem::path& folder) {
		if (Live(folder)) return false;
		std::error_code remove_error;
		std::filesystem::remove_all(folder, remove_error);
		if (remove_error) return false;
		removed++;
		return true;
	};
	std::vector<std::filesystem::path> kept;
	for (size_t index = 0; index < runs.size(); ++index) {
		if (index >= keep && drop(runs[index])) continue;
		kept.push_back(runs[index]);
	}
	if (max_bytes != 0) {
		uint64_t total = 0;
		std::vector<uint64_t> sizes;
		for (const auto& folder: kept) {
			sizes.push_back(FolderBytes(folder));
			total += sizes.back();
		}
		for (size_t index = kept.size(); index-- > 0 && total > max_bytes;) {
			if (drop(kept[index])) total -= sizes[index];
		}
	}
	return removed;
}

}

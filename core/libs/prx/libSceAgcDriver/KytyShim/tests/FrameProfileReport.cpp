#include "common/frameProfile.h"
#include "common/frameProfileReport.h"

#include <chrono>
#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <optional>
#include <sstream>
#include <string>
#include <algorithm>
#include <atomic>
#include <thread>
#include <vector>
#ifndef _WIN32
#include <time.h>
#endif

namespace {

namespace Profile = Common::FrameProfile;
namespace fs      = std::filesystem;
using Profile::Scope;
using Profile::Stage;

constexpr const char* Name = "kyty_shim_frame_profile_report";

int g_failures = 0;

void Require(bool ok, const std::string& what) {
	if (ok) return;
	std::fprintf(stderr, "%s: FAILED: %s\n", Name, what.c_str());
	g_failures++;
}

std::string Read(const fs::path& path) {
	std::ifstream file(path, std::ios::binary);
	return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

void SetEnvironment(const char* name, const char* value) {
#ifdef _WIN32
	_putenv_s(name, value);
#else
	setenv(name, value, 1);
#endif
}

bool Contains(const std::string& text, const std::string& part) {
	return text.find(part) != std::string::npos;
}

bool WellFormed(const std::string& xml, std::string& problem) {
	std::vector<std::string> open;
	size_t                   at = 0;
	bool                     root_seen = false;
	while (at < xml.size()) {
		if (xml[at] != '<') {
			if (xml[at] == '&') {
				const auto end = xml.find(';', at);
				const auto ref = end == std::string::npos ? std::string() : xml.substr(at, end - at + 1);
				if (ref != "&amp;" && ref != "&lt;" && ref != "&gt;" && ref != "&quot;" && ref != "&apos;") {
					problem = "bad entity at " + std::to_string(at);
					return false;
				}
			}
			if (open.empty() && xml[at] != ' ' && xml[at] != '\n' && xml[at] != '\r' && xml[at] != '\t') {
				problem = "text outside the root at " + std::to_string(at);
				return false;
			}
			++at;
			continue;
		}
		if (xml.compare(at, 9, "<![CDATA[") == 0) {
			const auto end = xml.find("]]>", at);
			if (end == std::string::npos) return problem = "unterminated CDATA section", false;
			if (open.empty()) return problem = "CDATA outside the root", false;
			at = end + 3;
			continue;
		}
		if (xml.compare(at, 2, "<?") == 0) {
			const auto end = xml.find("?>", at);
			if (end == std::string::npos) return problem = "unterminated declaration", false;
			at = end + 2;
			continue;
		}
		if (xml.compare(at, 2, "</") == 0) {
			const auto end = xml.find('>', at);
			if (end == std::string::npos) return problem = "unterminated closing tag", false;
			const auto name = xml.substr(at + 2, end - at - 2);
			if (open.empty() || open.back() != name) return problem = "mismatched </" + name + ">", false;
			open.pop_back();
			at = end + 1;
			continue;
		}
		size_t cursor = at + 1;
		while (cursor < xml.size() && xml[cursor] != ' ' && xml[cursor] != '>' && xml[cursor] != '/' && xml[cursor] != '\n') ++cursor;
		const auto name = xml.substr(at + 1, cursor - at - 1);
		if (name.empty()) return problem = "empty tag name at " + std::to_string(at), false;
		char quote = 0;
		for (; cursor < xml.size(); ++cursor) {
			const char c = xml[cursor];
			if (quote != 0) {
				if (c == quote) quote = 0;
				else if (c == '<') return problem = "'<' in an attribute of " + name, false;
				continue;
			}
			if (c == '"' || c == '\'') quote = c;
			else if (c == '>') break;
		}
		if (cursor >= xml.size()) return problem = "unterminated tag " + name, false;
		if (open.empty() && root_seen) return problem = "second root element " + name, false;
		root_seen = true;
		if (xml[cursor - 1] != '/') open.push_back(name);
		at = cursor + 1;
	}
	if (!open.empty()) return problem = "unclosed <" + open.back() + ">", false;
	return root_seen || (problem = "no root element", false);
}

std::string NodeAttribute(const std::string& svg, const std::string& name, const std::string& attribute) {
	const auto at = svg.find("data-n=\"" + name + "\"");
	if (at == std::string::npos) return {};
	const auto key = svg.find(" " + attribute + "=\"", at);
	if (key == std::string::npos) return {};
	const auto begin = key + attribute.size() + 3;
	return svg.substr(begin, svg.find('"', begin) - begin);
}

struct Json {
	enum class Kind { Null, Bool, Number, String, Array, Object } kind = Kind::Null;
	double                                    number = 0;
	bool                                      truth  = false;
	std::string                               text;
	std::vector<Json>                         items;
	std::vector<std::string>                  keys;

	[[nodiscard]] const Json* Find(std::string_view key) const {
		for (size_t index = 0; index < keys.size(); ++index) {
			if (keys[index] == key) return &items[index];
		}
		return nullptr;
	}
};

struct JsonReader {
	std::string_view text;
	size_t           at = 0;
	bool             ok = true;

	void Space() {
		while (at < text.size() && (text[at] == ' ' || text[at] == '\t' || text[at] == '\r' || text[at] == '\n')) ++at;
	}

	std::string String() {
		std::string out;
		++at;
		while (at < text.size() && text[at] != '"') {
			if (text[at] == '\\' && at + 1 < text.size()) {
				const char next = text[++at];
				if (next == 'u' && at + 4 < text.size()) {
					const auto code = static_cast<uint32_t>(std::stoul(std::string(text.substr(at + 1, 4)), nullptr, 16));
					if (code < 0x80u) {
						out += static_cast<char>(code);
					} else if (code < 0x800u) {
						out += static_cast<char>(0xc0u | (code >> 6u));
						out += static_cast<char>(0x80u | (code & 0x3fu));
					} else {
						out += static_cast<char>(0xe0u | (code >> 12u));
						out += static_cast<char>(0x80u | ((code >> 6u) & 0x3fu));
						out += static_cast<char>(0x80u | (code & 0x3fu));
					}
					at += 4;
				} else {
					out += next == 'n' ? '\n' : next == 't' ? '\t' : next == 'r' ? '\r' : next;
				}
			} else {
				out += text[at];
			}
			++at;
		}
		ok = ok && at < text.size();
		++at;
		return out;
	}

	Json Value() {
		Json value;
		Space();
		if (at >= text.size()) {
			ok = false;
			return value;
		}
		const char c = text[at];
		if (c == '{') {
			value.kind = Json::Kind::Object;
			++at;
			Space();
			if (at < text.size() && text[at] == '}') {
				++at;
				return value;
			}
			while (ok) {
				Space();
				if (at >= text.size() || text[at] != '"') {
					ok = false;
					break;
				}
				auto key = String();
				Space();
				if (at >= text.size() || text[at] != ':') {
					ok = false;
					break;
				}
				++at;
				value.keys.push_back(std::move(key));
				value.items.push_back(Value());
				Space();
				if (at < text.size() && text[at] == ',') {
					++at;
					continue;
				}
				ok = ok && at < text.size() && text[at] == '}';
				++at;
				break;
			}
		} else if (c == '[') {
			value.kind = Json::Kind::Array;
			++at;
			Space();
			if (at < text.size() && text[at] == ']') {
				++at;
				return value;
			}
			while (ok) {
				value.items.push_back(Value());
				Space();
				if (at < text.size() && text[at] == ',') {
					++at;
					continue;
				}
				ok = ok && at < text.size() && text[at] == ']';
				++at;
				break;
			}
		} else if (c == '"') {
			value.kind = Json::Kind::String;
			value.text = String();
		} else if (text.substr(at, 4) == "true" || text.substr(at, 5) == "false") {
			value.kind  = Json::Kind::Bool;
			value.truth = c == 't';
			at += value.truth ? 4 : 5;
		} else if (text.substr(at, 4) == "null") {
			at += 4;
		} else {
			value.kind        = Json::Kind::Number;
			const auto begin  = at;
			while (at < text.size() && std::string_view("+-0123456789.eE").find(text[at]) != std::string_view::npos) ++at;
			ok = ok && at > begin;
			value.number = ok ? std::stod(std::string(text.substr(begin, at - begin))) : 0.0;
		}
		return value;
	}
};

double NumberOf(const Json* value, double fallback = 0.0) {
	return value != nullptr && value->kind == Json::Kind::Number ? value->number : fallback;
}

int Replay(const fs::path& lines_path, const fs::path& folder) {
	std::map<std::string, size_t> stage_index;
	for (size_t stage = 0; stage < Profile::StageCount; ++stage) {
		stage_index[std::string(Profile::StageName(static_cast<Stage>(stage)))] = stage;
	}
	std::map<std::string, size_t> counter_index;
	for (size_t counter = 0; counter < Profile::CounterCount; ++counter) {
		counter_index[std::string(Profile::CounterName(static_cast<Profile::Counter>(counter)))] = counter;
	}
	std::vector<fs::path> sources;
	auto                  older = lines_path;
	older.replace_extension(".1.jsonl");
	if (fs::exists(older)) sources.push_back(older);
	sources.push_back(lines_path);
	Profile::Digest digest;
	size_t          lines = 0;
	for (const auto& source: sources) {
		std::ifstream file(source, std::ios::binary);
		std::string   text;
		while (std::getline(file, text)) {
			if (text.empty() || text == "\r") continue;
			JsonReader reader {text};
			const auto line = reader.Value();
			if (!reader.ok || line.kind != Json::Kind::Object) {
				if (file.peek() == std::char_traits<char>::eof()) break;
				std::fprintf(stderr, "%s: FAILED: %s: a line is not a JSON object\n", Name, source.string().c_str());
				return 1;
			}
			if (line.Find("meta") != nullptr) continue;
			Profile::FrameFacts facts;
			facts.number  = static_cast<uint64_t>(NumberOf(line.Find("frame")));
			facts.t       = NumberOf(line.Find("t"));
			facts.wall_ms = NumberOf(line.Find("wall_ms"));
			facts.gpu_ms  = NumberOf(line.Find("gpu_ms"), -1.0);
			if (const auto* stages = line.Find("stages")) {
				for (size_t index = 0; index < stages->keys.size(); ++index) {
					const auto it = stage_index.find(stages->keys[index]);
					if (it != stage_index.end()) facts.stage_ms[it->second] = stages->items[index].number;
				}
			}
			if (const auto* counts = line.Find("counts")) {
				for (size_t index = 0; index < counts->keys.size(); ++index) {
					const auto it = counter_index.find(counts->keys[index]);
					if (it != counter_index.end()) facts.counts[it->second] = static_cast<uint64_t>(counts->items[index].number);
				}
			}
			if (const auto* memory = line.Find("memory")) {
				facts.rss_mib  = NumberOf(memory->Find("rss_mib"));
				facts.vram_mib = NumberOf(memory->Find("vram_mib"));
			}
			std::map<std::string, double> stacks;
			if (const auto* paths = line.Find("paths")) {
				for (size_t index = 0; index < paths->keys.size(); ++index) stacks[paths->keys[index]] = paths->items[index].number;
			}
			facts.stacks       = &stacks;
			const auto* partial = line.Find("partial");
			digest.Add(facts, partial != nullptr && partial->kind == Json::Kind::Bool && partial->truth);
			lines++;
		}
	}
	fs::create_directories(folder);
	if (!digest.Write(folder)) {
		std::fprintf(stderr, "%s: FAILED: cannot write the report into %s\n", Name, folder.string().c_str());
		return 1;
	}
	std::printf("%s: replayed %zu lines into %s\n", Name, lines, folder.string().c_str());
	return 0;
}

int DrawFolded(char** argv) {
	std::map<std::string, uint64_t> stacks;
	std::ifstream                   file(argv[3], std::ios::binary);
	std::string                     text;
	while (std::getline(file, text)) {
		const auto space = text.rfind(' ');
		if (space == std::string::npos) continue;
		stacks[text.substr(0, space)] = std::stoull(text.substr(space + 1));
	}
	const auto optional = [](const char* value) {
		return std::string_view(value) == "-" ? std::optional<double>() : std::optional<double>(std::stod(value));
	};
	Profile::FlameHeader header;
	header.run         = argv[5];
	header.frames      = std::stoull(argv[6]);
	header.open_frames = std::stoull(argv[7]);
	header.wall_ms     = std::stod(argv[8]);
	header.median_ms   = optional(argv[9]);
	header.p90_ms      = optional(argv[10]);
	header.seconds     = std::stod(argv[11]);
	header.gpu_busy    = optional(argv[12]);
	const auto    svg = Profile::FlameSvg(stacks, header);
	std::ofstream out(argv[4], std::ios::binary);
	out.write(svg.data(), static_cast<std::streamsize>(svg.size()));
	return out.good() ? 0 : 1;
}

void Spin(std::chrono::microseconds span) {
	const auto until = std::chrono::steady_clock::now() + span;
	while (std::chrono::steady_clock::now() < until) {
	}
}

void SyntheticFrames(int frames) {
	for (int frame = 0; frame < frames; ++frame) {
		Profile::Count(Profile::Counter::Draws, 3);
		Profile::Count(Profile::Counter::GuestFlips);
		{
			const Scope prepare(Stage::PrepareBindings);
			const Scope tables(Stage::Tables);
			Spin(std::chrono::microseconds(300));
		}
		{
			const Scope commit(Stage::Commit);
			const Scope heap(Stage::ImageHeap);
			Spin(std::chrono::microseconds(200));
		}
		{
			const Scope readback(Stage::Readback);
			const Scope wait(Stage::WaitGpu);
			std::this_thread::sleep_for(std::chrono::milliseconds(2));
		}
		Profile::EndFrame(-1);
	}
}

void CheckRun(const fs::path& folder, int frames) {
	Require(fs::exists(folder / "frames.jsonl"), "frames.jsonl is missing in " + folder.string());
	const auto  svg = Read(folder / "flame.svg");
	std::string problem;
	Require(!svg.empty(), "flame.svg is missing or empty");
	Require(WellFormed(svg, problem), "flame.svg is not well formed: " + problem);
	Require(Contains(svg, "<svg xmlns=\"http://www.w3.org/2000/svg\""), "flame.svg has no svg root");
	Require(Contains(svg, "wait_gpu") && Contains(svg, "image_heap") && Contains(svg, "tables"),
	        "flame.svg lacks the stages that ran");
	const auto folded = Read(folder / "frames.folded");
	Require(Contains(folded, "execute;readback;wait_gpu "), "frames.folded lacks execute;readback;wait_gpu: " + folded);
	const auto report = Read(folder / "report.md");
	Require(Contains(report, std::to_string(frames) + " frames in"),
	        "report.md does not count " + std::to_string(frames) + " frames: " + report);
	Require(Contains(report, "stage shares of wall time") && Contains(report, "wait_gpu") && Contains(report, "worst 5 frames"),
	        "report.md lacks its sections: " + report);
}

fs::path Scratch(const fs::path& base, const std::string& name) {
	const auto folder = base / name;
	std::error_code error;
	fs::remove_all(folder, error);
	fs::create_directories(folder);
	return folder;
}

void Touch(const fs::path& path, size_t bytes) {
	fs::create_directories(path.parent_path());
	std::ofstream(path, std::ios::binary) << std::string(bytes, 'x');
}

int Unit(const fs::path& base) {
	for (const char* value: {static_cast<const char*>(nullptr), "", "  ", "1", "on", "AUTO", "true"}) {
		const auto target = Profile::ParseTarget(value);
		Require(target.on && target.automatic, std::string("default target for ") + (value != nullptr ? value : "null"));
	}
	for (const char* value: {"0", "off", "OFF", " 0 ", "false", "No", "none"}) {
		Require(!Profile::ParseTarget(value).on, std::string("opt-out for ") + value);
	}
	const auto explicit_target = Profile::ParseTarget("/tmp/some run");
	Require(explicit_target.on && !explicit_target.automatic && explicit_target.folder == "/tmp/some run",
	        "an explicit folder is used as given");

	std::string problem;
	std::map<std::string, uint64_t> stacks {{"execute;wait_gpu", 3000}, {"execute;tables", 1000}, {"record;a&b<c>", 500}};
	Profile::FlameHeader            header;
	header.run       = "run <1> & more";
	header.frames    = 2;
	header.wall_ms   = 4.5;
	header.median_ms = 2.25;
	header.p90_ms    = 2.5;
	header.seconds   = 0.5;
	header.gpu_busy  = 0.4;
	const auto svg   = Profile::FlameSvg(stacks, header);
	Require(WellFormed(svg, problem), "FlameSvg output is not well formed: " + problem);
	Require(Contains(svg, "<rect id=\"bg\" width=\"100%\" height=\"100%\" fill=\"#0d0e12\"/>"), "the background is dark");
	Require(Contains(svg, ">all threads \xc2\xb7 2.25 ms/frame</text>"), "the root carries the time per frame: " + svg);
	Require(Contains(svg, ">execute \xc2\xb7 2.00 ms/frame \xc2\xb7 88.9 %</text>"), "a thread carries its time per frame and share");
	Require(Contains(svg, "data-n=\"execute\" data-c=\"execute\" data-v=\"4000\" data-ms=\"2.00\" data-pct=\"88.9\" data-tot=\"4.0\""),
	        "the run total is kept for the tooltip");
	Require(NodeAttribute(svg, "wait_gpu", "data-c") == "wait" && NodeAttribute(svg, "wait_gpu", "fill") == "#fbbf24", "a GPU wait is amber");
	Require(NodeAttribute(svg, "execute", "fill") == "#38bdf8" && NodeAttribute(svg, "all threads", "fill") == "#27272f",
	        "a thread has its own colour");
	Require(Contains(svg, "data-n=\"tables\" data-c=\"execute\""), "a stage without its own colour takes its thread's");
	Require(Contains(svg, "data-n=\"a&amp;b&lt;c&gt;\" data-c=\"record\""), "names are escaped and keep their thread's colour");
	Require(Contains(svg, ">run &lt;1&gt; &amp; more</text>"), "the run name is escaped");
	Require(Contains(svg, "2 frames \xc2\xb7 median 2.2 ms \xc2\xb7 p90 2.5 ms \xc2\xb7 4.0 fps \xc2\xb7 run 0.5 s \xc2\xb7 GPU busy 40.0 %"),
	        "the header: " + svg);
	Require(Contains(svg, "<script><![CDATA[") && Contains(svg, "id=\"q\"") && Contains(svg, "id=\"reset\"") && Contains(svg, "id=\"idle\""),
	        "the page carries its search, zoom and idle controls");
	Require(svg.find("data-n=\"wait_gpu\"") < svg.find("data-n=\"tables\""), "the larger child comes first");
	Require(WellFormed(Profile::FlameSvg({}, Profile::FlameHeader {}), problem), "an empty flame graph is well formed: " + problem);
	Require(Contains(Profile::FlameSvg({}, Profile::FlameHeader {}), "0 frames \xc2\xb7 median n/a \xc2\xb7 p90 n/a \xc2\xb7 n/a fps"),
	        "an empty run says what it lacks");

	std::map<std::string, uint64_t> narrow {{"execute;dispatch", 500000}, {"execute;pipeline_lookup", 85034}, {"execute;urgent", 17000},
	                                        {"execute;idle", 397966}, {"compile;compile_wait", 1}};
	Profile::FlameHeader            narrow_header;
	narrow_header.frames  = 10;
	narrow_header.wall_ms = 1000.0;
	const auto elided     = Profile::FlameSvg(narrow, narrow_header);
	Require(Contains(elided, ">pipeline\xe2\x80\xa6</text>"), "a long name is elided at a word: " + elided);
	Require(!Contains(elided, ">pipeline_l") && !Contains(elided, ">urg<") && Contains(elided, "data-n=\"urgent\""),
	        "a name is never cut inside a word");
	Require(Contains(elided, "data-n=\"urgent\" data-c=\"execute\" data-v=\"17000\" data-ms=\"1.70\" data-pct=\"1.7\" data-tot=\"17.0\"><rect"),
	        "a box too narrow for its name stays, without a label");
	Require(elided.find("data-n=\"idle\"") > elided.find("data-n=\"urgent\""), "idle comes last, after smaller boxes");
	Require(NodeAttribute(elided, "idle", "fill") == "#3f3f46" && Contains(elided, "<g class=\"n q\" id=\"n5\" data-p=\"n1\" data-n=\"idle\""),
	        "idle is muted: " + elided);
	Require(NodeAttribute(elided, "compile_wait", "fill") == "#ef4444" && NodeAttribute(elided, "compile", "fill") == "#ef4444",
	        "compiles are red");
	Require(Contains(elided, " display=\"none\"><rect"), "a box under half a pixel is hidden until zoomed");

	Profile::Digest digest;
	Require(digest.Empty(), "a new digest is empty");
	std::map<std::string, double> first {{"execute;wait_gpu", 3.0}, {"execute;tables", 1.0}};
	std::map<std::string, double> open {{"execute;wait_gpu", 40.0}};
	for (int frame = 1; frame <= 100; ++frame) {
		Profile::FrameFacts facts;
		facts.number  = static_cast<uint64_t>(frame);
		facts.wall_ms = 9.0 + frame;
		facts.gpu_ms  = frame % 10 == 0 ? 5.0 : -1.0;
		facts.stage_ms[static_cast<size_t>(Stage::WaitGpu)] = 3.0;
		facts.stage_ms[static_cast<size_t>(Stage::Tables)]  = 1.0;
		facts.stacks = &first;
		digest.Add(facts, false);
	}
	Profile::FrameFacts pending;
	pending.number  = 101;
	pending.wall_ms = 2000.0;
	pending.stacks  = &open;
	digest.Add(pending, true);
	digest.Add(pending, true);
	const auto merged = digest.Stacks();
	Require(merged.at("execute;wait_gpu") == 100u * 3000u + 40000u, "a partial frame counts once");
	Require(merged.at("execute;tables") == 100u * 1000u, "stacks add up");
	Require(digest.Frames() == 100, "only full frames are counted");
	const auto report = digest.Report("synthetic");
	Require(Contains(report, "100 frames in") && Contains(report, "p50 59.500") && Contains(report, "max 109.000"),
	        "percentiles: " + report);
	Require(Contains(report, "gpu busy ms: 10 frames"), "gpu samples: " + report);
	Require(Contains(report, "frame 100: 109.000 ms, mostly wait_gpu"), "worst frames: " + report);
	Require(Contains(digest.Folded(), "execute;tables 100000\n"), "folded stacks");
	Require(!Contains(report, "rendering: failed") && !Contains(report, "without a bound framebuffer"),
	        "a normal run has no failure banner: " + report);

	const auto verdict = [&](Profile::Counter counter, uint64_t value) {
		Profile::Digest run;
		Profile::FrameFacts facts;
		facts.number  = 1;
		facts.wall_ms = 10.0;
		facts.stacks  = &first;
		facts.counts[static_cast<size_t>(counter)] = value;
		run.Add(facts, false);
		return run.Report("synthetic");
	};
	const auto unbound = verdict(Profile::Counter::UnboundDraws, 46956);
	Require(!Contains(unbound, "rendering: failed") && Contains(unbound, "rendering: no skipped operations"),
	        "draws without a framebuffer are not a failure: " + unbound);
	Require(Contains(unbound, "46956 draws without a bound framebuffer or pixel shader (not failures"),
	        "the unbound draws are reported with what they are: " + unbound);
	const auto dropped = verdict(Profile::Counter::Skipped, 3);
	Require(Contains(dropped, "rendering: failed (3 skipped operations, 0 null images)"),
	        "dropped draws are a failure: " + dropped);
	const auto no_image = verdict(Profile::Counter::NullImages, 2);
	Require(Contains(no_image, "rendering: failed (0 skipped operations, 2 null images)"),
	        "null images are a failure: " + no_image);

	const auto runs = Scratch(base, "runs");
	const auto now  = std::time(nullptr);
	const auto a    = Profile::NewRunFolder(runs, now);
	const auto b    = Profile::NewRunFolder(runs, now);
	Require(!a.empty() && !b.empty() && a != b && fs::is_directory(a) && fs::is_directory(b), "two runs in one second get two folders");
	Require(a.filename().string().size() == 19, "the run folder is named by date and time: " + a.filename().string());
	fs::remove_all(runs);

	const auto prune = Scratch(base, "prune");
	for (int day = 1; day <= 6; ++day) Touch(prune / ("2026-01-0" + std::to_string(day) + "_10-00-00") / "frames.jsonl", 100);
	fs::create_directories(prune / "keepme");
	Touch(prune / "notes.txt", 10);
	for (int day = 1; day <= 6; ++day) {
		fs::last_write_time(prune / ("2026-01-0" + std::to_string(day) + "_10-00-00") / "frames.jsonl",
		                    fs::file_time_type::clock::now() - std::chrono::hours(1));
	}
	Require(Profile::PruneRuns(prune, 3, 0) == 3, "the count cap removes the oldest runs");
	Require(!fs::exists(prune / "2026-01-01_10-00-00") && !fs::exists(prune / "2026-01-03_10-00-00") &&
	            fs::exists(prune / "2026-01-04_10-00-00") && fs::exists(prune / "2026-01-06_10-00-00"),
	        "the newest runs stay");
	Require(fs::exists(prune / "keepme") && fs::exists(prune / "notes.txt"), "pruning touches only run folders");
	Require(Profile::PruneRuns(prune, UINT32_MAX, 250) == 1 && !fs::exists(prune / "2026-01-04_10-00-00"),
	        "the size cap removes the oldest run first");
	Touch(prune / "2026-01-02_10-00-00" / "frames.jsonl", 100);
	Require(Profile::PruneRuns(prune, 1, 0) == 1 && fs::exists(prune / "2026-01-02_10-00-00") &&
	            fs::exists(prune / "2026-01-06_10-00-00"),
	        "a folder written to in the last minute is never removed");
	Require(Profile::PruneRuns(prune, UINT32_MAX, 0) == 0, "no limit removes nothing");
	fs::remove_all(prune);

	const auto digest_dir = Scratch(base, "digest" );
	Require(!digest.Write(digest_dir / "run"), "writing into a missing folder fails cleanly");
	return g_failures;
}

int Run(const fs::path& base, const std::string& mode) {
	const auto work = Scratch(base, mode);
	fs::current_path(work);
	if (mode == "default") {
		SetEnvironment("KYTY_FRAME_PROFILE", "");
		SetEnvironment("KYTY_FRAME_PROFILE_GPU_EVERY", "0");
	} else if (mode == "off") {
		SetEnvironment("KYTY_FRAME_PROFILE", "off");
	} else {
		SetEnvironment("KYTY_FRAME_PROFILE", (work / "chosen").string().c_str());
		SetEnvironment("KYTY_FRAME_PROFILE_GPU_EVERY", "0");
	}
	Require(!Profile::On(), "the profile is off before it is configured");
	Profile::NameThread("Thread_GpuExecute");
	if (mode == "off") {
		Require(!Profile::On(), "KYTY_FRAME_PROFILE=off keeps the profile off");
		Require(!fs::exists(work / "_FrameProfile"), "KYTY_FRAME_PROFILE=off writes nothing");
		return g_failures;
	}
	Require(Profile::On(), "the profile starts by itself in mode " + mode);
	SyntheticFrames(12);
	Profile::Stop();
	if (mode == "default") {
		std::vector<fs::path> runs;
		for (const auto& entry: fs::directory_iterator(work / "_FrameProfile")) runs.push_back(entry.path());
		Require(runs.size() == 1, "one run folder in _FrameProfile");
		if (runs.size() == 1) CheckRun(runs.front(), 12);
	} else {
		CheckRun(work / "chosen", 12);
		Require(!fs::exists(work / "_FrameProfile"), "an explicit folder does not create _FrameProfile");
	}
	return g_failures;
}

#ifndef _WIN32
double CpuSeconds(clockid_t clock) {
	timespec spec {};
	clock_gettime(clock, &spec);
	return static_cast<double>(spec.tv_sec) + static_cast<double>(spec.tv_nsec) / 1e9;
}

double WallSeconds() {
	return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

void Nested() {
	const Scope a(Stage::PrepareBindings);
	const Scope b(Stage::Tables);
	const Scope c(Stage::DescriptorWrites);
}

int Bench(const fs::path& base) {
	constexpr int Loops = 3'000'000;
	const auto    work  = Scratch(base, "bench");
	fs::current_path(work);

	auto timed = [](auto&& body) {
		const auto begin = WallSeconds();
		body();
		return (WallSeconds() - begin) * 1e9 / Loops;
	};
	const double off_scope = timed([] { for (int i = 0; i < Loops; ++i) Nested(); }) / 3.0;
	const double off_count = timed([] { for (int i = 0; i < Loops; ++i) Profile::Count(Profile::Counter::Draws); });

	SetEnvironment("KYTY_FRAME_PROFILE", "");
	SetEnvironment("KYTY_FRAME_PROFILE_GPU_EVERY", "0");
	Profile::NameThread("Thread_GpuExecute");
	Require(Profile::On(), "the profile is on");
	const double on_scope = timed([] { for (int i = 0; i < Loops; ++i) Nested(); }) / 3.0;
	const double on_count = timed([] { for (int i = 0; i < Loops; ++i) Profile::Count(Profile::Counter::Draws); });
	const double on_op    = timed([] {
        for (int i = 0; i < Loops; ++i) {
            const Profile::Operation op(Stage::Draw, Profile::OpKind::Draw);
            Profile::NoteShader(7);
        }
    });

	std::atomic<bool> stop {false};
	std::vector<std::thread> helpers;
	const char* names[] = {"Thread_Gpu", "Thread_GpuResolve", "Thread_GpuRecord", "Thread_GpuSubmitAhead", "Thread_GuestMirror",
	                       "Thread_PipelineA", "Thread_PipelineB", "Thread_PipelineC", "Thread_PipelineD", "Thread_Other1",
	                       "Thread_Other2", "Thread_Other3"};
	for (const char* name: names) {
		helpers.emplace_back([&stop, name] {
			Profile::NameThread(name);
			for (int i = 0; i < 200; ++i) Nested();
			while (!stop.load(std::memory_order_relaxed)) std::this_thread::sleep_for(std::chrono::milliseconds(10));
		});
	}
	std::this_thread::sleep_for(std::chrono::milliseconds(300));

	const double idle_begin = CpuSeconds(CLOCK_PROCESS_CPUTIME_ID);
	const double idle_wall  = WallSeconds();
	std::this_thread::sleep_for(std::chrono::seconds(3));
	const double idle_cpu_per_s = (CpuSeconds(CLOCK_PROCESS_CPUTIME_ID) - idle_begin) / (WallSeconds() - idle_wall);

	constexpr int Frames = 1500;
	std::vector<double> ends;
	ends.reserve(Frames);
	const double process_begin = CpuSeconds(CLOCK_PROCESS_CPUTIME_ID);
	const double main_begin    = CpuSeconds(CLOCK_THREAD_CPUTIME_ID);
	const double frames_wall   = WallSeconds();
	for (int frame = 0; frame < Frames; ++frame) {
		for (int i = 0; i < 40; ++i) Nested();
		Profile::Count(Profile::Counter::Draws, 40);
		const auto begin = WallSeconds();
		Profile::EndFrame(-1);
		ends.push_back((WallSeconds() - begin) * 1e6);
		std::this_thread::sleep_for(std::chrono::milliseconds(3));
	}
	const double process_cpu = CpuSeconds(CLOCK_PROCESS_CPUTIME_ID) - process_begin;
	const double main_cpu    = CpuSeconds(CLOCK_THREAD_CPUTIME_ID) - main_begin;
	const double frames_span = WallSeconds() - frames_wall;
	stop.store(true, std::memory_order_relaxed);
	for (auto& helper: helpers) helper.join();
	Profile::Stop();

	std::ranges::sort(ends);
	double mean = 0;
	for (const double value: ends) mean += value;
	mean /= static_cast<double>(ends.size());
	const double writer_us = std::max(0.0, (process_cpu - main_cpu - idle_cpu_per_s * frames_span) / Frames * 1e6);

	std::vector<fs::path> runs;
	for (const auto& entry: fs::directory_iterator(work / "_FrameProfile")) runs.push_back(entry.path());
	std::string text = Read(runs.front() / "frames.jsonl");
	const double line_bytes = static_cast<double>(text.size()) / Frames;

	Profile::Digest digest;
	std::map<std::string, double> stacks;
	for (int kind = 0; kind < 8; ++kind) {
		for (int a = 0; a < 6; ++a) {
			for (int b = 0; b < 6; ++b) stacks["kind" + std::to_string(kind) + ";a" + std::to_string(a) + ";b" + std::to_string(b)] = 0.1 + a + b;
		}
	}
	for (int frame = 1; frame <= 20000; ++frame) {
		Profile::FrameFacts facts;
		facts.number  = static_cast<uint64_t>(frame);
		facts.wall_ms = 16.0;
		facts.stacks  = &stacks;
		digest.Add(facts, false);
	}
	const double write_begin = WallSeconds();
	digest.Write(Scratch(base, "bench-digest"));
	const double write_ms = (WallSeconds() - write_begin) * 1e3;

	std::printf("scope off %.2f ns, on %.2f ns (nested 3)\n", off_scope, on_scope);
	std::printf("count off %.2f ns, on %.2f ns\n", off_count, on_count);
	std::printf("operation on %.2f ns\n", on_op);
	std::printf("EndFrame with %zu threads attached: mean %.2f us, p50 %.2f us, p99 %.2f us\n", sizeof(names) / sizeof(names[0]) + 1,
	            mean, ends[ends.size() / 2], ends[ends.size() * 99 / 100]);
	std::printf("writer thread: %.2f us of CPU per frame, %.3f ms of CPU per second idle\n", writer_us, idle_cpu_per_s * 1e3);
	std::printf("frames.jsonl: %.0f bytes per frame\n", line_bytes);
	std::printf("report files every 30 s: %.2f ms (%zu stacks, 20000 frames)\n", write_ms, stacks.size());
	std::printf("frames paced at %.2f ms\n", frames_span / Frames * 1e3);
	return g_failures;
}
#endif

}

int main(int argc, char** argv) {
	const std::string mode = argc >= 3 ? argv[2] : "";
	if (mode == "svg" && argc == 13) return DrawFolded(argv);
	if (mode == "replay" && argc == 5) return Replay(argv[3], argv[4]);
	if (argc != 3) {
		std::fprintf(stderr,
		             "usage: %s <scratch directory> unit|default|off|explicit\n"
		             "       %s - replay <frames.jsonl> <run folder>\n"
		             "       %s - svg <frames.folded> <flame.svg> <run> <frames> <open frames> <wall ms> <median|-> <p90|-> <seconds> <gpu busy|->\n",
		             argv[0], argv[0], argv[0]);
		return 2;
	}
	const fs::path base = fs::absolute(argv[1]);
	fs::create_directories(base);
	#ifndef _WIN32
	if (mode == "bench") {
		const int result = Bench(base);
		return result == 0 ? 0 : 1;
	}
#endif
	const int         failed = mode == "unit" ? Unit(base) : Run(base, mode);
	if (failed != 0) return 1;
	std::printf("%s: ok %s\n", Name, mode.c_str());
	return 0;
}

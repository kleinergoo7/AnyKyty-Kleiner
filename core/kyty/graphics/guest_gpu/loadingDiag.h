#ifndef EMULATOR_INCLUDE_EMULATOR_GRAPHICS_LOADINGDIAG_H_
#define EMULATOR_INCLUDE_EMULATOR_GRAPHICS_LOADINGDIAG_H_

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <sstream>
#include <string>
#include <string_view>

// Optional, read-only diagnostics for the front-end loading/out-of-band draw.
//
// Everything here is pure CPU logic so it is unit-testable without a Vulkan
// device.  The callers in the renderer and the presenter only fill a Sample /
// PresentSample and print the formatted line; the environment check keeps the
// diagnostic completely inert unless KYTY_DIAG_LOADING is set to a non-zero
// value.  No geometry, viewport, scissor or FSR state is changed here.
namespace Libs::Graphics::LoadingDiag {

inline bool Enabled() {
	static const bool enabled = [] {
		const char* value = std::getenv("KYTY_DIAG_LOADING");
		return value != nullptr && std::strcmp(value, "1") == 0;
	}();
	return enabled;
}

struct Extent {
	uint32_t width  = 0;
	uint32_t height = 0;

	[[nodiscard]] bool Valid() const { return width != 0 && height != 0; }
	bool operator==(const Extent& other) const = default;
};

struct Rect {
	int32_t left   = 0;
	int32_t top    = 0;
	int32_t right  = 0;
	int32_t bottom = 0;

	[[nodiscard]] bool Valid() const { return right > left && bottom > top; }
	[[nodiscard]] uint32_t Width() const {
		return right > left ? static_cast<uint32_t>(right - left) : 0u;
	}
	[[nodiscard]] uint32_t Height() const {
		return bottom > top ? static_cast<uint32_t>(bottom - top) : 0u;
	}
	[[nodiscard]] Extent Size() const { return {Width(), Height()}; }
	bool operator==(const Rect& other) const = default;
};

// Normalizes a pair of opposite corners.  Guest viewports commonly have a
// negative Y scale, so the raw offsets arrive as bottom/top rather than
// top/bottom; without normalization a 960x540 viewport would look 960x0 and
// the half-size decision would be lost.
[[nodiscard]] inline Rect NormalizeRect(int32_t x0, int32_t y0, int32_t x1, int32_t y1) {
	return {std::min(x0, x1), std::min(y0, y1), std::max(x0, x1), std::max(y0, y1)};
}

[[nodiscard]] inline Rect ViewportRect(float xscale, float xoffset, float yscale,
                                       float yoffset) {
	return NormalizeRect(static_cast<int32_t>(std::lround(xoffset - xscale)),
	                     static_cast<int32_t>(std::lround(yoffset - yscale)),
	                     static_cast<int32_t>(std::lround(xoffset + xscale)),
	                     static_cast<int32_t>(std::lround(yoffset + yscale)));
}

[[nodiscard]] inline bool ParseExtent(std::string_view text, Extent& extent) {
	const auto x = text.find('x');
	if (x == std::string_view::npos || x == 0 || x + 1 >= text.size()) {
		return false;
	}
	auto parse = [](std::string_view part, uint32_t& value) {
		if (part.empty()) return false;
		uint64_t parsed = 0;
		for (const char ch: part) {
			if (ch < '0' || ch > '9') return false;
			parsed = parsed * 10u + static_cast<uint32_t>(ch - '0');
			if (parsed > UINT32_MAX) return false;
		}
		if (parsed == 0) return false;
		value = static_cast<uint32_t>(parsed);
		return true;
	};
	Extent parsed {};
	if (!parse(text.substr(0, x), parsed.width) || !parse(text.substr(x + 1), parsed.height)) {
		return false;
	}
	extent = parsed;
	return true;
}

// The guest output resolution comes from APS5_OUTPUT_RESOLUTION.  Config's
// screen_width/height are the host window, which must not be used to decide
// whether the guest target is half-size.
[[nodiscard]] inline Extent OutputExtent(const char* override_text, Extent fallback) {
	Extent parsed {};
	if (override_text != nullptr && ParseExtent(override_text, parsed)) {
		return parsed;
	}
	return fallback;
}

struct TextureInfo {
	uint64_t address   = 0;
	Extent   extent {};
	uint32_t format    = 0;
	uint32_t tile_mode = 0;
	bool     valid     = false;
};

struct FsrInfo {
	bool     enabled      = false;
	uint64_t revision     = 0;
	uint32_t recursion[2] = {0, 0};
	uint32_t window_left  = 0;
	uint32_t window_right = 0;
	std::array<uint32_t, 4> control_points_x {};
	std::array<uint32_t, 4> control_points_y {};
	std::array<uint32_t, 2> alpha_x {};
	std::array<uint32_t, 2> alpha_y {};
	Rect     window {};
	bool     window_valid = false;
};

struct Sample {
	const char* draw_name = "draw";
	uint32_t    frame     = 0;

	// Effective draw target (guest mip included) and the raw
	// CB_COLOR0_ATTRIB2 MIP0_WIDTH/MIP0_HEIGHT + 1 values.
	Extent   target {};
	Extent   target_attrib2 {};
	uint64_t target_address = 0;
	uint64_t target_size    = 0;

	// Guest output resolution (APS5_OUTPUT_RESOLUTION) and the host window
	// extent (Config::GetScreenWidth/Height).  The output extent, not the
	// window, decides whether the guest target is half-size.
	Extent display {};
	Extent window {};

	Rect viewport {};
	Rect scissor {};
	Rect viewport_scissor {};

	std::array<TextureInfo, 4> textures {};
	uint32_t                   texture_count = 0;
	uint32_t                   image_total  = 0;
	uint32_t                   table_images = 0;
	uint32_t                   heap_images  = 0;
	uint32_t                   ps_inputs    = 0;
	uint32_t                   param_export_mask = 0;
	bool                       rect_skip    = false;

	// Flattened shader user data (root constants / vertex constants the guest
	// made available to the shaders).  Empty for draws that carry none.
	std::array<uint32_t, 8> user_data {};
	uint32_t                user_data_count = 0;

	uint32_t index_count    = 0;
	uint32_t instance_count = 1;
	bool     indexed        = true;
	uint32_t prim_type      = 0;
	bool     rect_list      = false;

	uint32_t vertex_buffer_count = 0;
	uint64_t vertex0_address     = 0;
	uint32_t vertex0_stride      = 0;
	uint32_t vertex0_records     = 0;

	FsrInfo fsr {};
};

struct Analysis {
	bool target_half       = false;
	bool viewport_half     = false;
	bool scissor_half      = false;
	bool vport_scissor_half = false;
	bool fsr_active        = false;
	bool fsr_window_half   = false;
	bool texture_full      = false;
	bool texture_into_half = false;
	bool fullscreen_like   = false;
	bool candidate         = false;
	const char* verdict    = "full-size";
};

// A region is half-size only when both dimensions are exactly half of the
// reference.  It intentionally does not snap arbitrary ratios: the loading
// artifact is a 2x difference and guessing other ratios would hide a real
// resolution-class bug.
[[nodiscard]] inline bool IsHalfExtent(const Extent& candidate, const Extent& reference) {
	return reference.Valid() && candidate.Valid() &&
	       static_cast<uint64_t>(candidate.width) * 2u == reference.width &&
	       static_cast<uint64_t>(candidate.height) * 2u == reference.height;
}

[[nodiscard]] inline Analysis Analyze(const Sample& sample) {
	Analysis analysis;
	const auto& display = sample.display;
	analysis.target_half = IsHalfExtent(sample.target, display);
	analysis.viewport_half = IsHalfExtent(sample.viewport.Size(), display);
	analysis.scissor_half = IsHalfExtent(sample.scissor.Size(), display);
	analysis.vport_scissor_half = IsHalfExtent(sample.viewport_scissor.Size(), display);
	analysis.fsr_active = sample.fsr.enabled;
	analysis.fsr_window_half =
	    sample.fsr.enabled && sample.fsr.window_valid &&
	    IsHalfExtent(sample.fsr.window.Size(), sample.target.Valid() ? sample.target : display);

	const auto reference = display.Valid() ? display : sample.target;
	for (uint32_t i = 0; i < sample.texture_count && i < sample.textures.size(); ++i) {
		const auto& texture = sample.textures[i];
		if (texture.valid && reference.Valid() && texture.extent.width >= reference.width &&
		    texture.extent.height >= reference.height) {
			analysis.texture_full = true;
			break;
		}
	}

	analysis.fullscreen_like = sample.rect_list || sample.index_count <= 6u;
	const bool half_output = analysis.target_half || analysis.viewport_half ||
	                         analysis.scissor_half || analysis.vport_scissor_half;
	analysis.texture_into_half = analysis.texture_full && half_output;
	analysis.candidate = half_output || analysis.fsr_active || analysis.fsr_window_half ||
	                     (analysis.fullscreen_like && analysis.texture_full);

	if (analysis.target_half &&
	    (analysis.viewport_half || analysis.scissor_half || analysis.vport_scissor_half)) {
		analysis.verdict = "half render target and half viewport/scissor";
	} else if (analysis.target_half) {
		analysis.verdict = "half render target";
	} else if (analysis.viewport_half) {
		analysis.verdict = "half viewport";
	} else if (analysis.scissor_half || analysis.vport_scissor_half) {
		analysis.verdict = "half scissor";
	} else if (analysis.fsr_window_half) {
		analysis.verdict = "half FSR window";
	} else if (analysis.fsr_active) {
		analysis.verdict = "FSR enabled";
	} else if (analysis.texture_full && analysis.fullscreen_like) {
		analysis.verdict = "full-size texture on full-size output";
	}
	return analysis;
}

enum class LoadingSource : uint32_t {
	Unknown,
	HalfGeometry,
	FsrWindow,
	FullSizeTexture1To1,
	TextureUpscale,
};

// Classifies a loading-path draw from the fields the rect-list capture logs.
// It deliberately separates a full-size 1:1 draw (the quarter is already in
// the guest texture or a later pass is missing) from geometry that is actually
// half-size (target/viewport/scissor).
[[nodiscard]] inline LoadingSource ClassifySource(const Sample& sample, const Analysis& analysis) {
	if (analysis.fsr_active || analysis.fsr_window_half) return LoadingSource::FsrWindow;
	if (analysis.target_half || analysis.viewport_half || analysis.scissor_half ||
	    analysis.vport_scissor_half) {
		return LoadingSource::HalfGeometry;
	}
	if (sample.texture_count != 0 && sample.textures[0].valid && sample.target.Valid()) {
		const auto& texture = sample.textures[0].extent;
		if (texture.width < sample.target.width || texture.height < sample.target.height) {
			return LoadingSource::TextureUpscale;
		}
		if (texture.width >= sample.target.width && texture.height >= sample.target.height) {
			return LoadingSource::FullSizeTexture1To1;
		}
	}
	return LoadingSource::Unknown;
}

[[nodiscard]] inline const char* SourceName(LoadingSource source) {
	switch (source) {
		case LoadingSource::HalfGeometry: return "half geometry";
		case LoadingSource::FsrWindow: return "FSR window";
		case LoadingSource::FullSizeTexture1To1: return "full-size texture 1:1";
		case LoadingSource::TextureUpscale: return "texture upscale";
		case LoadingSource::Unknown: break;
	}
	return "unknown";
}

[[nodiscard]] inline const char* YesNo(bool value) {
	return value ? "yes" : "no";
}

// Identifies the draw state the line describes, so a title that repeats the
// same fullscreen pass every frame consumes one log line instead of the whole
// budget before the loading artwork appears.
[[nodiscard]] inline uint64_t StateHash(const Sample& sample) {
	uint64_t hash = 1469598103934665603ull;
	const auto mix = [&hash](uint64_t value) {
		hash ^= value;
		hash *= 1099511628211ull;
	};
	mix(sample.target.width);
	mix(sample.target.height);
	mix(sample.target_attrib2.width);
	mix(sample.target_attrib2.height);
	mix(sample.display.width);
	mix(sample.display.height);
	mix(static_cast<uint32_t>(sample.viewport.left));
	mix(static_cast<uint32_t>(sample.viewport.top));
	mix(static_cast<uint32_t>(sample.viewport.right));
	mix(static_cast<uint32_t>(sample.viewport.bottom));
	mix(static_cast<uint32_t>(sample.scissor.left));
	mix(static_cast<uint32_t>(sample.scissor.top));
	mix(static_cast<uint32_t>(sample.scissor.right));
	mix(static_cast<uint32_t>(sample.scissor.bottom));
	mix(static_cast<uint32_t>(sample.viewport_scissor.left));
	mix(static_cast<uint32_t>(sample.viewport_scissor.top));
	mix(static_cast<uint32_t>(sample.viewport_scissor.right));
	mix(static_cast<uint32_t>(sample.viewport_scissor.bottom));
	mix(sample.index_count);
	mix(sample.instance_count);
	mix(sample.prim_type);
	mix(sample.rect_list ? 1u : 0u);
	for (uint32_t i = 0; i < sample.texture_count && i < sample.textures.size(); ++i) {
		mix(sample.textures[i].address);
		mix(sample.textures[i].extent.width);
		mix(sample.textures[i].extent.height);
		mix(sample.textures[i].format);
	}
	for (uint32_t i = 0; i < sample.user_data_count && i < sample.user_data.size(); ++i) {
		mix(sample.user_data[i]);
	}
	mix(sample.fsr.enabled ? 1u : 0u);
	mix(sample.fsr.revision);
	mix(sample.fsr.window_left);
	mix(sample.fsr.window_right);
	for (const auto value: sample.fsr.control_points_y) mix(value);
	return hash;
}

[[nodiscard]] inline std::string Format(const Sample& sample, const Analysis& analysis,
                                       bool raw = false) {
	std::ostringstream out;
	out << "[loading-diag]" << (raw ? " raw" : "") << " draw=" << sample.draw_name
	    << " frame=" << sample.frame
	    << " target=" << sample.target.width << 'x' << sample.target.height
	    << " attrib2=" << sample.target_attrib2.width << 'x' << sample.target_attrib2.height
	    << " target_addr=0x" << std::hex << sample.target_address << std::dec
	    << " target_bytes=" << sample.target_size
	    << " display=" << sample.display.width << 'x' << sample.display.height
	    << " window=" << sample.window.width << 'x' << sample.window.height
	    << " target_half=" << YesNo(analysis.target_half)
	    << " viewport=(" << sample.viewport.left << ',' << sample.viewport.top << ")-("
	    << sample.viewport.right << ',' << sample.viewport.bottom << ") "
	    << sample.viewport.Width() << 'x' << sample.viewport.Height()
	    << " viewport_half=" << YesNo(analysis.viewport_half)
	    << " scissor=(" << sample.scissor.left << ',' << sample.scissor.top << ")-("
	    << sample.scissor.right << ',' << sample.scissor.bottom << ") "
	    << sample.scissor.Width() << 'x' << sample.scissor.Height()
	    << " scissor_half=" << YesNo(analysis.scissor_half)
	    << " vport_scissor=(" << sample.viewport_scissor.left << ','
	    << sample.viewport_scissor.top << ")-(" << sample.viewport_scissor.right << ','
	    << sample.viewport_scissor.bottom << ") " << sample.viewport_scissor.Width() << 'x'
	    << sample.viewport_scissor.Height()
	    << " vport_scissor_half=" << YesNo(analysis.vport_scissor_half)
	    << " textures=" << sample.texture_count << '[';
	for (uint32_t i = 0; i < sample.texture_count && i < sample.textures.size(); ++i) {
		if (i != 0) out << ';';
		const auto& texture = sample.textures[i];
		if (!texture.valid) {
			out << "invalid";
			continue;
		}
		out << "addr=0x" << std::hex << texture.address << std::dec << ' '
		    << texture.extent.width << 'x' << texture.extent.height
		    << " fmt=" << texture.format << " tile=" << texture.tile_mode;
	}
	out << "] images=" << sample.image_total << " table=" << sample.table_images
	    << " heap=" << sample.heap_images << " ps_inputs=" << sample.ps_inputs
	    << " param_mask=0x" << std::hex << sample.param_export_mask << std::dec
	    << " rect_skip=" << YesNo(sample.rect_skip)
	    << " texture_full=" << YesNo(analysis.texture_full)
	    << " texture_into_half=" << YesNo(analysis.texture_into_half)
	    << " indexed=" << YesNo(sample.indexed) << " index_count=" << sample.index_count
	    << " instance_count=" << sample.instance_count << " prim=" << sample.prim_type
	    << " rect_list=" << YesNo(sample.rect_list)
	    << " vb_count=" << sample.vertex_buffer_count << " vb0=0x" << std::hex
	    << sample.vertex0_address << std::dec << " vb0_stride=" << sample.vertex0_stride
	    << " vb0_records=" << sample.vertex0_records << " user_data=" << sample.user_data_count
	    << '[';
	for (uint32_t i = 0; i < sample.user_data_count && i < sample.user_data.size(); ++i) {
		if (i != 0) out << ',';
		out << "0x" << std::hex << sample.user_data[i] << std::dec;
	}
	out << ']' << " fsr_enable=" << sample.fsr.enabled << " fsr_rev=" << sample.fsr.revision
	    << " fsr_recursions=" << sample.fsr.recursion[0] << ',' << sample.fsr.recursion[1]
	    << " fsr_window=" << sample.fsr.window.left << ',' << sample.fsr.window.top << ".."
	    << sample.fsr.window.right << ',' << sample.fsr.window.bottom
	    << " fsr_window_half=" << YesNo(analysis.fsr_window_half)
	    << " fsr_cp_x=[" << sample.fsr.control_points_x[0] << ','
	    << sample.fsr.control_points_x[1] << ',' << sample.fsr.control_points_x[2] << ','
	    << sample.fsr.control_points_x[3] << "] fsr_cp_y=["
	    << sample.fsr.control_points_y[0] << ',' << sample.fsr.control_points_y[1] << ','
	    << sample.fsr.control_points_y[2] << ',' << sample.fsr.control_points_y[3]
	    << "] fsr_alpha_x=[" << sample.fsr.alpha_x[0] << ',' << sample.fsr.alpha_x[1]
	    << "] fsr_alpha_y=[" << sample.fsr.alpha_y[0] << ',' << sample.fsr.alpha_y[1] << ']'
	    << " verdict=\"" << analysis.verdict << '"'
	    << " source=\"" << SourceName(ClassifySource(sample, analysis)) << '"';
	return out.str();
}

struct PresentSample {
	Extent display {};
	Extent source {};
	Extent prepared {};
	Rect   fsr_window {};
	bool   fsr_window_valid = false;
	bool   converted        = false;
	bool   blank            = false;
	uint32_t source_flags   = 0;
};

struct PresentAnalysis {
	bool source_half      = false;
	bool prepared_half    = false;
	bool source_differs   = false;
	bool candidate        = false;
	const char* verdict   = "full-size presentation";
};

[[nodiscard]] inline PresentAnalysis AnalyzePresent(const PresentSample& sample) {
	PresentAnalysis analysis;
	analysis.source_half    = IsHalfExtent(sample.source, sample.display);
	analysis.prepared_half  = IsHalfExtent(sample.prepared, sample.display);
	analysis.source_differs = sample.source.Valid() && sample.display.Valid() &&
	                          !(sample.source == sample.display);
	analysis.candidate = analysis.source_half || analysis.prepared_half ||
	                     sample.fsr_window_valid;
	if (analysis.source_half && analysis.prepared_half) {
		analysis.verdict = "half-size presentation source and prepared frame";
	} else if (analysis.source_half) {
		analysis.verdict = "half-size presentation source";
	} else if (analysis.prepared_half) {
		analysis.verdict = "half-size prepared frame";
	} else if (sample.fsr_window_valid) {
		analysis.verdict = "guest FSR window presentation";
	}
	return analysis;
}

[[nodiscard]] inline std::string FormatPresent(const PresentSample& sample,
                                               const PresentAnalysis& analysis) {
	std::ostringstream out;
	out << "[loading-diag] present source=" << sample.source.width << 'x' << sample.source.height
	    << " prepared=" << sample.prepared.width << 'x' << sample.prepared.height
	    << " display=" << sample.display.width << 'x' << sample.display.height
	    << " source_half=" << YesNo(analysis.source_half)
	    << " prepared_half=" << YesNo(analysis.prepared_half)
	    << " source_differs=" << YesNo(analysis.source_differs)
	    << " converted=" << YesNo(sample.converted) << " blank=" << YesNo(sample.blank)
	    << " source_flags=0x" << std::hex << sample.source_flags << std::dec
	    << " fsr_window=" << sample.fsr_window.left << ',' << sample.fsr_window.top << ".."
	    << sample.fsr_window.right << ',' << sample.fsr_window.bottom
	    << " fsr_window_valid=" << YesNo(sample.fsr_window_valid)
	    << " verdict=\"" << analysis.verdict << '"';
	return out.str();
}

// Prepared hand-off for the renderer-owned asynchronous readback stream.  The
// readback workstream owns the copy/transition/timeline mechanics; this struct
// only describes the loading draw the diagnostic observed, so the future
// captureReadback caller can request the target/texture without guessing.
struct ReadbackPlan {
	bool     requested        = false;
	uint64_t target_address   = 0;
	uint64_t target_size      = 0;
	Extent   target {};
	uint64_t texture_address  = 0;
	Extent   texture {};
	Rect     viewport {};
	Rect     scissor {};
	bool     fsr_enabled      = false;
	Rect     fsr_window {};
};

[[nodiscard]] inline ReadbackPlan PlanReadback(const Sample& sample, const Analysis& analysis) {
	ReadbackPlan plan;
	plan.target_address = sample.target_address;
	plan.target_size    = sample.target_size;
	plan.target         = sample.target;
	plan.viewport       = sample.viewport;
	plan.scissor        = sample.scissor;
	plan.fsr_enabled    = sample.fsr.enabled;
	plan.fsr_window     = sample.fsr.window;
	for (uint32_t i = 0; i < sample.texture_count && i < sample.textures.size(); ++i) {
		if (sample.textures[i].valid) {
			plan.texture_address = sample.textures[i].address;
			plan.texture         = sample.textures[i].extent;
			break;
		}
	}
	plan.requested = analysis.candidate && sample.target_address != 0 && sample.target_size != 0 &&
	                 sample.target.Valid();
	return plan;
}

}

#endif

// Host-only regression test for the native_backend_meshlet native module (GPU-free, no
// Vulkan device; fake VkBuffer handles / dispatch as in the original
// offline differential test this file was ported from in-tree).
// Guarded by NATIVE_BACKEND_MESHLET_TEST_MAIN: core/kyty/CMakeLists.txt globs graphics/**/*.cpp
// into kyty_gpu, so without the guard this TU would add a main() there.
// The standalone tests/CMakeLists.txt defines the macro for this target.

#ifdef NATIVE_BACKEND_MESHLET_TEST_MAIN

// Offline differential test for L3-C4 native meshlet decode (no GPU).
// MeshletSerialReference (validate-whole-payload-first) vs
// MeshletHostModel (mirror of meshlet.comp: wave64 loop, LDS header,
// lane-strided vertex copy, 64-corner LDS index tiles), on synthetic
// meshlets incl. edge counts; plus Validate* / Record* rejection paths
// against a fake dispatch table. Invalid => false, never clamp, and
// the reference writes NOTHING on invalid input.
#include "graphics/native_backend/meshlet.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <random>
#include <vector>

using namespace Libs::Graphics::NativeBackend;

static int g_checks = 0;
static int g_failures = 0;
static void Check(bool ok, const char* what) {
	++g_checks;
	if (!ok) {
		++g_failures;
		std::fprintf(stderr, "FAIL: %s\n", what);
	}
}

static constexpr uint32_t kSentinel = 0xCDCDCDCDu;

// Build a guaranteed-valid payload: meshlets packed with random gaps.
// Returns inputs with spans sized to the payload ends.
struct Built {
	std::vector<uint32_t> headers, src_v, src_i;
	uint32_t meshlets = 0, stride = 1, corners = 3;
	uint32_t dst_v_words = 0, dst_i_words = 0;
};

static Built BuildValid(std::mt19937& rng, uint32_t meshlets, uint32_t stride, uint32_t corners,
                        uint32_t max_vc, uint32_t max_tc, bool allow_empty) {
	Built b;
	b.meshlets = meshlets;
	b.stride = stride;
	b.corners = corners;
	uint32_t v_cursor = 0, i_cursor = 0;
	for (uint32_t m = 0; m < meshlets; ++m) {
		uint32_t vc = (rng() % (max_vc + 1));
		uint32_t tc = (rng() % (max_tc + 1));
		if (!allow_empty && vc == 0) vc = 1;
		if (vc == 0) tc = 0; // no vertices => no valid index exists
		v_cursor += (rng() % 5); // gap words
		i_cursor += (rng() % 5);
		uint32_t voff = v_cursor, toff = i_cursor;
		uint32_t vw = vc * stride, iw = tc * corners;
		if (b.src_v.size() < size_t(voff + vw)) b.src_v.resize(voff + vw);
		if (b.src_i.size() < size_t(toff + iw)) b.src_i.resize(toff + iw);
		for (uint32_t w = 0; w < vw; ++w) b.src_v[voff + w] = rng();
		for (uint32_t c = 0; c < iw; ++c) b.src_i[toff + c] = vc ? (rng() % vc) : 0u;
		b.headers.push_back(vc);
		b.headers.push_back(tc);
		b.headers.push_back(voff);
		b.headers.push_back(toff);
		v_cursor = voff + vw;
		i_cursor = toff + iw;
		b.dst_v_words += vw;
		b.dst_i_words += iw;
	}
	// Padspans a little (spare capacity must be accepted).
	b.src_v.resize(b.src_v.size() + 3, 0x11111111u);
	b.src_i.resize(b.src_i.size() + 3, 0x22222222u);
	return b;
}

static MeshletHostInputs Inputs(const Built& b, std::vector<uint32_t>& dv, std::vector<uint32_t>& di,
                                uint32_t dst_v_cap, uint32_t dst_i_cap) {
	MeshletHostInputs in;
	in.headers = b.headers.empty() ? nullptr : b.headers.data();
	in.meshlet_count = b.meshlets;
	in.src_vertices = b.src_v.empty() ? nullptr : b.src_v.data();
	in.src_vertex_words = static_cast<uint32_t>(b.src_v.size());
	in.src_indices = b.src_i.empty() ? nullptr : b.src_i.data();
	in.src_index_words = static_cast<uint32_t>(b.src_i.size());
	in.dst_vertices = dv.empty() ? nullptr : dv.data();
	in.dst_vertex_words = dst_v_cap;
	in.dst_indices = di.empty() ? nullptr : di.data();
	in.dst_index_words = dst_i_cap;
	in.vertex_stride_words = b.stride;
	in.corners = b.corners;
	return in;
}

static bool Untouched(const std::vector<uint32_t>& v) {
	for (uint32_t w : v) if (w != kSentinel) return false;
	return true;
}

// --- fake dispatch for RecordMeshletDecode -----------------------------------
static int g_barrier = 0, g_bind_pipe = 0, g_bind_sets = 0, g_push = 0, g_dispatch = 0;
static uint32_t g_push_words[16] = {};
static uint32_t g_disp[3] = {};
static void FakeBarrier(VkCommandBuffer, VkPipelineStageFlags, VkPipelineStageFlags, VkDependencyFlags, uint32_t,
                        const VkMemoryBarrier*, uint32_t, const VkBufferMemoryBarrier*, uint32_t,
                        const VkImageMemoryBarrier*) { ++g_barrier; }
static void FakeBindPipe(VkCommandBuffer, VkPipelineBindPoint, VkPipeline) { ++g_bind_pipe; }
static void FakeBindSets(VkCommandBuffer, VkPipelineBindPoint, VkPipelineLayout, uint32_t, uint32_t,
                         const VkDescriptorSet*, uint32_t, const uint32_t*) { ++g_bind_sets; }
static void FakePush(VkCommandBuffer, VkPipelineLayout, VkShaderStageFlags, uint32_t, uint32_t, const void* p) {
	++g_push;
	std::memcpy(g_push_words, p, sizeof(g_push_words));
}
static void FakeDispatchFn(VkCommandBuffer, uint32_t x, uint32_t y, uint32_t z) {
	++g_dispatch; g_disp[0] = x; g_disp[1] = y; g_disp[2] = z;
}
static int RecordedCalls() { return g_barrier + g_bind_pipe + g_bind_sets + g_push + g_dispatch; }
static void ResetFake() { g_barrier = g_bind_pipe = g_bind_sets = g_push = g_dispatch = 0; std::memset(g_disp, 0, sizeof(g_disp)); }

static VkBuffer FakeBuf(uintptr_t v) { return reinterpret_cast<VkBuffer>(v); }

static MeshletDesc ValidDesc() {
	MeshletDesc d;
	d.header_buffer = FakeBuf(0x1000);
	d.header_capacity_words = 4 * 3;
	d.src_vertex_buffer = FakeBuf(0x2000);
	d.src_vertex_capacity_words = 1024;
	d.src_index_buffer = FakeBuf(0x3000);
	d.src_index_capacity_words = 512;
	d.dst_vertex_buffer = FakeBuf(0x4000);
	d.dst_vertex_capacity_words = 1024;
	d.dst_index_buffer = FakeBuf(0x5000);
	d.dst_index_capacity_words = 512;
	d.status_buffer = FakeBuf(0x6000);
	d.status_capacity_words = 1;
	d.meshlet_count = 3;
	d.vertex_stride_words = 4;
	d.corners = 3;
	d.count_source = MeshletCountSource::HostVerifiedHeaders;
	d.subgroup_size = 64;
	return d;
}

int main() {
	// ---------- deterministic valid edge cases ----------
	struct Edge { uint32_t meshlets, stride, corners; };
	const Edge edges[] = {{0,1,3},{1,1,3},{1,4,3},{1,7,1},{1,16,4},{2,2,2},{3,4,3},
	                      {5,1,4},{1,1,1},{4,3,3}};
	int diff_pass = 0, diff_fail = 0;
	for (auto e : edges) {
		for (uint32_t seed = 0; seed < 4; ++seed) {
			std::mt19937 rng(777 + seed * 131 + e.meshlets * 17 + e.stride);
			Built b = BuildValid(rng, e.meshlets, e.stride, e.corners, 130, 70, true);
			std::vector<uint32_t> dv_ref(b.dst_v_words + 8, kSentinel), di_ref(b.dst_i_words + 8, kSentinel);
			std::vector<uint32_t> dv_mod = dv_ref, di_mod = di_ref;
			bool ok_ref = MeshletSerialReference(Inputs(b, dv_ref, di_ref, b.dst_v_words, b.dst_i_words));
			bool ok_mod = MeshletHostModel(Inputs(b, dv_mod, di_mod, b.dst_v_words, b.dst_i_words));
			bool ok = ok_ref && ok_mod && dv_ref == dv_mod && di_ref == di_mod;
			if (!ok) { ++diff_fail; std::fprintf(stderr, "FAIL edge meshlets=%u stride=%u corners=%u seed=%u ref=%d mod=%d\n", e.meshlets, e.stride, e.corners, seed, ok_ref, ok_mod); }
			else ++diff_pass;
			g_checks += 1;
		}
	}
	// Explicit count edges incl. exact 64-corner tile boundaries and 128 caps
	// (seed-base-10 mesh entries all declare mmaxv=mmaxp=128).
	{
		std::vector<uint32_t> headers = {128,128,0,0,  0,1,512,384,  1,0,512,387,  65,64,516,388};
		// stride 4, corners 3: v words = 512+0+4+260 -> span 776+pad
		std::vector<uint32_t> sv(800), si(600);
		std::mt19937 rng(42);
		for (auto& w : sv) w = rng();
		for (uint32_t c = 0; c < 384; ++c) si[c] = rng() % 128;
		for (uint32_t c = 384; c < 387; ++c) si[c] = 0; // tc=1, vc=0? no: meshlet1 vc=0 tc=1 -> INVALID intentionally below fixed
		// meshlet1 has vc=0,tc=1: any index is >=0 -> invalid. Fix: tc=0 for a valid variant.
		headers[4+1] = 0;
		for (uint32_t c = 0; c < 192; ++c) si[388 + c] = rng() % 65;
		Built b; b.headers = headers; b.meshlets = 4; b.stride = 4; b.corners = 3;
		b.src_v = sv; b.src_i = si; b.dst_v_words = 512 + 0 + 4 + 260; b.dst_i_words = 384 + 0 + 0 + 192;
		std::vector<uint32_t> dvr(b.dst_v_words, kSentinel), dir(b.dst_i_words, kSentinel), dvm = dvr, dim = dir;
		bool okr = MeshletSerialReference(Inputs(b, dvr, dir, b.dst_v_words, b.dst_i_words));
		bool okm = MeshletHostModel(Inputs(b, dvm, dim, b.dst_v_words, b.dst_i_words));
		Check(okr && okm && dvr == dvm && dir == dim, "explicit 128/tile-boundary edge differential");
		if (okr && okm) ++diff_pass; else ++diff_fail;
		// Exact destination spot checks (rebase bases: 0,128,128,129).
		Check(dir[384] == 129 + si[388] && dir[384 + 191] == 129 + si[388 + 191], "rebase spot checks (m3 base=129)");
	}
	std::printf("deterministic differential: %d PASS, %d FAIL\n", diff_pass, diff_fail);
	g_failures += diff_fail;

	// ---------- randomized valid fuzz ----------
	{
		std::mt19937 rng(20261210);
		int pass = 0, fail = 0;
		for (int iter = 0; iter < 2000; ++iter) {
			uint32_t meshlets = rng() % 21;
			uint32_t stride = 1 + rng() % 16;
			uint32_t corners = 1 + rng() % 4;
			Built b = BuildValid(rng, meshlets, stride, corners, 200, 90, true);
			std::vector<uint32_t> dv_ref(b.dst_v_words + 4, kSentinel), di_ref(b.dst_i_words + 4, kSentinel);
			std::vector<uint32_t> dv_mod = dv_ref, di_mod = di_ref;
			bool okr = MeshletSerialReference(Inputs(b, dv_ref, di_ref, b.dst_v_words, b.dst_i_words));
			bool okm = MeshletHostModel(Inputs(b, dv_mod, di_mod, b.dst_v_words, b.dst_i_words));
			if (okr && okm && dv_ref == dv_mod && di_ref == di_mod) ++pass;
			else { ++fail; std::fprintf(stderr, "FAIL fuzz iter=%d meshlets=%u stride=%u corners=%u ref=%d mod=%d\n", iter, meshlets, stride, corners, okr, okm); }
			g_checks += 1;
		}
		std::printf("randomized valid differential: %d PASS, %d FAIL\n", pass, fail);
		g_failures += fail;
	}

	// ---------- invalid inputs: reference false + untouched, model false ----------
	{
		std::mt19937 rng(99);
		int pass = 0, fail = 0;
		auto expect_invalid = [&](Built b, const char* what, uint32_t dst_v_cap, uint32_t dst_i_cap) {
			std::vector<uint32_t> dv_ref(std::max<uint32_t>(dst_v_cap, b.dst_v_words) + 4, kSentinel);
			std::vector<uint32_t> di_ref(std::max<uint32_t>(dst_i_cap, b.dst_i_words) + 4, kSentinel);
			std::vector<uint32_t> dv_mod = dv_ref, di_mod = di_ref;
			bool okr = MeshletSerialReference(Inputs(b, dv_ref, di_ref, dst_v_cap, dst_i_cap));
			bool okm = MeshletHostModel(Inputs(b, dv_mod, di_mod, dst_v_cap, dst_i_cap));
			bool ok = !okr && !okm && Untouched(dv_ref) && Untouched(di_ref);
			if (!ok) { ++fail; std::fprintf(stderr, "FAIL invalid: %s ref=%d mod=%d untouched=%d\n", what, okr, okm, Untouched(dv_ref) && Untouched(di_ref)); }
			else ++pass;
			g_checks += 1;
		};
		Built base = BuildValid(rng, 3, 4, 3, 64, 32, false);
		{ Built b = base; b.stride = 0; expect_invalid(b, "stride 0", b.dst_v_words, b.dst_i_words); }
		{ Built b = base; b.corners = 0; expect_invalid(b, "corners 0", b.dst_v_words, b.dst_i_words); }
		{ Built b = base; b.corners = 5; expect_invalid(b, "corners 5", b.dst_v_words, b.dst_i_words); }
		{ Built b = base; b.headers[0] += 100000; expect_invalid(b, "vertex_count overflow", b.dst_v_words, b.dst_i_words); }
		{ Built b = base; b.headers[2] += 100000; expect_invalid(b, "vertex_offset beyond span", b.dst_v_words, b.dst_i_words); }
		{ Built b = base; b.headers[1] += 100000; expect_invalid(b, "triangle_count overflow", b.dst_v_words, b.dst_i_words); }
		{ Built b = base; b.headers[3] += 100000; expect_invalid(b, "triangle_offset beyond span", b.dst_v_words, b.dst_i_words); }
		{ Built b = base; uint32_t vc = b.headers[0]; b.src_i[b.headers[3]] = vc; expect_invalid(b, "index == vertex_count", b.dst_v_words, b.dst_i_words); }
		{ Built b = base; b.src_i[b.headers[3]] = 0xffffffffu; expect_invalid(b, "index = UINT32_MAX", b.dst_v_words, b.dst_i_words); }
		{ Built b = base; expect_invalid(b, "dst vertex cap by1", b.dst_v_words - 1, b.dst_i_words); }
		{ Built b = base; expect_invalid(b, "dst index cap by1", b.dst_v_words, b.dst_i_words - 1); }
		{ Built b = base; b.headers[0] = 0xffffffffu; b.headers[2] = 0; expect_invalid(b, "vertex_count UINT32_MAX w/ stride", b.dst_v_words, b.dst_i_words); }
		// Randomized corruptions: must always be refused (or stay valid if the
		// mutation is a no-op value-wise; only assert when ref refuses, then model must refuse too and ref untouched).
		for (int iter = 0; iter < 500; ++iter) {
			Built b = BuildValid(rng, 1 + rng() % 6, 1 + rng() % 8, 1 + rng() % 4, 50, 30, true);
			uint32_t which = rng() % 4;
			uint32_t m = rng() % b.meshlets;
			if (which == 0) b.headers[m*4+0] = rng();
			else if (which == 1) b.headers[m*4+1] = rng();
			else if (which == 2) b.headers[m*4+2] = rng();
			else if (!b.src_i.empty()) b.src_i[rng() % b.src_i.size()] = 0xffffff00u + rng() % 256;
			std::vector<uint32_t> dv(b.dst_v_words + 8, kSentinel), di(b.dst_i_words + 8, kSentinel);
			std::vector<uint32_t> dv2 = dv, di2 = di;
			bool okr = MeshletSerialReference(Inputs(b, dv, di, b.dst_v_words, b.dst_i_words));
			if (!okr) {
				bool okm = MeshletHostModel(Inputs(b, dv2, di2, b.dst_v_words, b.dst_i_words));
				Check(!okm && Untouched(dv) && Untouched(di), "random corruption refused by both, ref untouched");
				++pass;
			} else {
				bool okm = MeshletHostModel(Inputs(b, dv2, di2, b.dst_v_words, b.dst_i_words));
				Check(okm && dv == dv2 && di == di2, "random corruption stayed valid: models agree");
				++pass;
			}
		}
		std::printf("invalid-input refusal: %d PASS, %d FAIL\n", pass, fail);
		g_failures += fail;
	}

	// ---------- Validate* direct checks ----------
	{
		std::mt19937 rng(7);
		Built b = BuildValid(rng, 3, 4, 3, 64, 32, false);
		MeshletTotals tot{};
		uint32_t bad = 999;
		Check(ValidateMeshletHeaders(b.headers.data(), 3, 4, 3, (uint32_t)b.src_v.size(), (uint32_t)b.src_i.size(),
		      b.dst_v_words, b.dst_i_words, &tot, &bad) == MeshletReject::None, "headers valid at exact caps");
		Check(tot.dst_vertex_words == b.dst_v_words && tot.dst_index_words == b.dst_i_words, "totals exact");
		Check(ValidateMeshletHeaders(b.headers.data(), 3, 4, 3, (uint32_t)b.src_v.size(), (uint32_t)b.src_i.size(),
		      b.dst_v_words - 1, b.dst_i_words, &tot, &bad) == MeshletReject::DstVertexCapacityExceeded, "dst vertex cap-1 rejected");
		Check(ValidateMeshletHeaders(b.headers.data(), 3, 4, 3, (uint32_t)b.src_v.size(), (uint32_t)b.src_i.size(),
		      b.dst_v_words, b.dst_i_words - 1, &tot, &bad) == MeshletReject::DstIndexCapacityExceeded, "dst index cap-1 rejected");
		Check(ValidateMeshletIndices(b.headers.data(), 3, 3, b.src_i.data(), (uint32_t)b.src_i.size()) == MeshletReject::None, "indices valid");
		uint32_t bm = 999, bc = 999;
		std::vector<uint32_t> badidx = b.src_i;
		badidx[b.headers[3]] = b.headers[0];
		Check(ValidateMeshletIndices(b.headers.data(), 3, 3, badidx.data(), (uint32_t)badidx.size(), &bm, &bc) ==
		          MeshletReject::VertexIndexOutOfRange && bm == 0 && bc == 0,
		      "index==vc rejected with location");
		Check(std::strcmp(MeshletRejectName(MeshletReject::VertexIndexOutOfRange), "vertex-index-out-of-range") == 0, "reject name");
	}

	// ---------- ValidateMeshletDesc / RecordMeshletDecode ----------
	{
		MeshletPipeline pipe;
		pipe.set_layout = FakeBuf(0xA) ? reinterpret_cast<VkDescriptorSetLayout>(uintptr_t(0xA)) : VK_NULL_HANDLE;
		pipe.layout = reinterpret_cast<VkPipelineLayout>(uintptr_t(0xB));
		pipe.pipeline = reinterpret_cast<VkPipeline>(uintptr_t(0xC));
		pipe.subgroup_size = 64;
		VulkanDispatch disp{};
		disp.cmd_pipeline_barrier = &FakeBarrier;
		disp.cmd_bind_pipeline = &FakeBindPipe;
		disp.cmd_bind_descriptor_sets = &FakeBindSets;
		disp.cmd_push_constants = &FakePush;
		disp.cmd_dispatch = &FakeDispatchFn;
		VkCommandBuffer cmd = reinterpret_cast<VkCommandBuffer>(uintptr_t(0xD));
		VkDescriptorSet set = reinterpret_cast<VkDescriptorSet>(uintptr_t(0xE));

		auto expect_reject = [&](MeshletDesc d, MeshletReject want, const char* what) {
			Check(ValidateMeshletDesc(d) == want, what);
			ResetFake();
			MeshletReject got = MeshletReject::None;
			bool ok = RecordMeshletDecode(cmd, disp, pipe, set, d, &got);
			Check(!ok && got == want && RecordedCalls() == 0, "record rejects and records nothing");
		};
		{ MeshletDesc d = ValidDesc(); Check(ValidateMeshletDesc(d) == MeshletReject::None, "valid desc accepted"); }
		{ MeshletDesc d = ValidDesc(); d.count_source = MeshletCountSource::Unknown; expect_reject(d, MeshletReject::UnprovenCountSource, "Unknown source unproven"); }
		{ MeshletDesc d = ValidDesc(); d.count_source = MeshletCountSource::DeviceHeadersUnverified; expect_reject(d, MeshletReject::UnprovenCountSource, "device headers unverified unproven"); }
		{ MeshletDesc d = ValidDesc(); d.vertex_stride_words = 0; expect_reject(d, MeshletReject::InvalidStride, "stride 0"); }
		{ MeshletDesc d = ValidDesc(); d.corners = 5; expect_reject(d, MeshletReject::InvalidCorners, "corners 5"); }
		{ MeshletDesc d = ValidDesc(); d.corners = 0; expect_reject(d, MeshletReject::InvalidCorners, "corners 0"); }
		{ MeshletDesc d = ValidDesc(); d.subgroup_size = 32; expect_reject(d, MeshletReject::InvalidSubgroupSize, "subgroup 32"); }
		{ MeshletDesc d = ValidDesc(); d.status_capacity_words = 0; expect_reject(d, MeshletReject::StatusCapacityExceeded, "status cap 0"); }
		{ MeshletDesc d = ValidDesc(); d.header_offset_bytes = 2; expect_reject(d, MeshletReject::MisalignedOffset, "misaligned header offset"); }
		{ MeshletDesc d = ValidDesc(); d.dst_index_buffer = VK_NULL_HANDLE; expect_reject(d, MeshletReject::NullBuffer, "null dst index"); }
		{ MeshletDesc d = ValidDesc(); d.header_capacity_words = 8; expect_reject(d, MeshletReject::HeaderCapacityExceeded, "header cap < 4*count"); }
		{ MeshletDesc d = ValidDesc(); d.dst_vertex_buffer = d.src_vertex_buffer; d.dst_vertex_offset_bytes = 16; expect_reject(d, MeshletReject::PartialOverlap, "partial same-buffer overlap"); }
		{ // identical in-place src/dst vertex range: allowed (single pair).
			MeshletDesc d = ValidDesc();
			d.dst_vertex_buffer = d.src_vertex_buffer;
			d.dst_vertex_offset_bytes = d.src_vertex_offset_bytes;
			d.dst_vertex_capacity_words = d.src_vertex_capacity_words;
			Check(ValidateMeshletDesc(d) == MeshletReject::None, "identical src/dst vertex range allowed");
		}
		{ // recorded valid: exactly one dispatch(1,1,1), push matches desc.
			MeshletDesc d = ValidDesc();
			d.header_offset_bytes = 16; d.src_vertex_offset_bytes = 64; d.dst_index_offset_bytes = 8;
			ResetFake();
			MeshletReject got = MeshletReject::PartialOverlap;
			bool ok = RecordMeshletDecode(cmd, disp, pipe, set, d, &got);
			Check(ok && got == MeshletReject::None, "valid record ok");
			Check(g_dispatch == 1 && g_disp[0] == 1 && g_disp[1] == 1 && g_disp[2] == 1, "dispatch(1,1,1)");
			Check(g_push_words[0] == 3 && g_push_words[1] == 3 && g_push_words[2] == 4 &&
			      g_push_words[3] == 4 && g_push_words[4] == 16 && g_push_words[7] == 2 &&
			      g_push_words[9] == 12 && g_push_words[10] == 1024, "push constants match desc");
			Check(g_barrier == 1 && g_bind_pipe == 1 && g_bind_sets == 1 && g_push == 1, "barrier+binds recorded once");
		}
		{ // zero meshlets, proven: records nothing, returns true.
			MeshletDesc d = ValidDesc(); d.meshlet_count = 0; d.header_capacity_words = 0;
			ResetFake();
			Check(RecordMeshletDecode(cmd, disp, pipe, set, d) && RecordedCalls() == 0, "zero meshlets: no-op true");
		}
		{ // bad pipeline subgroup.
			MeshletPipeline bad = pipe; bad.subgroup_size = 32;
			ResetFake();
			Check(!RecordMeshletDecode(cmd, disp, bad, set, ValidDesc()) && RecordedCalls() == 0, "pipeline subgroup 32 refused");
		}
	}

	std::printf("meshlet host test: %s (%d checks, %d failures)\n", g_failures == 0 ? "PASS" : "FAIL", g_checks, g_failures);
	return g_failures == 0 ? 0 : 1;
}

#endif // NATIVE_BACKEND_MESHLET_TEST_MAIN

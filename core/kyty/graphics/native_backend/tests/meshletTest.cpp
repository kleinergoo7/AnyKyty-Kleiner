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

// MESH-VALIDATE: guard-region check for partial-write models (the GPU
// mirror may write inside its declared caps on invalid input, never past).
static bool UntouchedFrom(const std::vector<uint32_t>& v, size_t from) {
	for (size_t i = from; i < v.size(); ++i) if (v[i] != kSentinel) return false;
	return true;
}

// MESH-VALIDATE: payload ends actually referenced by the headers.
static void PayloadEnds(const Built& b, uint32_t& vend, uint32_t& iend) {
	vend = 0;
	iend = 0;
	for (uint32_t m = 0; m < b.meshlets; ++m) {
		const uint32_t* h = b.headers.data() + size_t(m) * 4;
		const uint64_t  v = uint64_t {h[2]} + uint64_t {h[0]} * b.stride;
		const uint64_t  i = uint64_t {h[3]} + uint64_t {h[1]} * b.corners;
		if (v > vend) vend = static_cast<uint32_t>(v);
		if (i > iend) iend = static_cast<uint32_t>(i);
	}
}

// MESH-VALIDATE: independent expected decode (plain loops, no module code),
// same payload semantics as the header comment: copy vertex blocks in meshlet
// order, rebase every index by the cumulative destination vertex base.
static void ExpectedDecode(const Built& b, std::vector<uint32_t>& dv, std::vector<uint32_t>& di) {
	uint64_t vbase = 0, vpos = 0, ipos = 0;
	for (uint32_t m = 0; m < b.meshlets; ++m) {
		const uint32_t* h  = b.headers.data() + size_t(m) * 4;
		const uint64_t  vc = h[0], tc = h[1], vo = h[2], to = h[3];
		for (uint64_t w = 0; w < vc * b.stride; ++w) dv[vpos + w] = b.src_v[vo + w];
		for (uint64_t c = 0; c < tc * b.corners; ++c) di[ipos + c] = static_cast<uint32_t>(vbase + b.src_i[to + c]);
		vpos += vc * b.stride;
		ipos += tc * b.corners;
		vbase += vc;
	}
}

static MeshletHostInputs InputsCaps(const Built& b, std::vector<uint32_t>& dv, std::vector<uint32_t>& di,
                                   uint32_t dst_v_cap, uint32_t dst_i_cap, uint32_t src_v_cap,
                                   uint32_t src_i_cap) {
	MeshletHostInputs in = Inputs(b, dv, di, dst_v_cap, dst_i_cap);
	in.src_vertex_words   = src_v_cap;
	in.src_index_words    = src_i_cap;
	return in;
}

static MeshletPayloadDesc PayloadDesc(const Built& b, uint32_t header_cap, uint32_t src_v_cap,
                                      uint32_t src_i_cap, uint32_t dst_v_cap, uint32_t dst_i_cap) {
	MeshletPayloadDesc pd;
	pd.headers                      = b.headers.empty() ? nullptr : b.headers.data();
	pd.header_capacity_words        = header_cap;
	pd.meshlet_count               = b.meshlets;
	pd.src_vertices                = b.src_v.empty() ? nullptr : b.src_v.data();
	pd.src_vertex_capacity_words    = src_v_cap;
	pd.src_indices                 = b.src_i.empty() ? nullptr : b.src_i.data();
	pd.src_index_capacity_words     = src_i_cap;
	pd.dst_vertex_capacity_words    = dst_v_cap;
	pd.dst_index_capacity_words     = dst_i_cap;
	pd.vertex_stride_words          = b.stride;
	pd.corners                     = b.corners;
	return pd;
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

	// ---------- MESH-VALIDATE: payload predicate roundtrip fuzz ----------
	// Fixed seed, 300 cases: random vertex/index payloads, counts spanning
	// 0 / 1 / 128 (the captured meshlet caps), exact and spare capacities,
	// corners 1..4, stride 1..8. Property: the predicate accepts exactly the
	// safe payloads and both decoders reproduce an independent expected decode.
	// Reference for the decode-validation shape: meshoptimizer rev c7d40a18
	// tools/codecfuzz.cpp:143-183 (fuzz decode + roundtrip) and
	// src/meshletcodec.cpp:981-1013.
	{
		std::mt19937 rng(0x5EED5EEDu);
		int pass = 0, fail = 0;
		for (int iter = 0; iter < 300; ++iter) {
			const uint32_t meshlets = rng() % 9;
			const uint32_t stride   = 1 + rng() % 8;
			const uint32_t corners  = 1 + rng() % 4;
			const uint32_t mode     = static_cast<uint32_t>(iter) % 9;
			const uint32_t max_vc   = mode == 0 ? 0 : (mode == 1 ? 1 : 128);
			const uint32_t max_tc   = mode == 2 ? 0 : (mode == 3 ? 1 : 128);
			Built b = BuildValid(rng, meshlets, stride, corners, max_vc, max_tc, true);
			uint32_t vend = 0, iend = 0;
			PayloadEnds(b, vend, iend);
			const bool     exact  = (iter % 3) == 0;
			const uint32_t sv_cap = exact ? vend : vend + 7;
			const uint32_t si_cap = exact ? iend : iend + 7;
			b.src_v.resize(std::max<size_t>(b.src_v.size(), sv_cap), 0x33333333u);
			b.src_i.resize(std::max<size_t>(b.src_i.size(), si_cap), 0x44444444u);
			MeshletPayloadDesc pd =
			    PayloadDesc(b, meshlets * 4 + (exact ? 0 : 2), sv_cap, si_cap, b.dst_v_words, b.dst_i_words);
			pd.max_vertices_per_meshlet  = max_vc;
			pd.max_triangles_per_meshlet = max_tc;
			MeshletTotals tot{};
			uint32_t      badm = 999, badc = 999;
			const bool    ok_pred = ValidateMeshletPayload(pd, &tot, &badm, &badc) == MeshletReject::None;
			// Non-null storage even for an all-empty payload.
			const uint32_t store_v = std::max<uint32_t>(b.dst_v_words, 1);
			const uint32_t store_i = std::max<uint32_t>(b.dst_i_words, 1);
			std::vector<uint32_t> dv_exp(store_v, kSentinel), di_exp(store_i, kSentinel);
			std::vector<uint32_t> dv_ref = dv_exp, di_ref = di_exp, dv_mod = dv_exp, di_mod = di_exp;
			if (ok_pred) ExpectedDecode(b, dv_exp, di_exp);
			const bool ok_ref = MeshletSerialReference(
			    InputsCaps(b, dv_ref, di_ref, b.dst_v_words, b.dst_i_words, sv_cap, si_cap));
			const bool ok_mod =
			    MeshletHostModel(InputsCaps(b, dv_mod, di_mod, b.dst_v_words, b.dst_i_words, sv_cap, si_cap));
			const bool ok = ok_pred && ok_ref && ok_mod && dv_ref == dv_exp && di_ref == di_exp &&
			                dv_mod == dv_exp && di_mod == di_exp && tot.dst_vertex_words == b.dst_v_words &&
			                tot.dst_index_words == b.dst_i_words;
			if (ok) ++pass;
			else {
				++fail;
				std::fprintf(stderr,
				             "FAIL roundtrip iter=%d meshlets=%u stride=%u corners=%u pred=%d ref=%d mod=%d\n",
				             iter, meshlets, stride, corners, ok_pred, ok_ref, ok_mod);
			}
			g_checks += 1;
		}
		std::printf("MESH-VALIDATE roundtrip fuzz: %d PASS, %d FAIL\n", pass, fail);
		g_failures += fail;
	}

	// ---------- MESH-VALIDATE: adversarial valid corners ----------
	{
		// Maximal local reference (index == vc-1), every count exactly at cap:
		// header span 4*n, source spans at their ends, dst at totals, per-meshlet
		// caps equal to the counts.
		Built b;
		b.meshlets = 1;
		b.stride   = 3;
		b.corners  = 3;
		b.headers  = {4, 2, 0, 0};
		b.src_v.resize(4 * 3);
		for (uint32_t w = 0; w < b.src_v.size(); ++w) b.src_v[w] = 0xA000u + w;
		b.src_i       = {0, 1, 3, 3, 2, 1}; // 3 == vc-1
		b.dst_v_words = 12;
		b.dst_i_words = 6;
		MeshletPayloadDesc pd = PayloadDesc(b, 4, 12, 6, 12, 6);
		pd.max_vertices_per_meshlet  = 4;
		pd.max_triangles_per_meshlet = 2;
		Check(ValidateMeshletPayload(pd) == MeshletReject::None, "max index and count == cap accepted");
		std::vector<uint32_t> dv(12, kSentinel), di(6, kSentinel), dv_exp(12, kSentinel), di_exp(6, kSentinel);
		ExpectedDecode(b, dv_exp, di_exp);
		Check(MeshletSerialReference(Inputs(b, dv, di, 12, 6)) && dv == dv_exp && di == di_exp,
		      "max index decode matches expected");
	}
	{
		// Overlapping source ranges: two meshlets reuse the same vertex and
		// index words (allowed; role overlap is a RecordMeshletDecode concern).
		Built b;
		b.meshlets    = 2;
		b.stride      = 2;
		b.corners     = 3;
		b.headers     = {2, 1, 0, 0, 2, 1, 0, 0};
		b.src_v       = {10, 11, 12, 13};
		b.src_i       = {0, 1, 0};
		b.dst_v_words = 8;
		b.dst_i_words = 6;
		Check(ValidateMeshletPayload(PayloadDesc(b, 8, 4, 3, 8, 6)) == MeshletReject::None,
		      "overlapping source ranges accepted");
		std::vector<uint32_t> dv(8, kSentinel), di(6, kSentinel), dv_exp(8, kSentinel), di_exp(6, kSentinel);
		ExpectedDecode(b, dv_exp, di_exp);
		Check(MeshletSerialReference(Inputs(b, dv, di, 8, 6)) && dv == dv_exp && di == di_exp,
		      "overlapping source ranges decode matches expected");
		Check(di[0] == 0 && di[3] == 2 && di[5] == 2, "overlap rebase bases 0 then 2");
	}

	// ---------- MESH-VALIDATE: malformed payload rejected ----------
	// Truncated payload, bad offsets, count > cap, out-of-range refs and
	// offset+count overflow must all fail closed with the documented reject.
	{
		Built base;
		base.meshlets    = 3;
		base.stride      = 2;
		base.corners     = 3;
		base.headers     = {3, 2, 0, 0, 1, 1, 6, 6, 2, 0, 8, 9};
		base.src_v.resize(12);
		for (uint32_t w = 0; w < base.src_v.size(); ++w) base.src_v[w] = 0xB000u + w;
		base.src_i       = {0, 1, 2, 0, 2, 1, 0, 0, 0};
		base.dst_v_words = 12;
		base.dst_i_words = 9;
		uint32_t vend = 0, iend = 0;
		PayloadEnds(base, vend, iend); // 12, 9
		auto expect = [](MeshletPayloadDesc pd, MeshletReject want, const char* what) {
			uint32_t      bm  = 999, bc = 999;
			MeshletReject got = ValidateMeshletPayload(pd, nullptr, &bm, &bc);
			Check(got == want, what);
		};
		Check(ValidateMeshletPayload(PayloadDesc(base, 12, vend, iend, 12, 9)) == MeshletReject::None,
		      "base payload valid");
		expect(PayloadDesc(base, 11, vend, iend, 12, 9), MeshletReject::HeaderCapacityExceeded,
		       "header span truncated");
		expect(PayloadDesc(base, 12, vend - 1, iend, 12, 9), MeshletReject::VertexPayloadOutOfRange,
		       "vertex span truncated");
		expect(PayloadDesc(base, 12, vend, iend - 1, 12, 9), MeshletReject::IndexPayloadOutOfRange,
		       "index span truncated");
		expect(PayloadDesc(base, 12, vend, iend, 11, 9), MeshletReject::DstVertexCapacityExceeded,
		       "dst vertex cap by 1");
		expect(PayloadDesc(base, 12, vend, iend, 12, 8), MeshletReject::DstIndexCapacityExceeded,
		       "dst index cap by 1");
		{
			MeshletPayloadDesc pd = PayloadDesc(base, 12, vend, iend, 12, 9);
			pd.headers = nullptr;
			expect(pd, MeshletReject::InvalidArgument, "null headers");
		}
		{
			MeshletPayloadDesc pd = PayloadDesc(base, 12, vend, iend, 12, 9);
			pd.src_vertices = nullptr;
			expect(pd, MeshletReject::InvalidArgument, "null src vertices");
		}
		{
			MeshletPayloadDesc pd = PayloadDesc(base, 12, vend, iend, 12, 9);
			pd.src_indices = nullptr;
			expect(pd, MeshletReject::InvalidArgument, "null src indices");
		}
		{
			MeshletPayloadDesc pd = PayloadDesc(base, 12, vend, iend, 12, 9);
			pd.vertex_stride_words = 0;
			expect(pd, MeshletReject::InvalidStride, "stride 0");
		}
		{
			MeshletPayloadDesc pd = PayloadDesc(base, 12, vend, iend, 12, 9);
			pd.corners = 0;
			expect(pd, MeshletReject::InvalidCorners, "corners 0");
		}
		{
			MeshletPayloadDesc pd = PayloadDesc(base, 12, vend, iend, 12, 9);
			pd.corners = 5;
			expect(pd, MeshletReject::InvalidCorners, "corners 5");
		}
		{
			MeshletPayloadDesc pd = PayloadDesc(base, 12, vend, iend, 12, 9);
			pd.max_vertices_per_meshlet = 2;
			expect(pd, MeshletReject::MeshletCountExceeded, "vertex count > host cap");
		}
		{
			MeshletPayloadDesc pd = PayloadDesc(base, 12, vend, iend, 12, 9);
			pd.max_triangles_per_meshlet = 1;
			expect(pd, MeshletReject::MeshletCountExceeded, "triangle count > host cap");
		}
		{
			Built bad  = base;
			bad.headers[2] = vend; // m0 vertex offset at span end
			expect(PayloadDesc(bad, 12, vend, iend, 12, 9), MeshletReject::VertexPayloadOutOfRange,
			       "vertex offset at span end");
		}
		{
			Built bad      = base;
			bad.headers[3] = iend;
			expect(PayloadDesc(bad, 12, vend, iend, 12, 9), MeshletReject::IndexPayloadOutOfRange,
			       "triangle offset at span end");
		}
		{
			Built bad  = base;
			bad.src_i[0] = base.headers[0]; // index == vertex_count
			uint32_t bm = 999, bc = 999;
			Check(ValidateMeshletPayload(PayloadDesc(bad, 12, vend, iend, 12, 9), nullptr, &bm, &bc) ==
			          MeshletReject::VertexIndexOutOfRange && bm == 0 && bc == 0,
			      "index == vertex_count rejected with location");
		}
		{
			Built bad    = base;
			bad.src_i[6] = 0xffffffffu;
			uint32_t bm = 999, bc = 999;
			Check(ValidateMeshletPayload(PayloadDesc(bad, 12, vend, iend, 12, 9), nullptr, &bm, &bc) ==
			          MeshletReject::VertexIndexOutOfRange && bm == 1 && bc == 0,
			      "index UINT32_MAX rejected with location");
		}
		{
			Built bad      = base;
			bad.headers[2] = 0xffffffffu; // offset == capacity, count > 0
			expect(PayloadDesc(bad, 12, 0xffffffffu, iend, 12, 9), MeshletReject::VertexPayloadOutOfRange,
			       "offset+count overflow (offset == cap)");
		}
		{
			Built bad      = base;
			bad.headers[2] = 0xfffffffeu; // u64 sum exceeds u32 capacity
			expect(PayloadDesc(bad, 12, 0xffffffffu, iend, 12, 9), MeshletReject::VertexPayloadOutOfRange,
			       "offset+count overflow (u64 sum exceeds cap)");
		}
		{
			MeshletPayloadDesc pd = PayloadDesc(base, 0xffffffffu, vend, iend, 12, 9);
			pd.meshlet_count      = 0x40000000u; // 4*count == 2^32: must not wrap
			expect(pd, MeshletReject::HeaderCapacityExceeded, "header count overflow rejected before dereference");
		}
		{
			MeshletPayloadDesc pd = PayloadDesc(base, 0, 0, 0, 0, 0);
			pd.meshlet_count = 0;
			pd.headers       = nullptr;
			pd.src_vertices  = nullptr;
			pd.src_indices   = nullptr;
			Check(ValidateMeshletPayload(pd) == MeshletReject::None, "zero meshlets no-op accepted");
		}
	}

	// ---------- MESH-VALIDATE: randomized malformed fuzz ----------
	// Fixed seed, 400 cases: mutate one header word / span / index of a valid
	// payload. Properties: the predicate is exactly as strict as the serial
	// reference (accept agreement), an accepted payload decodes to the
	// independent expected result on both models, and every rejection leaves
	// the reference's destination untouched while both models' guard regions
	// stay intact (no OOB write).
	{
		std::mt19937 rng(0xBADF00Du);
		int pass = 0, fail = 0;
		for (int iter = 0; iter < 400; ++iter) {
			Built b = BuildValid(rng, 1 + rng() % 6, 1 + rng() % 8, 1 + rng() % 4, 60, 40, true);
			uint32_t vend = 0, iend = 0;
			PayloadEnds(b, vend, iend);
			uint32_t       sv_cap = vend + rng() % 3;
			uint32_t       si_cap = iend + rng() % 3;
			const uint32_t hcap   = b.meshlets * 4;
			const uint32_t m      = rng() % b.meshlets;
			switch (rng() % 6) {
				case 0: b.headers[m * 4 + 0] = rng() % 200; break;
				case 1: b.headers[m * 4 + 1] = rng() % 120; break;
				case 2: b.headers[m * 4 + 2] = rng() % (vend + 8); break;
				case 3: b.headers[m * 4 + 3] = rng() % (iend + 8); break;
				case 4: sv_cap = rng() % (vend + 1); break;
				default:
					if (!b.src_i.empty()) b.src_i[rng() % b.src_i.size()] = rng();
					break;
			}
			// Every capacity passed in is backed by a real buffer span.
			b.src_v.resize(std::max<size_t>(b.src_v.size(), sv_cap), 0x55555555u);
			b.src_i.resize(std::max<size_t>(b.src_i.size(), si_cap), 0x66666666u);
			MeshletPayloadDesc pd      = PayloadDesc(b, hcap, sv_cap, si_cap, b.dst_v_words, b.dst_i_words);
			uint32_t           bm = 0, bc = 0;
			const bool pred_ok = ValidateMeshletPayload(pd, nullptr, &bm, &bc) == MeshletReject::None;
			const uint32_t store_v = std::max<uint32_t>(b.dst_v_words, 1);
			const uint32_t store_i = std::max<uint32_t>(b.dst_i_words, 1);
			std::vector<uint32_t> dv(store_v + 8, kSentinel), di(store_i + 8, kSentinel);
			std::vector<uint32_t> dv2 = dv, di2 = di;
			const bool ref_ok = MeshletSerialReference(
			    InputsCaps(b, dv, di, b.dst_v_words, b.dst_i_words, sv_cap, si_cap));
			const bool mod_ok =
			    MeshletHostModel(InputsCaps(b, dv2, di2, b.dst_v_words, b.dst_i_words, sv_cap, si_cap));
			bool ok = pred_ok == ref_ok;
			if (pred_ok) {
				std::vector<uint32_t> dv_exp(store_v + 8, kSentinel), di_exp(store_i + 8, kSentinel);
				ExpectedDecode(b, dv_exp, di_exp);
				ok = ok && ref_ok && mod_ok && dv == dv_exp && di == di_exp && dv2 == dv_exp && di2 == di_exp;
			} else {
				ok = ok && !ref_ok && Untouched(dv) && Untouched(di) &&
				     UntouchedFrom(dv2, b.dst_v_words) && UntouchedFrom(di2, b.dst_i_words);
			}
			if (ok) ++pass;
			else {
				++fail;
				std::fprintf(stderr, "FAIL malformed fuzz iter=%d pred=%d ref=%d mod=%d\n", iter, pred_ok, ref_ok,
				             mod_ok);
			}
			g_checks += 1;
		}
		std::printf("MESH-VALIDATE malformed fuzz: %d PASS, %d FAIL\n", pass, fail);
		g_failures += fail;
	}

	std::printf("meshlet host test: %s (%d checks, %d failures)\n", g_failures == 0 ? "PASS" : "FAIL", g_checks, g_failures);
	return g_failures == 0 ? 0 : 1;
}

#endif // NATIVE_BACKEND_MESHLET_TEST_MAIN

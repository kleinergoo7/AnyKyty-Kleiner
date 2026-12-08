#include "prx/libSceAgcDriver/Execution/include/FrameCapture.hpp"
#include "prx/libSceAgcDriver/tools/FrameCaptureFilter.hpp"
#include <array>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

#ifdef _WIN32
#include <process.h>
#define getpid _getpid
#else
#include <unistd.h>
#endif

namespace {

void check(bool condition, const std::string& message) {
    if (!condition) {
        std::fprintf(stderr, "FAILED: %s\n", message.c_str());
        std::exit(1);
    }
}

template <typename TFunction>
void checkThrows(TFunction&& function, const std::string& message) {
    try {
        function();
    } catch (const std::runtime_error&) {
        return;
    }
    check(false, message);
}

void writeCapture(const std::filesystem::path& path) {
    AgcDriver::FrameCaptureWriter writer(path);
    writer.WriteRange(0x10000, 0x4000, AgcDriver::FrameRangeKind::Watched, 3, AgcDriver::FrameRangeAccess::Readable | AgcDriver::FrameRangeAccess::Writable);
    std::vector<std::byte> snapshot(8192, std::byte{0x31});
    writer.WriteSnapshot(0x10000, snapshot);
    AgcDriver::FrameCall start;
    start.kind = AgcDriver::FrameCallKind::FrameStart;
    start.ordinal = 1;
    writer.WriteCall(start);
    AgcDriver::FrameCall memory;
    memory.kind = AgcDriver::FrameCallKind::Memory;
    memory.ordinal = 2;
    memory.values = {7, 0};
    writer.WriteCall(memory);
    std::vector<std::byte> delta(64, std::byte{0x52});
    writer.WriteDelta(7, 3, 0x11000, delta);
    writer.WriteDelta(7, 3, 0x12000, delta);
    AgcDriver::FrameCall submit;
    submit.kind = AgcDriver::FrameCallKind::Submit;
    submit.ordinal = 3;
    writer.WriteCall(submit);
    AgcDriver::FrameCall end;
    end.kind = AgcDriver::FrameCallKind::End;
    end.ordinal = 4;
    writer.WriteCall(end);
    writer.Finish("{\"magic\":\"aps5-frame-capture 1\"}\n");
}

void writeDiffCapture(const std::filesystem::path& path, std::uint32_t descriptorWord, std::byte snapshotByte) {
    AgcDriver::FrameCaptureWriter writer(path);
    writer.WriteRange(0x10000, 0x4000, AgcDriver::FrameRangeKind::Watched, 3,
                      AgcDriver::FrameRangeAccess::Readable | AgcDriver::FrameRangeAccess::Writable);
    const std::vector<std::byte> snapshot(8192, snapshotByte);
    writer.WriteSnapshot(0x10000, snapshot);
    AgcDriver::FrameCall pipeline;
    pipeline.kind    = AgcDriver::FrameCallKind::PipelineKey;
    pipeline.ordinal = 1;
    pipeline.values  = {0, 0x817d9d2f8e73938dull, 7, 64, 64, 0};
    writer.WriteCall(pipeline);
    AgcDriver::FrameCall descriptors;
    descriptors.kind    = AgcDriver::FrameCallKind::DescriptorState;
    descriptors.ordinal = 2;
    descriptors.values  = {1};
    descriptors.context = {{0, descriptorWord}};
    writer.WriteCall(descriptors);
    AgcDriver::FrameCall capture;
    capture.kind    = AgcDriver::FrameCallKind::ShaderCapture;
    capture.ordinal = 3;
    capture.values  = {1, 0, 0x817d9d2f8e73938dull, 7, 64, 64, 0, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0};
    capture.context = {{0, descriptorWord}};
    writer.WriteCall(capture);
    writer.Finish("{\"magic\":\"aps5-frame-capture 1\",\"calls_format\":4}\n");
}

void testCaptureDiff(const std::filesystem::path& root) {
    const auto baseline = root / "diff-baseline";
    const auto twin     = root / "diff-twin";
    const auto descriptor = root / "diff-descriptor";
    const auto content  = root / "diff-content";
    writeDiffCapture(baseline, 0x11u, std::byte{0x31});
    writeDiffCapture(twin, 0x11u, std::byte{0x31});
    writeDiffCapture(descriptor, 0x12u, std::byte{0x31});
    writeDiffCapture(content, 0x11u, std::byte{0x32});
    check(AgcDriverTools::DiffFrameCapture(baseline, twin).empty(), "identical captures were reported different");
    check(!AgcDriverTools::DiffFrameCapture(baseline, descriptor).empty(), "a changed descriptor state was not detected");
    check(!AgcDriverTools::DiffFrameCapture(baseline, content).empty(), "changed memory content was not detected");
}

void testCallFilter(const std::filesystem::path& root) {
    const auto source = root / "source";
    const auto output = root / "call-filtered";
    writeCapture(source);
    AgcDriverTools::FrameCaptureFilterPlan plan;
    plan.calls.insert(1);
    AgcDriverTools::FilterFrameCapture(source, output, plan);

    const AgcDriver::FrameCaptureReader original(source);
    const AgcDriver::FrameCaptureReader filtered(output);
    check(filtered.Header() == original.Header(), "filtering changed the capture header");
    check(filtered.Calls().size() == 3, "filtering retained the removed memory call");
    check(filtered.Calls()[0].kind == AgcDriver::FrameCallKind::FrameStart && filtered.Calls()[1].kind == AgcDriver::FrameCallKind::Submit && filtered.Calls()[2].kind == AgcDriver::FrameCallKind::End,
          "filtering changed the order of retained calls");
    check(filtered.Chunks().size() == 2, "filtering retained an excluded snapshot or memory-group delta");
    check(filtered.Chunks()[0].kind == AgcDriver::FrameMemoryKind::Range && filtered.Chunks()[1].kind == AgcDriver::FrameMemoryKind::Snapshot,
          "filtering removed range metadata or retained a removed memory-group delta");
    check(filtered.Read(filtered.Chunks()[1]) == std::vector<std::byte>(8192, std::byte{0x31}), "filtering changed retained snapshot bytes");
    const auto description = AgcDriverTools::DescribeFrameCapture(output);
    check(description.find("\"kind\":\"submit\"") != std::string::npos, "capture inspection omitted retained calls");
    check(description.find("\"memory_group\":null") != std::string::npos, "capture inspection omitted non-memory call group markers");
}

void testChunkFilter(const std::filesystem::path& root) {
    const auto source = root / "source";
    const auto output = root / "chunk-filtered";
    writeCapture(source);
    AgcDriverTools::FrameCaptureFilterPlan plan;
    plan.chunks.insert(1);
    AgcDriverTools::FilterFrameCapture(source, output, plan);
    const AgcDriver::FrameCaptureReader filtered(output);
    check(filtered.Chunks().size() == 3, "filtering did not remove exactly one memory chunk");
    check(filtered.Chunks()[0].kind == AgcDriver::FrameMemoryKind::Range && filtered.Chunks()[1].kind == AgcDriver::FrameMemoryKind::Delta && filtered.Chunks()[2].kind == AgcDriver::FrameMemoryKind::Delta,
          "filtering changed range metadata or retained the excluded snapshot");
    check(filtered.Read(filtered.Chunks()[1]) == std::vector<std::byte>(64, std::byte{0x52}), "filtering changed retained delta bytes");
}

void testInvalidPlan(const std::filesystem::path& root) {
    const auto source = root / "source";
    writeCapture(source);
    AgcDriverTools::FrameCaptureFilterPlan outside;
    outside.calls.insert(99);
    checkThrows([&] { AgcDriverTools::FilterFrameCapture(source, root / "bad-index", outside); }, "filtering accepted an out-of-range call index");
    AgcDriverTools::FrameCaptureFilterPlan alias;
    checkThrows([&] { AgcDriverTools::FilterFrameCapture(source, source, alias); }, "filtering accepted the source as its output");
    const auto existing = root / "existing";
    std::filesystem::create_directories(existing);
    checkThrows([&] { AgcDriverTools::FilterFrameCapture(source, existing, alias); }, "filtering overwrote an existing destination");
}

#ifndef _WIN32
void testDanglingSymlinkDestination(const std::filesystem::path& root) {
    const auto source = root / "source";
    const auto destination = root / "dangling-output";
    const auto missingTarget = root / "missing-output-target";
    writeCapture(source);
    std::filesystem::create_symlink(missingTarget, destination);
    AgcDriverTools::FrameCaptureFilterPlan plan;
    checkThrows([&] { AgcDriverTools::FilterFrameCapture(source, destination, plan); }, "filtering accepted a dangling output symlink");
    std::error_code error;
    const auto status = std::filesystem::symlink_status(destination, error);
    check(!error && status.type() == std::filesystem::file_type::symlink, "filtering removed a pre-existing dangling output symlink");
    check(!std::filesystem::exists(missingTarget), "filtering created the dangling symlink target");
}
#endif

void testPlanReader(const std::filesystem::path& root) {
    const auto path = root / "capture.plan";
    {
        std::ofstream output(path);
        output << "aps5-frame-filter 1\ncall 3\nchunk 9\n";
    }
    const auto plan = AgcDriverTools::ReadFrameCaptureFilterPlan(path);
    check(plan.calls == std::set<std::uint64_t>{3} && plan.chunks == std::set<std::uint64_t>{9}, "plan reader changed its call or chunk indexes");
    {
        std::ofstream output(path);
        output << "aps5-frame-filter 1\ncall nope\n";
    }
    checkThrows([&] { AgcDriverTools::ReadFrameCaptureFilterPlan(path); }, "plan reader accepted a non-numeric index");
}


void testOutOfRangeChunk(const std::filesystem::path& root) {
    const auto source = root / "source";
    writeCapture(source);
    AgcDriverTools::FrameCaptureFilterPlan plan;
    plan.chunks.insert(99);
    checkThrows([&] { AgcDriverTools::FilterFrameCapture(source, root / "bad-chunk", plan); }, "filtering accepted an out-of-range chunk index");
}


void testNestedDestination(const std::filesystem::path& root) {
    const auto source = root / "source";
    writeCapture(source);
    AgcDriverTools::FrameCaptureFilterPlan plan;
    checkThrows([&] { AgcDriverTools::FilterFrameCapture(source, source / "nested", plan); }, "filtering accepted an output nested under its source");
}


void testParentDestination(const std::filesystem::path& root) {
    const auto source = root / "source";
    writeCapture(source);
    AgcDriverTools::FrameCaptureFilterPlan plan;
    checkThrows([&] { AgcDriverTools::FilterFrameCapture(source, root, plan); }, "filtering accepted an output parent of its source");
}


void testEmptyPlan(const std::filesystem::path& root) {
    const auto source = root / "source";
    const auto output = root / "empty-plan";
    writeCapture(source);
    AgcDriverTools::FrameCaptureFilterPlan plan;
    AgcDriverTools::FilterFrameCapture(source, output, plan);
    const AgcDriver::FrameCaptureReader original(source);
    const AgcDriver::FrameCaptureReader filtered(output);
    check(filtered.Header() == original.Header(), "empty plan changed capture header");
    check(filtered.Calls().size() == original.Calls().size(), "empty plan changed call count");
    check(filtered.Chunks().size() == original.Chunks().size(), "empty plan changed chunk count");
}


void testReferenceChunk(const std::filesystem::path& root) {
    const auto source = root / "reference-source";
    const auto output = root / "reference-output";
    AgcDriver::FrameCaptureWriter writer(source);
    const std::vector<std::byte> reference(32, std::byte{0x63});
    writer.WriteReference(4, 0x20000, reference);
    writer.Finish("{}\n");
    AgcDriverTools::FrameCaptureFilterPlan plan;
    AgcDriverTools::FilterFrameCapture(source, output, plan);
    const AgcDriver::FrameCaptureReader filtered(output);
    check(filtered.Chunks().size() == 1 && filtered.Chunks()[0].kind == AgcDriver::FrameMemoryKind::Reference, "filtering dropped a reference chunk");
    check(filtered.Read(filtered.Chunks()[0]) == reference, "filtering changed reference bytes");
}


void testSharedMemoryGroup(const std::filesystem::path& root) {
    const auto source = root / "shared-source";
    const auto output = root / "shared-output";
    AgcDriver::FrameCaptureWriter writer(source);
    AgcDriver::FrameCall first; first.kind = AgcDriver::FrameCallKind::Memory; first.values = {7, 0}; writer.WriteCall(first);
    AgcDriver::FrameCall second; second.kind = AgcDriver::FrameCallKind::Memory; second.values = {7, 1}; writer.WriteCall(second);
    const std::vector<std::byte> bytes(8, std::byte{0x42}); writer.WriteDelta(7, 1, 0x30000, bytes); writer.Finish("{}\n");
    AgcDriverTools::FrameCaptureFilterPlan plan; plan.calls.insert(0);
    AgcDriverTools::FilterFrameCapture(source, output, plan);
    const AgcDriver::FrameCaptureReader filtered(output);
    check(filtered.Calls().size() == 1 && filtered.Chunks().size() == 1 && filtered.Chunks()[0].kind == AgcDriver::FrameMemoryKind::Delta, "removing one call discarded a shared memory group");
}


void testAllMemoryGroupCallsRemoved(const std::filesystem::path& root) {
    const auto source = root / "all-group-source";
    const auto output = root / "all-group-output";
    AgcDriver::FrameCaptureWriter writer(source);
    for (std::uint64_t value = 0; value < 2; ++value) { AgcDriver::FrameCall call; call.kind = AgcDriver::FrameCallKind::Memory; call.values = {9, value}; writer.WriteCall(call); }
    const std::vector<std::byte> bytes(8, std::byte{0x42}); writer.WriteDelta(9, 1, 0x30000, bytes); writer.Finish("{}\n");
    AgcDriverTools::FrameCaptureFilterPlan plan; plan.calls = {0, 1};
    AgcDriverTools::FilterFrameCapture(source, output, plan);
    const AgcDriver::FrameCaptureReader filtered(output);
    check(filtered.Calls().empty() && filtered.Chunks().empty(), "removing every call in a memory group retained its deltas");
}


void testMalformedPlanHeader(const std::filesystem::path& root) {
    const auto path = root / "bad-header.plan";
    { std::ofstream output(path); output << "aps5-frame-filter 2\n"; }
    checkThrows([&] { AgcDriverTools::ReadFrameCaptureFilterPlan(path); }, "plan reader accepted an unsupported version");
}


void testUnknownPlanEntry(const std::filesystem::path& root) {
    const auto path = root / "unknown-entry.plan";
    { std::ofstream output(path); output << "aps5-frame-filter 1\nrange 1\n"; }
    checkThrows([&] { AgcDriverTools::ReadFrameCaptureFilterPlan(path); }, "plan reader accepted an unknown entry kind");
}


void testDuplicateCallPlanIndex(const std::filesystem::path& root) {
    const auto path = root / "duplicate-call.plan";
    { std::ofstream output(path); output << "aps5-frame-filter 1\ncall 2\ncall 2\n"; }
    checkThrows([&] { AgcDriverTools::ReadFrameCaptureFilterPlan(path); }, "plan reader accepted duplicate call indexes");
}


void testDuplicateChunkPlanIndex(const std::filesystem::path& root) {
    const auto path = root / "duplicate-chunk.plan";
    { std::ofstream output(path); output << "aps5-frame-filter 1\nchunk 2\nchunk 2\n"; }
    checkThrows([&] { AgcDriverTools::ReadFrameCaptureFilterPlan(path); }, "plan reader accepted duplicate chunk indexes");
}


void testMissingPlanIndex(const std::filesystem::path& root) {
    const auto path = root / "missing-index.plan";
    { std::ofstream output(path); output << "aps5-frame-filter 1\ncall\n"; }
    checkThrows([&] { AgcDriverTools::ReadFrameCaptureFilterPlan(path); }, "plan reader accepted a missing index");
}


void testNegativePlanIndex(const std::filesystem::path& root) {
    const auto path = root / "negative-index.plan";
    { std::ofstream output(path); output << "aps5-frame-filter 1\ncall -1\n"; }
    checkThrows([&] { AgcDriverTools::ReadFrameCaptureFilterPlan(path); }, "plan reader accepted a negative index");
}


void testOverflowPlanIndex(const std::filesystem::path& root) {
    const auto path = root / "overflow-index.plan";
    { std::ofstream output(path); output << "aps5-frame-filter 1\nchunk 18446744073709551616\n"; }
    checkThrows([&] { AgcDriverTools::ReadFrameCaptureFilterPlan(path); }, "plan reader accepted an overflowing index");
}


void testBlankPlanLines(const std::filesystem::path& root) {
    const auto path = root / "blank-lines.plan";
    { std::ofstream output(path); output << "aps5-frame-filter 1\n\ncall 3\n\n"; }
    const auto plan = AgcDriverTools::ReadFrameCaptureFilterPlan(path);
    check(plan.calls == std::set<std::uint64_t>{3}, "plan reader did not ignore blank lines");
}


void testMissingPlanFile(const std::filesystem::path& root) {
    checkThrows([&] { AgcDriverTools::ReadFrameCaptureFilterPlan(root / "missing.plan"); }, "plan reader accepted a missing file");
}


void testTruncatedCapture(const std::filesystem::path& root) {
    const auto source = root / "truncated";
    writeCapture(source);
    std::filesystem::resize_file(source / "calls.bin", 10);
    AgcDriverTools::FrameCaptureFilterPlan plan;
    checkThrows([&] { AgcDriverTools::FilterFrameCapture(source, root / "truncated-output", plan); }, "filtering accepted a truncated capture");
}


void testNormalizedSourceAlias(const std::filesystem::path& root) {
    const auto source = root / "source";
    writeCapture(source);
    AgcDriverTools::FrameCaptureFilterPlan plan;
    checkThrows([&] { AgcDriverTools::FilterFrameCapture(source, root / "other" / ".." / "source", plan); }, "filtering accepted a normalized source path alias");
}


void testRangeMetadata(const std::filesystem::path& root) {
    const auto source = root / "source";
    const auto output = root / "range-copy";
    writeCapture(source);
    AgcDriverTools::FrameCaptureFilterPlan plan;
    AgcDriverTools::FilterFrameCapture(source, output, plan);
    const AgcDriver::FrameCaptureReader original(source); const AgcDriver::FrameCaptureReader filtered(output);
    const auto& before = original.Chunks().front(); const auto& after = filtered.Chunks().front();
    check(after.address == before.address && after.bytes == before.bytes && after.rangeKind == before.rangeKind && after.protection == before.protection && after.access == before.access, "filtering changed range metadata");
}


void testAliasRange(const std::filesystem::path& root) {
    const auto source = root / "alias-source";
    const auto output = root / "alias-copy";
    {
        AgcDriver::FrameCaptureWriter writer(source);
        const auto access = AgcDriver::FrameRangeAccess::Readable | AgcDriver::FrameRangeAccess::Writable;
        writer.WriteRange(0x10000, 0x4000, AgcDriver::FrameRangeKind::Watched, 3, access);
        writer.WriteAlias(0x20000, 0x4000, 0x10000, 3, access);
        AgcDriver::FrameCall start;
        start.kind = AgcDriver::FrameCallKind::FrameStart;
        start.ordinal = 1;
        writer.WriteCall(start);
        AgcDriver::FrameCall end;
        end.kind = AgcDriver::FrameCallKind::End;
        end.ordinal = 2;
        writer.WriteCall(end);
        writer.Finish("{\"magic\":\"aps5-frame-capture 1\"}\n");
    }
    AgcDriverTools::FrameCaptureFilterPlan plan;
    AgcDriverTools::FilterFrameCapture(source, output, plan);
    const AgcDriver::FrameCaptureReader filtered(output);
    check(filtered.Chunks().size() == 2, "filtering dropped a range of a capture with an alias range");
    const auto& alias = filtered.Chunks().back();
    check(alias.rangeKind == AgcDriver::FrameRangeKind::Alias && alias.address == 0x20000 && alias.bytes == 0x4000 && alias.group == 0x10000,
          "filtering changed an alias range or its target");
}

void testSparseBindRoundTrip(const std::filesystem::path& root) {
    const auto source = root / "sparse-source";
    const auto output = root / "sparse-copy";
    {
        AgcDriver::FrameCaptureWriter writer(source);
        AgcDriver::FrameCall call;
        call.kind = AgcDriver::FrameCallKind::SparseBind;
        call.ordinal = 1;
        call.address = 0x20000;
        call.size = 0x8000;
        call.queue = 3;
        call.values = {static_cast<std::uint64_t>(AgcDriver::FrameSparseResourceKind::Image), 0xabc, 0x20000, 0x8000,
                       4096, 0x55, 0x100, 8, 3,
                       AgcDriver::FrameSparseBindFlags::Bind | AgcDriver::FrameSparseBindFlags::RendererObserved |
                           AgcDriver::FrameSparseBindFlags::VirtualPages,
                       0};
        writer.WriteCall(call);
        writer.Finish("{\"magic\":\"aps5-frame-capture 1\"}\n");
    }
    const AgcDriver::FrameCaptureReader reader(source);
    check(reader.Calls().size() == 1, "sparse-bind round trip wrote an unexpected call count");
    const auto record = AgcDriver::DecodeSparseBind(reader.Calls()[0]);
    check(record.resourceKind == AgcDriver::FrameSparseResourceKind::Image && record.resourceId == 0xabc &&
              record.address == 0x20000 && record.bytes == 0x8000 && record.pageSize == 4096 &&
              record.bindingId == 0x55 && record.offset == 0x100 && record.virtualPages == 8 &&
              record.queueFamily == 3 && record.Bind() && record.RendererObserved(),
          "sparse-bind round trip changed a field");
    AgcDriverTools::FrameCaptureFilterPlan plan;
    AgcDriverTools::FilterFrameCapture(source, output, plan);
    const AgcDriver::FrameCaptureReader filtered(output);
    check(filtered.Calls().size() == 1 && filtered.Calls()[0].kind == AgcDriver::FrameCallKind::SparseBind,
          "filtering dropped or changed a sparse-bind record");
    const auto copied = AgcDriver::DecodeSparseBind(filtered.Calls()[0]);
    check(copied.resourceId == record.resourceId && copied.address == record.address && copied.flags == record.flags,
          "filtering changed a sparse-bind payload");
}

void testDeviceIdentityParsing(const std::filesystem::path& root) {
    AgcDriver::FrameDeviceIdentity identity;
    identity.available = true;
    identity.vendorId = 0x1002;
    identity.deviceId = 0x67df;
    identity.driverVersion = 0x02006000;
    identity.driverId = 3;
    identity.apiVersion = 0x00403000;
    identity.queueFamily = 1;
    identity.deviceType = 2;
    identity.subgroupSize = 64;
    identity.capabilities = 0x1b;
    identity.pipelineCacheUuid = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
    identity.name = "RADV POLARIS10";
    identity.driverName = "radv";
    identity.driverInfo = "Mesa";
    const auto header = "{\"device\":\"RADV POLARIS10\",\"device_identity\":{" +
                        AgcDriver::FrameDeviceIdentityJson(identity) + "}}\n";
    const auto parsed = AgcDriver::ParseFrameCaptureDeviceIdentity(header);
    check(parsed.available && parsed.vendorId == 0x1002 && parsed.deviceId == 0x67df &&
              parsed.driverVersion == 0x02006000 && parsed.driverId == 3 && parsed.apiVersion == 0x00403000 &&
              parsed.queueFamily == 1 && parsed.subgroupSize == 64 && parsed.capabilities == 0x1b &&
              parsed.name == "RADV POLARIS10" && parsed.driverName == "radv" && parsed.driverInfo == "Mesa" &&
              parsed.PipelineCacheUuid() == "000102030405060708090a0b0c0d0e0f",
          "device identity parsing changed a field");

    const auto old = AgcDriver::ParseFrameCaptureDeviceIdentity("{\"device\":\"unknown\"}\n");
    check(!old.available && AgcDriver::FrameDeviceIdentityDisplayName(old) == "unknown",
          "an old unknown-device manifest did not stay unavailable");
    const auto legacy = AgcDriver::ParseFrameCaptureDeviceIdentity("{\"device\":\"Some GPU\"}\n");
    check(legacy.available && legacy.name == "Some GPU",
          "a legacy human-readable device string did not stay readable");
}

void testRemapBoundary(const std::filesystem::path& root) {
    const auto source = root / "remap-source";
    {
        AgcDriver::FrameCaptureWriter writer(source);
        writer.WriteRange(0x10000, 0x2000, AgcDriver::FrameRangeKind::Watched, 3,
                          AgcDriver::FrameRangeAccess::Readable | AgcDriver::FrameRangeAccess::Writable);
        const std::vector<std::byte> first(0x2000, std::byte{0x11});
        writer.WriteSnapshot(1, 0x10000, first);
        AgcDriver::FrameCall memory;
        memory.kind = AgcDriver::FrameCallKind::Memory;
        memory.ordinal = 1;
        memory.values = {1, 0};
        writer.WriteCall(memory);
        AgcDriver::FrameCall marker;
        marker.kind = AgcDriver::FrameCallKind::SparseBind;
        marker.ordinal = 2;
        marker.values = {0, 0, 0, 0, 4096, 7, 0, 0, 0,
                         AgcDriver::FrameSparseBindFlags::RemapBoundary | AgcDriver::FrameSparseBindFlags::GuestRange, 1};
        writer.WriteCall(marker);
        writer.WriteRange(0x30000, 0x2000, AgcDriver::FrameRangeKind::Watched, 3,
                          AgcDriver::FrameRangeAccess::Readable | AgcDriver::FrameRangeAccess::Writable);
        const std::vector<std::byte> second(0x2000, std::byte{0x22});
        writer.WriteSnapshot(2, 0x30000, second);
        AgcDriver::FrameCall remapped;
        remapped.kind = AgcDriver::FrameCallKind::Memory;
        remapped.ordinal = 3;
        remapped.flags = AgcDriver::FrameMemoryFlags::RemapSnapshot;
        remapped.values = {2, 0};
        writer.WriteCall(remapped);
        writer.Finish("{\"magic\":\"aps5-frame-capture 1\",\"remaps\":1,\"source\":\"live\"}\n");
    }
    const AgcDriver::FrameCaptureReader reader(source);
    check(reader.Calls().size() == 3, "remap capture wrote an unexpected call count");
    const auto boundary = AgcDriver::DecodeSparseBind(reader.Calls()[1]);
    check(boundary.Remap() && boundary.supersededGroup == 1 && !boundary.Bind() && boundary.Guest(),
          "remap boundary record lost its marker or superseded group");
    const auto first = AgcDriver::DecodeMemoryCall(reader.Calls()[0]);
    const auto second = AgcDriver::DecodeMemoryCall(reader.Calls()[2]);
    check(first.group == 1 && first.flags == 0, "pre-remap memory record changed");
    check(second.group == 2 && (second.flags & AgcDriver::FrameMemoryFlags::RemapSnapshot) != 0,
          "post-remap memory record did not mark its snapshot");
    std::vector<std::uint64_t> snapshotGroups;
    for (const auto& chunk : reader.Chunks()) {
        if (chunk.kind == AgcDriver::FrameMemoryKind::Snapshot) snapshotGroups.push_back(chunk.group);
    }
    check(snapshotGroups == std::vector<std::uint64_t>{1, 2},
          "snapshot chunks did not carry their memory group");
}

void testIndirectArguments(const std::filesystem::path& root) {
    const auto source = root / "indirect-source";
    {
        AgcDriver::FrameCaptureWriter writer(source);
        AgcDriver::FrameCall call;
        call.kind = AgcDriver::FrameCallKind::ShaderCapture;
        call.ordinal = 1;
        call.values = {2, 0, 0x1234, 0, 64, 64, 0,
                       4, 2, 1,
                       8, 1, 1,
                       16, 1, 1,
                       0x30000, 5, 2, 1, 0,
                       2, 1, 0, 0, 0,
                       12, 3,
                       AgcDriver::FrameIndirectFlags::SourceAddress | AgcDriver::FrameIndirectFlags::CapturedBytes};
        call.values.push_back(5);
        call.values.push_back(2);
        call.values.push_back(1);
        writer.WriteCall(call);
        AgcDriver::FrameCall memoryOnly;
        memoryOnly.kind = AgcDriver::FrameCallKind::ShaderCapture;
        memoryOnly.ordinal = 2;
        memoryOnly.values = {2, 0, 0x5678, 0, 64, 64, 0,
                             1, 1, 1,
                             64, 1, 1,
                             0, 0, 0,
                             0x40000, 0, 0, 0, 0,
                             1, 1, 0, 0, 0,
                             12, 0,
                             AgcDriver::FrameIndirectFlags::SourceAddress | AgcDriver::FrameIndirectFlags::SourceBytesDerived};
        writer.WriteCall(memoryOnly);
        writer.Finish("{\"magic\":\"aps5-frame-capture 1\"}\n");
    }
    const AgcDriver::FrameCaptureReader reader(source);
    const auto args = AgcDriver::DecodeShaderCaptureIndirect(reader.Calls()[0]);
    check(args.sourceAddress == 0x30000 && args.sourceBytes == 12 && args.wordCount == 3,
          "indirect argument capture lost its source range");
    check(args.words[0] == 5 && args.words[1] == 2 && args.words[2] == 1,
          "indirect argument capture lost the argument words");
    check((args.flags & AgcDriver::FrameIndirectFlags::SourceAddress) != 0 &&
              (args.flags & AgcDriver::FrameIndirectFlags::CapturedBytes) != 0 &&
              (args.flags & AgcDriver::FrameIndirectFlags::ResolvedShape) != 0,
          "indirect argument capture lost its flags");
    check(args.groups == std::array<std::uint32_t, 3>{4, 2, 1} &&
              args.dispatchThreads == std::array<std::uint32_t, 3>{16, 1, 1},
          "indirect argument capture lost the resolved launch shape");
    const auto memoryArgs = AgcDriver::DecodeShaderCaptureIndirect(reader.Calls()[1]);
    check(memoryArgs.sourceAddress == 0x40000 && memoryArgs.sourceBytes == 12 && memoryArgs.wordCount == 0 &&
              (memoryArgs.flags & AgcDriver::FrameIndirectFlags::SourceBytesDerived) != 0 &&
              (memoryArgs.flags & AgcDriver::FrameIndirectFlags::BytesInMemory) != 0,
          "an indirect source range without copied words did not point at memory.bin");
}

void testReferenceComparison(const std::filesystem::path& root) {
    const auto source = root / "reference-source";
    const auto output = root / "reference-output";
    const std::vector<std::byte> reference{std::byte{0x10}, std::byte{0x20}, std::byte{0x30}, std::byte{0x40},
                                           std::byte{0x50}, std::byte{0x60}, std::byte{0x70}, std::byte{0x80}};
    {
        AgcDriver::FrameCaptureWriter writer(source);
        writer.WriteReference(4, 0x20000, reference);
        writer.Finish("{\"magic\":\"aps5-frame-capture 1\",\"source\":\"live\","
                      "\"expected\":{\"references\":[{\"index\":4,\"hash\":\"deadbeef\"}]}}\n");
    }
    const AgcDriver::FrameCaptureReader reader(source);
    check(reader.Chunks().size() == 1 && reader.Chunks()[0].kind == AgcDriver::FrameMemoryKind::Reference,
          "reference output capture did not write one reference chunk");
    const auto stored = reader.Read(reader.Chunks()[0]);
    check(AgcDriver::FrameContentHash(reference) == AgcDriver::FrameContentHash(stored),
          "reference content hash is not stable for identical bytes");
    const auto same = AgcDriver::CompareFramePixels(reference, stored);
    check(same.Identical() && same.comparedPixels == 2 && same.identicalPixels == 2,
          "reference comparison rejected identical pixels");
    auto changed = stored;
    changed[5] = std::byte{0x61};
    const auto different = AgcDriver::CompareFramePixels(reference, changed);
    check(!different.Identical() && different.maxChannelDifference == 1 && different.identicalPixels == 1,
          "reference comparison missed a changed channel");
    const auto truncated = std::span<const std::byte>(reference).first(4);
    const auto sizeMismatch = AgcDriver::CompareFramePixels(reference, truncated);
    check(!sizeMismatch.Identical() && sizeMismatch.comparedPixels == 0 && sizeMismatch.maxChannelDifference == 255,
          "reference comparison accepted a shorter candidate");
    const auto expected = AgcDriver::ParseFrameCaptureExpectedReferences(reader.Header());
    check(expected.size() == 1 && expected[0].index == 4 && expected[0].hash == 0xdeadbeefull,
          "expected reference hashes were not parsed from the manifest");
    check(reader.Header().find("\"source\":\"live\"") != std::string::npos &&
              reader.Header().find("\"references\"") != std::string::npos,
          "reference manifest did not stay separate from the synthetic path");
    AgcDriverTools::FrameCaptureFilterPlan plan;
    AgcDriverTools::FilterFrameCapture(source, output, plan);
    const AgcDriver::FrameCaptureReader filtered(output);
    check(filtered.Chunks().size() == 1 && filtered.Read(filtered.Chunks()[0]) == reference,
          "filtering changed a reference-output chunk");
}

}

int main() {
    const auto root = std::filesystem::temp_directory_path() / ("aps5-frame-capture-filter-test-" + std::to_string(getpid()));
    testOutOfRangeChunk(root);
    testNestedDestination(root);
    testParentDestination(root);
    testEmptyPlan(root);
    testReferenceChunk(root);
    testSharedMemoryGroup(root);
    testAllMemoryGroupCallsRemoved(root);
    testMalformedPlanHeader(root);
    testUnknownPlanEntry(root);
    testDuplicateCallPlanIndex(root);
    testDuplicateChunkPlanIndex(root);
    testMissingPlanIndex(root);
    testNegativePlanIndex(root);
    testOverflowPlanIndex(root);
    testBlankPlanLines(root);
    testMissingPlanFile(root);
    testTruncatedCapture(root);
    testNormalizedSourceAlias(root);
    testRangeMetadata(root);
    testAliasRange(root);
    std::filesystem::remove_all(root);
    std::filesystem::create_directories(root);
    testSparseBindRoundTrip(root);
    testDeviceIdentityParsing(root);
    testRemapBoundary(root);
    testIndirectArguments(root);
    testReferenceComparison(root);
    testCaptureDiff(root);
    testCallFilter(root);
    testChunkFilter(root);
    testInvalidPlan(root);
#ifndef _WIN32
    testDanglingSymlinkDestination(root);
#endif
    testPlanReader(root);
    std::filesystem::remove_all(root);
    std::puts("frame capture filter tests passed");
    return 0;
}

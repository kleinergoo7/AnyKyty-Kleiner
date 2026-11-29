#include "graphics/guest_gpu/tile.h"
#include "graphics/host_gpu/renderer/pipeline/descriptors.h"
#include "graphics/shader/recompiler/ir/passes/ResourceMaterialization.h"

#include <array>
#include <cstdio>
#include <string_view>

namespace {

using namespace Libs::Graphics;
using namespace Libs::Graphics::ShaderRecompiler;
using F = Prospero::BufferFormat;

constexpr std::array word_formats {F::k32UInt, F::k32Float, F::k32SInt};
constexpr std::array wide_formats {F::k32_32UInt, F::k32_32Float, F::k32_32SInt, F::k16_16_16_16Float};

ShaderTextureResource AtomicDescriptor(F format) {
    return {{0x1000u, (static_cast<uint32_t>(format) << 20u) | (3u << 30u), 15u, 0xfacu | (9u << 28u)}};
}

IR::ImageResource AtomicResource(bool wide, bool or_only = false) {
    IR::ImageResource image;
    image.resource_class = IR::ImageResourceClass::Storage;
    image.dimension = Decoder::ImageDimension::Dim2D;
    image.atomic = true;
    image.atomic64 = wide;
    image.atomic_or32_only = or_only;
    image.read = true;
    image.written = true;
    image.source = 0u;
    return image;
}

void CheckAtomicStorageBinding(F format, bool wide, bool or_only = false) {
    auto image = AtomicResource(wide, or_only);
    image.numeric_class = Prospero::TextureNumericClass::Uint;
    const auto descriptor = AtomicDescriptor(format);
    TileSizeAlign layout;
    TileGetTextureTotalSize(format, descriptor.Width5() + 1u, descriptor.Height5() + 1u,
                            1u, 1u, descriptor.TileMode(), false, layout);
    ValidateStorageTexture(image, descriptor, layout.size);
}

bool CheckAtomicImageMaterialization(Prospero::BufferFormat format, bool wide, bool expected,
                                     bool or_only = false) {
    IR::ResourcePlan plan;
    plan.stage = ShaderType::Compute;
    plan.resource_tracking_complete = true;
    plan.srt_plan_complete = true;
    const auto descriptor = AtomicDescriptor(format);
    IR::DescriptorSource source;
    source.dword_count = std::size(descriptor.fields);
    for (size_t i = 0; i < source.dword_count; ++i) {
        source.dwords[i] = IR::Value(descriptor.fields[i]);
    }
    plan.descriptor_sources.push_back(std::move(source));
    plan.info.images.push_back(AtomicResource(wide, or_only));
    IR::CompileSrtWalker(plan);
    IR::ResourceSnapshot snapshot;
    IR::ResourceSpecialization specialization;
    const bool accepted = IR::MaterializeResources(plan, {}, snapshot, specialization);
    if (accepted == expected && (!accepted || (specialization.images.size() == 1u &&
            specialization.images.front().numeric_class == Prospero::TextureNumericClass::Uint))) {
        return true;
    }
    std::fprintf(stderr, "atomic image format %u, width %u: expected %d, materialized %d\n",
                 static_cast<unsigned>(format), wide ? 64u : 32u, expected, accepted);
    return false;
}

}

extern "C" int RunKytyImageAtomicFormatsTests(int argc, char** argv) {
    if (argc == 2 && std::string_view(argv[1]) == "--bindings") {
        for (const auto format : word_formats) CheckAtomicStorageBinding(format, false);
        for (const auto format : wide_formats) CheckAtomicStorageBinding(format, true);
        CheckAtomicStorageBinding(F::k8UInt, false, true);
        return 0;
    }
    if (argc != 1) return 1;
    bool passed = true;
    for (const auto format : word_formats) {
        passed &= CheckAtomicImageMaterialization(format, false, true);
        passed &= CheckAtomicImageMaterialization(format, true, false);
    }
    for (const auto format : wide_formats) {
        passed &= CheckAtomicImageMaterialization(format, true, true);
        passed &= CheckAtomicImageMaterialization(format, false, false);
    }
    for (const auto format : {F::k8UInt, F::k8_8_8_8UNorm, F::k32_32_32_32UInt, F::kBc1UNorm,
                              F::kFmask32_S8_F4, F::kFmask64_S16_F8}) {
        passed &= CheckAtomicImageMaterialization(format, false, false);
        passed &= CheckAtomicImageMaterialization(format, true, false);
    }
    passed &= CheckAtomicImageMaterialization(F::k8UInt, false, true, true);
    passed &= CheckAtomicImageMaterialization(F::k8UInt, true, false, true);
    return passed ? 0 : 1;
}

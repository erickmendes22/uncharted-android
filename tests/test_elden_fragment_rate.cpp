// SPDX-License-Identifier: GPL-2.0-or-later
#include <cassert>
#include <cstdio>
#include "shader_recompiler/elden_compute_format.h"
#include "shader_recompiler/elden_fragment_rate.h"

int main() {
    using namespace Shader;
    using IR::Attribute;
    AmdGpu::Image image{};
    image.data_format = static_cast<u64>(AmdGpu::DataFormat::Format32_32_32_32);
    image.num_format = static_cast<u64>(AmdGpu::NumberFormat::Float);
    ImageResource storage{};
    storage.is_written = true;
    using Format = EldenStorageFormat;
    assert(SelectEldenStorageFormat(true, true, EldenStartupCompute, storage, image) == Format::Rgba32f);
    assert(SelectEldenStorageFormat(false, true, EldenStartupCompute, storage, image) == Format::Unknown);
    // Exact guest T# from the failing 0.1.49 Qualcomm capture: data=2, number=0.
    image.data_format = 2;
    image.num_format = 0;
    assert(SelectEldenStorageFormat(true, true, EldenStartupCompute, storage, image) == Format::R16);
    assert(SelectEldenStorageFormat(false, true, EldenStartupCompute, storage, image) == Format::R16);
    assert(SelectEldenStorageFormat(true, false, EldenStartupCompute, storage, image) == Format::Unknown);
    assert(SelectEldenStorageFormat(true, true, EldenStartupCompute + 1, storage, image) == Format::Unknown);
    storage.table_count = 2;
    assert(SelectEldenStorageFormat(true, true, EldenStartupCompute, storage, image) == Format::Unknown);
    storage.table_count = 0;
    storage.is_depth = true;
    assert(SelectEldenStorageFormat(true, true, EldenStartupCompute, storage, image) == Format::Unknown);
    storage.is_depth = false;
    storage.is_atomic = true;
    assert(SelectEldenStorageFormat(true, true, EldenStartupCompute, storage, image) == Format::Unknown);
    storage.is_atomic = false;
    storage.is_written = false;
    assert(SelectEldenStorageFormat(true, true, EldenStartupCompute, storage, image) == Format::Unknown);
    storage.is_written = true;
    image.num_format = static_cast<u64>(AmdGpu::NumberFormat::Uint);
    assert(SelectEldenStorageFormat(true, true, EldenStartupCompute, storage, image) == Format::Unknown);
    std::puts("PASS: exact startup R16_UNORM and RGBA32F format selection with feature and resource guards");

    HwFragmentRuntimeInfo runtime{};
    Info shader{};

    assert(!AllowsEldenCoarseShading(shader, runtime));
    runtime.allow_coarse_fragment_rate = true;
    assert(AllowsEldenCoarseShading(shader, runtime));

    assert(FragmentInterpolation(Qualifier::Sample, true) == Qualifier::None);
    assert(FragmentInterpolation(Qualifier::Sample, false) == Qualifier::Sample);
    assert(FragmentInterpolation(Qualifier::Centroid, true) == Qualifier::Centroid);
    assert(FragmentInterpolation(Qualifier::None, true) == Qualifier::None);

    auto multisampled = runtime;
    multisampled.num_samples = 4;
    assert(multisampled != runtime);
    assert(!AllowsEldenCoarseShading(shader, multisampled));
    auto unmodified = runtime;
    unmodified.allow_coarse_fragment_rate = false;
    assert(unmodified != runtime);
    auto constant_sample = runtime;
    constant_sample.constant_sample_index = true;
    assert(constant_sample != runtime);

    for (const auto attribute : {Attribute::SampleIndex, Attribute::SampleMask,
                                 Attribute::PackedAncillary, Attribute::IsHelperInvocation}) {
        shader.loads = {};
        shader.loads.Set(attribute, 1);
        assert(!AllowsEldenCoarseShading(shader, runtime));
    }
    shader.loads = {};
    for (const auto attribute : {Attribute::BaryCoordSmoothSample, Attribute::BaryCoordNoPerspSample}) {
        shader.loads.Set(attribute, 1);
        assert(AllowsEldenCoarseShading(shader, runtime));
        assert(!AllowsEldenCoarseShading(shader, multisampled));
        const auto center = attribute == Attribute::BaryCoordSmoothSample
            ? Attribute::BaryCoordSmooth : Attribute::BaryCoordNoPersp;
        assert(FragmentSampleAlias(attribute, true) == center);
        assert(FragmentSampleAlias(attribute, false) == attribute);
    }
    assert(FragmentSampleAlias(Attribute::SampleIndex, true) == Attribute::SampleIndex);
    shader.loads = {};
    for (const auto attribute : {Attribute::Depth, Attribute::StencilRef, Attribute::SampleMask}) {
        shader.stores = {};
        shader.stores.Set(attribute);
        assert(!AllowsEldenCoarseShading(shader, runtime));
    }
    shader.stores = {};

    shader.has_discard = true;
    assert(!AllowsEldenCoarseShading(shader, runtime));
    for (const u64 hash : {0x9c0e8998u, 0xb572822eu, 0x455f6cb8u}) {
        shader.pgm_hash = hash;
        assert(EldenCoarseBlockers(shader, runtime, false) == 4);
        assert(EldenCoarseBlockers(shader, runtime, true) == 0);
        assert(EldenCoarseBlockers(shader, multisampled, true) == 2);
        auto native = unmodified;
        native.constant_sample_index = true;
        shader.mrt_mask = 7;
        assert(!UsesPixelInterpolation(shader, native));
        native.native_center_interpolation = true;
        assert(native != unmodified && UsesPixelInterpolation(shader, native));
        assert(!AllowsEldenCoarseShading(shader, native));
        for (auto attr : {Attribute::SampleMask, Attribute::SampleIndex,
                          Attribute::IsHelperInvocation, Attribute::PackedAncillary}) {
            shader.loads.Set(attr, 1);
            assert(!UsesPixelInterpolation(shader, native));
            shader.loads = {};
        }
        native.num_samples = 4;
        assert(!UsesPixelInterpolation(shader, native));
        native.num_samples = 1;
        shader.mrt_mask = 1;
        assert(!UsesPixelInterpolation(shader, native));
        shader.mrt_mask = 0;
        shader.uses_group_quad = true;
        assert(EldenCoarseBlockers(shader, runtime, true) == 8);
        shader.uses_group_quad = false;
        shader.stores.Set(Attribute::SampleMask);
        assert(EldenCoarseBlockers(shader, runtime, true) == 4);
        shader.stores = {};
        runtime.mrtz_mask = 8;
        assert(EldenCoarseBlockers(shader, runtime, true) == 4);
        runtime.mrtz_mask = 0;
        assert(!AllowsEldenEarlyTests(shader, runtime));
    }
    static_assert(AuxiliaryTarget(0x3e586b92, 1, true, true));
    static_assert(!AuxiliaryTarget(0x3e586b92, 3, true, true));
    static_assert(!AuxiliaryTarget(0x3e586b92, 1, false, true));
    static_assert(!AuxiliaryTarget(0x3e586b92, 1, true, false));
    static_assert(!AuxiliaryTarget(0x44012c3f, 1, true, true));
    shader.mrt_mask = 1;
    for (u64 hash : {0x3e586b92u, 0x8fb80459u, 0x44012c3fu}) {
        shader.pgm_hash = hash;
        assert(EldenCoarseBlockers(shader, runtime, true) == 0);
        assert(EldenCoarseBlockers(shader, runtime, false) == 4);
        shader.uses_group_quad = true;
        assert(EldenCoarseBlockers(shader, runtime, true) == 8);
        shader.uses_group_quad = false;
    }
    shader.mrt_mask = 0;
    shader.pgm_hash = 0x8fb80459;
    assert(EldenCoarseBlockers(shader, runtime, true) == 4);
    shader.mrt_mask = 31;
    shader.uses_group_shuffle = true;
    assert(EldenCoarseBlockers(shader, runtime, true) == 8);
    shader.uses_group_shuffle = false;
    assert(EldenCoarseBlockers(shader, runtime, true) == 0);
    assert(EldenCoarseBlockers(shader, runtime, false) == 4);
    shader.mrt_mask = 0;
    CoarseAttachment lighting[2]{{true,true,false},{true,true,true}};
    assert(HdrAttachmentsCompatible(0xc2f0f4b9, 3, lighting));
    assert(!HdrAttachmentsCompatible(0x584281fd, 3, lighting));
    lighting[0].opaque = true;
    assert(HdrAttachmentsCompatible(0x584281fd, 3, lighting));
    assert(!HdrAttachmentsCompatible(0xed1314d1, 1, lighting));
    assert(!HdrAttachmentsCompatible(0x0709c795, 1, lighting));
    lighting[1].bound = false;
    assert(!HdrAttachmentsCompatible(0x0709c795, 3, lighting));
    lighting[1] = {true,false,true};
    assert(!HdrAttachmentsCompatible(0xc2f0f4b9, 3, lighting));
    assert(HdrAttachmentsCompatible(0xd50b3795, 1, lighting));
    shader.pgm_hash = 0;
    shader.has_discard = false;
    shader.uses_dma = true;
    assert(!AllowsEldenCoarseShading(shader, runtime));
    shader.uses_dma = false;
    shader.uses_group_ballot = true;
    assert(!AllowsEldenCoarseShading(shader, runtime));
    shader.uses_group_ballot = false;

    shader.buffers.emplace_back();
    shader.images.emplace_back();
    assert(AllowsEldenCoarseShading(shader, runtime));
    shader.buffers.back().is_written = true;
    assert(!AllowsEldenCoarseShading(shader, runtime));
    shader.buffers.back().is_written = false;
    shader.images.back().is_written = true;
    assert(!AllowsEldenCoarseShading(shader, runtime));

    shader.images.back().is_written = false;
    assert(!AllowsEldenEarlyTests(shader, runtime));
    runtime.allow_early_fragment_tests = true;
    assert(AllowsEldenEarlyTests(shader, runtime));
    assert(AllowsEldenDepthFragmentElision(shader, runtime));
    shader.mrt_mask = 1;
    assert(AllowsEldenDepthFragmentElision(shader, runtime));
    shader.mrt_mask = 0;
    runtime.mrtz_mask = 1;
    assert(AllowsEldenEarlyTests(shader, runtime));
    shader.stores.Set(Attribute::Depth);
    assert(!AllowsEldenEarlyTests(shader, runtime));
    shader.stores = {};
    runtime.mrtz_mask = 8;
    assert(!AllowsEldenEarlyTests(shader, runtime));
    runtime.mrtz_mask = 0;
    shader.loads.Set(Attribute::SampleMask);
    assert(!AllowsEldenEarlyTests(shader, runtime));
    shader.loads = {};
    runtime.clip_distance_emulation = true;
    assert(!AllowsEldenEarlyTests(shader, runtime));
    assert(!AllowsEldenCoarseShading(shader, runtime));
    runtime.clip_distance_emulation = false;
    shader.uses_group_quad = true;
    assert(!AllowsEldenEarlyTests(shader, runtime));
    shader.uses_group_quad = false;
    shader.has_discard = true;
    assert(!AllowsEldenDepthFragmentElision(shader, runtime));
    shader.has_discard = false;
    shader.buffers.back().is_written = true;
    assert(!AllowsEldenEarlyTests(shader, runtime));
    shader.buffers.back().is_written = false;
    shader.uses_shader_clock = true;
    assert(!AllowsEldenEarlyTests(shader, runtime));
    shader.uses_shader_clock = false;
    std::array<CoarseAttachment,8> a{};
    for (u32 i = 0; i < 3; ++i) a[i] = {true,true,true};
    a[3] = {true,false,false};
    assert(CoarseAttachmentsCompatible(true,7,a));
    assert(!CoarseAttachmentsCompatible(true,15,a));
    assert(!CoarseAttachmentsCompatible(false,7,a));
    assert(!CoarseAttachmentsCompatible(true,3,a));
    a[3] = {true,true,true};
    assert(CoarseAttachmentsCompatible(true,15,a));
    a[0].bound = false;
    assert(!CoarseAttachmentsCompatible(true,15,a));
    std::puts("PASS: single-sample barycentric aliases, actual attachment mask, guarded early tests and depth-only module elision");
}

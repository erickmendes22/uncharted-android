// SPDX-License-Identifier: GPL-2.0-or-later
#include <cassert>
#include <cstdio>
#include "shader_recompiler/elden_fragment_rate.h"

int main() {
    using namespace Shader;
    using IR::Attribute;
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

    for (const auto attribute : {Attribute::SampleIndex, Attribute::SampleMask,
                                 Attribute::BaryCoordSmoothSample, Attribute::BaryCoordNoPerspSample}) {
        shader.loads = {};
        shader.loads.Set(attribute, 1);
        assert(!AllowsEldenCoarseShading(shader, runtime));
    }
    shader.loads = {};
    for (const auto attribute : {Attribute::Depth, Attribute::StencilRef, Attribute::SampleMask}) {
        shader.stores = {};
        shader.stores.Set(attribute);
        assert(!AllowsEldenCoarseShading(shader, runtime));
    }
    shader.stores = {};

    shader.has_discard = true;
    assert(!AllowsEldenCoarseShading(shader, runtime));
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

    std::puts("PASS: standard sample interpolation, distinct runtime variants, sample input and export exclusions, and shader side-effect exclusions");
}

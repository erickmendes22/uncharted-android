// SPDX-License-Identifier: GPL-2.0-or-later
#include "video_core/renderer_vulkan/vk_frame_capture.h"

#include <algorithm>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <format>
#include <mutex>

#include "video_core/renderer_vulkan/vk_common.h"
#include "video_core/texture_cache/image_info.h"
#include "video_core/texture_cache/image_view.h"

namespace Vulkan {

namespace {

struct Target {
    VAddr address{};
    vk::Format format{};
    u32 width{}, height{};
    bool operator==(const Target&) const = default;
};

struct Entry {
    bool compute{};
    std::vector<Target> colors;
    Target depth;
    u32 draws{};
    u64 indices{};
    std::vector<u64> shaders; ///< vs and ps (graphics) or cs (compute), the first 64
    std::vector<std::pair<Target, bool>> sampled; ///< textures (false) and storage images (true)
    std::string note;
    std::vector<std::string> buffers; ///< dumped constants, per draw
    std::vector<std::string> bindings;
};

// GPU thread only.
std::vector<Entry> entries;
std::vector<std::pair<Target, bool>> pending_sampled;
std::vector<std::string> pending_buffers;
std::vector<std::string> pending_bindings;
std::vector<std::pair<VAddr,u64>> readbacks;

void AddBuffers(Entry& entry) {
    // Constants of full-screen passes (post-processing: camera matrices) and of the first draw
    // of each geometry pass.
    if (entry.draws <= 4) {
        for (auto& b : pending_buffers) {
            entry.buffers.push_back(std::move(b));
        }
    }
    pending_buffers.clear();
}
bool pass_open = false;
// BB_CAPTURE_BY_FLIP=1: the recording spans the passes between two flips instead of starting
// and ending at passes that write a display buffer (Uncharted writes two per frame).
u64 record_start_flip = 0;
bool CaptureByFlip() {
    static const bool value = [] {
        const char* env = std::getenv("BB_CAPTURE_BY_FLIP");
        return env && env[0] == '1';
    }();
    return value;
}
std::mutex display_mutex;
std::vector<VAddr> display_buffers;
// bbport: read on every draw; the game registers a handful of display buffers once.
std::array<std::atomic<VAddr>, 16> display_list{};
std::atomic<u32> display_count{0};

Target ToTarget(const VideoCore::ImageInfo& info) {
    return {info.guest_address, info.pixel_format, info.size.width, info.size.height};
}

std::string Describe(const Target& t) {
    if (!t.address) {
        return "-";
    }
    return std::format("{:#x} {} {}x{}", t.address, vk::to_string(t.format), t.width, t.height);
}

void AddSampled(Entry& entry) {
    for (const auto& s : pending_sampled) {
        if (entry.sampled.size() < 32 &&
            std::ranges::find(entry.sampled, s) == entry.sampled.end()) {
            entry.sampled.push_back(s);
        }
    }
    pending_sampled.clear();
    for (auto& b : pending_bindings) {
        if (entry.bindings.size() < 256 && std::ranges::find(entry.bindings, b) == entry.bindings.end()) {
            entry.bindings.push_back(std::move(b));
        }
    }
    pending_bindings.clear();
}

void AddShader(Entry& entry, u64 hash) {
    if (entry.shaders.size() < 64 && std::ranges::find(entry.shaders, hash) == entry.shaders.end()) {
        entry.shaders.push_back(hash);
    }
}

void Write(VAddr presented) {
    const char* dir = std::getenv("BB_CAPTURE_DIR");
    const std::string path =
        std::format("{}/frame_{}.txt", dir ? dir : ".", static_cast<long long>(std::time(nullptr)));
    const auto temporary = path + ".tmp";
    FILE* f = std::fopen(temporary.c_str(), "w");
    if (!f) {
        std::printf("Frame capture: cannot write %s\n", path.c_str());
        return;
    }
    std::fprintf(f, "presented buffer %#llx\n", static_cast<unsigned long long>(presented));
    u32 index = 0;
    for (const auto& e : entries) {
        if (e.compute) {
            std::fprintf(f, "\n#%u COMPUTE dispatches %u, cs", index++, e.draws);
        } else {
            std::fprintf(f, "\n#%u PASS draws %u (indices %llu), vs/ps", index++, e.draws,
                         static_cast<unsigned long long>(e.indices));
        }
        for (const u64 h : e.shaders) {
            std::fprintf(f, " %016llx", static_cast<unsigned long long>(h));
        }
        std::fprintf(f, "\n");
        for (size_t i = 0; i < e.colors.size(); ++i) {
            std::fprintf(f, "  color%zu %s\n", i, Describe(e.colors[i]).c_str());
        }
        if (!e.compute) {
            std::fprintf(f, "  depth  %s\n", Describe(e.depth).c_str());
        }
        for (const auto& [t, storage] : e.sampled) {
            std::fprintf(f, "  %s %s\n", storage ? "writes " : "samples", Describe(t).c_str());
        }
        if (!e.note.empty()) {
            std::fprintf(f, "  note: %s\n", e.note.c_str());
        }
        for (const auto& b : e.bindings) {
            std::fprintf(f, "%s\n", b.c_str());
        }
        for (const auto& b : e.buffers) {
            std::fprintf(f, "%s\n", b.c_str());
        }
    }
    std::fclose(f);
    std::error_code ec;
    std::filesystem::rename(temporary, path, ec);
    if (ec) {
        std::printf("Frame capture: cannot finalize %s\n", path.c_str());
        return;
    }
    std::printf("Frame capture: %zu passes written to %s\n", entries.size(), path.c_str());
}

} // namespace

void FrameCapture::OnFlip(VAddr presented_address) {
    last_presented.store(presented_address, std::memory_order_relaxed);
    flips.fetch_add(1, std::memory_order_release);
    static const char* trigger = std::getenv("BB_CAPTURE_TRIGGER");
    if (state.load(std::memory_order_relaxed) == Idle &&
        requested.exchange(false, std::memory_order_acq_rel)) {
        state.store(Armed, std::memory_order_release);
        std::printf("Frame capture: armed from menu\n");
    }
    if (trigger && state.load(std::memory_order_relaxed) == Idle &&
        std::filesystem::exists(trigger)) {
        std::error_code ec;
        std::filesystem::remove(trigger, ec);
        state.store(Armed, std::memory_order_release);
        std::printf("Frame capture: armed\n");
    }
}

bool FrameCapture::Request() {
    if (state.load(std::memory_order_acquire) != Idle) return false;
    return !requested.exchange(true, std::memory_order_acq_rel);
}

void FrameCapture::Poll() {
    if (!CaptureByFlip()) return;
    const auto current = state.load(std::memory_order_acquire);
    const u64 now = flips.load(std::memory_order_acquire);
    if (current == Armed) {
        entries.clear();
        pending_sampled.clear();
        pending_buffers.clear();
        pending_bindings.clear();
        readbacks.clear();
        pass_open = false;
        record_start_flip = now;
        state.store(Recording, std::memory_order_release);
    } else if (current == Recording && (now >= record_start_flip + 2 || entries.size() >= 2048)) {
        Write(last_presented.load(std::memory_order_relaxed));
        entries.clear();
        pending_sampled.clear();
        pending_buffers.clear();
        pending_bindings.clear();
        pass_open = false;
        state.store(Idle, std::memory_order_release);
    }
}

bool FrameCapture::ClaimReadback(VAddr address, u64 shader) {
    if (!RecordingNow() || readbacks.size() >= 96) return false;
    const std::pair key{address, shader};
    if (std::ranges::find(readbacks, key) != readbacks.end()) return false;
    readbacks.push_back(key);
    return true;
}

void FrameCapture::Binding(u64 shader, u32 slot, const VideoCore::ImageInfo& requested_info,
                           const VideoCore::ImageInfo& resolved, const VideoCore::ImageViewInfo& view) {
    if (!RecordingNow() || pending_bindings.size() >= 128) return;
    pending_bindings.push_back(std::format(
        "  binding shader {:016x} slot {} requested {:#x}+{:#x} {} {}x{}x{} type {} pitch {} "
        "resolved {:#x}+{:#x} {} {}x{}x{} type {} pitch {} view {} type {} mip {}+{} layer {}+{} storage {}",
        shader, slot, requested_info.guest_address, requested_info.guest_size,
        vk::to_string(requested_info.pixel_format), requested_info.size.width, requested_info.size.height,
        requested_info.size.depth, u32(requested_info.type), requested_info.pitch,
        resolved.guest_address, resolved.guest_size, vk::to_string(resolved.pixel_format),
        resolved.size.width, resolved.size.height, resolved.size.depth, u32(resolved.type), resolved.pitch,
        vk::to_string(view.format), u32(view.type), view.range.base.level, view.range.extent.levels,
        view.range.base.layer, view.range.extent.layers, view.is_storage));
}

bool FrameCapture::IsDisplayBuffer(VAddr address) {
    const u32 count = display_count.load(std::memory_order_acquire);
    for (u32 i = 0; i < count; ++i) {
        if (display_list[i].load(std::memory_order_relaxed) == address) {
            return true;
        }
    }
    if (count < display_list.size()) {
        return false;
    }
    std::scoped_lock lk{display_mutex};
    return std::ranges::find(display_buffers, address) != display_buffers.end();
}

void FrameCapture::AddDisplayBuffer(VAddr address) {
    std::scoped_lock lk{display_mutex};
    if (std::ranges::find(display_buffers, address) == display_buffers.end()) {
        display_buffers.push_back(address);
        const u32 count = display_count.load(std::memory_order_relaxed);
        if (count < display_list.size()) {
            display_list[count].store(address, std::memory_order_relaxed);
            display_count.store(count + 1, std::memory_order_release);
        }
    }
}

void FrameCapture::BeginPass(const VideoCore::ImageInfo* const* colors, u32 num_colors,
                             const VideoCore::ImageInfo* depth) {
    std::vector<Target> targets;
    bool display = false;
    {
        std::scoped_lock lk{display_mutex};
        for (u32 i = 0; i < num_colors; ++i) {
            targets.push_back(colors[i] ? ToTarget(*colors[i]) : Target{});
            display |= colors[i] && std::ranges::find(display_buffers, colors[i]->guest_address) !=
                                        display_buffers.end();
        }
    }
    // Frame boundaries in the command stream: the pass that writes a display buffer.
    const bool new_pass = !(pass_open && !entries.empty() && !entries.back().compute &&
                            entries.back().colors == targets);
    if (CaptureByFlip()) display = false;
    if (display && new_pass) {
        if (state.load(std::memory_order_relaxed) == Recording) {
            Write(last_presented.load(std::memory_order_relaxed));
            entries.clear();
            pending_sampled.clear();
            pending_buffers.clear();
            state.store(Idle, std::memory_order_release);
            return;
        }
        entries.clear();
        pending_sampled.clear();
        pending_buffers.clear();
        pass_open = false;
        state.store(Recording, std::memory_order_release);
    }
    if (state.load(std::memory_order_relaxed) != Recording) {
        pending_sampled.clear();
        pending_buffers.clear();
        return;
    }
    const Target d = depth ? ToTarget(*depth) : Target{};
    if (pass_open && !entries.empty() && !entries.back().compute &&
        entries.back().colors == targets && entries.back().depth == d) {
        return;
    }
    entries.push_back({.compute = false, .colors = std::move(targets), .depth = d});
    pass_open = true;
}

void FrameCapture::Draw(u64 vs_hash, u64 ps_hash, u32 num_indices, u32 num_instances) {
    if (state.load(std::memory_order_relaxed) != Recording || entries.empty() ||
        entries.back().compute) {
        return;
    }
    auto& e = entries.back();
    ++e.draws;
    e.indices += u64(num_indices) * std::max(num_instances, 1u);
    AddShader(e, vs_hash);
    AddShader(e, ps_hash);
    AddSampled(e);
    AddBuffers(e);
}

void FrameCapture::Dispatch(u64 cs_hash, u32 x, u32 y, u32 z) {
    if (state.load(std::memory_order_relaxed) != Recording) {
        pending_sampled.clear();
        pending_buffers.clear();
        return;
    }
    if (!entries.empty() && entries.back().compute && !entries.back().shaders.empty() &&
        entries.back().shaders[0] == cs_hash) {
        ++entries.back().draws;
    } else {
        entries.push_back({.compute = true, .draws = 1, .shaders = {cs_hash}});
        entries.back().note = std::format("groups {}x{}x{}", x, y, z);
    }
    AddSampled(entries.back());
    AddBuffers(entries.back());
    pass_open = false;
}

void FrameCapture::Buffer(u64 stage_hash, u32 slot, VAddr address, const void* data, u64 size) {
    if (!RecordingNow() || pending_buffers.size() >= 32) return;
    const u64 bytes = std::min<u64>(size, 1024) & ~u64(3);
    std::string out = std::format("  buffer stage {:016x} slot {} at {:#x} size {}:", stage_hash,
                                  slot, address, size);
    const auto* words = static_cast<const float*>(data);
    for (u64 i = 0; i < bytes / 4; ++i) {
        if (i % 8 == 0) {
            out += std::format("\n    [{:3}]", i);
        }
        out += std::format(" {:12.6g}", words[i]);
    }
    pending_buffers.push_back(std::move(out));
}

void FrameCapture::Sampled(const VideoCore::ImageInfo& info, bool storage) {
    if (pending_sampled.size() < 64) {
        pending_sampled.emplace_back(ToTarget(info), storage);
    }
}

void FrameCapture::Note(const char* text) {
    if (!entries.empty() && entries.back().note.size() < 16384) {
        entries.back().note += text;
    }
}

} // namespace Vulkan

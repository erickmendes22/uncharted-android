// SPDX-License-Identifier: GPL-2.0-or-later
// Real DataBase, Archive, IOFile and GraphicsPipelineKey layout. Shader bodies
// are opaque test markers: no shader compilation or Vulkan execution is claimed.
#include <array>
#include <atomic>
#include <barrier>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "common/elf_info.h"
#include "common/hash.h"
#include "common/io_file.h"
#include "common/serdes.h"
#include "common/shader_cache_version.h"
#include "shader_recompiler/info.h"
#include "video_core/cache_storage.h"
#include "video_core/renderer_vulkan/vk_graphics_pipeline.h"

static_assert(Common::ShaderCacheVersion::Metadata != 9,
              "Compile this native-generation regression test with BB_NATIVE_SRT.");

void assert_fail_impl() { std::abort(); }
[[noreturn]] void unreachable_impl() { std::abort(); }
namespace Common::Log {
bool ShouldLog(Level) { return false; }
void Write(std::string_view, Level, const char*, int, const char*, std::string&&) {}
} // namespace Common::Log
namespace Common {
void SetCurrentThreadName(const char*) {}
} // namespace Common
namespace Common::FS {
std::filesystem::path test_cache_root;
const std::filesystem::path& GetUserPath(PathType) { return test_cache_root; }
std::string PathToUTF8String(const std::filesystem::path& path) { return path.string(); }
} // namespace Common::FS
namespace Core {
// ElfInfo grants its initializer friendship; no production identity is changed.
class Emulator {
public:
    static void SetTestIdentity() {
        auto& elf = Common::ElfInfo::Instance();
        elf.game_serial = "CACHE_GENERATION_TEST";
        elf.initialized = true;
    }
};
} // namespace Core

namespace {
using Storage::BlobType;
using Bytes = std::vector<u8>;
using Serialization::Archive;
using Serialization::Writer;
constexpr u64 ProgramHash = 0x3456789abcd;
const u64 PermutationHash = HashCombine(ProgramHash, u64{0});

void Check(bool ok, const char* message) {
    if (!ok) {
        throw std::runtime_error(message);
    }
}

Bytes Key(u32 attachments) {
    Vulkan::GraphicsPipelineKey key;
    key.stage_hashes[static_cast<u32>(Shader::SwStage::Vertex)] = PermutationHash;
    key.num_color_attachments = attachments;
    Archive ar;
    Writer writer{ar};
    writer.Write(Common::ShaderCacheVersion::PipelineKey);
    writer.Write(u32{0}); // Graphics key header.
    // GraphicsPipelineKey::Serialize uses this same whole-struct Archive operation.
    writer.Write(&key, sizeof(key));
    return ar.TakeOff();
}

Bytes Meta(u32 version, u64 marker) {
    Archive ar;
    Writer writer{ar};
    writer.Write(version);
    writer.Write(Common::ShaderCacheVersion::Binary);
    writer.Write(PermutationHash);
    writer.Write(size_t{0});
    writer.Write(marker); // Opaque specialization body, never passed to a shader loader.
    return ar.TakeOff();
}

void Put(const std::filesystem::path& path, const Bytes& bytes) {
    Common::FS::IOFile file{path, Common::FS::FileAccessMode::Create};
    Check(file.IsOpen() && file.Write(bytes) == bytes.size(), "seed file write failed");
}

bool CompleteFile(const std::filesystem::path& path, const Bytes& expected) {
    Common::FS::IOFile file{path, Common::FS::FileAccessMode::Read};
    if (!file.IsOpen() || file.GetSize() != expected.size()) {
        return false;
    }
    Bytes bytes(expected.size());
    return file.Read(bytes) == bytes.size() && bytes == expected;
}

void WaitForCompleteFile(const std::filesystem::path& path, const Bytes& expected) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!CompleteFile(path, expected)) {
        Check(std::chrono::steady_clock::now() < deadline, "cache IO did not complete");
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

struct Blob {
    BlobType type;
    std::string old_name;
    std::string new_name;
    const char* extension;
    Bytes old_bytes;
    Bytes new_bytes;
};

struct TemporaryDirectory {
    TemporaryDirectory() {
        auto pattern = (std::filesystem::temp_directory_path() /
                        "shader-cache-generation-XXXXXX").string();
        Check(mkdtemp(pattern.data()) != nullptr, "mkdtemp failed");
        Common::FS::test_cache_root = pattern;
    }
    ~TemporaryDirectory() {
        auto& db = Storage::DataBase::Instance();
        if (db.IsOpened()) {
            db.Close();
        }
        std::error_code error;
        std::filesystem::remove_all(Common::FS::test_cache_root, error);
    }
};

void ConcurrentWrites(Storage::DataBase& db, const std::filesystem::path& native) {
    constexpr size_t Producers = 4;
    constexpr size_t WritesPerProducer = 16;
    std::array<Bytes, Producers * WritesPerProducer> payloads;
    for (size_t id = 0; id != payloads.size(); ++id) {
        auto& bytes = payloads[id];
        bytes.resize(512 + (id % 8) * 32);
        for (size_t pos = 0; pos != bytes.size(); ++pos) {
            bytes[pos] = static_cast<u8>(id * 37 + pos * 17);
        }
    }
    auto name = [](size_t id) { return "concurrent_" + std::to_string(id); };
    db.Open();
    db.FinishPreload();
    std::barrier start{static_cast<std::ptrdiff_t>(Producers + 1)};
    std::atomic<bool> save_failed{};
    std::array<std::jthread, Producers> writers;
    for (size_t producer = 0; producer != Producers; ++producer) {
        writers[producer] = std::jthread{[&, producer] {
            start.arrive_and_wait();
            for (size_t entry = 0; entry != WritesPerProducer; ++entry) {
                const auto id = producer * WritesPerProducer + entry;
                if (!db.Save(BlobType::ShaderBinary, name(id), Bytes{payloads[id]})) {
                    save_failed.store(true, std::memory_order_relaxed);
                }
            }
        }};
    }
    start.arrive_and_wait();
    for (auto& writer : writers) {
        writer.join();
    }
    Check(!save_failed.load(std::memory_order_relaxed), "concurrent save failed");
    for (size_t id = 0; id != payloads.size(); ++id) {
        WaitForCompleteFile(native / (name(id) + ".spv"), payloads[id]);
    }
    // Verify every payload before and after reopening. This is a bounded
    // concurrent correctness case, not an exhaustive proof of thread schedules.
    for (int open_pass = 0; open_pass != 2; ++open_pass) {
        for (size_t id = 0; id != payloads.size(); ++id) {
            Bytes bytes;
            db.Load(BlobType::ShaderBinary, name(id), bytes);
            Check(bytes == payloads[id], "concurrent payload was lost or corrupted");
        }
        db.Close();
        if (open_pass == 0) {
            db.Open();
            db.FinishPreload();
        }
    }
}

void Run() {
    TemporaryDirectory temporary;
    Check(setenv("BB_NAN_GUARD", "1", 1) == 0, "setenv failed");
    Core::Emulator::SetTestIdentity();
    const std::string prefix = "CACHE_GENERATION_TEST-nan1";
    const auto suffix = Common::ShaderCacheVersion::GenerationSuffix();
    const auto legacy = Common::FS::test_cache_root / (prefix + "-spv13");
    const auto native = Common::FS::test_cache_root / (prefix + suffix);
    Check(native != legacy, "native generation shares the legacy namespace");
    std::filesystem::create_directories(legacy);

    const auto meta_name = fmt::format("{:#018x}", PermutationHash);
    const auto binary_name = fmt::format("{:#018x}_0", ProgramHash);
    const std::array blobs{
        Blob{BlobType::ShaderProfile, "profile", "profile", ".bin", {1, 2, 3}, {4, 5, 6}},
        Blob{BlobType::ShaderMeta, meta_name, meta_name, ".meta", Meta(9, 0xaaaa),
             Meta(Common::ShaderCacheVersion::Metadata, 0xbbbb)},
        Blob{BlobType::ShaderBinary, binary_name, binary_name, ".spv", {0x41, 0x41},
             {0x42, 0x42}},
        Blob{BlobType::PipelineKey, "g_old", "g_new", ".key", Key(1), Key(2)},
    };
    for (const auto& blob : blobs) {
        Put(legacy / (blob.old_name + blob.extension), blob.old_bytes);
    }

    auto& db = Storage::DataBase::Instance();
    db.Open();
    db.FinishPreload();
    for (const auto& blob : blobs) {
        Bytes bytes;
        db.Load(blob.type, blob.old_name, bytes);
        Check(bytes.empty(), "legacy blob leaked into native generation");
        Check(db.Save(blob.type, blob.new_name, Bytes{blob.new_bytes}), "cache save failed");
    }
    // Save is asynchronous. Check complete expected bytes, not just file existence.
    // The final FIFO request also bounds waiting for earlier files. Each file is
    // independently checked below before closing and reopening the database.
    const auto& last = blobs.back();
    WaitForCompleteFile(native / (last.new_name + last.extension), last.new_bytes);

    for (int open_pass = 0; open_pass != 2; ++open_pass) {
        for (const auto& blob : blobs) {
            Check(CompleteFile(native / (blob.new_name + blob.extension), blob.new_bytes),
                  "native file is incomplete or incorrect");
            Check(CompleteFile(legacy / (blob.old_name + blob.extension), blob.old_bytes),
                  "legacy file was overwritten");
            Bytes bytes;
            db.Load(blob.type, blob.new_name, bytes);
            Check(bytes == blob.new_bytes, "native blob did not persist");
            size_t count = 0;
            db.ForEachBlob(blob.type, [&](Bytes&& stored) {
                Check(stored == blob.new_bytes, "enumerated foreign or incomplete blob");
                ++count;
            });
            Check(count == 1, "unexpected blob count in native generation");
        }
        Bytes old_key;
        db.Load(BlobType::PipelineKey, "g_old", old_key);
        Check(old_key.empty(), "old key can resolve a reassigned permutation");
        db.Close();
        if (open_pass == 0) {
            db.Open();
            db.FinishPreload();
        }
    }
    ConcurrentWrites(db, native);
    constexpr std::array<const char*, 2> drivers = {"-vk-turnip-test", "-vk-qualcomm-test"};
    for (size_t i = 0; i < drivers.size(); ++i) {
        db.Open(drivers[i]);
        db.FinishPreload();
        Bytes empty;
        db.Load(BlobType::ShaderProfile, "profile", empty);
        Check(empty.empty(), "driver cache leaked a previous profile");
        const Bytes marker{static_cast<u8>(i + 1)};
        Check(db.Save(BlobType::ShaderProfile, "profile", Bytes{marker}), "driver profile save");
        auto path = native;
        path += drivers[i];
        WaitForCompleteFile(path / "profile.bin", marker);
        db.Close();
    }
    for (size_t i : {size_t{1}, size_t{0}}) {
        db.Open(drivers[i]);
        Bytes profile;
        db.Load(BlobType::ShaderProfile, "profile", profile);
        Check(profile == Bytes{static_cast<u8>(i + 1)}, "switching drivers lost cached profile");
        db.FinishPreload();
        db.Close();
    }
}
} // namespace

int main() {
    try {
        Run();
        std::puts("PASS: cache generation isolation, reopen and 4 concurrent producers/64 payloads");
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "FAIL: %s\n", error.what());
        return 1;
    }
}

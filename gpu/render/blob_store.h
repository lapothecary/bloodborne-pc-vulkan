// SPDX-License-Identifier: GPL-2.0-or-later
// bbport render: the pipeline cache on disk, one file per blob in the user's cache directory
// under the game's serial (name.meta: shader metadata, name.spv: SPIR-V, name.key: pipeline keys,
// profile.bin: the build that wrote them). Writes go to a writer thread, each to a temporary
// file renamed into place, so a crash leaves the old file or none, never a cut-short one.
#pragma once

#include <condition_variable>
#include <deque>
#include <filesystem>
#include <functional>
#include <mutex>
#include <shared_mutex>
#include <span>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "common/types.h"

namespace BbCache {

enum class BlobType : u32 {
    ShaderMeta,
    ShaderBinary,
    PipelineKey,
    ShaderProfile,
};

class BlobStore {
public:
    static BlobStore& Instance();

    void Open();
    /// Blocks until every currently queued blob has been written to disk.
    void Flush();
    /// Writes what is queued, then stops the writer.
    void Close();
    [[nodiscard]] bool IsOpened() const {
        return opened;
    }
    /// Releases preload-only `.meta` payload caches once WarmUp() finishes (~25-60 MiB RAM).
    void FinishPreload();
    /// Removes every blob: an incompatible cache is rebuilt, not ignored.
    void Clear();

    bool Save(BlobType type, const std::string& name, std::vector<u8>&& data);
    bool Save(BlobType type, const std::string& name, std::vector<u32>&& data);
    void Load(BlobType type, const std::string& name, std::vector<u8>& data);
    void Load(BlobType type, const std::string& name, std::vector<u32>& data);
    void ForEachBlob(BlobType type, const std::function<void(std::vector<u8>&& data)>& func);
    /// Single-pass directory scan collecting `.key` and `.meta` paths for parallel WarmUp().
    void ListWarmUpFiles(std::vector<std::filesystem::path>& key_files,
                         std::vector<std::filesystem::path>& meta_files) const;
    /// Thread-safe raw file read for parallel WarmUp() workers.
    static bool LoadFile(const std::filesystem::path& path, std::vector<u8>& data);

private:
    struct Write {
        std::filesystem::path path;
        std::vector<u8> bytes;
        std::vector<u32> words;
    };

    std::filesystem::path PathOf(BlobType type, const std::string& name) const;
    bool QueueBytes(std::filesystem::path path, std::vector<u8>&& data);
    bool QueueWords(std::filesystem::path path, std::vector<u32>&& data);
    void Writer(std::stop_token stop);
    static void WriteFile(const Write& write);
    template <typename T>
    void LoadInto(BlobType type, const std::string& name, std::vector<T>& data);

    std::filesystem::path dir;
    bool opened = false;
    bool cache_meta_memory = true;
    std::atomic<bool> preload_done{false};
    std::mutex mutex;
    std::condition_variable_any cv;
    std::condition_variable drained_cv;
    bool writer_busy = false;
    std::deque<Write> queue;
    std::jthread writer;
    mutable std::shared_mutex cache_mutex;
    std::unordered_set<std::string> known_files;
    std::unordered_map<std::string, std::vector<u8>> meta_cache;
};

} // namespace BbCache

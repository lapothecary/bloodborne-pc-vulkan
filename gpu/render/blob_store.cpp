// SPDX-License-Identifier: GPL-2.0-or-later
#include "render/blob_store.h"

#include <cstdlib>
#include <cstring>

#include "common/elf_info.h"
#include "common/io_file.h"
#include "common/logging/log.h"
#include "common/path_util.h"
#include "common/thread.h"

namespace BbCache {

namespace {

const char* Extension(BlobType type) {
    switch (type) {
    case BlobType::ShaderMeta:
        return ".meta";
    case BlobType::ShaderBinary:
        return ".spv";
    case BlobType::PipelineKey:
        return ".key";
    case BlobType::ShaderProfile:
        return ".bin";
    }
    return ".blob";
}

} // namespace

BlobStore& BlobStore::Instance() {
    static BlobStore store;
    return store;
}

void BlobStore::Open() {
    if (opened) {
        return;
    }
    const char* env = std::getenv("BB_CACHE_META_MEMORY");
    cache_meta_memory = !(env && env[0] == '0');
    dir = Common::FS::GetUserPath(Common::FS::PathType::CacheDir) /
          Common::ElfInfo::Instance().GameSerial();
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    if (cache_meta_memory) {
        std::unique_lock lk{cache_mutex};
        known_files.clear();
        meta_cache.clear();
        for (const auto& entry : std::filesystem::directory_iterator{dir, ec}) {
            const auto& path = entry.path();
            if (path.extension() == ".tmp") {
                continue;
            }
            known_files.insert(path.filename().string());
        }
    }
    writer = std::jthread([this](std::stop_token stop) { Writer(stop); });
    preload_done.store(false, std::memory_order_release);
    opened = true;
}

void BlobStore::FinishPreload() {
    preload_done.store(true, std::memory_order_release);
    std::unique_lock lk{cache_mutex};
    meta_cache.clear();
    meta_cache.rehash(0);
}

void BlobStore::Flush() {
    if (!opened) {
        return;
    }
    std::unique_lock lk{mutex};
    drained_cv.wait(lk, [&] { return queue.empty() && !writer_busy; });
}

void BlobStore::Close() {
    if (!opened) {
        return;
    }
    writer.request_stop();
    cv.notify_all();
    writer.join();
    {
        std::unique_lock lk{cache_mutex};
        known_files.clear();
        meta_cache.clear();
    }
    opened = false;
    LOG_INFO(Render, "Pipeline cache written");
}

std::filesystem::path BlobStore::PathOf(BlobType type, const std::string& name) const {
    return dir / (name + Extension(type));
}

bool BlobStore::Save(BlobType type, const std::string& name, std::vector<u8>&& data) {
    if (!opened) {
        return false;
    }
    if (cache_meta_memory) {
        std::string filename = name + Extension(type);
        std::unique_lock lk{cache_mutex};
        known_files.insert(filename);
        if (type == BlobType::ShaderMeta && !preload_done.load(std::memory_order_acquire)) {
            meta_cache[std::move(filename)] = data;
        }
    }
    return QueueBytes(PathOf(type, name), std::move(data));
}

bool BlobStore::Save(BlobType type, const std::string& name, std::vector<u32>&& data) {
    if (!opened) {
        return false;
    }
    if (cache_meta_memory) {
        std::string filename = name + Extension(type);
        std::unique_lock lk{cache_mutex};
        known_files.insert(std::move(filename));
    }
    return QueueWords(PathOf(type, name), std::move(data));
}

bool BlobStore::QueueBytes(std::filesystem::path path, std::vector<u8>&& data) {
    Write write{std::move(path), std::move(data), {}};
    {
        std::scoped_lock lk{mutex};
        queue.push_back(std::move(write));
    }
    cv.notify_one();
    return true;
}

bool BlobStore::QueueWords(std::filesystem::path path, std::vector<u32>&& data) {
    Write write{std::move(path), {}, std::move(data)};
    {
        std::scoped_lock lk{mutex};
        queue.push_back(std::move(write));
    }
    cv.notify_one();
    return true;
}

void BlobStore::Writer(std::stop_token stop) {
    Common::SetCurrentThreadName("bb:PipeCacheIO");
    std::unique_lock lk{mutex};
    for (;;) {
        cv.wait(lk, [&] { return !queue.empty() || stop.stop_requested(); });
        if (queue.empty()) {
            writer_busy = false;
            drained_cv.notify_all();
            return; // stopping with nothing left to write
        }
        Write write = std::move(queue.front());
        queue.pop_front();
        writer_busy = true;
        lk.unlock();
        WriteFile(write);
        lk.lock();
        writer_busy = false;
        if (queue.empty()) {
            drained_cv.notify_all();
        }
    }
}

void BlobStore::WriteFile(const Write& write) {
    using namespace Common::FS;
    auto temp = write.path;
    temp += ".tmp";
    bool written = false;
    {
        const IOFile file{temp, FileAccessMode::Create};
        if (file.IsOpen()) {
            if (!write.words.empty()) {
                written = file.Write(write.words) == write.words.size();
            } else {
                written = file.Write(write.bytes) == write.bytes.size();
            }
        }
    }
    std::error_code ec;
    if (written) {
        std::filesystem::rename(temp, write.path, ec);
    }
    if (!written || ec) {
        LOG_ERROR(Render, "Failed to write {}", write.path.string());
        std::filesystem::remove(temp, ec);
    }
}

template <typename T>
void BlobStore::LoadInto(BlobType type, const std::string& name, std::vector<T>& data) {
    if (!opened) {
        return;
    }
    std::string filename;
    if (cache_meta_memory) {
        filename = name + Extension(type);
        std::shared_lock lk{cache_mutex};
        if (type == BlobType::ShaderMeta) {
            if (const auto it = meta_cache.find(filename); it != meta_cache.end()) {
                const auto& cached = it->second;
                data.resize(cached.size() / sizeof(T));
                if (!data.empty()) {
                    std::memcpy(data.data(), cached.data(), data.size() * sizeof(T));
                }
                return;
            }
        }
        if (!known_files.contains(filename)) {
            data.clear();
            return;
        }
    }
    using namespace Common::FS;
    const IOFile file{cache_meta_memory ? (dir / filename) : PathOf(type, name),
                      FileAccessMode::Read};
    if (!file.IsOpen()) {
        data.clear();
        return;
    }
    data.resize(file.GetSize() / sizeof(T));
    if (!data.empty()) {
        file.Read(data);
    }
    if (cache_meta_memory && type == BlobType::ShaderMeta && !data.empty() &&
        !preload_done.load(std::memory_order_acquire)) {
        std::vector<u8> copy(data.size() * sizeof(T));
        std::memcpy(copy.data(), data.data(), copy.size());
        std::unique_lock lk{cache_mutex};
        meta_cache.emplace(std::move(filename), std::move(copy));
    }
}

void BlobStore::Load(BlobType type, const std::string& name, std::vector<u8>& data) {
    LoadInto(type, name, data);
}

void BlobStore::Load(BlobType type, const std::string& name, std::vector<u32>& data) {
    LoadInto(type, name, data);
}

void BlobStore::ForEachBlob(BlobType type,
                            const std::function<void(std::vector<u8>&& data)>& func) {
    const std::string ext = Extension(type);
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator{dir, ec}) {
        if (entry.path().extension() != ext) {
            continue;
        }
        std::vector<u8> data;
        if (LoadFile(entry.path(), data)) {
            func(std::move(data));
        }
    }
}

void BlobStore::ListWarmUpFiles(std::vector<std::filesystem::path>& key_files,
                                std::vector<std::filesystem::path>& meta_files) const {
    key_files.clear();
    meta_files.clear();
    if (!opened) {
        return;
    }
    const std::string key_ext = Extension(BlobType::PipelineKey);
    const std::string meta_ext = Extension(BlobType::ShaderMeta);
    if (cache_meta_memory) {
        std::shared_lock lk{cache_mutex};
        key_files.reserve(known_files.size() / 3);
        meta_files.reserve(known_files.size() / 3);
        for (const auto& filename : known_files) {
            if (filename.size() > key_ext.size() &&
                filename.compare(filename.size() - key_ext.size(), key_ext.size(), key_ext) == 0) {
                key_files.push_back(dir / filename);
            } else if (filename.size() > meta_ext.size() &&
                       filename.compare(filename.size() - meta_ext.size(), meta_ext.size(),
                                        meta_ext) == 0) {
                meta_files.push_back(dir / filename);
            }
        }
        return;
    }
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator{dir, ec}) {
        const auto ext = entry.path().extension();
        if (ext == key_ext) {
            key_files.push_back(entry.path());
        } else if (ext == meta_ext) {
            meta_files.push_back(entry.path());
        }
    }
}

bool BlobStore::LoadFile(const std::filesystem::path& path, std::vector<u8>& data) {
    using namespace Common::FS;
    const IOFile file{path, FileAccessMode::Read};
    if (!file.IsOpen()) {
        data.clear();
        return false;
    }
    data.resize(file.GetSize());
    if (!data.empty()) {
        file.Read(data);
    }
    return true;
}

void BlobStore::Clear() {
    if (!opened) {
        return;
    }
    {
        std::scoped_lock lk{mutex};
        queue.clear();
    }
    {
        std::unique_lock lk{cache_mutex};
        known_files.clear();
        meta_cache.clear();
    }
    std::error_code ec;
    u64 removed = 0;
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
        if (entry.is_regular_file(ec) && std::filesystem::remove(entry.path(), ec)) {
            ++removed;
        }
    }
    LOG_WARNING(Render, "Pipeline cache cleared ({} files): it is rebuilt for this build", removed);
}

} // namespace BbCache

#include <sys/stat.h>
#include <dirent.h>
#include <ctime>
#include <algorithm>
#include <sys/time.h>
#include <atomic>
#include <mutex>
#include <vector>
#include <queue>
#include "precompiled.h"
#include "RenderCommon.h"
#include "TextureCache.h"

static const char CACHE_MAGIC[4] = {'T', 'C', '0', '1'};
// 2: the levels are ASTC (AstcTextures, app/src/main/jni/astcencsources); version 1 held etcpak's ETC2
static const uint32_t CACHE_VERSION = 2;
// A source record (Image_GL.cpp has its own version of what one holds)
static const char SOURCE_MAGIC[4] = {'T', 'S', 'R', '1'};
static const uint32_t SOURCE_VERSION = 1;

#pragma pack(push, 1)
struct SourceHeader {
    char magic[4];
    uint32_t version;
    uint64_t key;
    uint32_t size;
};
#pragma pack(pop)
extern std::atomic<bool> g_enableTextureCache;  // (Image_GL.cpp)

/*
The buffers of the RAM cache and of the queued writes. Never destroyed (see idTextureCache): its destructor ran at
exit() before the cache's and freed every buffer, those the RAM cache, a running write and the java side's
ClearRamCache still used.
*/
class BufferPool {
public:
    static BufferPool& Instance() {
        static BufferPool* instance = new BufferPool();
        return *instance;
    }

    uint8_t* Acquire(size_t requestedSize) {
        if (requestedSize == 0) return nullptr;

        const size_t bucketSize = BucketSize(requestedSize);
        const size_t idx = GetBucketIndex(bucketSize);
        if (idx >= NUM_BUCKETS) return nullptr;

        Bucket& bucket = m_buckets[idx];
        {
            std::lock_guard<std::mutex> lock(bucket.mutex);
            if (!bucket.freeBuffers.empty()) {
                uint8_t* buf = bucket.freeBuffers.back();
                bucket.freeBuffers.pop_back();
                return buf;
            }
        }

        // allocated without the bucket's lock: a failed allocation runs the out of memory handler, which frees the
        // RAM cache's buffers (TryClearRamCache)
        uint8_t* newBuf = new (std::nothrow) uint8_t[bucketSize];
        if (!newBuf) return nullptr;
        m_totalAllocated.fetch_add(bucketSize, std::memory_order_relaxed);
        return newBuf;
    }

    void Release(uint8_t* buf, size_t originalRequestedSize) {
        if (!buf) return;

        const size_t bucketSize = BucketSize(originalRequestedSize);
        const size_t idx = GetBucketIndex(bucketSize);
        if (idx >= NUM_BUCKETS) {
            Free(buf, originalRequestedSize);
            return;
        }

        Bucket& bucket = m_buckets[idx];
        std::lock_guard<std::mutex> lock(bucket.mutex);
        bucket.freeBuffers.push_back(buf);
    }

    // back to the system, without a lock of the pool: the out of memory handler, whose thread may hold one
    void Free(uint8_t* buf, size_t originalRequestedSize) {
        if (!buf) return;
        delete[] buf;
        m_totalAllocated.fetch_sub(BucketSize(originalRequestedSize), std::memory_order_relaxed);
    }

    size_t GetTotalAllocated() const { return m_totalAllocated.load(std::memory_order_relaxed); }

    // Release only queues a buffer for reuse, the memory stays allocated: this frees the queued ones.
    // Buckets in use by another thread are skipped, it is called on low memory.
    size_t TrimFree() {
        size_t freed = 0;
        for (size_t idx = 0; idx < NUM_BUCKETS; ++idx) {
            Bucket& bucket = m_buckets[idx];
            std::unique_lock<std::mutex> lock(bucket.mutex, std::try_to_lock);
            if (!lock.owns_lock()) {
                continue;
            }
            const size_t bucketSize = static_cast<size_t>(4096) << idx;
            for (uint8_t* buf : bucket.freeBuffers) {
                delete[] buf;
                freed += bucketSize;
            }
            std::vector<uint8_t*>().swap(bucket.freeBuffers);
        }
        m_totalAllocated.fetch_sub(freed, std::memory_order_relaxed);
        return freed;
    }

private:
    BufferPool() = default;
    ~BufferPool() = default;    // (never called)

    static inline size_t RoundUpToPowerOfTwo(size_t v) {
        if (v <= 1) return 1;
        return (size_t)1 << (64 - __builtin_clzll(v - 1));
    }

    static inline size_t BucketSize(size_t requestedSize) {
        const size_t bucketSize = RoundUpToPowerOfTwo(requestedSize);
        return bucketSize < 4096 ? 4096 : bucketSize;
    }

    static inline size_t GetBucketIndex(size_t size) {
        return 63 - __builtin_clzll(size) - 12;
    }

    struct Bucket {
        std::vector<uint8_t*> freeBuffers;
        std::mutex mutex;
    };

    static constexpr size_t NUM_BUCKETS = 20;
    Bucket m_buckets[NUM_BUCKETS];
    std::atomic<size_t> m_totalAllocated{0};
};

#pragma pack(push, 1)
struct CacheHeader {
    char magic[4];
    uint32_t version;
    uint64_t hash;
    uint32_t width;
    uint32_t height;
    uint32_t mipCount;
    uint32_t format;
    uint64_t timestamp;
    uint32_t dataSize;
};
#pragma pack(pop)

idTextureCache& idTextureCache::Instance() {
    // (never destroyed, see TextureCache.h: exit() destroyed it with the writer thread and its users alive)
    static idTextureCache* instance = new idTextureCache();
    return *instance;
}

void idTextureCache::Init(const char* cacheDir, uint64_t maxSizeBytes) {
    std::lock_guard<std::mutex> lock(m_indexMutex);
    if (m_initialized.load()) return;

    m_cacheDir = cacheDir;
    m_maxSizeBytes = maxSizeBytes;

    struct stat st;
    if (stat(m_cacheDir.c_str(), &st) != 0) {
        std::string cmd = "mkdir -p " + m_cacheDir;
        system(cmd.c_str());
    }

    mkdir((m_cacheDir + "/source").c_str(), 0755);

    DIR* dir = opendir(m_cacheDir.c_str());
    if (dir) {
        struct dirent* entry;
        while ((entry = readdir(dir)) != nullptr) {
            std::string name = entry->d_name;
            if (name.size() < 6 || name.substr(name.size() - 6) != ".cache") continue;

            std::string fullPath = m_cacheDir + "/" + name;
            struct stat fileStat;
            if (stat(fullPath.c_str(), &fileStat) == 0) {
                CacheEntry e;
                e.filename = fullPath;
                e.size = fileStat.st_size;
                e.lastAccessTime = fileStat.st_mtime;
                e.hash = 0;
                m_entries[name] = e;
                m_currentSizeBytes += fileStat.st_size;
            }
        }
        closedir(dir);
    }

    {
        std::lock_guard<std::mutex> queueLock(m_queueMutex);
        m_shutdownRequested.store(false);
        m_workerRunning = true;
    }
    m_workerThread = std::thread(&idTextureCache::WorkerThreadFunc, this);

    struct sched_param param;
    param.sched_priority = 0;
    pthread_setschedparam(m_workerThread.native_handle(), SCHED_NORMAL, &param);

    m_initialized.store(true);

    common->Printf("TextureCache initialized: %zu entries, %zu MB used\n",
                   m_entries.size(), (size_t)(m_currentSizeBytes / (1024 * 1024)));
}

void idTextureCache::Shutdown() {
    Flush();
    {
        std::lock_guard<std::mutex> lock(m_queueMutex);
        m_shutdownRequested.store(true);
    }
    m_queueCV.notify_one();

    if (m_workerThread.joinable()) {
        m_workerThread.join();
    }

    {
        // (the producers refuse once shutdown is requested, nothing should be left: their buffers back if it is)
        std::lock_guard<std::mutex> lock(m_queueMutex);
        m_workerRunning = false;
        while (!m_jobQueue.empty()) {
            CacheWriteJob& job = m_jobQueue.front();
            BufferPool::Instance().Release(job.blobData, job.blobSize);
            m_jobQueue.pop();
        }
        m_pendingJobs.store(0);
        m_queuedBytes = 0;
        m_jobsDone = m_jobsQueued;
    }
    m_queueSpaceCV.notify_all();

    {
        std::lock_guard<std::mutex> lock(m_sourceMutex);
        m_sourceRecords.clear();
        m_sourceMissing.clear();
    }

    std::lock_guard<std::mutex> lock(m_indexMutex);
    m_entries.clear();
    m_currentSizeBytes = 0;
    m_initialized.store(false);
}

void idTextureCache::Flush() {
    std::unique_lock<std::mutex> lock(m_queueMutex);
    const uint64_t ticket = m_jobsQueued;
    m_queueSpaceCV.wait(lock, [this, ticket]() {
        return !m_workerRunning || m_jobsDone >= ticket;
    });
}

bool idTextureCache::WaitForQueueRoom(std::unique_lock<std::mutex>& lock, size_t bytes) {
    m_queueSpaceCV.wait(lock, [this, bytes]() {
        return m_shutdownRequested.load(std::memory_order_acquire) || !m_workerRunning || m_queuedBytes == 0 ||
               m_queuedBytes + bytes <= MAX_QUEUED_BYTES;
    });
    return m_workerRunning && !m_shutdownRequested.load(std::memory_order_acquire);
}

std::string idTextureCache::GetCachePath(uint64_t hash) {
    char buf[32];
    snprintf(buf, sizeof(buf), "%016llx.cache", (unsigned long long)hash);
    return m_cacheDir + "/" + buf;
}

// (a folder of their own: Init's walk and the eviction see only the textures)
std::string idTextureCache::GetSourcePath(uint64_t key) {
    char buf[48];
    snprintf(buf, sizeof(buf), "/source/%016llx.src", (unsigned long long)key);
    return m_cacheDir + buf;
}

bool idTextureCache::TryGetSourceRecord(uint64_t key, std::vector<uint8_t>& out) {
    {
        std::lock_guard<std::mutex> lock(m_sourceMutex);
        auto it = m_sourceRecords.find(key);
        if (it != m_sourceRecords.end()) {
            out = it->second;
            return true;
        }
        if (m_sourceMissing.count(key)) return false;
    }

    std::string path;
    {
        std::lock_guard<std::mutex> lock(m_indexMutex);
        if (!m_initialized.load()) return false;
        path = GetSourcePath(key);
    }

    std::vector<uint8_t> data;
    bool ok = false;
    if (FILE* f = fopen(path.c_str(), "rb")) {
        SourceHeader header;
        if (fread(&header, sizeof(header), 1, f) == 1 && memcmp(header.magic, SOURCE_MAGIC, 4) == 0 &&
            header.version == SOURCE_VERSION && header.key == key && header.size > 0 && header.size <= 64 * 1024) {
            data.resize(header.size);
            ok = fread(data.data(), 1, data.size(), f) == data.size();
        }
        fclose(f);
    }

    std::lock_guard<std::mutex> lock(m_sourceMutex);
    if (!ok) {
        m_sourceMissing.insert(key);
        return false;
    }
    out = data;
    m_sourceRecords[key] = std::move(data);
    return true;
}

void idTextureCache::SaveSourceRecordAsync(uint64_t key, const void* data, size_t size) {
    if (!m_initialized.load() || data == nullptr || size == 0 || size > 64 * 1024) return;
    const uint8_t* bytes = static_cast<const uint8_t*>(data);
    {
        std::lock_guard<std::mutex> lock(m_sourceMutex);
        auto it = m_sourceRecords.find(key);
        if (it != m_sourceRecords.end() && it->second.size() == size && memcmp(it->second.data(), bytes, size) == 0) {
            return;    // (on disk already, or queued)
        }
        m_sourceRecords[key].assign(bytes, bytes + size);
        m_sourceMissing.erase(key);
    }

    CacheWriteJob job;
    {
        std::lock_guard<std::mutex> lock(m_indexMutex);
        if (!m_initialized.load()) return;
        job.cachePath = GetSourcePath(key);
    }
    job.tempPath = job.cachePath + ".tmp";
    job.hash = key;
    job.blobData = nullptr;
    job.blobSize = 0;
    job.width = job.height = job.mipCount = job.format = 0;
    job.timestamp = time(nullptr);
    job.record.assign(bytes, bytes + size);

    {
        // never dropped: the record above counts as written, a dropped one was never written at all
        std::lock_guard<std::mutex> lock(m_queueMutex);
        if (m_shutdownRequested.load(std::memory_order_acquire) || !m_workerRunning) return;
        m_jobQueue.push(std::move(job));
        m_pendingJobs.fetch_add(1, std::memory_order_release);
        m_jobsQueued++;
    }
    m_queueCV.notify_one();
}

bool idTextureCache::TryGetCached(const char* textureName,
                                      const void* dxtData, size_t dxtSize,
                                      int width, int height, int format, int mipCount,
                                      std::vector<uint8_t>& outBuffer, size_t* outSize) {
    (void)textureName;
    return TryGetCached(ComputeTextureHash(dxtData, dxtSize, width, height, format), width, height, format,
                            mipCount, outBuffer, outSize);
}

bool idTextureCache::TryGetCached(uint64_t hash, int width, int height, int format, int mipCount,
                                      std::vector<uint8_t>& outBuffer, size_t* outSize) {
    std::string cachePath = GetCachePath(hash);
    std::string fileName = cachePath.substr(cachePath.find_last_of('/') + 1);

    {
        std::lock_guard<std::mutex> lock(m_indexMutex);
        if (!m_initialized.load()) return false;

        auto it = m_entries.find(fileName);
        if (it == m_entries.end()) return false;

        it->second.lastAccessTime = time(nullptr);
    }

    // stdio, one open: the loader's threads read here too (idFileSystem is the main thread's), and the file was
    // opened three times (stat, the header, the data)
    FILE* f = fopen(cachePath.c_str(), "rb");
    if (f == nullptr) {
        // evicted meanwhile, or removed: the entry goes
        std::lock_guard<std::mutex> lock(m_indexMutex);
        auto it = m_entries.find(fileName);
        if (it != m_entries.end()) {
            m_currentSizeBytes -= it->second.size;
            m_entries.erase(it);
        }
        return false;
    }

    CacheHeader header;
    struct stat st;
    // the size the header gives must be what follows it: a damaged header never sizes the buffer
    const bool valid = fread(&header, sizeof(header), 1, f) == 1 &&
                       fstat(fileno(f), &st) == 0 &&
                       memcmp(header.magic, CACHE_MAGIC, 4) == 0 &&
                       header.version == CACHE_VERSION &&
                       header.hash == hash &&
                       (int)header.width == width &&
                       (int)header.height == height &&
                       (int)header.format == format &&
                       (int)header.mipCount == mipCount &&
                       header.dataSize > 0 &&
                       static_cast<uint64_t>(st.st_size) == sizeof(header) + static_cast<uint64_t>(header.dataSize);
    if (!valid) {
        fclose(f);
        remove(cachePath.c_str());
        std::lock_guard<std::mutex> lock(m_indexMutex);
        auto it = m_entries.find(fileName);
        if (it != m_entries.end()) {
            m_currentSizeBytes -= it->second.size;
            m_entries.erase(it);
        }
        return false;
    }

    if (outBuffer.size() < header.dataSize) {
        outBuffer.resize(header.dataSize);
    }
    const bool ok = fread(outBuffer.data(), 1, header.dataSize, f) == header.dataSize;
    fclose(f);
    if (!ok) {
        return false;
    }
    utimes(cachePath.c_str(), nullptr);
    *outSize = header.dataSize;
    return true;
}

void idTextureCache::SaveToCacheAsync(const char* textureName,
                                      const void* dxtData, size_t dxtSize,
                                      int width, int height, int format, int mipCount,
                                      const void* blobData, size_t blobSize) {
    (void)textureName;
    if (!m_initialized.load()) return;

    SaveToCacheAsync(ComputeTextureHash(dxtData, dxtSize, width, height, format), width, height, format, mipCount,
                     blobData, blobSize);
}

void idTextureCache::SaveToCacheAsync(uint64_t hash, int width, int height, int format, int mipCount,
                                      const void* blobData, size_t blobSize) {
    if (!m_initialized.load() || blobData == nullptr || blobSize == 0) return;

    std::string cachePath = GetCachePath(hash);
    std::string fileName = cachePath.substr(cachePath.find_last_of('/') + 1);

    {
        std::lock_guard<std::mutex> lock(m_indexMutex);
        if (m_entries.find(fileName) != m_entries.end()) return;
    }

    uint8_t* buffer = BufferPool::Instance().Acquire(blobSize);
    if (!buffer) return;
    memcpy(buffer, blobData, blobSize);

    CacheWriteJob job;
    job.cachePath = cachePath;
    job.tempPath = cachePath + ".tmp";
    job.hash = hash;
    job.width = width;
    job.height = height;
    job.mipCount = mipCount;
    job.format = format;
    job.timestamp = time(nullptr);
    job.blobData = buffer;
    job.blobSize = blobSize;

    {
        // The loader's threads make the chains faster than the writer writes them: a full queue dropped them, and
        // the next start transcoded those again. Now the producer waits for room (64 MB, 16 MB on 32 bit).
        std::unique_lock<std::mutex> lock(m_queueMutex);
        if (!WaitForQueueRoom(lock, blobSize)) {
            lock.unlock();
            BufferPool::Instance().Release(buffer, blobSize);
            return;
        }
        m_jobQueue.push(std::move(job));
        m_pendingJobs.fetch_add(1, std::memory_order_release);
        m_jobsQueued++;
        m_queuedBytes += blobSize;
    }
    m_queueCV.notify_one();
}

void idTextureCache::WorkerThreadFunc() {
    while (true) {
        CacheWriteJob job;
        {
            std::unique_lock<std::mutex> lock(m_queueMutex);
            m_queueCV.wait(lock, [this]() {
                return !m_jobQueue.empty() || m_shutdownRequested.load(std::memory_order_acquire);
            });

            if (m_shutdownRequested.load(std::memory_order_acquire) && m_jobQueue.empty()) {
                break;
            }

            job = std::move(m_jobQueue.front());
            m_jobQueue.pop();
        }

        ProcessJob(job);

        {
            std::lock_guard<std::mutex> lock(m_queueMutex);
            m_queuedBytes -= std::min(m_queuedBytes, job.blobSize);
            m_pendingJobs.fetch_sub(1, std::memory_order_release);
            m_jobsDone++;
        }
        m_queueSpaceCV.notify_all();
    }
}

// The writer thread: stdio only (no idFileSystem, no printing), it may still run while exit() destroys the engine
void idTextureCache::ProcessJob(const CacheWriteJob& job) {
    if (!job.record.empty()) {
        // a source record: not counted, never evicted (a few hundred bytes)
        FILE* f = fopen(job.tempPath.c_str(), "wb");
        if (f == nullptr) return;
        SourceHeader header;
        memcpy(header.magic, SOURCE_MAGIC, 4);
        header.version = SOURCE_VERSION;
        header.key = job.hash;
        header.size = static_cast<uint32_t>(job.record.size());
        bool ok = fwrite(&header, sizeof(header), 1, f) == 1 &&
                  fwrite(job.record.data(), 1, job.record.size(), f) == job.record.size();
        ok = (fclose(f) == 0) && ok;
        if (!ok || rename(job.tempPath.c_str(), job.cachePath.c_str()) != 0) {
            remove(job.tempPath.c_str());
        }
        return;
    }

    const std::string fileName = job.cachePath.substr(job.cachePath.find_last_of('/') + 1);
    {
        // two loads of the same data (two threads, or a load before the first one's write) queue it twice
        std::lock_guard<std::mutex> lock(m_indexMutex);
        if (m_entries.find(fileName) != m_entries.end()) {
            BufferPool::Instance().Release(job.blobData, job.blobSize);
            return;
        }
    }

    CacheHeader header;
    memcpy(header.magic, CACHE_MAGIC, 4);
    header.version = CACHE_VERSION;
    header.hash = job.hash;
    header.width = job.width;
    header.height = job.height;
    header.mipCount = job.mipCount;
    header.format = job.format;
    header.timestamp = job.timestamp;
    header.dataSize = (uint32_t)job.blobSize;

    bool ok = false;
    if (FILE* f = fopen(job.tempPath.c_str(), "wb")) {
        ok = fwrite(&header, sizeof(header), 1, f) == 1 &&
             fwrite(job.blobData, 1, job.blobSize, f) == job.blobSize;
        ok = (fclose(f) == 0) && ok;
    }
    BufferPool::Instance().Release(job.blobData, job.blobSize);

    if (!ok || rename(job.tempPath.c_str(), job.cachePath.c_str()) != 0) {
        remove(job.tempPath.c_str());
        return;
    }

    std::lock_guard<std::mutex> lock(m_indexMutex);
    if (!m_initialized.load()) {
        return;
    }
    CacheEntry entry;
    entry.filename = job.cachePath;
    entry.hash = job.hash;
    entry.size = sizeof(CacheHeader) + job.blobSize;
    entry.lastAccessTime = job.timestamp;

    auto it = m_entries.find(fileName);
    if (it != m_entries.end()) {
        m_currentSizeBytes -= it->second.size;
    }
    m_entries[fileName] = entry;
    m_currentSizeBytes += entry.size;

    EvictIfNeeded();
}

void idTextureCache::EvictIfNeeded() {
    if (m_currentSizeBytes <= m_maxSizeBytes) return;

    std::vector<std::pair<std::string, CacheEntry*>> sorted;
    sorted.reserve(m_entries.size());
    for (auto& kv : m_entries) {
        sorted.push_back({kv.first, &kv.second});
    }

    size_t toRemove = sorted.size() / 5;
    if (toRemove < 1) toRemove = 1;

    std::nth_element(sorted.begin(), sorted.begin() + toRemove, sorted.end(),
                     [](const auto& a, const auto& b) {
                         return a.second->lastAccessTime < b.second->lastAccessTime;
                     });

    for (size_t i = 0; i < toRemove && i < sorted.size(); ++i) {
        const std::string& name = sorted[i].first;
        CacheEntry* entry = sorted[i].second;

        if (remove(entry->filename.c_str()) == 0) {
            m_currentSizeBytes -= entry->size;
            m_entries.erase(name);
        }
    }
}

bool idTextureCache::TryGetFromRamCache(uint64_t hash, std::vector<uint8_t>& outBuffer, size_t* outSize) {
    size_t dataSize = 0;
    {
        std::lock_guard<std::mutex> lock(m_ramCacheMutex);
        auto it = m_ramCacheIndex.find(hash);
        if (it == m_ramCacheIndex.end()) return false;
        dataSize = it->second->blobSize;
    }

    // (sized without the lock: an allocation that fails runs the out of memory handler, which clears this cache)
    if (outBuffer.size() < dataSize) {
        outBuffer.resize(dataSize);
    }
    uint8_t* buffer = outBuffer.data();
    if (!buffer) return false;

    {
        std::lock_guard<std::mutex> lock(m_ramCacheMutex);
        auto it = m_ramCacheIndex.find(hash);
        if (it == m_ramCacheIndex.end()) return false;

        auto& entry = *it->second;
        // Evicted and saved again between the two locks: its size is the one to copy. The first lookup's was
        // copied out of the new entry's buffer, past its end when that one was smaller.
        if (entry.blobSize > outBuffer.size()) return false;
        dataSize = entry.blobSize;

        m_ramCacheList.splice(m_ramCacheList.begin(), m_ramCacheList, it->second);

        static thread_local uint64_t accessCounter = 0;
        if (++accessCounter % 128 == 0) {
            entry.lastAccessTime = std::chrono::steady_clock::now().time_since_epoch().count();
        }

        memcpy(buffer, entry.blobData, dataSize);
    }

    *outSize = dataSize;
    return true;
}

void idTextureCache::SaveToRamCache(uint64_t hash, const void* blobData, size_t blobSize,
                                    uint32_t width, uint32_t height, uint32_t format) {
    if (blobData == nullptr || blobSize == 0) return;

    uint8_t* buffer = BufferPool::Instance().Acquire(blobSize);
    if (!buffer) return;
    memcpy(buffer, blobData, blobSize);

    std::lock_guard<std::mutex> lock(m_ramCacheMutex);

    if (m_ramCacheIndex.find(hash) != m_ramCacheIndex.end()) {
        BufferPool::Instance().Release(buffer, blobSize);
        return;
    }

    m_ramCacheList.emplace_front();
    auto& entry = m_ramCacheList.front();

    entry.hash = hash;
    entry.blobData = buffer;
    entry.blobSize = blobSize;
    entry.width = width;
    entry.height = height;
    entry.format = format;
    entry.lastAccessTime = static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
    entry.size = blobSize;

    m_ramCacheIndex.emplace(hash, m_ramCacheList.begin());
    m_ramCacheCurrentSize += blobSize;

    EvictRamCacheIfNeeded();
}

void idTextureCache::EvictRamCacheIfNeeded() {
    if (m_ramCacheCurrentSize <= m_ramCacheMaxSize) return;

    size_t toRemove = m_ramCacheList.size() / 5;
    if (toRemove < 1) toRemove = 1;

    for (size_t i = 0; i < toRemove && !m_ramCacheList.empty(); ++i) {
        auto& oldest = m_ramCacheList.back();
        m_ramCacheCurrentSize -= oldest.size;
        m_ramCacheIndex.erase(oldest.hash);
        BufferPool::Instance().Release(oldest.blobData, oldest.blobSize);
        m_ramCacheList.pop_back();
    }
}

void idTextureCache::ClearRamCache() {
    std::lock_guard<std::mutex> lock(m_ramCacheMutex);
    for (auto& entry : m_ramCacheList) {
        BufferPool::Instance().Release(entry.blobData, entry.blobSize);
    }
    m_ramCacheList.clear();
    m_ramCacheIndex.clear();
    m_ramCacheCurrentSize = 0;
    // on low memory and between maps: without this the pool kept all of it allocated
    BufferPool::Instance().TrimFree();
}

bool idTextureCache::TryClearRamCache() {
    std::unique_lock<std::mutex> lock(m_ramCacheMutex, std::try_to_lock);
    if (!lock.owns_lock() || m_ramCacheList.empty()) {
        return false;
    }
    // straight back to the system: Release takes a lock of the pool, which the failed allocation's thread may hold
    for (auto& entry : m_ramCacheList) {
        BufferPool::Instance().Free(entry.blobData, entry.blobSize);
    }
    m_ramCacheList.clear();
    m_ramCacheIndex.clear();
    m_ramCacheCurrentSize = 0;
    // the pool keeps what was released, give it back to the system
    BufferPool::Instance().TrimFree();
    return true;
}

void idTextureCache::ForceEvictRamCache(float fraction) {
    std::lock_guard<std::mutex> lock(m_ramCacheMutex);

    size_t toRemove = static_cast<size_t>(m_ramCacheList.size() * fraction);
    if (toRemove < 1 && !m_ramCacheList.empty()) toRemove = 1;

    for (size_t i = 0; i < toRemove && !m_ramCacheList.empty(); ++i) {
        auto& oldest = m_ramCacheList.back();
        m_ramCacheCurrentSize -= oldest.size;
        m_ramCacheIndex.erase(oldest.hash);
        BufferPool::Instance().Release(oldest.blobData, oldest.blobSize);
        m_ramCacheList.pop_back();
    }
}

extern "C" {
__attribute__((used)) __attribute__((visibility("default")))
void ClearRamCache() {
    if (g_enableTextureCache) {
        idTextureCache::Instance().Flush();
        idTextureCache::Instance().ClearRamCache();
    }
}
}

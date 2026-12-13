#pragma once
#include <unordered_map>
#include <string>
#include <mutex>
#include <queue>
#include <thread>
#include <condition_variable>
#include <atomic>
#include <list>
#include <iostream>
#include <unordered_set>
#include <vector>

#include "AstcTextures.h"

inline uint64_t FNV1a_Hash(const void* data, size_t size) {
    const uint8_t* bytes = reinterpret_cast<const uint8_t*>(data);
    uint64_t hash = 14695981039346656037ULL;
    for (size_t i = 0; i < size; ++i) {
        hash ^= bytes[i];
        hash *= 1099511628211ULL;
    }
    return hash;
}

// The ASTC levels are found by a hash the encoder's revision is part of (astctex::EncoderRevision: astc-encoder's
// version, the interface's revision, the launcher's quality and footprint): another encoder or setting makes other
// keys, the old levels are evicted unused. The format hashed is the GL format, which names the footprint.

inline uint64_t ComputeTextureHash(const void* data, size_t dataSize,
                                   int width, int height, int format) {
    uint64_t h = FNV1a_Hash(data, dataSize);
    h ^= FNV1a_Hash(&width, sizeof(width));
    h ^= FNV1a_Hash(&height, sizeof(height));
    h ^= FNV1a_Hash(&format, sizeof(format));
    const uint32_t encoderRevision = astctex::EncoderRevision();
    h ^= FNV1a_Hash(&encoderRevision, sizeof(encoderRevision)) * 31;
    return h;
}

struct RamCacheEntry {
    uint64_t hash;
    uint8_t* blobData;          // выделяется через BufferPool
    size_t blobSize;            // размер данных
    uint32_t width;
    uint32_t height;
    uint32_t format;
    uint64_t lastAccessTime;
    size_t size;                // дублирует blobSize, оставлено для совместимости
};

struct CacheEntry {
    uint64_t hash;
    std::string filename;
    uint64_t lastAccessTime;
    uint64_t size;
};

struct CacheWriteJob {
    std::string cachePath;
    std::string tempPath;
    uint8_t* blobData;          // выделяется через BufferPool
    size_t blobSize;            // размер данных
    uint64_t hash;
    uint32_t width;
    uint32_t height;
    uint32_t mipCount;
    uint32_t format;
    uint64_t timestamp;
    std::vector<uint8_t> record;    // not empty: a source record (its key in hash), no texture data
};

/*
The ASTC cache of the texture loads (Image_GL.cpp), used by the thread with the GL context and by the image loader's
threads at once: every member is under its lock, the files are read and written with stdio (idFileSystem is the main
thread's). The one instance is never destroyed: exit() runs no destructor of it, nor of the buffer pool, while the
writer thread, a loader thread or the java side's thread (ClearRamCache) may still use them - the pool destroyed
first freed the buffers of the RAM cache and of the writes under them.
*/
class idTextureCache {
public:
    static idTextureCache& Instance();

    // (the disk cache's sizes are 64 bit: size_t is 32 bits on armv7, a limit of 4 GB or more did not fit)
    void Init(const char* cacheDir, uint64_t maxSizeBytes = 512ULL * 1024ULL * 1024ULL);
    void Shutdown();

    bool TryGetCached(const char* textureName,
                          const void* dxtData, size_t dxtSize,
                          int width, int height, int format, int mipCount,
                          std::vector<uint8_t>& outBuffer, size_t* outSize);

    void SaveToCacheAsync(const char* textureName,
                          const void* dxtData, size_t dxtSize,
                          int width, int height, int format, int mipCount,
                          const void* blobData, size_t blobSize);

    // The same with the hash (ComputeTextureHash) the caller has: the data is not hashed again
    bool TryGetCached(uint64_t hash, int width, int height, int format, int mipCount,
                          std::vector<uint8_t>& outBuffer, size_t* outSize);
    void SaveToCacheAsync(uint64_t hash, int width, int height, int format, int mipCount,
                          const void* blobData, size_t blobSize);

    // By source (idImage::UploadBySource): a small record under a key of an image's file and processing, naming
    // its levels in this cache, so that the next load neither reads the file nor hashes its data.
    // <cacheDir>/source/<key>.src, written by the worker; read once, then kept in memory.
    bool TryGetSourceRecord(uint64_t key, std::vector<uint8_t>& out);
    void SaveSourceRecordAsync(uint64_t key, const void* data, size_t size);

    size_t GetPendingJobsCount() const { return m_pendingJobs.load(); }
    // waits for the writes queued so far (not for those queued meanwhile: the loader's threads may queue writes for
    // as long as a level loads, the java side's thread flushes); returns at once when no writer runs
    void Flush();

    bool TryGetFromRamCache(uint64_t hash,
                            std::vector<uint8_t>& outBuffer, size_t* outSize);

    void SaveToRamCache(uint64_t hash, const void* blobData, size_t blobSize,
                        uint32_t width, uint32_t height, uint32_t format);
    void EvictRamCacheIfNeeded();
    size_t GetRamCacheSize() const { return m_ramCacheCurrentSize; }
    void ClearRamCache();
    void ForceEvictRamCache(float fraction);
    // ClearRamCache for the out of memory handler: returns false at once when the cache is in use
    bool TryClearRamCache();

private:
    idTextureCache() = default;
    ~idTextureCache() = default;    // (never called, see above)

    std::string GetCachePath(uint64_t hash);
    std::string GetSourcePath(uint64_t key);    // m_indexMutex held

    // the queue's lock held: room for a write of 'bytes' (the producers wait for the writer instead of dropping it)
    bool WaitForQueueRoom(std::unique_lock<std::mutex>& lock, size_t bytes);
    void WorkerThreadFunc();
    void ProcessJob(const CacheWriteJob& job);
    void EvictIfNeeded();

    std::string m_cacheDir;
    uint64_t m_maxSizeBytes = 0;
    uint64_t m_currentSizeBytes = 0;
    std::unordered_map<std::string, CacheEntry> m_entries;
    std::mutex m_indexMutex;
    std::atomic<bool> m_initialized{false};

    std::mutex m_queueMutex;
    std::condition_variable m_queueCV;
    std::condition_variable m_queueSpaceCV;     // the writer took a job: room in the queue, or no more pending
    std::queue<CacheWriteJob> m_jobQueue;
    std::thread m_workerThread;
    bool m_workerRunning = false;               // (m_queueMutex)
    std::atomic<bool> m_shutdownRequested{false};
    std::atomic<size_t> m_pendingJobs{0};
    size_t m_queuedBytes = 0;                   // the texture data of the queued and running writes (m_queueMutex)
    uint64_t m_jobsQueued = 0;                  // every write queued, and done (m_queueMutex): Flush's tickets
    uint64_t m_jobsDone = 0;
#if defined( ID_LOW_MEMORY )
    static constexpr size_t MAX_QUEUED_BYTES = 16 * 1024 * 1024;
#else
    static constexpr size_t MAX_QUEUED_BYTES = 64 * 1024 * 1024;
#endif

    // the source records read or written in this run, the keys found to have none
    std::mutex m_sourceMutex;
    std::unordered_map<uint64_t, std::vector<uint8_t>> m_sourceRecords;
    std::unordered_set<uint64_t> m_sourceMissing;

    std::unordered_map<uint64_t, std::list<RamCacheEntry>::iterator> m_ramCacheIndex;
    std::list<RamCacheEntry> m_ramCacheList;
    std::mutex m_ramCacheMutex;
#if defined( ID_LOW_MEMORY )
    // a 32 bit process: the textures on the GPU and the disk cache matter more than a RAM copy
    size_t m_ramCacheMaxSize = 16 * 1024 * 1024;
#else
    size_t m_ramCacheMaxSize = 200 * 1024 * 1024;
#endif
    size_t m_ramCacheCurrentSize = 0;
};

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

inline uint64_t FNV1a_Hash(const void* data, size_t size) {
    const uint8_t* bytes = reinterpret_cast<const uint8_t*>(data);
    uint64_t hash = 14695981039346656037ULL;
    for (size_t i = 0; i < size; ++i) {
        hash ^= bytes[i];
        hash *= 1099511628211ULL;
    }
    return hash;
}

inline uint64_t ComputeTextureHash(const void* dxtData, size_t dxtSize,
                                   int width, int height, int format) {
    uint64_t h = FNV1a_Hash(dxtData, dxtSize);
    h ^= FNV1a_Hash(&width, sizeof(width));
    h ^= FNV1a_Hash(&height, sizeof(height));
    h ^= FNV1a_Hash(&format, sizeof(format));
    return h;
}

struct RamCacheEntry {
    uint64_t hash;
    uint8_t* etc2Data;          // выделяется через BufferPool
    size_t etc2Size;            // размер данных
    uint32_t width;
    uint32_t height;
    uint32_t format;
    uint64_t lastAccessTime;
    size_t size;                // дублирует etc2Size, оставлено для совместимости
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
    uint8_t* etc2Data;          // выделяется через BufferPool
    size_t etc2Size;            // размер данных
    uint64_t hash;
    uint32_t width;
    uint32_t height;
    uint32_t mipCount;
    uint32_t format;
    uint64_t timestamp;
    std::vector<uint8_t> record;    // not empty: a source record (its key in hash), no texture data
};

class idTextureCache {
public:
    static idTextureCache& Instance();

    // (the disk cache's sizes are 64 bit: size_t is 32 bits on armv7, a limit of 4 GB or more did not fit)
    void Init(const char* cacheDir, uint64_t maxSizeBytes = 512ULL * 1024ULL * 1024ULL);
    void Shutdown();

    bool TryGetCachedETC2(const char* textureName,
                          const void* dxtData, size_t dxtSize,
                          int width, int height, int format, int mipCount,
                          std::vector<uint8_t>& outBuffer, size_t* outSize);

    void SaveToCacheAsync(const char* textureName,
                          const void* dxtData, size_t dxtSize,
                          int width, int height, int format, int mipCount,
                          const void* etc2Data, size_t etc2Size);

    // The same with the hash (ComputeTextureHash) the caller has: the data is not hashed again
    bool TryGetCachedETC2(uint64_t hash, int width, int height, int format, int mipCount,
                          std::vector<uint8_t>& outBuffer, size_t* outSize);
    void SaveToCacheAsync(uint64_t hash, int width, int height, int format, int mipCount,
                          const void* etc2Data, size_t etc2Size);

    // By source (idImage::UploadBySource): a small record under a key of an image's file and processing, naming
    // its levels in this cache, so that the next load neither reads the file nor hashes its data.
    // <cacheDir>/source/<key>.src, written by the worker; read once, then kept in memory.
    bool TryGetSourceRecord(uint64_t key, std::vector<uint8_t>& out);
    void SaveSourceRecordAsync(uint64_t key, const void* data, size_t size);

    size_t GetPendingJobsCount() const { return m_pendingJobs.load(); }
    void Flush();

    bool TryGetFromRamCache(uint64_t hash,
                            std::vector<uint8_t>& outBuffer, size_t* outSize);

    void SaveToRamCache(uint64_t hash, const void* etc2Data, size_t etc2Size,
                        uint32_t width, uint32_t height, uint32_t format);
    void EvictRamCacheIfNeeded();
    size_t GetRamCacheSize() const { return m_ramCacheCurrentSize; }
    void ClearRamCache();
    void ForceEvictRamCache(float fraction);
    // ClearRamCache for the out of memory handler: returns false at once when the cache is in use
    bool TryClearRamCache();

private:
    idTextureCache() = default;
    ~idTextureCache();

    std::string GetCachePath(uint64_t hash);
    std::string GetSourcePath(uint64_t key);    // m_indexMutex held
    bool ValidateCacheFile(const char* path, uint64_t expectedHash,
                           int expectedWidth, int expectedHeight,
                           int expectedFormat, int expectedMipCount);

    void WorkerThreadFunc();
    void ProcessJob(const CacheWriteJob& job);
    void EvictIfNeeded();

    std::string m_cacheDir;
    uint64_t m_maxSizeBytes = 0;
    uint64_t m_currentSizeBytes = 0;
    std::unordered_map<std::string, CacheEntry> m_entries;
    std::mutex m_indexMutex;
    bool m_initialized = false;

    std::mutex m_queueMutex;
    std::condition_variable m_queueCV;
    std::queue<CacheWriteJob> m_jobQueue;
    std::thread m_workerThread;
    std::atomic<bool> m_shutdownRequested{false};
    std::atomic<size_t> m_pendingJobs{0};
    std::atomic<size_t> m_maxQueueSize{64};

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
#include "ShaderBinaryCache.h"
#include <thread>
#include <mutex>
#include <condition_variable>
#include <atomic>
#include <deque>
#include <unordered_map>
#include <list>
#include <vector>
#include <string>
#include <cstring>
#include <cstdio>
#include <ctime>
#include <functional>
#include "framework/Common.h"
#include "SDL3/SDL_system.h"

/*
================================================================================================
idShaderBinaryCache

GLES 3.0 program binaries: on disk (<the app's cache>/id_tech_4_5_shaders_cache/<hash>.bin, the format then the
binary) for the next start, in RAM for the programs made again in this run (KillAllShaders + LoadAllShaders: r_useHDR
or r_useHalfLambertLighting changed, reloadShaders).

The RAM copies almost never served a load:
- clearBlobShaderCache emptied them at every map load (idFileSystemLocal::UnloadMapResources), while the programs are
  all made at the start, before any map: in game the RAM cache was empty, every reload read the disk;
- a reload asks for the programs in the order they were made, and an LRU smaller than all of them (32 MB, 4 MB on
  32 bit) evicted, each time, the very binary asked for next: not one hit;
- Clear() also dropped the binaries queued for the disk, those were compiled again at the next start.
Now a binary that does not fit is not kept instead of evicting older ones (a reload hits all the ones kept), and Clear()
leaves the disk writes alone. clearBlobShaderCache empties the RAM copies at every map unload
(idFileSystemLocal::UnloadMapResources) and on a low memory notice (AndroidLifeCycleEventFilter), as it did before.

The key on 32 bit was std::hash of the sources, a size_t of 32 bits there: two programs of one key took each other's
binary, which links. It is a 64 bit FNV-1a there now (64 bit processes keep their std::hash keys and files).
The files are read and written with stdio: the writer thread must not use idFileSystem, which is the main thread's
(and which exit() destroys while the thread writes).
================================================================================================
*/
class idShaderBinaryCache::Impl {
public:
    Impl() : maxRAMCacheBytes(32 * 1024 * 1024), currentRAMCacheBytes(0),
             binarySupported(false), numBinaryFormats(0), workerRunning(false), stopThread(false) {}

    void Init() {
        // program binaries are core GLES 3.0, GL_OES_get_program_binary isn't needed
        numBinaryFormats = 0;
        glGetIntegerv(GL_NUM_PROGRAM_BINARY_FORMATS, &numBinaryFormats);
        if (numBinaryFormats <= 0) {
            idLib::Printf("idShaderBinaryCache: No program binary formats available.\n");
            binarySupported = false;
            return;
        }
        supportedFormats.resize(numBinaryFormats);
        glGetIntegerv(GL_PROGRAM_BINARY_FORMATS, (GLint*)supportedFormats.data());
        idLib::Printf("idShaderBinaryCache: %d program binary formats supported.\n", numBinaryFormats);

        const char* const androidCachePath = SDL_GetAndroidCachePath();
        if (androidCachePath == nullptr) {
            // (SDL returns null when it fails: a std::string of null is undefined)
            idLib::Printf("idShaderBinaryCache: no cache folder: %s\n", SDL_GetError());
            binarySupported = false;
            return;
        }
        cacheFolder = std::string(androidCachePath) + "/id_tech_4_5_shaders_cache/";
        fileSystem->CreateOSPath(cacheFolder.c_str());
        binarySupported = true;

        std::lock_guard<std::mutex> lock(queueMutex);
        if (!workerRunning) {
            stopThread = false;
            workerRunning = true;
            saveThread = std::thread(&Impl::SaveWorker, this);
        }
    }

    // the queued binaries written, the writer stopped
    void Shutdown() {
        {
            std::lock_guard<std::mutex> lock(queueMutex);
            stopThread = true;
        }
        queueCond.notify_one();
        if (saveThread.joinable()) {
            saveThread.join();
        }
        {
            std::lock_guard<std::mutex> lock(queueMutex);
            workerRunning = false;
        }
        Clear();
    }

    bool LoadBinary(GLuint program, const std::string& shaderSource,
                    const std::string& name, const std::string& additional) {
        if (!binarySupported) return false;

        const std::string hash = ComputeHash(shaderSource, additional);
        std::vector<unsigned char> binaryData;
        GLenum format = 0;

        bool fromRAM = false;
        {
            std::lock_guard<std::mutex> lock(ramCacheMutex);
            fromRAM = GetFromRAMCacheLocked(hash, binaryData, format);
        }
        if (fromRAM) {
            idLib::Printf("Loading shader binary from RAM cache: %s\n", name.c_str());
            glProgramBinary(program, format, binaryData.data(), (GLsizei)binaryData.size());
            GLint linkStatus = GL_FALSE;
            glGetProgramiv(program, GL_LINK_STATUS, &linkStatus);
            if (linkStatus == GL_TRUE) {
                return true;
            }
            std::lock_guard<std::mutex> lock(ramCacheMutex);
            RemoveFromRAMCacheLocked(hash);
            return false;
        }

        if (ReadBinaryFromFile(hash, binaryData, format)) {
            idLib::Printf("Loading shader binary from disk: %s\n", name.c_str());
            glProgramBinary(program, format, binaryData.data(), (GLsizei)binaryData.size());
            GLint linkStatus = GL_FALSE;
            glGetProgramiv(program, GL_LINK_STATUS, &linkStatus);
            if (linkStatus == GL_TRUE) {
                std::lock_guard<std::mutex> lock(ramCacheMutex);
                AddToRAMCacheLocked(hash, std::move(binaryData), format, name);
                return true;
            }
            // (another driver's binary: compiled again, SaveBinary writes the new one)
            remove(GetCachePath(hash).c_str());
            return false;
        }
        return false;
    }

    void SaveBinary(GLuint program, const std::string& shaderSource,
                    const std::string& name, const std::string& additional) {
        if (!binarySupported) return;

        GLint binaryLength = 0;
        glGetProgramiv(program, GL_PROGRAM_BINARY_LENGTH, &binaryLength);
        if (binaryLength <= 0) return;

        GLenum format = 0;
        GLsizei written = 0;
        std::vector<unsigned char> binaryData(binaryLength);
        glGetProgramBinary(program, binaryLength, &written, &format, binaryData.data());
        if (written <= 0) return;
        binaryData.resize(written);

        if (!IsFormatSupported(format)) {
            idLib::Warning("Unsupported binary format for shader %s", name.c_str());
            return;
        }

        const std::string hash = ComputeHash(shaderSource, additional);
        {
            std::lock_guard<std::mutex> lock(ramCacheMutex);
            AddToRAMCacheLocked(hash, binaryData, format, name);
        }

        {
            std::lock_guard<std::mutex> lock(queueMutex);
            if (!workerRunning || stopThread) return;
            saveQueue.push_back(SaveTask{hash, name, std::move(binaryData), format});
        }
        queueCond.notify_one();
    }

    // any thread (the java side's on low memory): the RAM copies only
    void Clear() {
        std::lock_guard<std::mutex> lock(ramCacheMutex);
        ramCache.clear();
        lruList.clear();
        currentRAMCacheBytes = 0;
    }

    void SetMaxRAMCacheSize(size_t maxBytes) {
        std::lock_guard<std::mutex> lock(ramCacheMutex);
        maxRAMCacheBytes = maxBytes;
        while (currentRAMCacheBytes > maxRAMCacheBytes && !lruList.empty()) {
            RemoveFromRAMCacheLocked(lruList.front());
        }
    }

private:
    struct CachedBinary {
        std::vector<unsigned char> data;
        GLenum format;
        std::string name;
        std::list<std::string>::iterator lru;
    };
    struct SaveTask {
        std::string hash;
        std::string name;
        std::vector<unsigned char> data;
        GLenum format;
    };

    std::unordered_map<std::string, CachedBinary> ramCache;
    std::list<std::string> lruList;     // the least recently used first
    std::mutex ramCacheMutex;

    std::deque<SaveTask> saveQueue;
    std::mutex queueMutex;
    std::condition_variable queueCond;
    std::thread saveThread;
    bool workerRunning;                 // (queueMutex)
    bool stopThread;                    // (queueMutex)

    size_t maxRAMCacheBytes;
    size_t currentRAMCacheBytes;
    bool binarySupported;
    GLint numBinaryFormats;
    std::vector<GLenum> supportedFormats;
    std::string cacheFolder;

    bool GetFromRAMCacheLocked(const std::string& hash, std::vector<unsigned char>& outData, GLenum& outFormat) {
        auto it = ramCache.find(hash);
        if (it == ramCache.end()) return false;
        CachedBinary& bin = it->second;
        lruList.splice(lruList.end(), lruList, bin.lru);
        outData = bin.data;
        outFormat = bin.format;
        return true;
    }

    void AddToRAMCacheLocked(const std::string& hash, std::vector<unsigned char> data, GLenum format,
                             const std::string& name) {
        if (!binarySupported || data.empty()) return;
        RemoveFromRAMCacheLocked(hash);
        // Not kept when it does not fit: evicting the least recently used made a reload (the programs in the order
        // they were made) evict the binary it asked for next, every time
        if (currentRAMCacheBytes + data.size() > maxRAMCacheBytes) return;
        currentRAMCacheBytes += data.size();
        lruList.push_back(hash);
        CachedBinary& bin = ramCache[hash];
        bin.data = std::move(data);
        bin.format = format;
        bin.name = name;
        bin.lru = std::prev(lruList.end());
    }

    void RemoveFromRAMCacheLocked(const std::string& hash) {
        auto it = ramCache.find(hash);
        if (it != ramCache.end()) {
            currentRAMCacheBytes -= it->second.data.size();
            lruList.erase(it->second.lru);
            ramCache.erase(it);
        }
    }

    static std::string ComputeHash(const std::string& shaderSource, const std::string& additional) {
        char buf[32];
        if (sizeof(size_t) >= 8) {
            // (the keys of the files written so far)
            const size_t h = std::hash<std::string>{}(shaderSource + additional);
            snprintf(buf, sizeof(buf), "%zx", h);
        } else {
            uint64_t h = 14695981039346656037ULL;
            for (unsigned char c : shaderSource) {
                h = (h ^ c) * 1099511628211ULL;
            }
            for (unsigned char c : additional) {
                h = (h ^ c) * 1099511628211ULL;
            }
            h ^= static_cast<uint64_t>(shaderSource.size() + additional.size()) * 0x9e3779b97f4a7c15ULL;
            snprintf(buf, sizeof(buf), "%016llx", (unsigned long long)h);
        }
        return std::string(buf);
    }
    std::string GetCachePath(const std::string& hash) const { return cacheFolder + hash + ".bin"; }

    bool ReadBinaryFromFile(const std::string& hash, std::vector<unsigned char>& outData, GLenum& outFormat) {
        const std::string path = GetCachePath(hash);
        FILE* f = fopen(path.c_str(), "rb");
        if (f == nullptr) {
            return false;
        }
        bool ok = false;
        uint32_t format = 0;
        if (fseek(f, 0, SEEK_END) == 0) {
            const long length = ftell(f);
            if (length > 4 && fseek(f, 0, SEEK_SET) == 0 && fread(&format, 4, 1, f) == 1) {
                outData.resize(static_cast<size_t>(length - 4));
                ok = fread(outData.data(), 1, outData.size(), f) == outData.size();
            }
        }
        fclose(f);
        if (!ok || !IsFormatSupported(static_cast<GLenum>(format))) {
            remove(path.c_str());
            return false;
        }
        outFormat = static_cast<GLenum>(format);
        return true;
    }

    // the writer thread: stdio only, written aside and renamed (a cut write left a file that failed to link)
    bool WriteBinaryToFile(const std::string& hash, const unsigned char* data, size_t size, GLenum format) {
        const std::string path = GetCachePath(hash);
        const std::string tempPath = path + ".tmp";
        FILE* f = fopen(tempPath.c_str(), "wb");
        if (f == nullptr) {
            return false;
        }
        const uint32_t format32 = static_cast<uint32_t>(format);
        bool ok = fwrite(&format32, 4, 1, f) == 1 && fwrite(data, 1, size, f) == size;
        ok = (fclose(f) == 0) && ok;
        if (!ok || rename(tempPath.c_str(), path.c_str()) != 0) {
            remove(tempPath.c_str());
            return false;
        }
        return true;
    }

    bool IsFormatSupported(GLenum format) const {
        for (GLenum f : supportedFormats) if (f == format) return true;
        return false;
    }

    // (no printing here: the engine's console is the main thread's)
    void SaveWorker() {
        while (true) {
            SaveTask task;
            {
                std::unique_lock<std::mutex> lock(queueMutex);
                queueCond.wait(lock, [this]() { return !saveQueue.empty() || stopThread; });
                if (saveQueue.empty()) break;
                task = std::move(saveQueue.front());
                saveQueue.pop_front();
            }
            WriteBinaryToFile(task.hash, task.data.data(), task.data.size(), task.format);
        }
    }
};

idShaderBinaryCache::idShaderBinaryCache() : pImpl(new Impl()) {}
idShaderBinaryCache::~idShaderBinaryCache() {}    // (pImpl is never deleted, see ShaderBinaryCache.h)
void idShaderBinaryCache::Init() { pImpl->Init(); }
void idShaderBinaryCache::Shutdown() { pImpl->Shutdown(); }
bool idShaderBinaryCache::LoadBinary(GLuint program, const std::string& shaderSource,
                                     const std::string& name, const std::string& additional) {
    return pImpl->LoadBinary(program, shaderSource, name, additional);
}
void idShaderBinaryCache::SaveBinary(GLuint program, const std::string& shaderSource,
                                     const std::string& name, const std::string& additional) {
    pImpl->SaveBinary(program, shaderSource, name, additional);
}
void idShaderBinaryCache::Clear() { pImpl->Clear(); }
void idShaderBinaryCache::SetMaxRAMCacheSize(size_t maxBytes) { pImpl->SetMaxRAMCacheSize(maxBytes); }

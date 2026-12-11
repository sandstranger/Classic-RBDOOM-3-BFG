#pragma once
#include "precompiled.h"
#include <string>
#include <vector>
#include <unordered_map>
#include <list>
#include <memory>

class idShaderBinaryCache {
public:
    idShaderBinaryCache();
    ~idShaderBinaryCache();

    void Init();
    void Shutdown();

    bool LoadBinary( GLuint program, const std::string& shaderSource,
                     const std::string& name, const std::string& additional = "" );
    void SaveBinary( GLuint program, const std::string& shaderSource,
                     const std::string& name, const std::string& additional = "" );
    // the RAM copies only (low memory): the binaries still queued for the disk are written
    void Clear();
    void SetMaxRAMCacheSize( size_t maxBytes );

private:
    class Impl;
    // never deleted: the cache lives in the global renderProgManager, which exit() destroys while the java side's
    // thread may still clear it (clearBlobShaderCache on low memory)
    Impl* pImpl;
};

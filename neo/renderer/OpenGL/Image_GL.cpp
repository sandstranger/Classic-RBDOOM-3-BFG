/*
===========================================================================

Doom 3 BFG Edition GPL Source Code
Copyright (C) 1993-2012 id Software LLC, a ZeniMax Media company.
Copyright (C) 2013-2016 Robert Beckebans

This file is part of the Doom 3 BFG Edition GPL Source Code ("Doom 3 BFG Edition Source Code").

Doom 3 BFG Edition Source Code is free software: you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation, either version 3 of the License, or
(at your option) any later version.

Doom 3 BFG Edition Source Code is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with Doom 3 BFG Edition Source Code.  If not, see <http://www.gnu.org/licenses/>.

In addition, the Doom 3 BFG Edition Source Code is also subject to certain additional terms. You should have received a copy of these additional terms immediately following the terms and conditions of the GNU General Public License which accompanied the Doom 3 BFG Edition Source Code.  If not, please request a copy in writing from id Software at the address below.

If you have questions concerning this license or the applicable additional terms, you may contact in writing id Software LLC, c/o ZeniMax Media Inc., Suite 120, Rockville, Maryland 20850 USA.

===========================================================================
*/

#include "precompiled.h"

#if ANDROID

#include "ProcessRGB.hpp"
#include <atomic>
#include <string>
#include <cstring>
#include <vector>
#include <deque>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <chrono>
#include <algorithm>
#include <pthread.h>
#include "../TextureCache.h"

#endif
#if defined( ID_NEON )
#include "arm_neon.h"
#endif

#pragma hdrstop
/*
================================================================================================
Contains the Image implementation for OpenGL.
================================================================================================
*/

#include "../RenderCommon.h"
#include "renderer/DXT/DXTCodec.h"

#define GL_LUMINANCE16_ALPHA16            0x8048
#define GL_INTENSITY                0x8049
#define GL_INTENSITY4                0x804A
#define GL_INTENSITY8                0x804B
#define GL_INTENSITY12                0x804C
#define GL_INTENSITY16                0x804D
#define GL_TEXTURE_MAX_ANISOTROPY_EXT     0x84FE
#define GL_MAX_TEXTURE_MAX_ANISOTROPY_EXT 0x84FF
#if ANDROID

#define MIPMAPS_SKIP_LEVEL                1
// Set by the launcher through JNA (enableTexturesShrinking, setTextureCacheData), on the java side's thread: atomic, and the
// cache's folder under a mutex
static std::atomic<bool> g_enableTexturesShrinking(false);
std::atomic<bool> g_enableTextureCache(false);
static std::mutex g_textureCacheDirMutex;
static std::string g_pathToTextureCacheDir;
// SubImageUpload's (the GL thread's, imageMutex): the image loader's threads have their own
static std::vector<uint8_t> s_decodeBuffer;
static std::vector<uint8_t> s_etc2Buffer;
static std::mutex imageMutex;

/*
================================================================================================
ETC2 by source

The GPU levels a load of a generated file (.bimage) makes - each the ETC2 chain of a DXT level transcoded, or of
an RGBA level compressed, kept in the texture cache under the hash of its data - are the same for the same file
(where it is read from: idFileSystem::GetFileSourceStamp), image name, usage, the options derived before the load
and the GPU's compression support. A record under a key of those (idTextureCache::SaveSourceRecordAsync) holds
the file's header and the uploads: the next load takes the chains without reading the file or hashing its data.
Recorded only when every upload of the load came from the ETC2 cache path.
================================================================================================
*/

// Bump when what a load makes of a file changes in a way the key does not tell (the transcoders, this record).
// 2: the DXT levels whose size is no multiple of 4 transcode right and have keys of their own (DXT_PADDED_LEVEL_KEY):
// the records of version 1 name their wrong chains. 3: the chains keyed on the encoder's revision too
// (ETC2_ENCODER_REVISION, TextureCache.h): the records of version 2 name the chains etcpak made as it is.
static const uint32_t ETC2_SOURCE_VERSION = 3;

// Mixed into the cache key of a DXT level whose width or height is no multiple of 4 (the mips below 4 pixels, the
// sizes that are not). Those were decoded and handed to etcpak with the level's width as the rows' stride, while the
// decoder writes whole 4x4 blocks and etcpak reads them: their rows came out shifted, the smallest mips garbage. The
// ETC2 the texture cache keeps of them is not taken again; the levels of whole blocks were right and keep theirs.
static const uint64_t DXT_PADDED_LEVEL_KEY = 0x9e3779b97f4a7c15ULL;

struct idImageSourceHeader {
    uint32_t version;
    int32_t format;             // the binary file's header, as ActuallyLoadImage puts it into opts
    int32_t colorFormat;
    int32_t width;
    int32_t height;
    int32_t numLevels;
    int32_t textureType;
    int32_t mipSkip;            // MipLevelsToSkip then
    uint32_t internalFormat;    // AllocImage's then
    uint32_t count;             // the uploads that follow
    int64_t binaryFileTime;
};

struct idImageSourceLevel {
    uint64_t hash;              // the chain in the texture cache
    uint32_t size;
    uint32_t format;
    int32_t gpuMipLevel;
    int32_t x;
    int32_t y;
    int32_t z;
    int32_t width;
    int32_t height;
};

struct idImageSourceRecorder {
    std::vector<idImageSourceLevel> levels;
    bool complete = true;
};

static std::atomic<unsigned> s_sourceTaken{0};
static std::atomic<unsigned> s_sourceRecorded{0};
static std::atomic<uint64_t> s_sourceTakenUs{0};

// (idImageManager::EndLevelLoad)
void R_PrintEtc2SourceStats() {
    const unsigned taken = s_sourceTaken.exchange(0);
    const unsigned recorded = s_sourceRecorded.exchange(0);
    const uint64_t us = s_sourceTakenUs.exchange(0);
    if (taken + recorded > 0) {
        idLib::Printf("%5u images taken by source (ETC2 cache) in %5.1f seconds, %u recorded\n",
                      taken, us * 0.000001, recorded);
    }
}

/*
========================
R_MultisampleTextureTarget

GLES 3.0 has no multisample textures (GL_TEXTURE_2D_MULTISAMPLE is GLES 3.1): a TT_2D_MULTISAMPLE
image is a plain 2D texture that EXT_multisampled_render_to_texture renders into with MSAA resolved
on the tile, see idImage::GenerateImage and Framebuffer::AttachImage2D.
========================
*/
static inline GLenum R_MultisampleTextureTarget()
{
#if defined(ANDROID)
    return GL_TEXTURE_2D;
#else
    return glConfig.hasMSAAEXT ? GL_TEXTURE_2D : GL_TEXTURE_2D_MULTISAMPLE;
#endif
}

extern "C" {
__attribute__((used)) __attribute__((visibility("default")))
void enableTexturesShrinking(const int enableTexturesShrinking) {   // (an int: JNA passes a java 'boolean' as a 32 bit int)
    g_enableTexturesShrinking = (enableTexturesShrinking != 0);
}

// The cache is started where it is first used, on the renderer's thread (R_TextureCacheEnabled). It was started here, on the
// java side's thread: its folder (a std::string) assigned while the renderer's thread could read it, its index filled and its
// writer thread started from there. (A std::string of a null String is undefined: null is taken as "".)
__attribute__((used)) __attribute__((visibility("default")))
void setTextureCacheData(const int enableTextureCache, const char *pathToTextureCacheDir) {   // (an int: JNA passes a java 'boolean' as a 32 bit int)
    {
        std::lock_guard<std::mutex> lock(g_textureCacheDirMutex);
        g_pathToTextureCacheDir = (pathToTextureCacheDir != nullptr) ? pathToTextureCacheDir : "";
    }
    g_enableTextureCache.store(enableTextureCache != 0, std::memory_order_release);
}
}

//! Whether the etc2 texture cache is on: started the first time
static bool R_TextureCacheEnabled() {
    if (!g_enableTextureCache.load(std::memory_order_acquire)) {
        return false;
    }
    static std::once_flag started;
    std::call_once(started, []() {
        std::string cacheDir;
        {
            std::lock_guard<std::mutex> lock(g_textureCacheDirMutex);
            cacheDir = g_pathToTextureCacheDir;
        }
        idTextureCache::Instance().Init(cacheDir.c_str(), 15ULL * 1024 * 1024 * 1024);
    });
    return true;
}

static inline bool IsForcedEtc2Format(textureFormat_t fmt, textureUsage_t usage,
                                      bool isRenderTarget, cubeFiles_t cubeFiles) {
    // Don't compress render targets (dynamic textures, video, FBOs)
    if (isRenderTarget) {
        return false;
    }

    if (cubeFiles != CF_2D && cubeFiles != CF_2D_ARRAY) {
        return false;
    }

    if (usage != TD_DIFFUSE && usage != TD_DEFAULT && usage != TD_SPECULAR) {
        return false;
    }

    switch (fmt) {
        case FMT_RGBA8:
        case FMT_XRGB8:
        case FMT_RGB565:
            return true;
        default:
            return false;
    }
}

static inline GLenum GetEtc2InternalFormat(bool isSrgb) {
    return isSrgb
           ? GL_COMPRESSED_SRGB8_ALPHA8_ETC2_EAC
           : GL_COMPRESSED_RGBA8_ETC2_EAC;
}

/*
========================
R_Etc2FormatForDxt

The ETC2 a DXT texture is transcoded to when the GPU has no S3TC. DXT1 carries no alpha the engine
reads: the specular maps, and the coverage and font images whose alpha is the green channel (the
CFM_GREEN_ALPHA swizzle). ETC2 RGB8 is 4 bits per pixel like DXT1, RGBA8 EAC doubled them.
========================
*/
static inline GLenum R_Etc2FormatForDxt(textureFormat_t format, textureUsage_t usage, textureColor_t colorFormat) {
    if (format == FMT_DXT1 && (usage == TD_SPECULAR || colorFormat == CFM_GREEN_ALPHA)) {
        return GL_COMPRESSED_RGB8_ETC2;
    }
    return GL_COMPRESSED_RGBA8_ETC2_EAC;
}

static inline size_t R_Etc2BlockBytes(GLenum format) {
    return (format == GL_COMPRESSED_RGB8_ETC2 || format == GL_COMPRESSED_SRGB8_ETC2) ? 8 : 16;
}

/*
========================
R_IsTexStorageFormat

glTexStorage takes sized formats only. GL_INTENSITY16 and GL_LUMINANCE16_ALPHA16 (FMT_X16,
FMT_Y16_X16) are no GLES formats at all, they keep the old path and fail there as before.
========================
*/
static inline bool R_IsTexStorageFormat(GLenum internalFormat) {
    return internalFormat != GL_INTENSITY16 && internalFormat != GL_LUMINANCE16_ALPHA16;
}

// glTexStorage refuses more levels than the size has, the per level definition made them 1x1
static inline int R_MaxMipLevels(int width, int height) {
    int levels = 1;
    for (int size = Max(width, height); size > 1; size >>= 1) {
        levels++;
    }
    return levels;
}

/*
========================
R_PadRgbaToBlocks

Tight RGBA rows (stride width) to rows of whole 4x4 blocks (stride paddedWidth) in place, the
padding repeats the edge pixels. etcpak reads the blocks with the padded stride: the tight rows
gave the levels below 4 pixels and the sizes that are no multiple of 4 pixels of the wrong rows.
========================
*/
static void R_PadRgbaToBlocks(uint8_t *pixels, int width, int height, int paddedWidth, int paddedHeight) {
    const size_t rowBytes = static_cast<size_t>(width) * 4;
    const size_t strideBytes = static_cast<size_t>(paddedWidth) * 4;

    if (paddedWidth != width) {
        // from the last row up: a row never lands on one that was not moved yet
        for (int y = height - 1; y >= 0; y--) {
            uint8_t *row = pixels + static_cast<size_t>(y) * strideBytes;
            memmove(row, pixels + static_cast<size_t>(y) * rowBytes, rowBytes);
            const uint8_t *last = row + rowBytes - 4;
            for (int x = width; x < paddedWidth; x++) {
                memcpy(row + static_cast<size_t>(x) * 4, last, 4);
            }
        }
    }

    const uint8_t *lastRow = pixels + static_cast<size_t>(height - 1) * strideBytes;
    for (int y = height; y < paddedHeight; y++) {
        memcpy(pixels + static_cast<size_t>(y) * strideBytes, lastRow, strideBytes);
    }
}


static inline void SwapRB_NEON(uint8_t *dpic, size_t pixelCount) {
#if defined( ID_NEON )
    size_t i = 0;
    for (; i + 16 <= pixelCount; i += 16) {
        uint8x16x4_t pixels = vld4q_u8(&dpic[i * 4]);
        uint8x16_t temp = pixels.val[0];
        pixels.val[0] = pixels.val[2];
        pixels.val[2] = temp;
        vst4q_u8(&dpic[i * 4], pixels);
    }
    for (; i < pixelCount; i++) {
        std::swap(dpic[i * 4], dpic[i * 4 + 2]);
    }
#else
    for (size_t i = 0; i < pixelCount; i++) {
        std::swap(dpic[i * 4], dpic[i * 4 + 2]);
    }
#endif
}


static inline void ZeroAlphaChannel(uint8_t *dpic, size_t pixelCount) {
    for (size_t i = 0; i < pixelCount; ++i) {
        dpic[i * 4 + 3] = 0;
    }
}


static inline void ConvertRawToRgba(const void *src, uint8_t *dst,
                                    GLenum dataFormat, GLenum dataType,
                                    int width, int height, int pixelPitch) {
    const int stride = (pixelPitch > 0) ? pixelPitch : width;
    const uint8_t *src8 = static_cast<const uint8_t *>(src);
    const uint16_t *src16 = static_cast<const uint16_t *>(src);

    if (dataType == GL_UNSIGNED_BYTE) {
        switch (dataFormat) {
            case GL_RGBA:
                for (int y = 0; y < height; ++y) {
                    memcpy(dst + static_cast<size_t>(y) * width * 4,
                           src8 + static_cast<size_t>(y) * stride * 4,
                           static_cast<size_t>(width) * 4);
                }
                break;

            case GL_RGB:
                for (int y = 0; y < height; ++y) {
                    const uint8_t *row = src8 + static_cast<size_t>(y) * stride * 3;
                    uint8_t *drow = dst + static_cast<size_t>(y) * width * 4;
                    for (int x = 0; x < width; ++x) {
                        drow[x * 4 + 0] = row[x * 3 + 0];
                        drow[x * 4 + 1] = row[x * 3 + 1];
                        drow[x * 4 + 2] = row[x * 3 + 2];
                        drow[x * 4 + 3] = 255;
                    }
                }
                break;

            case GL_RED:
                for (int y = 0; y < height; ++y) {
                    const uint8_t *row = src8 + static_cast<size_t>(y) * stride;
                    uint8_t *drow = dst + static_cast<size_t>(y) * width * 4;
                    for (int x = 0; x < width; ++x) {
                        drow[x * 4 + 0] = row[x];
                        drow[x * 4 + 1] = row[x];
                        drow[x * 4 + 2] = row[x];
                        drow[x * 4 + 3] = 255;
                    }
                }
                break;

            case GL_RG:
                for (int y = 0; y < height; ++y) {
                    const uint8_t *row = src8 + static_cast<size_t>(y) * stride * 2;
                    uint8_t *drow = dst + static_cast<size_t>(y) * width * 4;
                    for (int x = 0; x < width; ++x) {
                        drow[x * 4 + 0] = row[x * 2 + 0];
                        drow[x * 4 + 1] = row[x * 2 + 1];
                        drow[x * 4 + 2] = 0;
                        drow[x * 4 + 3] = 255;
                    }
                }
                break;

            case GL_LUMINANCE:
                for (int y = 0; y < height; ++y) {
                    const uint8_t *row = src8 + static_cast<size_t>(y) * stride;
                    uint8_t *drow = dst + static_cast<size_t>(y) * width * 4;
                    for (int x = 0; x < width; ++x) {
                        drow[x * 4 + 0] = row[x];
                        drow[x * 4 + 1] = row[x];
                        drow[x * 4 + 2] = row[x];
                        drow[x * 4 + 3] = 255;
                    }
                }
                break;

            case GL_LUMINANCE_ALPHA:
                for (int y = 0; y < height; ++y) {
                    const uint8_t *row = src8 + static_cast<size_t>(y) * stride * 2;
                    uint8_t *drow = dst + static_cast<size_t>(y) * width * 4;
                    for (int x = 0; x < width; ++x) {
                        drow[x * 4 + 0] = row[x * 2 + 0];
                        drow[x * 4 + 1] = row[x * 2 + 0];
                        drow[x * 4 + 2] = row[x * 2 + 0];
                        drow[x * 4 + 3] = row[x * 2 + 1];
                    }
                }
                break;

            default:
                memset(dst, 255, static_cast<size_t>(width) * height * 4);
                break;
        }
    } else if (dataType == GL_UNSIGNED_SHORT_5_6_5) {

        for (int y = 0; y < height; ++y) {
            const uint16_t *row = src16 + static_cast<size_t>(y) * stride;
            uint8_t *drow = dst + static_cast<size_t>(y) * width * 4;
            for (int x = 0; x < width; ++x) {
                const uint16_t p = row[x];
                drow[x * 4 + 0] = static_cast<uint8_t>(((p >> 11) & 0x1F) * 255 / 31);
                drow[x * 4 + 1] = static_cast<uint8_t>(((p >> 5) & 0x3F) * 255 / 63);
                drow[x * 4 + 2] = static_cast<uint8_t>((p & 0x1F) * 255 / 31);
                drow[x * 4 + 3] = 255;
            }
        }
    } else {

        memset(dst, 255, static_cast<size_t>(width) * height * 4);
    }
}

#endif

int getMipmapSkipLevel(const int numLevels) {
#if ANDROID
    return g_enableTexturesShrinking && MIPMAPS_SKIP_LEVEL < numLevels ? MIPMAPS_SKIP_LEVEL : 0;
#else
    return 0;
#endif
}

/*
====================
idImage::idImage
====================
*/
idImage::idImage(const char *name) : imgName(name) {
    texnum = TEXTURE_NOT_LOADED;
    renderTargetPoolAllocated = false;
    internalFormat = 0;
    dataFormat = 0;
    dataType = 0;
    generatorFunction = NULL;
    filter = TF_DEFAULT;
    repeat = TR_REPEAT;
    usage = TD_DEFAULT;
    cubeFiles = CF_2D;
    cubeMapSize = 0;

    referencedOutsideLevelLoad = false;
    levelLoadReferenced = false;
    defaulted = false;
    sourceFileTime = FILE_NOT_FOUND_TIMESTAMP;
    binaryFileTime = FILE_NOT_FOUND_TIMESTAMP;
    refCount = 0;
}

/*
====================
idImage::~idImage
====================
*/
idImage::~idImage() {
    PurgeImage();
}

/*
====================
idImage::IsLoaded
====================
*/
bool idImage::IsLoaded() const {
    return texnum != TEXTURE_NOT_LOADED;
}

/*
==============
Bind

Automatically enables 2D mapping or cube mapping if needed
==============
*/
void idImage::Bind() {
    RENDERLOG_PRINTF("idImage::Bind( %s )\n", GetName());


#if ANDROID
    // (a load of LoadLevelImages still on the image loader's threads is finished first)
    const bool needsLoad = !IsLoaded() || pendingLoad != nullptr;
#else
    const bool needsLoad = !IsLoaded();
#endif
    if (needsLoad) {
        ActuallyLoadImage(true);
    }

    const int texUnit = tr.backend.GetCurrentTextureUnit();

    // what the unit has bound, as far as Bind knows: binds and deletes elsewhere drop it
    // (R_DirectBindTexture, R_DirectDeleteTextures), so does every new frame;
    // units past the cache are bound every time
    uint uncachedMap = TEXTURE_NOT_LOADED;
    uint* currentMap = &uncachedMap;
    if (texUnit >= 0 && texUnit < MAX_MULTITEXTURE_UNITS) {
        tmu_t *tmu = &glcontext.tmu[texUnit];
        if (opts.textureType == TT_CUBIC) {
            currentMap = &tmu->currentCubeMap;
        } else if (opts.textureType == TT_2D_ARRAY) {
            currentMap = &tmu->current2DArray;
        } else {
            currentMap = &tmu->current2DMap;
        }
    }
    if (*currentMap != texnum || currentMap == &uncachedMap || !r_useStateCaching.GetBool()) {

#if !defined(USE_GLES2) && !defined(USE_GLES3) && !ANDROID
        if( glConfig.directStateAccess )
        {
            glBindTextureUnit( texUnit, texnum );
        }
        else
#endif
        {
            int target = GL_TEXTURE_2D;
            switch (opts.textureType) {
                case TT_2D:
                    target = GL_TEXTURE_2D;
                    break;
                case TT_CUBIC:
                    target = GL_TEXTURE_CUBE_MAP;
                    break;
                case TT_2D_ARRAY:
                    target = GL_TEXTURE_2D_ARRAY;
                    break;
                case TT_2D_MULTISAMPLE:
                    target = R_MultisampleTextureTarget();
                    break;
            }
            // the unit is only selected for a bind, code that works on the bound
            // texture itself calls idRenderBackend::GL_ActivateTextureUnit
            if (glcontext.activeTextureUnit != texUnit) {
                glActiveTexture(GL_TEXTURE0 + texUnit);
                glcontext.activeTextureUnit = texUnit;
            }
            glBindTexture(target, texnum);
        }
        *currentMap = texnum;
    }

}

/*
====================
CopyFramebuffer
====================
*/

void idImage::CopyFramebufferLegacy(int x, int y, int imageWidth, int imageHeight, bool forceLDR) {
    int target = GL_TEXTURE_2D;
    switch (opts.textureType) {
        case TT_2D:
            target = GL_TEXTURE_2D;
            break;
        case TT_CUBIC:
            target = GL_TEXTURE_CUBE_MAP;
            break;
        case TT_2D_ARRAY:
            target = GL_TEXTURE_2D_ARRAY;
            break;
        case TT_2D_MULTISAMPLE:
            target = R_MultisampleTextureTarget();
            break;
        default:
            return;
    }

    const textureFormat_t desiredFormat = FMT_RGBA8;
    bool needRecreate = (texnum == TEXTURE_NOT_LOADED) ||
                        (opts.width != imageWidth) ||
                        (opts.height != imageHeight) ||
                        (opts.format != desiredFormat);

    if (needRecreate) {
        // AllocImage gives immutable storage (glTexStorage) that glCopyTexImage2D can't redefine:
        // a new texture name. The copy targets are no framebuffer attachments.
        PurgeImage();
        glGenTextures(1, (GLuint *) &texnum);
        opts.width = imageWidth;
        opts.height = imageHeight;
        opts.format = desiredFormat;

        R_DirectBindTexture(target, texnum);
        glCopyTexImage2D(target, 0, GL_RGBA8, x, y, imageWidth, imageHeight, 0);
        glTexParameterf(target, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameterf(target, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameterf(target, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameterf(target, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    } else {
        R_DirectBindTexture(target, texnum);
        glCopyTexSubImage2D(target, 0, 0, 0, x, y, imageWidth, imageHeight);
    }
}

void idImage::CopyFramebufferDSA(int x, int y, int imageWidth, int imageHeight, bool forceLDR) {
    textureFormat_t HDRFormat = FMT_RGBA8;

    if (r_useHDR.GetBool() && globalFramebuffers.hdrFBO->IsBound() && !forceLDR) {
        HDRFormat = FMT_RGBA16F;
    }
    if (opts.width != imageWidth || opts.height != imageHeight || opts.format != HDRFormat) {
        opts.width = imageWidth;
        opts.height = imageHeight;
        opts.format = HDRFormat;
        AllocImage();
    }
#if !defined(USE_GLES2) && !ANDROID
        if (Framebuffer::IsDefaultFramebufferActive())
    {
        glNamedFramebufferReadBuffer(0, GL_BACK);
    }
#endif
#ifndef ANDROID
        glCopyTextureSubImage2D(texnum, 0, 0, 0, x, y, imageWidth, imageHeight);

    glTextureParameterf(texnum, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTextureParameterf(texnum, GL_TEXTURE_MAG_FILTER, GL_LINEAR);

    glTextureParameterf(texnum, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTextureParameterf(texnum, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
#else
    R_DirectBindTexture(GL_TEXTURE_2D, texnum);

    glCopyTexSubImage2D(
            GL_TEXTURE_2D,
            0,
            0, 0,
            x, y,
            imageWidth,
            imageHeight
    );
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);

    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
#endif
}

void idImage::CopyFramebuffer(int x, int y, int imageWidth, int imageHeight, bool forceLDR) {
#ifndef ANDROID
    if (!glConfig.directStateAccess) {
        CopyFramebufferLegacy(x, y, imageWidth, imageHeight, forceLDR);
    }
    else {
        CopyFramebufferDSA(x, y, imageWidth, imageHeight, forceLDR);
    }
#else
    // the multisampled HDR scene is read single sampled, see Framebuffer::BeginSceneRead
    const bool sceneRead = Framebuffer::BeginSceneRead();
    CopyFramebufferLegacy(x, y, imageWidth, imageHeight, forceLDR);
    if (sceneRead)
    {
        Framebuffer::EndSceneRead();
    }
#endif
    tr.backend.pc.c_copyFrameBuffer++;
}


/*
====================
CopyDepthbuffer
====================
*/
void idImage::CopyDepthbuffer(int x, int y, int imageWidth, int imageHeight) {
    // a lazy render target gets its storage first, there is no texture name to bind before
    if (lazyRenderTarget && !IsLoaded() && !EnsureAllocated()) {
        return;
    }
#ifndef ANDROID
    if (!glConfig.directStateAccess)
#endif
    {
        R_DirectBindTexture((opts.textureType == TT_CUBIC) ? GL_TEXTURE_CUBE_MAP : GL_TEXTURE_2D, texnum);

        opts.width = imageWidth;
        opts.height = imageHeight;
        glCopyTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT, x, y, imageWidth, imageHeight, 0);
    }
#ifndef ANDROID
    else {
        if (opts.width != imageWidth || opts.height != imageHeight) {
            opts.width = imageWidth;
            opts.height = imageHeight;
            AllocImage();
        }

        if (opts.textureType == TT_CUBIC) {
            glCopyTextureSubImage3D(texnum, 0, 0, 0, 0, x, y, imageWidth, imageHeight);
        }
        else {
            glCopyTextureSubImage2D(texnum, 0, 0, 0, x, y, imageWidth, imageHeight);
        }
    }
#endif
    tr.backend.pc.c_copyFrameBuffer++;
}

/*
================================================================================================
Level uploads and the image loader's threads

A SubImageUpload is described (idImageLevelUpload, on the GL thread: what its work needs of the image is copied into
it), its CPU work is done - the hashes and the ETC2 cache, the DXT decode, the ETC2 compression, the chain a source
record names read from the cache - and it is uploaded on the GL thread (CommitLevelUpload).

SubImageUpload does all of it at once on its thread, in the shared buffers (imageMutex). The loads of files
(ActuallyLoadImage, UploadBySource) leave the work to the loader's threads: the file is read and the texture
allocated on the GL thread, the levels are transcoded on all the loader's threads at once, the uploads follow on the
GL thread (FinishPendingLoad). LoadLevelImages keeps several loads in flight (idImageLoadBatch): the next file is read
while the levels of the ones before it are transcoded - all of that was the GL thread's, one level after the other.

The loader's threads touch no idImage, no GL and no idFileSystem (the texture cache reads and writes with stdio).
The pool is never destroyed: exit() runs no destructor of it, see idTextureCache.
================================================================================================
*/

enum levelWork_t {
    LEVEL_RAW,              // the data as it is (glTexSubImage2D)
    LEVEL_COMPRESSED,       // DXT on a GPU with S3TC (glCompressedTexSubImage2D)
    LEVEL_DXT_TO_ETC2,      // DXT decoded and compressed to ETC2, or the cache's chain of it
    LEVEL_RGBA_TO_ETC2,     // RGBA, XRGB or 565 compressed to ETC2, or the cache's chain of it
    LEVEL_SOURCE_CHAIN      // a chain a source record names, from the cache (UploadBySource)
};

struct idImageLevelUpload {
    levelWork_t work = LEVEL_RAW;
    GLenum target = GL_TEXTURE_2D;
    GLenum uploadTarget = GL_TEXTURE_2D;
    int gpuMipLevel = 0;
    int x = 0;
    int y = 0;
    int z = 0;
    int width = 0;
    int height = 0;
    int pixelPitch = 0;
    const void *pic = nullptr;
    size_t compressedSize = 0;          // DXT: the level's blocks
    // the image's state then
    textureFormat_t format = FMT_NONE;
    textureColor_t colorFormat = CFM_DEFAULT;
    textureUsage_t usage = TD_DEFAULT;
    GLenum internalFormat = 0;
    GLenum dataFormat = 0;
    GLenum dataType = 0;
    bool useCache = false;              // R_TextureCacheEnabled, asked on the GL thread (its first call starts the cache)
    // LEVEL_SOURCE_CHAIN: the record's level
    uint64_t sourceHash = 0;
    size_t sourceSize = 0;
    // the ETC2 work's result: the chain to upload and its key in the cache (0: none, the level is not recorded)
    const uint8_t *chainData = nullptr;
    size_t chainSize = 0;
    GLenum chainFormat = 0;
    uint64_t chainHash = 0;
    bool failed = false;                // LEVEL_SOURCE_CHAIN: the chain is gone
};

static inline bool R_LevelNeedsWork(const idImageLevelUpload &level) {
    return level.work == LEVEL_DXT_TO_ETC2 || level.work == LEVEL_RGBA_TO_ETC2 || level.work == LEVEL_SOURCE_CHAIN;
}

/*
========================
idImage::DescribeLevelUpload
========================
*/
void idImage::DescribeLevelUpload(idImageLevelUpload &level, int gpuMipLevel, int x, int y, int z, int width,
                                  int height, const void *pic, int pixelPitch) const {
    level.gpuMipLevel = gpuMipLevel;
    level.x = x;
    level.y = y;
    level.z = z;
    level.pic = pic;
    level.pixelPitch = pixelPitch;
    level.format = opts.format;
    level.colorFormat = opts.colorFormat;
    level.usage = usage;
    level.internalFormat = internalFormat;
    level.dataFormat = dataFormat;
    level.dataType = dataType;

    const bool isDXT = (opts.format == FMT_DXT1 || opts.format == FMT_DXT5);
#if ANDROID
    const bool isForcedEtc2 = IsForcedEtc2Format(opts.format, usage, opts.isRenderTarget, cubeFiles);
#else
    const bool isForcedEtc2 = false;
#endif

    if (isDXT) {
        assert(!(x & 3) && !(y & 3));

        const int quadW = (width + 3) & ~3;
        const int quadH = (height + 3) & ~3;
        level.compressedSize = static_cast<size_t>(quadW) * quadH * BitsForFormat(opts.format) / 8;

        if (x + width > opts.width) {
            width = opts.width - x;
        }
        if (y + height > opts.height) {
            height = opts.height - y;
        }
#if ANDROID
        level.work = glConfig.textureCompressionAvailable ? LEVEL_COMPRESSED : LEVEL_DXT_TO_ETC2;
#else
        level.work = LEVEL_COMPRESSED;
#endif
    } else if (isForcedEtc2) {
        assert(!(x & 3) && !(y & 3));

        if (x + width > opts.width) {
            width = opts.width - x;
        }
        if (y + height > opts.height) {
            height = opts.height - y;
        }
        level.work = LEVEL_RGBA_TO_ETC2;
    } else {
        assert(x + width <= opts.width && y + height <= opts.height);
        level.work = LEVEL_RAW;
    }
    level.width = width;
    level.height = height;

    if (opts.textureType == TT_2D) {
        level.target = level.uploadTarget = GL_TEXTURE_2D;
    } else if (opts.textureType == TT_CUBIC) {
        level.target = GL_TEXTURE_CUBE_MAP;
        level.uploadTarget = GL_TEXTURE_CUBE_MAP_POSITIVE_X + z;
    } else {
        assert(!"invalid opts.textureType");
        level.target = level.uploadTarget = GL_TEXTURE_2D;
    }
#if ANDROID
    level.useCache = (level.work == LEVEL_DXT_TO_ETC2 || level.work == LEVEL_RGBA_TO_ETC2) && R_TextureCacheEnabled();
#endif
}

/*
========================
idImage::CommitLevelUpload

The GL thread, imageMutex held.
========================
*/
void idImage::CommitLevelUpload(const idImageLevelUpload &level) {
    R_DirectBindTexture(level.target, texnum);

    if (level.pixelPitch != 0) {
        glPixelStorei(GL_UNPACK_ROW_LENGTH, level.pixelPitch);
    }
#if !defined(USE_GLES3) && !ANDROID
    if (level.format == FMT_RGB565) {
        glPixelStorei(GL_UNPACK_SWAP_BYTES, GL_TRUE);
    }
#endif

    bool recorded = false;
    switch (level.work) {
        case LEVEL_COMPRESSED:
            glCompressedTexSubImage2D(level.uploadTarget, level.gpuMipLevel, level.x, level.y, level.width,
                                      level.height, level.internalFormat, static_cast<GLsizei>(level.compressedSize),
                                      level.pic);
            break;

        case LEVEL_DXT_TO_ETC2:
        case LEVEL_RGBA_TO_ETC2:
        case LEVEL_SOURCE_CHAIN:
            // the level has its logical size (glTexStorage), the chain whole blocks: GLES 3 takes a size that is
            // no multiple of 4 when the update reaches the edge of the level
            glCompressedTexSubImage2D(level.uploadTarget, level.gpuMipLevel, level.x, level.y, level.width,
                                      level.height, level.chainFormat, static_cast<GLsizei>(level.chainSize),
                                      level.chainData);
#if ANDROID
            // ETC2 by source: this upload into the record of the load (BeginSourceRecord), its chain in the cache
            if (sourceRecorder != nullptr && level.chainHash != 0) {
                idImageSourceLevel record;
                memset(&record, 0, sizeof(record));
                record.hash = level.chainHash;
                record.size = static_cast<uint32_t>(level.chainSize);
                record.format = static_cast<uint32_t>(level.chainFormat);
                record.gpuMipLevel = level.gpuMipLevel;
                record.x = level.x;
                record.y = level.y;
                record.z = level.z;
                record.width = level.width;
                record.height = level.height;
                sourceRecorder->levels.push_back(record);
                recorded = true;
            }
#endif
            break;

        default: {
            const int unpackAlignment = level.width * BitsForFormat(level.format) / 8;
            glPixelStorei(GL_UNPACK_ALIGNMENT, ((unpackAlignment & 3) == 0) ? 4 : 1);
            glTexSubImage2D(level.uploadTarget, level.gpuMipLevel, level.x, level.y, level.width, level.height,
                            level.dataFormat, level.dataType, level.pic);
            break;
        }
    }

#if !defined(USE_GLES3) && !ANDROID
    if (level.format == FMT_RGB565) {
        glPixelStorei(GL_UNPACK_SWAP_BYTES, GL_FALSE);
    }
#endif
    if (level.pixelPitch != 0) {
        glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    }
#if ANDROID
    if (sourceRecorder != nullptr && !recorded) {
        sourceRecorder->complete = false;    // (an upload not from the ETC2 cache: the file's data is needed again)
    }
#else
    (void)recorded;
#endif
}

#if ANDROID
/*
========================
R_TranscodeLevel

The CPU work of a level, on any thread: 'decode' is that thread's scratch, 'out' the buffer of the chain.
========================
*/
static void R_TranscodeLevel(idImageLevelUpload &level, std::vector<uint8_t> &decode, std::vector<uint8_t> &out) {
    idTextureCache &cache = idTextureCache::Instance();
    const int width = level.width;
    const int height = level.height;

    if (level.work == LEVEL_SOURCE_CHAIN) {
        size_t size = 0;
        bool found = cache.TryGetFromRamCache(level.sourceHash, out, &size) && size == level.sourceSize;
        if (!found) {
            found = cache.TryGetCachedETC2(level.sourceHash, width, height, level.chainFormat, level.gpuMipLevel, out,
                                           &size) && size == level.sourceSize;
            if (found) {
                cache.SaveToRamCache(level.sourceHash, out.data(), size, width, height, level.chainFormat);
            }
        }
        level.failed = !found;
        level.chainData = out.data();
        level.chainSize = size;
        level.chainHash = level.sourceHash;
        return;
    }

    // what AllocImage gave the texture: R_Etc2FormatForDxt of a DXT image, the RGBA ETC2 of a forced one
    const GLenum etc2Format = level.internalFormat;
    const bool fromDxt = (level.work == LEVEL_DXT_TO_ETC2);
    const size_t paddedWidth = ((static_cast<size_t>(width) + 3) / 4) * 4;
    const size_t paddedHeight = ((static_cast<size_t>(height) + 3) / 4) * 4;
    const size_t blocks = (paddedWidth / 4) * (paddedHeight / 4);
    const size_t etc2Size = blocks * R_Etc2BlockBytes(etc2Format);

    uint64_t hash = 0;
    size_t size = 0;
    bool hit = false;
    if (level.useCache) {
        if (fromDxt) {
            hash = ComputeTextureHash(level.pic, level.compressedSize, width, height, etc2Format);
            if ((width & 3) || (height & 3)) {
                hash ^= DXT_PADDED_LEVEL_KEY;
            }
        } else {
            const size_t rawSourceSize = static_cast<size_t>(width) * height * ((level.format == FMT_RGB565) ? 2 : 4);
            hash = ComputeTextureHash(level.pic, rawSourceSize, width, height, etc2Format);
        }
        // (a chain of another size is none of this level: it is made again)
        hit = cache.TryGetFromRamCache(hash, out, &size) && size == etc2Size;
        if (!hit) {
            hit = cache.TryGetCachedETC2(hash, width, height, etc2Format, level.gpuMipLevel, out, &size) &&
                  size == etc2Size;
            if (hit) {
                cache.SaveToRamCache(hash, out.data(), size, width, height, etc2Format);
            }
        }
    }

    if (!hit) {
        const size_t decodeSize = paddedWidth * paddedHeight * 4;
        if (decode.size() < decodeSize) {
            decode.resize(decodeSize);
        }
        uint8_t *dpic = decode.data();

        if (fromDxt) {
            // The level's blocks decoded into rows of whole blocks (paddedWidth): the decoder writes each 4x4 block at
            // the stride it is given, etcpak reads them at the stride it is given. With the level's own width (no
            // multiple of 4: the mips below 4 pixels, the sizes that are not) the blocks wrapped into the wrong rows
            // and the 1x1 and 2x2 mips were read as garbage.
            const byte *src = static_cast<const byte *>(level.pic);
            const int decodeWidth = static_cast<int>(paddedWidth);
            const int decodeHeight = static_cast<int>(paddedHeight);
            idDxtDecoder decoder;
            if (level.format == FMT_DXT1) {
                decoder.DecompressImageDXT1(src, dpic, decodeWidth, decodeHeight);
            } else if (level.colorFormat == CFM_YCOCG_DXT5) {
                decoder.DecompressYCoCgDXT5(src, dpic, decodeWidth, decodeHeight);
            } else if (level.colorFormat == CFM_NORMAL_DXT5) {
                decoder.DecompressNormalMapDXT5Renormalize(src, dpic, decodeWidth, decodeHeight);
            } else {
                decoder.DecompressImageDXT5(src, dpic, decodeWidth, decodeHeight);
            }
        } else {
            ConvertRawToRgba(level.pic, dpic, level.dataFormat, level.dataType, width, height, level.pixelPitch);
            if (level.usage == TD_SPECULAR) {
                ZeroAlphaChannel(dpic, static_cast<size_t>(width) * height);
            }
            // every byte of the decode buffer is written here, no memset first
            R_PadRgbaToBlocks(dpic, width, height, static_cast<int>(paddedWidth), static_cast<int>(paddedHeight));
        }
        SwapRB_NEON(dpic, paddedWidth * paddedHeight);

        if (out.size() < etc2Size) {
            out.resize(etc2Size);
        }
        // (etcpak's width is the rows' stride, the padded one: it reads the blocks 4 rows at a time)
        if (etc2Format == GL_COMPRESSED_RGB8_ETC2) {
            CompressEtc2Rgb(reinterpret_cast<const uint32_t *>(dpic), reinterpret_cast<uint64_t *>(out.data()),
                            static_cast<uint32_t>(blocks), paddedWidth, true);
        } else {
            CompressEtc2Rgba(reinterpret_cast<const uint32_t *>(dpic), reinterpret_cast<uint64_t *>(out.data()),
                             static_cast<uint32_t>(blocks), paddedWidth, true);
        }
        size = etc2Size;

        if (level.useCache && hash != 0) {
            cache.SaveToRamCache(hash, out.data(), size, width, height, etc2Format);
            cache.SaveToCacheAsync(hash, width, height, etc2Format, level.gpuMipLevel, out.data(), size);
        }
    }

    level.chainData = out.data();
    level.chainSize = size;
    level.chainFormat = etc2Format;
    level.chainHash = hash;
}

// A load whose levels are on the loader's threads (idImage::pendingLoad)
struct idImagePendingLoad {
    idImage *image = nullptr;
    bool bySource = false;
    idBinaryImage *binary = nullptr;                // the file's data the levels point into
    std::vector<idImageLevelUpload> levels;
    std::vector<std::vector<uint8_t>> chains;       // the levels' ETC2
    std::atomic<int> remaining{0};                  // the levels still on the loader's threads
    std::atomic<bool> failed{false};                // by source: a chain of the record is gone
    size_t bytes = 0;                               // what it holds, for idImageLoadBatch
    idImageSourceHeader header;                     // by source: the record
    uint64_t startUs = 0;

    ~idImagePendingLoad() {
        delete binary;
    }
};

// The loader's threads: one fewer than the cores, at most 4 (2 in a 32 bit process, each keeps a scratch of its
// biggest level until it idles: 16 MB for 2048x2048)
class idImageLoadPool {
public:
    static idImageLoadPool &Get() {
        static idImageLoadPool *pool = new idImageLoadPool();    // (never destroyed, see above)
        return *pool;
    }

    void Submit(idImagePendingLoad *load) {
        {
            std::lock_guard<std::mutex> lock(mutex);
            for (int i = 0; i < static_cast<int>(load->levels.size()); i++) {
                if (R_LevelNeedsWork(load->levels[i])) {
                    tasks.push_back({load, i});
                }
            }
        }
        taskCv.notify_all();
    }

    void Wait(const idImagePendingLoad *load) {
        std::unique_lock<std::mutex> lock(mutex);
        doneCv.wait(lock, [load]() { return load->remaining.load(std::memory_order_acquire) == 0; });
    }

    // until 'done' is true, checked under the lock after each level the threads finish
    template<typename Done>
    void WaitUntil(Done done) {
        std::unique_lock<std::mutex> lock(mutex);
        doneCv.wait(lock, done);
    }

private:
    idImageLoadPool() {
        unsigned cores = std::thread::hardware_concurrency();
        if (cores == 0) {
            cores = 4;
        }
#if defined( ID_LOW_MEMORY )
        const unsigned maxThreads = 2;
#else
        const unsigned maxThreads = 4;
#endif
        const unsigned count = std::max(1u, std::min(maxThreads, cores - 1));
        for (unsigned i = 0; i < count; i++) {
            std::thread thread(&idImageLoadPool::Worker, this);
            pthread_setname_np(thread.native_handle(), "ImageLoader");
            thread.detach();
        }
    }

    void Worker() {
        std::vector<uint8_t> decode;    // this thread's scratch
        std::unique_lock<std::mutex> lock(mutex);
        for (;;) {
            if (tasks.empty() &&
                !taskCv.wait_for(lock, std::chrono::seconds(2), [this]() { return !tasks.empty(); })) {
                // idle: the scratch back, then asleep until there is work
                std::vector<uint8_t>().swap(decode);
                taskCv.wait(lock, [this]() { return !tasks.empty(); });
            }
            const task_t task = tasks.front();
            tasks.pop_front();
            lock.unlock();

            idImagePendingLoad *load = task.load;
            idImageLevelUpload &level = load->levels[task.level];
            if (level.work != LEVEL_SOURCE_CHAIN || !load->failed.load(std::memory_order_relaxed)) {
                R_TranscodeLevel(level, decode, load->chains[task.level]);
                if (level.failed) {
                    load->failed.store(true, std::memory_order_relaxed);
                }
            }

            lock.lock();
            // (under the lock, as the waiters check it: no wakeup is lost)
            if (load->remaining.fetch_sub(1, std::memory_order_acq_rel) == 1) {
                doneCv.notify_all();
            }
        }
    }

    struct task_t {
        idImagePendingLoad *load;
        int level;
    };
    std::mutex mutex;
    std::condition_variable taskCv;
    std::condition_variable doneCv;
    std::deque<task_t> tasks;
};

// idImageLoadBatch's ActuallyLoadImage: the load of that image is left to the batch (the GL thread's). Only that
// image's: a frame of the load screen drawn meanwhile (the binarize pacifier) may load another, finished at once.
static idImage *s_queueFor = nullptr;
static idImagePendingLoad *s_queuedLoad = nullptr;

/*
========================
idImage::QueueLevelUploads

ActuallyLoadImage's levels, the texture allocated: their work on the loader's threads, the uploads after it.
========================
*/
void idImage::QueueLevelUploads(idBinaryImage *binary, int mipmapsToSkip) {
    idImagePendingLoad *load = new idImagePendingLoad;
    load->image = this;
    load->binary = binary;
    for (int i = 0; i < binary->NumImages(); i++) {
        if (i < mipmapsToSkip) {
            continue;
        }
        const bimageImage_t &img = binary->GetImageHeader(i);
        if (img.level < mipmapsToSkip) {
            continue;    // (SubImageUpload's own test)
        }
        idImageLevelUpload level;
        DescribeLevelUpload(level, img.level - mipmapsToSkip, 0, 0, img.destZ, img.width, img.height,
                            binary->GetImageData(i), 0);
        load->bytes += static_cast<size_t>(img.dataSize);
        if (R_LevelNeedsWork(level)) {
            load->bytes += static_cast<size_t>(img.dataSize) * 2;    // its chain (RGBA ETC2 of DXT1 is twice the size)
        }
        load->levels.push_back(level);
    }
    RunLoad(load);
}

/*
========================
idImage::RunLoad
========================
*/
void idImage::RunLoad(idImagePendingLoad *load) {
    int work = 0;
    for (const idImageLevelUpload &level : load->levels) {
        if (R_LevelNeedsWork(level)) {
            work++;
        }
    }
    load->chains.resize(load->levels.size());
    load->remaining.store(work, std::memory_order_release);
    pendingLoad = load;

    if (work > 0) {
        idImageLoadPool::Get().Submit(load);
        if (s_queueFor == this && s_queuedLoad == nullptr) {
            s_queuedLoad = load;    // idImageLoadBatch finishes it
            return;
        }
    }
    FinishPendingLoad();
}

/*
========================
idImage::FinishPendingLoad
========================
*/
void idImage::FinishPendingLoad() {
    idImagePendingLoad *load = pendingLoad;
    if (load == nullptr) {
        return;
    }
    pendingLoad = nullptr;
    idImageLoadPool::Get().Wait(load);

    if (load->bySource) {
        const bool taken = !load->failed.load(std::memory_order_acquire) && FinishBySource(*load);
        delete load;
        if (!taken) {
            // a chain of the record is gone (evicted, the cache emptied) or the record no longer fits the image:
            // the load from the file, which records it again
            idImage *const queueFor = s_queueFor;
            s_queueFor = nullptr;
            skipSourceOnce = true;
            ActuallyLoadImage(false);
            s_queueFor = queueFor;
        }
        return;
    }

    {
        std::lock_guard<std::mutex> lock(imageMutex);
        for (const idImageLevelUpload &level : load->levels) {
            CommitLevelUpload(level);
        }
    }
    EndSourceRecord();
    delete load;
}

/*
========================
idImage::CancelPendingLoad
========================
*/
void idImage::CancelPendingLoad() {
    idImagePendingLoad *load = pendingLoad;
    if (load == nullptr) {
        return;
    }
    pendingLoad = nullptr;
    idImageLoadPool::Get().Wait(load);    // (its levels point into it)
    delete load;
    delete sourceRecorder;
    sourceRecorder = nullptr;
    sourceKey = 0;
}

/*
========================
idImageLoadBatch
========================
*/
void idImageLoadBatch::Load(idImage *image) {
#if defined( ID_LOW_MEMORY )
    static const size_t MAX_BYTES = 24 * 1024 * 1024;    // (a 32 bit process: its address space)
#else
    static const size_t MAX_BYTES = 128 * 1024 * 1024;
#endif
    static const int MAX_LOADS = 32;

    // room: the loads in flight hold their files' data and their chains
    while (inFlight.Num() > 0 && (inFlightBytes >= MAX_BYTES || inFlight.Num() >= MAX_LOADS)) {
        FinishDone(true);
    }

    s_queueFor = image;
    s_queuedLoad = nullptr;
    image->ActuallyLoadImage(false);
    s_queueFor = nullptr;
    idImagePendingLoad *load = s_queuedLoad;
    s_queuedLoad = nullptr;
    if (load != nullptr && image->pendingLoad == load) {
        inFlight_t entry;
        entry.image = image;
        entry.bytes = load->bytes;
        inFlight.Append(entry);
        inFlightBytes += load->bytes;
    }

    FinishDone(false);
}

void idImageLoadBatch::FinishDone(bool waitForOne) {
    if (waitForOne && inFlight.Num() > 0) {
        idImageLoadPool::Get().WaitUntil([this]() {
            for (int i = 0; i < inFlight.Num(); i++) {
                const idImagePendingLoad *load = inFlight[i].image->pendingLoad;
                if (load == nullptr || load->remaining.load(std::memory_order_acquire) == 0) {
                    return true;
                }
            }
            return false;
        });
    }

    for (int i = 0; i < inFlight.Num();) {
        idImage *image = inFlight[i].image;
        const idImagePendingLoad *load = image->pendingLoad;
        if (load != nullptr && load->remaining.load(std::memory_order_acquire) != 0) {
            i++;
            continue;
        }
        inFlightBytes -= (inFlight[i].bytes < inFlightBytes) ? inFlight[i].bytes : inFlightBytes;
        inFlight.RemoveIndexFast(i);
        // (none when it was finished meanwhile: bound by a frame of the load screen)
        image->FinishPendingLoad();
    }
}

void idImageLoadBatch::Finish() {
    while (inFlight.Num() > 0) {
        FinishDone(true);
    }
}
#endif

/*
========================
idImage::SubImageUpload
========================
*/

void idImage::SubImageUpload(int mipLevel, int mipLevelToSkip, int x, int y, int z,
                             int width, int height, const void *pic, int pixelPitch) {
    if (mipLevel < mipLevelToSkip) {
        return;
    }

    assert(x >= 0 && y >= 0 && mipLevel >= 0 && width >= 0 && height >= 0 &&
           mipLevel < opts.numLevels);
    std::lock_guard<std::mutex> lock(imageMutex);
    idImageLevelUpload level;
    DescribeLevelUpload(level, mipLevel - mipLevelToSkip, x, y, z, width, height, pic, pixelPitch);
#if ANDROID
    if (R_LevelNeedsWork(level)) {
        // all of it on this thread, in the shared buffers (imageMutex)
        R_TranscodeLevel(level, s_decodeBuffer, s_etc2Buffer);
    }
#endif
    CommitLevelUpload(level);
}

#if ANDROID
/*
========================
idImage::UploadBySource

ETC2 by source (see above): the record of an earlier load of the generated file ActuallyLoadImage would read
(and the one it tries without the extension), its chains from the texture cache on the loader's threads, the image
allocated and uploaded as that load did (FinishBySource). False: nothing changed but sourceKey, under which the load
records its uploads.
========================
*/
bool idImage::UploadBySource(const char *generatedName) {
    sourceKey = 0;
    const bool skipSource = skipSourceOnce;
    skipSourceOnce = false;

    if (!R_TextureCacheEnabled() || cvarSystem->GetCVarBool("fs_buildresources") ||
        !idStr::Icmp(GetName(), "_doomClassic") || lazyRenderTarget || opts.isRenderTarget) {
        return false;
    }

    const uint64_t startUs = Sys_Microseconds();

    idStr fileName;
    idBinaryImage::GetGeneratedFileName(fileName, generatedName);
    idStr stamp = fileSystem->GetFileSourceStamp(fileName);
    idStr stripped = generatedName;
    stripped.Replace(".jpg", "");
    stripped.Replace(".png", "");
    if (stripped.Cmp(generatedName) != 0) {
        idStr strippedFile;
        idBinaryImage::GetGeneratedFileName(strippedFile, stripped);
        const idStr strippedStamp = fileSystem->GetFileSourceStamp(strippedFile);
        if (stamp.IsEmpty() && strippedStamp.IsEmpty()) {
            return false;
        }
        stamp += "|";
        stamp += strippedStamp;
        fileName += "|";
        fileName += strippedFile;
    } else if (stamp.IsEmpty()) {
        return false;
    }

    struct {
        uint32_t version;
        int32_t usage, cubeFiles, textureType, format, colorFormat, compression, production;
        int64_t sourceFileTime;
    } params;
    memset(&params, 0, sizeof(params));
    params.version = ETC2_SOURCE_VERSION;
    params.usage = usage;
    params.cubeFiles = cubeFiles;
    params.textureType = opts.textureType;
    params.format = opts.format;
    params.colorFormat = opts.colorFormat;
    params.compression = glConfig.textureCompressionAvailable ? 1 : 0;
    params.production = fileSystem->InProductionMode() ? 1 : 0;
    params.sourceFileTime = static_cast<int64_t>(sourceFileTime);

    std::string keyData(stamp.c_str());
    keyData += '\0';
    keyData += fileName.c_str();
    keyData.append(reinterpret_cast<const char *>(&params), sizeof(params));
    uint64_t key = FNV1a_Hash(keyData.data(), keyData.size());
    if (key == 0) {
        key = 1;
    }
    sourceKey = key;    // (no record: the load records its uploads under it)
    if (skipSource) {
        return false;    // (the record's chains were gone: the load from the file records it again)
    }

    std::vector<uint8_t> data;
    if (!idTextureCache::Instance().TryGetSourceRecord(key, data) || data.size() < sizeof(idImageSourceHeader)) {
        return false;
    }
    idImageSourceHeader header;
    memcpy(&header, data.data(), sizeof(header));
    if (header.version != ETC2_SOURCE_VERSION || header.count == 0 || header.count > 16 * 6 ||
        data.size() != sizeof(header) + header.count * sizeof(idImageSourceLevel) ||
        (header.textureType != TT_2D && header.textureType != TT_CUBIC) ||
        header.width <= 0 || header.height <= 0 || header.numLevels <= 0) {
        return false;
    }
    std::vector<idImageSourceLevel> levels(header.count);
    memcpy(levels.data(), data.data() + sizeof(header), header.count * sizeof(idImageSourceLevel));

    // the chains on the loader's threads, the image allocated and uploaded after them (FinishBySource): nothing
    // changes when one is gone
    idImagePendingLoad *load = new idImagePendingLoad;
    load->image = this;
    load->bySource = true;
    load->header = header;
    load->startUs = startUs;
    load->levels.resize(header.count);
    for (uint32_t i = 0; i < header.count; i++) {
        const idImageSourceLevel &source = levels[i];
        idImageLevelUpload &level = load->levels[i];
        level.work = LEVEL_SOURCE_CHAIN;
        if (header.textureType == TT_CUBIC) {
            level.target = GL_TEXTURE_CUBE_MAP;
            level.uploadTarget = GL_TEXTURE_CUBE_MAP_POSITIVE_X + source.z;
        }
        level.gpuMipLevel = source.gpuMipLevel;
        level.x = source.x;
        level.y = source.y;
        level.z = source.z;
        level.width = source.width;
        level.height = source.height;
        level.chainFormat = static_cast<GLenum>(source.format);
        level.sourceHash = source.hash;
        level.sourceSize = source.size;
        load->bytes += source.size;
    }
    RunLoad(load);
    return true;
}

/*
========================
idImage::FinishBySource

The chains of the record read (the loader's threads): the image allocated and uploaded as the recorded load did.
False: opts as they were, the load from the file follows.
========================
*/
bool idImage::FinishBySource(idImagePendingLoad &load) {
    const idImageSourceHeader &header = load.header;

    // as the binary file's header puts them into opts (ActuallyLoadImage)
    const idImageOpts savedOpts = opts;
    opts.format = static_cast<textureFormat_t>(header.format);
    opts.width = header.width;
    opts.height = header.height;
    opts.numLevels = header.numLevels;
    opts.colorFormat = static_cast<textureColor_t>(header.colorFormat);
    opts.textureType = static_cast<textureType_t>(header.textureType);
    if (MipLevelsToSkip() != header.mipSkip) {
        opts = savedOpts;
        return false;
    }

    AllocImage();
    if (internalFormat != header.internalFormat) {
        opts = savedOpts;
        return false;    // (the load allocates it again)
    }

    {
        std::lock_guard<std::mutex> lock(imageMutex);
        for (const idImageLevelUpload &level : load.levels) {
            CommitLevelUpload(level);
        }
    }

    actuallyloaded = true;
    binaryFileTime = static_cast<ID_TIME_T>(header.binaryFileTime);
    sourceKey = 0;
    s_sourceTaken++;
    s_sourceTakenUs += Sys_Microseconds() - load.startUs;
    return true;
}

/*
========================
idImage::BeginSourceRecord / EndSourceRecord
========================
*/
void idImage::BeginSourceRecord() {
    delete sourceRecorder;
    sourceRecorder = (sourceKey != 0) ? new idImageSourceRecorder : nullptr;
}

void idImage::EndSourceRecord() {
    idImageSourceRecorder *recorder = sourceRecorder;
    const uint64_t key = sourceKey;
    sourceRecorder = nullptr;
    sourceKey = 0;
    if (recorder == nullptr) {
        return;
    }
    if (recorder->complete && !recorder->levels.empty() && recorder->levels.size() <= 16 * 6 && key != 0 &&
        (opts.textureType == TT_2D || opts.textureType == TT_CUBIC)) {
        idImageSourceHeader header;
        memset(&header, 0, sizeof(header));
        header.version = ETC2_SOURCE_VERSION;
        header.format = opts.format;
        header.colorFormat = opts.colorFormat;
        header.width = opts.width;
        header.height = opts.height;
        header.numLevels = opts.numLevels;
        header.textureType = opts.textureType;
        header.mipSkip = MipLevelsToSkip();
        header.internalFormat = internalFormat;
        header.count = static_cast<uint32_t>(recorder->levels.size());
        header.binaryFileTime = static_cast<int64_t>(binaryFileTime);
        std::vector<uint8_t> data(sizeof(header) + recorder->levels.size() * sizeof(idImageSourceLevel));
        memcpy(data.data(), &header, sizeof(header));
        memcpy(data.data() + sizeof(header), recorder->levels.data(), recorder->levels.size() * sizeof(idImageSourceLevel));
        idTextureCache::Instance().SaveSourceRecordAsync(key, data.data(), data.size());
        s_sourceRecorded++;
    }
    delete recorder;
}
#endif

/*
========================
idImage::SetSamplerState
========================
*/
void idImage::SetSamplerState(textureFilter_t tf, textureRepeat_t tr) {
    if (tf == filter && tr == repeat) {
        return;
    }
    filter = tf;
    repeat = tr;
    if (!glConfig.directStateAccess) {
        R_DirectBindTexture((opts.textureType == TT_CUBIC) ? GL_TEXTURE_CUBE_MAP : GL_TEXTURE_2D, texnum);
    }
    SetTexParameters();

}

/*
========================
idImage::SetPixel
========================
*/
void idImage::SetPixel(int mipLevel, int x, int y, const void *data, int dataSize) {
    SubImageUpload(mipLevel, 0, x, y, 0, 1, 1, data, 0);
}

/*
========================
idImage::SetTexParameters
========================
*/

void idImage::SetTexParametersLegacy() {
    int target = GL_TEXTURE_2D;
    switch (opts.textureType) {
        case TT_2D:
            target = GL_TEXTURE_2D;
            break;
        case TT_CUBIC:
            target = GL_TEXTURE_CUBE_MAP;
            break;
        case TT_2D_ARRAY:
            target = GL_TEXTURE_2D_ARRAY;
            break;
        case TT_2D_MULTISAMPLE:
#if defined(ANDROID)
            // a plain 2D texture that is sampled after the resolve, see R_MultisampleTextureTarget:
            // without the filter of its image it would wait for mip levels it never gets
            target = GL_TEXTURE_2D;
            break;
#else
            return;
#endif
        default:
            idLib::FatalError("%s: bad texture type %d", GetName(), opts.textureType);
            return;
    }
    if (opts.colorFormat == CFM_GREEN_ALPHA) {
        glTexParameteri(target, GL_TEXTURE_SWIZZLE_R, GL_ONE);
        glTexParameteri(target, GL_TEXTURE_SWIZZLE_G, GL_ONE);
        glTexParameteri(target, GL_TEXTURE_SWIZZLE_B, GL_ONE);
        glTexParameteri(target, GL_TEXTURE_SWIZZLE_A, GL_GREEN);
    } else if (opts.format == FMT_LUM8) {
        glTexParameteri(target, GL_TEXTURE_SWIZZLE_R, GL_RED);
        glTexParameteri(target, GL_TEXTURE_SWIZZLE_G, GL_RED);
        glTexParameteri(target, GL_TEXTURE_SWIZZLE_B, GL_RED);
        glTexParameteri(target, GL_TEXTURE_SWIZZLE_A, GL_ONE);
    } else if (opts.format == FMT_L8A8) {
        glTexParameteri(target, GL_TEXTURE_SWIZZLE_R, GL_RED);
        glTexParameteri(target, GL_TEXTURE_SWIZZLE_G, GL_RED);
        glTexParameteri(target, GL_TEXTURE_SWIZZLE_B, GL_RED);
        glTexParameteri(target, GL_TEXTURE_SWIZZLE_A, GL_GREEN);
    } else if (opts.format == FMT_ALPHA) {
        glTexParameteri(target, GL_TEXTURE_SWIZZLE_R, GL_ONE);
        glTexParameteri(target, GL_TEXTURE_SWIZZLE_G, GL_ONE);
        glTexParameteri(target, GL_TEXTURE_SWIZZLE_B, GL_ONE);
        glTexParameteri(target, GL_TEXTURE_SWIZZLE_A, GL_RED);
    } else if (opts.format == FMT_INT8) {
        glTexParameteri(target, GL_TEXTURE_SWIZZLE_R, GL_RED);
        glTexParameteri(target, GL_TEXTURE_SWIZZLE_G, GL_RED);
        glTexParameteri(target, GL_TEXTURE_SWIZZLE_B, GL_RED);
        glTexParameteri(target, GL_TEXTURE_SWIZZLE_A, GL_RED);
    } else {
        glTexParameteri(target, GL_TEXTURE_SWIZZLE_R, GL_RED);
        glTexParameteri(target, GL_TEXTURE_SWIZZLE_G, GL_GREEN);
        glTexParameteri(target, GL_TEXTURE_SWIZZLE_B, GL_BLUE);
        glTexParameteri(target, GL_TEXTURE_SWIZZLE_A, GL_ALPHA);
    }

	switch (filter)
	{
	case TF_DEFAULT:
		if (r_useTrilinearFiltering.GetBool())
		{
			glTexParameterf(target, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
		}
		else
		{
			glTexParameterf(target, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_NEAREST);
		}
			glTexParameterf(target, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
		break;
	case TF_LINEAR:
		glTexParameterf(target, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
		glTexParameterf(target, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
		break;
	case TF_NEAREST:
	case TF_NEAREST_MIPMAP:
		glTexParameterf(target, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
		glTexParameterf(target, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
		break;
	default:
		common->FatalError("%s: bad texture filter %d", GetName(), filter);
	}

    if (glConfig.anisotropicFilterAvailable) {

        if (filter == TF_DEFAULT) {
            int aniso = r_maxAnisotropicFiltering.GetInteger();
            if (aniso > glConfig.maxTextureAnisotropy) {
                aniso = glConfig.maxTextureAnisotropy;
            }
            if (aniso < 0) {
                aniso = 0;
            }
            glTexParameterf(target, GL_TEXTURE_MAX_ANISOTROPY_EXT, aniso);
        } else {
            glTexParameterf(target, GL_TEXTURE_MAX_ANISOTROPY_EXT, 1);
        }
    }


    /*
    if( glConfig.textureLODBiasAvailable && ( usage != TD_FONT ) )
    {

        glTexParameterf( target, GL_TEXTURE_LOD_BIAS_EXT, 0.5 ); //r_lodBias.GetFloat() );
    }
    */
    switch (repeat) {
        case TR_REPEAT:
            glTexParameterf(target, GL_TEXTURE_WRAP_S, GL_REPEAT);
            glTexParameterf(target, GL_TEXTURE_WRAP_T, GL_REPEAT);
            break;
        case TR_CLAMP_TO_ZERO: {
#ifndef ANDROID
            float color[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
        glTexParameterfv(target, GL_TEXTURE_BORDER_COLOR, color);
        glTexParameterf(target, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_BORDER);
        glTexParameterf(target, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_BORDER);
#else
            glTexParameterf(target, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameterf(target, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
#endif
        }
            break;
        case TR_CLAMP_TO_ZERO_ALPHA: {
#ifndef ANDROID
            float color[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
        glTexParameterfv(target, GL_TEXTURE_BORDER_COLOR, color);
        glTexParameterf(target, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_BORDER);
        glTexParameterf(target, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_BORDER);
#else
            glTexParameterf(target, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameterf(target, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
#endif
        }
            break;
        case TR_CLAMP:
            glTexParameterf(target, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameterf(target, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            break;
        default:
            common->FatalError("%s: bad texture repeat %d", GetName(), repeat);
    }


    if (opts.format == FMT_SHADOW_ARRAY) {

#ifndef ANDROID
        glTexParameteri(target, GL_TEXTURE_COMPARE_MODE, GL_COMPARE_R_TO_TEXTURE);
#else
        glTexParameteri(target, GL_TEXTURE_COMPARE_MODE, GL_COMPARE_REF_TO_TEXTURE);
#endif
        glTexParameteri(target, GL_TEXTURE_COMPARE_FUNC, GL_LEQUAL);
    }
}

void idImage::SetTextureParameters() {
    if (opts.textureType == TT_2D_MULTISAMPLE) {
        return;
    }
#ifndef ANDROID


    if (opts.colorFormat == CFM_GREEN_ALPHA) {
        glTextureParameteri(texnum, GL_TEXTURE_SWIZZLE_R, GL_ONE);
        glTextureParameteri(texnum, GL_TEXTURE_SWIZZLE_G, GL_ONE);
        glTextureParameteri(texnum, GL_TEXTURE_SWIZZLE_B, GL_ONE);
        glTextureParameteri(texnum, GL_TEXTURE_SWIZZLE_A, GL_GREEN);
    }
    else {
        switch (opts.format) {
        case FMT_ALPHA:
            glTextureParameteri(texnum, GL_TEXTURE_SWIZZLE_R, GL_ONE);
            glTextureParameteri(texnum, GL_TEXTURE_SWIZZLE_G, GL_ONE);
            glTextureParameteri(texnum, GL_TEXTURE_SWIZZLE_B, GL_ONE);
            glTextureParameteri(texnum, GL_TEXTURE_SWIZZLE_A, GL_RED);
            break;
        case FMT_L8A8:
            glTextureParameteri(texnum, GL_TEXTURE_SWIZZLE_R, GL_RED);
            glTextureParameteri(texnum, GL_TEXTURE_SWIZZLE_G, GL_RED);
            glTextureParameteri(texnum, GL_TEXTURE_SWIZZLE_B, GL_RED);
            glTextureParameteri(texnum, GL_TEXTURE_SWIZZLE_A, GL_GREEN);
            break;
        case FMT_LUM8:
            glTextureParameteri(texnum, GL_TEXTURE_SWIZZLE_R, GL_RED);
            glTextureParameteri(texnum, GL_TEXTURE_SWIZZLE_G, GL_RED);
            glTextureParameteri(texnum, GL_TEXTURE_SWIZZLE_B, GL_RED);
            glTextureParameteri(texnum, GL_TEXTURE_SWIZZLE_A, GL_ONE);
            break;
        case FMT_INT8:
            glTextureParameteri(texnum, GL_TEXTURE_SWIZZLE_R, GL_RED);
            glTextureParameteri(texnum, GL_TEXTURE_SWIZZLE_G, GL_RED);
            glTextureParameteri(texnum, GL_TEXTURE_SWIZZLE_B, GL_RED);
            glTextureParameteri(texnum, GL_TEXTURE_SWIZZLE_A, GL_RED);
            break;
        default:
            glTextureParameteri(texnum, GL_TEXTURE_SWIZZLE_R, GL_RED);
            glTextureParameteri(texnum, GL_TEXTURE_SWIZZLE_G, GL_GREEN);
            glTextureParameteri(texnum, GL_TEXTURE_SWIZZLE_B, GL_BLUE);
            glTextureParameteri(texnum, GL_TEXTURE_SWIZZLE_A, GL_ALPHA);
        }
    }

    switch (filter)
    {
    case TF_DEFAULT:
        if (r_useTrilinearFiltering.GetBool())
        {
            glTextureParameterf(texnum, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
        }
        else
        {
            glTextureParameterf(texnum, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_NEAREST);
        }
        glTextureParameterf(texnum, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        break;
    case TF_LINEAR:
        glTextureParameterf(texnum, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTextureParameterf(texnum, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        break;
    case TF_NEAREST:
    case TF_NEAREST_MIPMAP:
        glTextureParameterf(texnum, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTextureParameterf(texnum, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        break;
    default:
        common->FatalError("%s: bad texture filter %d", GetName(), filter);
    }
#else
/*
========================
 SWIZZLE SETUP
========================
GLES 3.0+ supports swizzle.
We emulate legacy formats (L8A8, ALPHA, LUM, INT) using RGBA swizzle.
*/
    if (opts.colorFormat == CFM_GREEN_ALPHA) {
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_R, GL_ONE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_G, GL_ONE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_B, GL_ONE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_A, GL_GREEN);
    } else {
        switch (opts.format) {
            case FMT_ALPHA:
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_R, GL_ONE);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_G, GL_ONE);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_B, GL_ONE);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_A, GL_RED);
                break;

            case FMT_L8A8:
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_R, GL_RED);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_G, GL_RED);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_B, GL_RED);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_A, GL_GREEN);
                break;

            case FMT_LUM8:
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_R, GL_RED);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_G, GL_RED);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_B, GL_RED);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_A, GL_ONE);
                break;

            case FMT_INT8:
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_R, GL_RED);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_G, GL_RED);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_B, GL_RED);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_A, GL_RED);
                break;

            default:
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_R, GL_RED);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_G, GL_GREEN);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_B, GL_BLUE);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_A, GL_ALPHA);
                break;
        }
    }

/*
========================
 FILTERING SETUP
========================
GLES only supports glTexParameteri (no DSA, no glTextureParameterf)
*/
    switch (filter) {
        case TF_DEFAULT:
            if (r_useTrilinearFiltering.GetBool()) {
                glTexParameteri(GL_TEXTURE_2D,
                                GL_TEXTURE_MIN_FILTER,
                                GL_LINEAR_MIPMAP_LINEAR);
            } else {
                glTexParameteri(GL_TEXTURE_2D,
                                GL_TEXTURE_MIN_FILTER,
                                GL_LINEAR_MIPMAP_NEAREST);
            }

            glTexParameteri(GL_TEXTURE_2D,
                            GL_TEXTURE_MAG_FILTER,
                            GL_LINEAR);
            break;

        case TF_LINEAR:
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            break;

        case TF_NEAREST:
        case TF_NEAREST_MIPMAP:
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            break;

        default:
            common->FatalError("%s: bad texture filter %d", GetName(), filter);
            break;
    }
#endif
    if (glConfig.anisotropicFilterAvailable) {

#ifndef ANDROID
        if (filter == TF_DEFAULT)
        {
            int aniso = r_maxAnisotropicFiltering.GetInteger();
            if (aniso > glConfig.maxTextureAnisotropy)
            {
                aniso = glConfig.maxTextureAnisotropy;
            }
            if (aniso < 0)
            {
                aniso = 0;
            }
            glTextureParameterf(texnum, (glConfig.glVersion > 4.5) ? GL_TEXTURE_MAX_ANISOTROPY : GL_TEXTURE_MAX_ANISOTROPY_EXT, aniso);
        }
        else
        {
            glTextureParameterf(texnum, (glConfig.glVersion > 4.5) ? GL_TEXTURE_MAX_ANISOTROPY : GL_TEXTURE_MAX_ANISOTROPY_EXT, 1);
        }
#else
        if (glConfig.anisotropicFilterAvailable) {
            const GLenum ANISO_ENUM = GL_TEXTURE_MAX_ANISOTROPY_EXT;
            if (filter == TF_DEFAULT) {
                int aniso = r_maxAnisotropicFiltering.GetInteger();

                if (aniso > glConfig.maxTextureAnisotropy) {
                    aniso = glConfig.maxTextureAnisotropy;
                }

                if (aniso < 1) {
                    aniso = 1;
                }

                glTexParameterf(GL_TEXTURE_2D, ANISO_ENUM, (GLfloat) aniso);
            } else {
                glTexParameterf(GL_TEXTURE_2D, ANISO_ENUM, 1.0f);
            }
        }
#endif
    }
    /*
    if( glConfig.textureLODBiasAvailable && ( usage != TD_FONT ) )
    {
        glTextureParameterf( texnum, (glConfig.glVersion == 4.6) ? GL_TEXTURE_LOD_BIAS : GL_TEXTURE_LOD_BIAS_EXT, r_lodBias.GetFloat() );
    }
    */
#ifndef ANDROID
    switch (repeat)
    {
    case TR_REPEAT:
        glTextureParameterf(texnum, GL_TEXTURE_WRAP_S, GL_REPEAT);
        glTextureParameterf(texnum, GL_TEXTURE_WRAP_T, GL_REPEAT);
        break;
    case TR_CLAMP_TO_ZERO:
    {
        float color[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
        glTextureParameterfv(texnum, GL_TEXTURE_BORDER_COLOR, color);
        glTextureParameterf(texnum, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_BORDER);
        glTextureParameterf(texnum, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_BORDER);
    }
    break;
    case TR_CLAMP_TO_ZERO_ALPHA:
    {
        float color[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
        glTextureParameterfv(texnum, GL_TEXTURE_BORDER_COLOR, color);
        glTextureParameterf(texnum, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_BORDER);
        glTextureParameterf(texnum, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_BORDER);
    }
    break;
    case TR_CLAMP:
        glTextureParameterf(texnum, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTextureParameterf(texnum, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        break;
    default:
        common->FatalError("%s: bad texture repeat %d", GetName(), repeat);
    }
    if (opts.format == FMT_SHADOW_ARRAY)
    {
        glTextureParameteri(texnum, GL_TEXTURE_COMPARE_MODE, GL_COMPARE_R_TO_TEXTURE);
        glTextureParameteri(texnum, GL_TEXTURE_COMPARE_FUNC, GL_LEQUAL);
    }
#else
/*
========================
 WRAP / CLAMP
========================
NOTE:
GLES does NOT support:
- GL_CLAMP_TO_BORDER
- GL_TEXTURE_BORDER_COLOR

So we emulate via CLAMP_TO_EDGE
*/

    switch (repeat) {
        case TR_REPEAT:
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
            break;

        case TR_CLAMP_TO_ZERO:
        case TR_CLAMP_TO_ZERO_ALPHA:
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            break;

        case TR_CLAMP:
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            break;

        default:
            common->FatalError("%s: bad texture repeat %d", GetName(), repeat);
            break;
    }

/*
========================
 SHADOW MAP COMPARE
========================
GLES 3.0+ supports shadow samplers
*/

    if (opts.format == FMT_SHADOW_ARRAY) {
        glTexParameteri(GL_TEXTURE_2D,
                        GL_TEXTURE_COMPARE_MODE,
                        GL_COMPARE_REF_TO_TEXTURE);

        glTexParameteri(GL_TEXTURE_2D,
                        GL_TEXTURE_COMPARE_FUNC,
                        GL_LEQUAL);
    }
#endif
}


void idImage::SetTexParameters() {
#ifndef ANDROID
    if (!glConfig.directStateAccess) {
        SetTexParametersLegacy();
    }
    else {
        SetTextureParameters();
    }
#else
    SetTexParametersLegacy();
#endif
}

/*
========================
idImage::AllocImage

Every image will pass through this function. Allocates all the necessary MipMap levels for the
Image, but doesn't put anything in them.

This should not be done during normal game-play, if you can avoid it.
========================
*/
#if ANDROID
/*
====================
R_SingleChannelFloatTarget

The single channel float format the context renders into, asked once: GL_R32F with OpenGL ES 3.2 or
EXT_color_buffer_float, GL_R16F with EXT_color_buffer_half_float alone, 0 with neither. The extensions are looked
up in the context's list too: under ANGLE glad's flags have been seen missing for extensions the context lists.
====================
*/
static bool R_ContextListsExtension( const char* name )
{
    GLint count = 0;
    glGetIntegerv( GL_NUM_EXTENSIONS, &count );
    for( GLint i = 0; i < count; i++ )
    {
        const char* extension = reinterpret_cast<const char*>( glGetStringi( GL_EXTENSIONS, i ) );
        if( extension != NULL && strcmp( extension, name ) == 0 )
        {
            return true;
        }
    }
    return false;
}

static GLenum R_SingleChannelFloatTarget()
{
    static GLenum format = GL_NONE;
    static bool known = false;
    if( !known )
    {
        known = true;
        GLint major = 0, minor = 0;
        glGetIntegerv( GL_MAJOR_VERSION, &major );
        glGetIntegerv( GL_MINOR_VERSION, &minor );
        if( major > 3 || ( major == 3 && minor >= 2 ) || GLAD_GL_EXT_color_buffer_float || R_ContextListsExtension( "GL_EXT_color_buffer_float" ) )
        {
            format = GL_R32F;
        }
        else if( GLAD_GL_EXT_color_buffer_half_float || R_ContextListsExtension( "GL_EXT_color_buffer_half_float" ) )
        {
            format = GL_R16F;
        }
        common->Printf( "hierarchical depth buffer: %s\n", format == GL_R32F ? "R32F" : format == GL_R16F ? "R16F" : "R8, the context renders into no float target" );
    }
    return format;
}
#endif

void idImage::AllocImage() {
    PurgeImage();
    std::lock_guard<std::mutex> lock(imageMutex);
#if ANDROID
    const bool forcedEtc2 = IsForcedEtc2Format(opts.format, usage, opts.isRenderTarget, cubeFiles);
    const bool isSrgb = true;
#else
    const bool forcedEtc2 = false;
    const bool isSrgb = false;
    (void)isSrgb;
#endif

    switch (opts.format) {
        case FMT_RGBA8:
#ifndef ANDROID
            internalFormat = ( glConfig.sRGBFramebufferAvailable && ( sRGB == 1 || sRGB == 3 ) ) ? GL_SRGB8_ALPHA8 : GL_RGBA8;
#else
            internalFormat = forcedEtc2 ? GetEtc2InternalFormat(isSrgb) : GL_RGBA8;
#endif
            dataFormat = GL_RGBA;
            dataType = GL_UNSIGNED_BYTE;
            break;
        case FMT_XRGB8:
#ifndef ANDROID
            internalFormat = ( glConfig.sRGBFramebufferAvailable && ( sRGB == 1 || sRGB == 3 ) ) ? GL_SRGB8 : GL_RGB8;
#else
            internalFormat = forcedEtc2 ? GetEtc2InternalFormat(isSrgb) : GL_RGB8;
#endif
            dataFormat = GL_RGBA;
            dataType = GL_UNSIGNED_BYTE;
            break;
        case FMT_RGB565:
#ifndef ANDROID
            internalFormat = glConfig.directStateAccess ? GL_RGB8 : GL_RGB;
#else
            internalFormat = forcedEtc2 ? GetEtc2InternalFormat(isSrgb) : GL_RGB565;
#endif
            dataFormat = GL_RGB;
            dataType = GL_UNSIGNED_SHORT_5_6_5;
            break;
        case FMT_ALPHA:
#ifndef ANDROID
#if 1
            if( ( glConfig.sRGBFramebufferAvailable && ( sRGB == 1 || sRGB == 3 ) ) )
            {
                internalFormat = glConfig.directStateAccess? GL_SRGB8 : GL_SRGB;
                dataFormat = GL_RED;
            }
            else
#endif
#endif
        {
            internalFormat = GL_R8;
            dataFormat = GL_RED;
        }
            dataType = GL_UNSIGNED_BYTE;
            break;
        case FMT_L8A8:
            internalFormat = GL_RG8;
            dataFormat = GL_RG;
            dataType = GL_UNSIGNED_BYTE;
            break;
        case FMT_R32F:
#if ANDROID
            // _cszBuffer, the hierarchical depth of SSAO / SSGI, keeps the depth buffer's values (AmbientOcclusion_minify):
            // in R8 everything a few units off flattened into 1.0. R32F where the context renders into it, else R16F,
            // else R8 as before
            dataFormat = GL_RED;
            switch( R_SingleChannelFloatTarget() )
            {
                case GL_R32F:
                    internalFormat = GL_R32F;
                    dataType = GL_FLOAT;
                    break;
                case GL_R16F:
                    internalFormat = GL_R16F;
                    dataType = GL_HALF_FLOAT;
                    break;
                default:
                    internalFormat = GL_R8;
                    dataType = GL_UNSIGNED_BYTE;
                    break;
            }
            break;
#endif
        case FMT_LUM8:
        case FMT_INT8:
            internalFormat = GL_R8;
            dataFormat = GL_RED;
            dataType = GL_UNSIGNED_BYTE;
            break;
        case FMT_DXT1:
#ifndef ANDROID
            internalFormat = ( glConfig.sRGBFramebufferAvailable && ( sRGB == 1 || sRGB == 3 ) ) ? GL_COMPRESSED_SRGB_ALPHA_S3TC_DXT1_EXT : GL_COMPRESSED_RGBA_S3TC_DXT1_EXT;
#else
            internalFormat = !glConfig.textureCompressionAvailable
                             ? R_Etc2FormatForDxt(opts.format, usage, opts.colorFormat)
                             : GL_COMPRESSED_RGBA_S3TC_DXT1_EXT;
#endif
            dataFormat = GL_RGBA;
            dataType = GL_UNSIGNED_BYTE;
            break;
        case FMT_DXT5:
#ifndef ANDROID
            internalFormat = ( glConfig.sRGBFramebufferAvailable && ( sRGB == 1 || sRGB == 3 ) && opts.colorFormat != CFM_YCOCG_DXT5 && opts.colorFormat != CFM_NORMAL_DXT5 ) ? GL_COMPRESSED_SRGB_ALPHA_S3TC_DXT5_EXT : GL_COMPRESSED_RGBA_S3TC_DXT5_EXT;
#else
            internalFormat = !glConfig.textureCompressionAvailable
                             ? GL_COMPRESSED_RGBA8_ETC2_EAC
                             : GL_COMPRESSED_RGBA_S3TC_DXT5_EXT;
#endif

            dataFormat = GL_RGBA;
            dataType = GL_UNSIGNED_BYTE;
            break;
        case FMT_DEPTH:
#ifndef ANDROID
            internalFormat = glConfig.directStateAccess? GL_DEPTH_COMPONENT24 : GL_DEPTH_COMPONENT;
#else
            internalFormat = GL_DEPTH_COMPONENT16;
#endif
            dataFormat = GL_DEPTH_COMPONENT;
#ifndef ANDROID
            dataType = GL_UNSIGNED_BYTE;
#else
            dataType = GL_UNSIGNED_SHORT;
#endif
            break;


        case FMT_DEPTH_STENCIL:
            internalFormat = GL_DEPTH24_STENCIL8;
            dataFormat = GL_DEPTH_STENCIL;
            dataType = GL_UNSIGNED_INT_24_8;
            break;


        case FMT_SHADOW_ARRAY:
#ifndef ANDROID
            internalFormat = glConfig.directStateAccess? GL_DEPTH_COMPONENT24 : GL_DEPTH_COMPONENT;
#else
            // r_shadowMapDepth16: half the storage and bandwidth of the shadow maps, see its help
            internalFormat = r_shadowMapDepth16.GetBool() ? GL_DEPTH_COMPONENT16 : GL_DEPTH_COMPONENT24;
#endif
            dataFormat = GL_DEPTH_COMPONENT;
#ifndef ANDROID
            dataType = GL_UNSIGNED_BYTE;
#else
            dataType = ( internalFormat == GL_DEPTH_COMPONENT16 ) ? GL_UNSIGNED_SHORT : GL_UNSIGNED_INT;
#endif
            break;

        case FMT_RGBA32F:
        case FMT_RGBA16F:
            internalFormat = GL_RGB10_A2;
            dataFormat = GL_RGBA;
#ifndef ANDROID
            dataType = GL_UNSIGNED_BYTE;
#else
            dataType = GL_UNSIGNED_INT_2_10_10_10_REV;
#endif
            break;
        case FMT_X16:
            internalFormat = GL_INTENSITY16;
            dataFormat = GL_LUMINANCE;
            dataType = GL_UNSIGNED_SHORT;
            break;
        case FMT_Y16_X16:
            internalFormat = GL_LUMINANCE16_ALPHA16;
            dataFormat = GL_LUMINANCE_ALPHA;
            dataType = GL_UNSIGNED_SHORT;
            break;
        default:
            idLib::Error("Unhandled image format %d in %s\n", opts.format, GetName());
    }

    if (!tr.IsInitialized()) {
        return;
    }

    int numSides;
    int target;
    int uploadTarget;
    switch (opts.textureType) {
        case TT_2D:
            target = uploadTarget = GL_TEXTURE_2D;
            numSides = 1;
            break;
        case TT_CUBIC:
            target = GL_TEXTURE_CUBE_MAP;
            uploadTarget = GL_TEXTURE_CUBE_MAP_POSITIVE_X;
            numSides = 6;
            break;

        case TT_2D_ARRAY:
            target = GL_TEXTURE_2D_ARRAY;
            uploadTarget = GL_TEXTURE_2D_ARRAY;
            // the shadow atlas keeps every side of every light in one layer
            numSides = ( usage == TD_SHADOW_ATLAS ) ? 1 : 6;
            break;
        case TT_2D_MULTISAMPLE:
            target = R_MultisampleTextureTarget();
            uploadTarget = R_MultisampleTextureTarget();
            numSides = 1;
            break;

        default:
            assert(!"opts.textureType");
            target = uploadTarget = GL_TEXTURE_2D;
            numSides = 1;
    }
#ifndef _WIN32
    int w = opts.width > 0 ? opts.width : 1280;
    int h = opts.height > 0 ? opts.height : 720;
#else
    int w = opts.width;
    int h = opts.height;
#endif
    if (opts.isRenderTarget) {
        renderTargetCounters.allocations++;
    }
#if ANDROID
    bool allocatedFromPool=false;
    if(opts.isRenderTarget&&opts.textureType==TT_2D&&!IsCompressed())
    {
        // render targets don't skip mip levels, the shrinking is for the textures of the game data
        RenderTargetDesc d;
        d.target=GL_TEXTURE_2D;
        d.width=Max(1,w);
        d.height=Max(1,h);
        d.layers=1;
        d.internalFormat=internalFormat;
        d.format=dataFormat;
        d.type=dataType;
        d.samples=0;
        d.levels=Max(1,opts.numLevels);
        d.isDepth=(dataFormat==GL_DEPTH_COMPONENT||dataFormat==GL_DEPTH_STENCIL||
                   internalFormat==GL_DEPTH_COMPONENT16||internalFormat==GL_DEPTH_COMPONENT24||
                   internalFormat==GL_DEPTH24_STENCIL8||internalFormat==GL_DEPTH_COMPONENT32F);
        d.linearFilter=(filter!=TF_NEAREST&&filter!=TF_NEAREST_MIPMAP);
        texnum=Framebuffer::renderTargetPool.Acquire(GetName(),d,renderTargetAliasKey);
        if(texnum){renderTargetPoolAllocated=true;allocatedFromPool=true;}
    }
    if(allocatedFromPool)R_DirectBindTexture(target,texnum);
    else
#endif
#ifndef ANDROID
    if (!glConfig.directStateAccess)
#endif
    {
        glGenTextures(1, (GLuint *) &texnum);
        assert(texnum != TEXTURE_NOT_LOADED);
        R_DirectBindTexture(target, texnum);
#if defined(ANDROID)
        if (R_IsTexStorageFormat(internalFormat)) {
            // Immutable storage, GLES 3.0: every level at once and no data. The levels used to be
            // defined one by one, the compressed ones with a level sized buffer of zeros or garbage
            // that the driver copied in before SubImageUpload brought the real data. ANGLE took
            // those as real uploads through its staging buffers; it also gets the final level count
            // up front and never has to rebuild the Vulkan image when another level appears.
            if (opts.textureType == TT_2D_ARRAY) {
                glTexStorage3D(GL_TEXTURE_2D_ARRAY, 1, internalFormat, opts.width, opts.height, numSides);
            } else if (opts.textureType == TT_2D_MULTISAMPLE) {
                // the single sample storage, EXT_multisampled_render_to_texture keeps the samples on the tile
                glTexStorage2D(GL_TEXTURE_2D, 1, internalFormat, w, h);
            } else {
                if (opts.textureType == TT_CUBIC) {
                    h = w;
                }
                const int mipSkip = MipLevelsToSkip();
                const int levelW = Max(1, w >> mipSkip);
                const int levelH = Max(1, h >> mipSkip);
                const int levels = Max(1, Min(opts.numLevels - mipSkip, R_MaxMipLevels(levelW, levelH)));
                glTexStorage2D(target, levels, internalFormat, levelW, levelH);
                glTexParameteri(target, GL_TEXTURE_MAX_LEVEL, levels - 1);
            }
        } else
#endif
        if (opts.textureType == TT_2D_ARRAY) {
#ifndef ANDROID
            glTexImage3D(uploadTarget, 0, internalFormat, w, h, numSides, 0, dataFormat, GL_UNSIGNED_BYTE, NULL);
#else
            // D16 takes unsigned shorts, D24 unsigned ints
            GLenum arrayDataType = GL_FLOAT;
            if (internalFormat == GL_DEPTH_COMPONENT24) {
                arrayDataType = GL_UNSIGNED_INT;
            } else if (internalFormat == GL_DEPTH_COMPONENT16) {
                arrayDataType = GL_UNSIGNED_SHORT;
            }
            glTexImage3D(uploadTarget, 0, internalFormat, opts.width, opts.height, numSides, 0,
                         dataFormat, arrayDataType, NULL);
#endif
        } else if (opts.textureType == TT_2D_MULTISAMPLE) {
#ifndef ANDROID
            glTexImage2DMultisample(uploadTarget, opts.samples, internalFormat, w, h, GL_FALSE);
#else
            // the single sample storage, EXT_multisampled_render_to_texture keeps the samples on the tile
            glTexImage2D(uploadTarget, 0, internalFormat, w, h, 0, dataFormat, dataType, nullptr);
#endif
        } else {
            if (opts.textureType == TT_CUBIC) {
                h = w;
            }
            int mipSkip = MipLevelsToSkip();
            int effectiveNumLevels = opts.numLevels - mipSkip;
            if (effectiveNumLevels < 1) effectiveNumLevels = 1;

            for (int side = 0; side < numSides; side++) {
#ifndef _WIN32
                int baseW = opts.width > 0 ? opts.width : 1280;
                int baseH = opts.height > 0 ? opts.height : 720;
#else
                int baseW = opts.width;
                int baseH = opts.height;
#endif

                int w = baseW >> mipSkip;
                int h = baseH >> mipSkip;
                if (w < 1) w = 1;
                if (h < 1) h = 1;

                for (int level = 0; level < effectiveNumLevels; level++) {
                    if (IsCompressed()) {
                        {
                            int compressedSize = (((w + 3) / 4) * ((h + 3) / 4) * int64(16) *
                                                  BitsForFormat(opts.format)) / 8;

#if defined(_WIN32)
                            void* data = HeapAlloc(GetProcessHeap(), 0, compressedSize);
                            glCompressedTexImage2D(uploadTarget + side, level, internalFormat, w, h, 0, compressedSize, data);
                            if (data != NULL) HeapFree(GetProcessHeap(), 0, data);

#elif ANDROID
                            // compressed formats always take glTexStorage above
                            (void)compressedSize;
#else
                            byte* data = (byte*)Mem_Alloc(compressedSize, TAG_TEMP);
                            glCompressedTexImage2D(uploadTarget + side, level, internalFormat, w, h, 0, compressedSize, data);
                            if (data != NULL) Mem_Free(data);
#endif
                        }
                    } else {
                        glTexImage2D(uploadTarget + side, level, internalFormat, w, h, 0,
                                     dataFormat, dataType, NULL);
                    }

                    w = Max(1, w >> 1);
                    h = Max(1, h >> 1);
                }
            }

            glTexParameteri(target, GL_TEXTURE_MAX_LEVEL, effectiveNumLevels - 1);
        }
    }
#ifndef ANDROID
    else
    {
        glCreateTextures(target, 1, (GLuint*)&texnum);
        if (texnum != TEXTURE_NOT_LOADED) {
            if (opts.textureType == TT_2D_ARRAY) {
                glTextureStorage3D(texnum, opts.numLevels, internalFormat, w, h, numSides);
            } else if (opts.textureType == TT_2D_MULTISAMPLE) {
                glTextureStorage2DMultisample(texnum, opts.samples, internalFormat, w, h, GL_FALSE);
        } else {

                if (opts.textureType == TT_CUBIC) {
                    h = w;
                }
                glTextureStorage2D(texnum, opts.numLevels, internalFormat, w, h);
            }
            glTextureParameteri(texnum, GL_TEXTURE_MAX_LEVEL, opts.numLevels - 1);
        }
    }
#endif


    SetTexParameters();
}

/*
========================
idImage::PurgeImage
========================
*/
void idImage::PurgeImage() {
#if ANDROID
    // a load in flight: its work waited for and dropped, nothing is uploaded into a texture deleted under it
    CancelPendingLoad();
#endif
    if (texnum != TEXTURE_NOT_LOADED) {
        if (opts.isRenderTarget) {
            renderTargetCounters.deallocations++;
        }
        if(renderTargetPoolAllocated) {
            // the pool keeps the texture for the next target of the same description,
            // or for the other targets of its alias key that still hold it
            Framebuffer::renderTargetPool.Release(texnum, GetName());
            renderTargetPoolAllocated=false;
        } else R_DirectDeleteTextures(1,(GLuint *)&texnum);
        texnum=TEXTURE_NOT_LOADED;
    }

    for (int i = 0; i < MAX_MULTITEXTURE_UNITS; i++) {
        glcontext.tmu[i].current2DMap = TEXTURE_NOT_LOADED;
        glcontext.tmu[i].current2DArray = TEXTURE_NOT_LOADED;
        glcontext.tmu[i].currentCubeMap = TEXTURE_NOT_LOADED;
    }
}

/*
========================
idImage::Resize
========================
*/
void idImage::Resize(int width, int height, bool recalculateLevels) {
    if (opts.width == width && opts.height == height) {
        return;
    }
    opts.width = width;
    opts.height = height;
    if (recalculateLevels) {
        opts.numLevels = 0;
        DeriveOpts();
    }
    // a lazy render target without storage keeps the new size for its EnsureAllocated
    if (lazyRenderTarget && !IsLoaded()) {
        return;
    }
    AllocImage();
}

// resize(0) kept the capacity: a 2048 texture left 16 MB of decode buffer behind for the whole session
static size_t R_FreeTexturesBuffers() {
    const size_t freed = s_decodeBuffer.capacity() + s_etc2Buffer.capacity();
    std::vector<uint8_t>().swap(s_decodeBuffer);
    std::vector<uint8_t>().swap(s_etc2Buffer);
    return freed;
}

void ClearTexturesBuffers() {
    std::lock_guard<std::mutex> lock(imageMutex);
    R_FreeTexturesBuffers();
}

// from the out of memory handler: an upload of this thread may hold the lock, it must not wait for it
bool TryClearTexturesBuffers() {
    std::unique_lock<std::mutex> lock(imageMutex, std::try_to_lock);
    if (!lock.owns_lock()) {
        return false;
    }
    return R_FreeTexturesBuffers() > 0;
}
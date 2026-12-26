/*
===========================================================================

Doom 3 BFG Edition GPL Source Code
Copyright (C) 2014-2016 Robert Beckebans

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

#ifndef __FRAMEBUFFER_GL_H__
#define __FRAMEBUFFER_GL_H__

#include <unordered_map>
#include <vector>
#include <string>


constexpr int MAX_SHADOWMAP_RESOLUTIONS = 5;
constexpr int MAX_BLOOM_BUFFERS = 2;
constexpr int MAX_SSAO_BUFFERS = 2;
constexpr int MAX_HIERARCHICAL_ZBUFFERS = 6;
constexpr int MAX_COLOR_ATTACHMENTS = 16;


extern const int shadowMapResolutions[MAX_SHADOWMAP_RESOLUTIONS];
// the shadow atlas's cell: its smallest tile, so a crowded frame can still halve the least important lights' tiles
// below the smallest LOD (ShadowAtlasPass) instead of sending them to per light shadow maps
constexpr int SHADOW_ATLAS_MIN_TILE = 128;


class idImage;
class idCmdArgs;





/*
================================================================================================

RENDER TARGET POOL

Every 2D render target texture of an idImage goes through the pool on Android (idImage::AllocImage).
A physical texture is described by RenderTargetDesc and held by:
	- logical references: the idImages that use it as their texnum
	- attachment references: the framebuffers it is attached to
It is only handed to another image, or deleted, when both are zero. A texture nobody holds stays
cached for maxFrameAge frames, so a resize or a toggled feature finds it again, then it is deleted.

Aliasing: transient targets whose lifetimes never overlap within a frame share one texture when
their images carry the same alias key (idImage::SetRenderTargetAliasKey) and the same description.
The keys are only given to targets whose passes are known not to overlap, see renderTargetAlias_t.

GL keeps the order of the commands that read and write a texture, so a texture can be handed to
another image or deleted while the GPU still has commands for it in flight: no fence is needed.

================================================================================================
*/

// the alias keys, each groups targets that are written and read in passes that never overlap
// the tile SSAO of Android (idRenderBackend::TileSSAOPrepass): its depth, occlusion and blurs at the screen's size over
// this a side. Half: a quarter was tried (a sixteenth of the fragments) and darkened flat walls near the eye with
// occlusion they don't have, up to 109 levels against half's frames on the stand (recycling2, caverns1); half keeps the
// occlusion of the screen's size within the blur
static const int TILE_SSAO_DIVISOR = 2;

enum renderTargetAlias_t
{
	RT_ALIAS_NONE = 0,
	RT_ALIAS_FULL_A,		// _currentNormals (ambient pass -> SSAO / SSGI of a view) and _smaaEdges (PostProcess)
	RT_ALIAS_FULL_B,		// _ao0 (SSAO / SSGI of a view) and _smaaBlend (PostProcess); _ao1 is read with _ao0
};

struct RenderTargetDesc
{
    GLenum target;
    int width;
    int height;
    int layers;
    GLenum internalFormat;
    GLenum format;
    GLenum type;
    int samples;
    int levels;
    bool isDepth;
    bool linearFilter;

    RenderTargetDesc() : target(0x0DE1 /* GL_TEXTURE_2D */), width(0), height(0), layers(1), internalFormat(0), format(0), type(0), samples(0), levels(1), isDepth(false), linearFilter(true) {}

    bool operator==(const RenderTargetDesc& other) const
    {
        return target == other.target && width == other.width && height == other.height && layers == other.layers &&
               internalFormat == other.internalFormat && format == other.format &&
               type == other.type && samples == other.samples &&
               levels == other.levels && isDepth == other.isDepth && linearFilter == other.linearFilter;
    }
};

struct RenderTarget
{
    GLuint textureID;
    RenderTargetDesc desc;
    int aliasKey;
    int logicalRefs;			// idImages using the texture
    int attachmentRefs;			// framebuffer attachments of the texture
    int lastUsedFrame;
    int64_t bytes;
    int tileSamples;			// the samples on the tile it was last attached with (Framebuffer::AttachImagesMultisample, 0
								// single sampled), -1 never: under ANGLE a texture drawn with one count and attached with
								// another drew garbage (MSAA 4x -> 2x by vid_restart, the phone)
    std::vector<std::string> owners;	// names of the images holding it

    RenderTarget() : textureID(0), aliasKey(0), logicalRefs(0), attachmentRefs(0), lastUsedFrame(0), bytes(0), tileSamples(-1) {}
};

class RenderTargetPool
{
public:

    struct PoolConfig
    {
        size_t maxPoolSize;
        size_t preallocateCount;
        bool enableLRUEviction;
        int maxFrameAge;

        PoolConfig()
                : maxPoolSize(64)
                , preallocateCount(16)
                , enableLRUEviction(true)
                , maxFrameAge(10)
        {
        }
    };

    struct Stats
    {
        int cacheHits;			// an unused texture of the description was handed out again
        int cacheMisses;		// a new texture had to be created
        int aliasHits;			// a texture held by another image of the alias key was shared
        int allocations;		// textures created
        int deallocations;		// textures deleted
        int evictions;			// deleted because nobody held them for maxFrameAge frames, or for room
        int allocationFailures;
        int peakTextures;
        int64_t peakBytes;

        Stats() { memset( this, 0, sizeof( *this ) ); }
    };

private:
    std::vector<RenderTarget> _pool;
    int _currentFrame;
    PoolConfig _config;
    bool _initialized;
    Stats _stats;

public:
    RenderTargetPool();
    ~RenderTargetPool();

    void Initialize(const PoolConfig& config);

    RenderTargetPool(const RenderTargetPool&) = delete;
    RenderTargetPool& operator=(const RenderTargetPool&) = delete;

    // a texture for the image called name, shared with the holders of aliasKey when it isn't 0
    GLuint Acquire(const std::string& name, const RenderTargetDesc& desc, int aliasKey = RT_ALIAS_NONE);

    // the image called name doesn't use textureID any more
    void Release(GLuint textureID, const std::string& name);
    bool RetainTexture(GLuint textureID);
    void ReleaseAttachmentRef(GLuint textureID);
    bool IsInitialized() const { return _initialized; }

    const RenderTarget* FindTexture(GLuint textureID) const;

    // the samples on the tile textureID was last attached with, -1 never or not the pool's
    int TileSamples(GLuint textureID) const;
    void SetTileSamples(GLuint textureID, int samples);
    // a texture nobody holds is destroyed, never handed out again; false when someone still holds it
    bool Discard(GLuint textureID);

    void BeginFrame();
    void EndFrame();
    void Shutdown();

    size_t GetPoolSize() const { return _pool.size(); }
    size_t GetActiveCount() const;
    int64_t GetAllocatedBytes() const;
    int64_t GetIdleBytes() const;		// cached textures nobody holds
    const Stats& GetStats() const { return _stats; }
    void Print() const;

    static int64_t TextureBytes(const RenderTargetDesc& desc);

private:
    bool CreateRenderTarget(const RenderTargetDesc& desc, const std::string& name, int aliasKey, RenderTarget& rt);
    bool CanReuse(const RenderTarget& rt, const RenderTargetDesc& desc) const;
    void DestroyRenderTarget(RenderTarget& rt);
    static void RemoveOwner(RenderTarget& rt, const std::string& name);
};

// bytes per pixel of a GL internal format, a logical estimate: drivers may pad or compress
int R_InternalFormatBytes( GLenum internalFormat );
const char* R_InternalFormatName( GLenum internalFormat );





class Framebuffer
{
public:
    Framebuffer(const char* name, int width, int height);
    ~Framebuffer();

    static void Init();
    static void Shutdown();

    static void CheckFramebuffers();
    static void ResizeFramebuffers();

    static Framebuffer* Find(const char* name);


    static void InitializePool();
    static void BeginFrame();
    static void EndFrame();

    // Optional render targets get their storage when their feature runs and give it back when
    // the feature is turned off (Android, see the top of Framebuffer_GL.cpp). The other builds
    // allocate everything in Init, these only report that the targets are there.
    static bool EnsureSceneTargets( bool ldr = false );	// hdrFBO: scene color and depth stencil of HDR; ldr: of a frame without HDR that post process effects read (Android)
    static bool LDRSceneWantsTarget();	// without HDR: the samples of r_antiAliasing are not the window's (Android)
    // (Android) hdrFBO goes on in the twins of its colour and depth (the bound scene's render pass ends): 'oldColor' and
    // 'oldDepth' hold what it stored. False (nothing changed): no twins, the scene's depth no texture
    static bool SwapSceneTargets( bool ldr, idImage*& oldColor, idImage*& oldDepth );
    static bool EnsureExposureTargets();				// hdr64FBO, the HDR luminance
    static bool EnsureBloomTargets();					// bloomRenderFBO[]
    static bool EnsureAmbientOcclusionTargets();		// ambientOcclusionFBO[], SSAO / SSGI filtering
    static bool EnsureHierarchicalDepthTargets();		// csDepthFBO[], SSAO / SSGI
    static bool EnsureGeometryBufferTargets();			// geometryBufferFBO, the normals of SSAO / SSGI
    static bool EnsureSMAATargets();					// smaaEdgesFBO, smaaBlendFBO
    static bool EnsureShadowMapTargets( int lod );		// shadowFBO[lod], the per light shadow maps
    static bool EnsureShadowAtlasTarget( int size, int page = 0 );	// shadowAtlasFBO, shadowAtlasPageFBO[page - 1]
    static bool EnsureShadowCacheTarget( int size );	// shadowCacheFBO
    static bool EnsureShadowCacheScratchTarget( int size );	// shadowCacheScratchFBO (released with the cache)
    static void ReleaseShadowCacheTarget();

    // once per frame after the back end: frees the targets of features that are off
    static void UpdateOptionalTargets();

    // MSAA of the HDR scene (Android): hdrFBO renders through EXT_multisampled_render_to_texture, its samples
    // stay in tile memory and are resolved into the single sample textures when the tiles are written out.
    // Reads of the scene go through hdrResolveFBO, the same color texture attached single sampled.
    static uint32_t GetSceneReadFramebuffer();		// for a blit from the scene color
    static bool BeginSceneRead();					// hdrFBO is bound and multisampled: hdrResolveFBO becomes the read framebuffer
    static void EndSceneRead();						// hdrFBO is the read framebuffer again

#if defined(ANDROID)
    // the depth of a view drawn into the back buffer (no HDR) into _currentDepth, for the motion blur
    static bool CopyBackBufferDepth( int x, int y, int width, int height );
    // the depth of a view drawn into the multisampled scene target into _currentDepth, for the motion blur (the depth
    // stencil in a renderbuffer, see R_SceneDepthInRenderbuffer)
    static bool CopySceneDepth( int x, int y, int width, int height );
    // the framebuffer a copy reads is the HDR scene, sRGB encoded (_currentRenderHDR in SRGB8_ALPHA8): its copies are
    // SRGB8_ALPHA8 too (idImage::CopyFramebufferLegacy)
    static bool SceneReadIsSRGB();
    // the tile SSAO: ssaoDepthFBO and ssaoFBO[] at the screen's size over TILE_SSAO_DIVISOR (idRenderBackend::TileSSAOPrepass)
    static bool EnsureTileSSAOTargets();
    // postFBO[]: the finished frame between its effects (idRenderBackend::SetupPostChain), both for two of them or more
    static bool EnsurePostTargets( bool both );
    // cropFBO[index] with _crop0 or _crop1 at the size of a cropped gui view captured into an image (idRenderBackend::BeginCropCapture)
    static bool EnsureCropTarget( int index, int w, int h );
    // the back buffer's depth and stencil are read no more: the end of the pass does not write them out
    static void InvalidateDefaultFramebufferDepth();
#endif

    // listFramebuffers
    static void PrintRenderTargets( bool verbose );

    // drop all attachments, the references to the pool go with them
    void DetachAll();


    void Bind();
    bool IsBound() const;
    bool InvalidateAttachments(const GLenum* attachments, GLsizei count);
    static bool InvalidateDrawFramebufferAttachments(const GLenum* attachments, GLsizei count);
    static void InvalidateDefaultFramebufferAttachments();
    // binds the back buffer and drops all of it, for a pass that overwrites every pixel
    static void InvalidateDefaultFramebufferForOverwrite();
    static void Unbind();
    static bool IsDefaultFramebufferActive();


    void AddColorBuffer(int format, int index, int multiSamples = 0);
    void AddDepthBuffer(int format, int multiSamples = 0);
    void AddStencilBuffer(int format, int multiSamples = 0);


    void AttachImage2D(int target, const idImage* image, int index, int mipmapLod = 0);
    void AttachImage3D(const idImage* image);
    void AttachImageDepth(int target, const idImage* image);
    void AttachImageDepthLayer(const idImage* image, int layer);
    // with 'samples' samples: color 0 rendered through EXT_multisampled_render_to_texture (resolved on the tile into
    // 'color') and a multisampled depth stencil renderbuffer of this framebuffer of width x height ('depthStencil' is
    // not attached). With 0: both textures single sampled.
    void AttachImagesMultisample(idImage* color, idImage* depthStencil, int samples, int width_, int height_);


    void Check();


    void PurgeFramebuffer();


    uint32_t GetFramebuffer() const { return frameBuffer; }
    int GetWidth() const { return width; }
    int GetHeight() const { return height; }
    bool IsMultiSampled() const { return msaaSamples; }
    int GetSamples() const { return attachedSamples; }		// of the attachments rendered with EXT_multisampled_render_to_texture

    void Resize(int width_, int height_)
    {
        width = width_;
        height = height_;
    }
    const char* GetName() const { return fboName.c_str(); }
    GLuint GetColorAttachment( int index ) const { return ( index >= 0 && index < MAX_COLOR_ATTACHMENTS ) ? attachedColor[index] : 0; }
    GLuint GetDepthAttachment() const { return attachedDepth; }
    int GetNumAttachments() const;

    static idList<Framebuffer*> framebuffers;
    static RenderTargetPool renderTargetPool;
    static Framebuffer* currentBoundFramebuffer;

private:
    void TrackColorAttachment( int index, GLuint texture );
    void TrackDepthAttachment( GLuint texture, GLenum attachmentPoint );

    idStr fboName;


    uint32_t frameBuffer = 0;

    GLuint colorTextures[MAX_COLOR_ATTACHMENTS] = {};		// textures AddColorBuffer created for this framebuffer
    GLuint attachedColor[MAX_COLOR_ATTACHMENTS] = {};		// what is attached at each color, any texture
    bool attachedColorRetained[MAX_COLOR_ATTACHMENTS] = {};	// the pool counts that attachment
    GLuint attachedDepth = 0;
    GLenum attachedDepthPoint = 0;
    bool attachedDepthRetained = false;
    int colorFormat = 0;
    uint32_t depthBuffer = 0;
    GLuint depthTexture = 0;
    int depthFormat = 0;

    uint32_t stencilBuffer = 0;
    int stencilFormat = 0;

    int width = 0;
    int height = 0;

    bool msaaSamples = false;
    int attachedSamples = 0;
    GLuint msaaDepthStencil = 0;	// the multisampled depth stencil renderbuffer of AttachImagesMultisample
    int msaaDepthWidth = 0;
    int msaaDepthHeight = 0;
};





struct globalFramebuffers_t
{
    Framebuffer* shadowFBO[MAX_SHADOWMAP_RESOLUTIONS];
    Framebuffer* shadowAtlasFBO;
    Framebuffer* shadowAtlasPageFBO[MAX_SHADOW_ATLAS_PAGES - 1];	// the frame atlas's further pages, see ShadowAtlasPass
    Framebuffer* shadowCacheFBO;		// the static casters of stationary lights, see ShadowAtlasPass
    Framebuffer* shadowCacheScratchFBO;	// the cache's tiles drawn again, copied into the cache from it
    Framebuffer* hdrFBO;
    Framebuffer* hdrResolveFBO;		// the color of hdrFBO single sampled, for reads when hdrFBO is multisampled (Android)
#if defined(USE_HDR_MSAA)
    Framebuffer* hdrNonMSAAFBO;
#endif
    Framebuffer* hdr64FBO;
    Framebuffer* bloomRenderFBO[MAX_BLOOM_BUFFERS];
    Framebuffer* ambientOcclusionFBO[MAX_SSAO_BUFFERS];
    Framebuffer* csDepthFBO[MAX_HIERARCHICAL_ZBUFFERS];
    Framebuffer* geometryBufferFBO;
    Framebuffer* depthCopyFBO;		// _currentDepth alone, the destination of CopyBackBufferDepth (Android)
    Framebuffer* ssaoDepthFBO;		// _ssaoDepth alone: the tile SSAO's depth pass (Android)
    Framebuffer* ssaoFBO[2];			// _ssao0 / _ssao1: its occlusion and blur (Android)
    Framebuffer* postFBO[2];			// _post0 / _post1: the finished frame between the post process effects (Android)
    Framebuffer* cropFBO[2];			// _crop0 / _crop1: a cropped gui view captured into an image, in turn (Android)
    Framebuffer* smaaEdgesFBO;
    Framebuffer* smaaBlendFBO;
};

extern globalFramebuffers_t globalFramebuffers;

#endif
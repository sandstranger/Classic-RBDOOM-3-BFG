/*
===========================================================================

Doom 3 BFG Edition GPL Source Code
Copyright (C) 1993-2012 id Software LLC, a ZeniMax Media company.
Copyright (C) 2013-2015 Robert Beckebans
Copyright (C) 2016-2017 Dustin Land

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
#include <string>
#include <vector>
#endif
#pragma hdrstop

#include "../RenderCommon.h"
#include "../RenderBackend.h"
#include "../../framework/Common_local.h"

#if defined(ANDROID) && !defined(USE_VULKAN)
#include "../TextureCache.h"

extern void RB_InitExposureReadback();
extern void RB_ShutdownExposureReadback();
extern void RB_ShutdownWorldMerge();
static void R_ShutdownInstanceStream();
static void R_ShutdownLightBatchStream();
static void R_ShutdownLightBatchIndexStream();
static void R_MDI_ShutdownStream();
extern bool TryClearTexturesBuffers();

/*
==================
R_FreeMemoryOnOutOfMemory

Mem_Alloc16 calls this when an allocation fails (see Mem_SetOutOfMemoryHandler), on whatever thread
it runs: what the renderer can do without goes, without waiting for a lock its own thread may hold.
==================
*/
static bool R_FreeMemoryOnOutOfMemory( size_t failedBytes )
{
	// no printing here: that may need memory too
	( void )failedBytes;
	bool freed = idTextureCache::Instance().TryClearRamCache();
	freed = TryClearTexturesBuffers() || freed;
	return freed;
}
#endif
#if ANDROID

#define GL_TEXTURE_MAX_ANISOTROPY_EXT     0x84FE
#define GL_MAX_TEXTURE_MAX_ANISOTROPY_EXT 0x84FF
#endif

#ifdef USE_OPENXR
#include "../OpenXR/XRCommon.h"
#endif

idCVar r_drawFlickerBox( "r_drawFlickerBox", "0", CVAR_RENDERER | CVAR_BOOL, "visual test for dropping frames" );
idCVar stereoRender_warp( "stereoRender_warp", "1", CVAR_RENDERER | CVAR_ARCHIVE | CVAR_BOOL, "use the optical warping renderprog instead of stereoDeGhost" );
idCVar stereoRender_warpStrength( "stereoRender_warpStrength", "1.45", CVAR_RENDERER | CVAR_ARCHIVE | CVAR_FLOAT, "amount of pre-distortion" );

idCVar stereoRender_warpCenterX( "stereoRender_warpCenterX", "0.5", CVAR_RENDERER | CVAR_FLOAT | CVAR_ARCHIVE, "center for left eye, right eye will be 1.0 - this" );
idCVar stereoRender_warpCenterY( "stereoRender_warpCenterY", "0.5", CVAR_RENDERER | CVAR_FLOAT | CVAR_ARCHIVE, "center for both eyes" );
idCVar stereoRender_warpParmZ( "stereoRender_warpParmZ", "0", CVAR_RENDERER | CVAR_FLOAT | CVAR_ARCHIVE, "development parm" );
idCVar stereoRender_warpParmW( "stereoRender_warpParmW", "0", CVAR_RENDERER | CVAR_FLOAT | CVAR_ARCHIVE, "development parm" );
idCVar stereoRender_warpTargetFraction( "stereoRender_warpTargetFraction", "1.0", CVAR_RENDERER | CVAR_FLOAT | CVAR_ARCHIVE, "fraction of half-width the through-lens view covers" );
idCVar r_useOpenGLDSA("r_useOpenGLDSA", "0", CVAR_RENDERER | CVAR_INTEGER | CVAR_ARCHIVE, "Enable/Disable OpenGL DSA. -1 = Enable based on system detection, 0 = Force to Disable, 1 = Force to Enable", -1, 1);

//#ifdef _DEBUG
//idCVar r_showSwapBuffers("r_showSwapBuffers", "1", CVAR_BOOL, "Show timings from GL_BlockingSwapBuffers");
//#else
idCVar r_showSwapBuffers( "r_showSwapBuffers", "0", CVAR_BOOL, "Show timings from GL_BlockingSwapBuffers" );
//#endif
idCVar r_syncEveryFrame( "r_syncEveryFrame", "0", CVAR_BOOL, "Don't let the GPU buffer execution past swapbuffers" );

//GK: Begin
idCVar r_showGLExt("r_showGLExt", "0", CVAR_RENDERER | CVAR_BOOL, "Shows the OpenGL Extensions on the logfile");
//GK: End

extern idCVar r_oldGLSLVersion;
extern idCVar r_motionBlur;
extern idCVar g_fov;
void GLimp_SwapBuffers();
void RB_SetMVP( const idRenderMatrix& mvp );
#if defined(ANDROID) && !defined(USE_VULKAN)
// GL_EXT_multi_draw_indirect (below SetVertexAttribs)
static void R_MDI_TestDriver();
static void R_MDI_Discard();
static void R_MDI_EndFrame();
static bool R_MDI_Queue( GLuint elementBuffer, GLsizei numIndexes, GLintptr indexOffset, GLint baseVertex );
struct mdiCommand_t;
static void R_MDI_Flush();
static void R_MDI_DrawCommands( const mdiCommand_t* commands, int numCommands, GLuint elementBuffer );
#endif

glContext_t glcontext;
static int		swapIndex;		// 0 or 1 into renderSync
static GLsync	renderSync[2];
#if defined(ANDROID) && !defined(USE_VULKAN)
// the vertex buffer binding of the vertices (GLES 3.1 vertex attrib binding), see SetVertexAttribs: its offset (the
// vertices' phase, their offset modulo the stride), its stride, and the base vertex every draw starts at
static const GLuint VERTEX_BINDING = 0;
static const GLuint INSTANCE_BINDING = 1;		// the instances' data, divisor 1, see R_SetupInstanceAttributes
static uintptr_t currentVertOffset = ~( uintptr_t )0;
static GLsizei currentVertStride = 0;
static GLint currentBaseVertex = 0;
#endif
// (both set by the launcher through JNA, on the java side's thread: atomic)
static std::atomic<bool> gEnableGLSynchronization(false);

#if ANDROID
static std::atomic<bool> g_enableDXTSupport(false);

extern "C"{
__attribute__((used)) __attribute__((visibility("default")))
void setHardwareDXTSupport(const int enableDXTSupport) {  // (an int: JNA passes a java 'boolean' as a 32 bit int)
	g_enableDXTSupport = (enableDXTSupport != 0);
}

// kept for the launcher, which still passes the version of the device: the renderer is GLES 3.2
// on every device, the context and the shaders don't depend on it
__attribute__((used)) __attribute__((visibility("default")))
void setGLESVersion(const int targetGLESVersion) {
	(void)targetGLESVersion;
}

__attribute__((used)) __attribute__((visibility("default")))
void updateGLSynchronizationState(const int enableGLSynchronization) {
	gEnableGLSynchronization = (enableGLSynchronization != 0);
}
}

static inline bool IsDXTBCSupported() {
	GLint numFormats = 0;
	glGetIntegerv(GL_NUM_COMPRESSED_TEXTURE_FORMATS, &numFormats);
	if (numFormats <= 0) {
		return false;
	}
	std::vector<GLint> formats(numFormats);
	glGetIntegerv(GL_COMPRESSED_TEXTURE_FORMATS, formats.data());

	for (GLint i = 0; i < numFormats; ++i) {
		switch (formats[i]) {
			case GL_COMPRESSED_RGB_S3TC_DXT1_EXT:
			case GL_COMPRESSED_RGBA_S3TC_DXT1_EXT:
			case GL_COMPRESSED_RGBA_S3TC_DXT3_EXT:
			case GL_COMPRESSED_RGBA_S3TC_DXT5_EXT:
			case GL_COMPRESSED_RED_RGTC1_EXT:
			case GL_COMPRESSED_SIGNED_RED_RGTC1_EXT:
				return true;
		}
	}

	return false;
}
#endif


/*
==================
GL_CheckErrors
==================
*/
// RB: added filename, line parms
bool GL_CheckErrors_( const char* filename, int line )
{
	int		err;
	char	s[64];
	int		i;
	
	if( r_ignoreGLErrors.GetBool() )
	{
		return false;
	}
	
	// check for up to 10 errors pending
	bool error = false;
	for( i = 0 ; i < 10 ; i++ )
	{
		err = glGetError();
		if( err == GL_NO_ERROR )
		{
			break;
		}
		
		error = true;
		switch( err )
		{
			case GL_INVALID_ENUM:
				strcpy( s, "GL_INVALID_ENUM" );
				break;
			case GL_INVALID_VALUE:
				strcpy( s, "GL_INVALID_VALUE" );
				break;
			case GL_INVALID_OPERATION:
				strcpy( s, "GL_INVALID_OPERATION" );
				break;
#if !defined(USE_GLES2) && !defined(USE_GLES3) && !ANDROID
			case GL_STACK_OVERFLOW:
				strcpy( s, "GL_STACK_OVERFLOW" );
				break;
			case GL_STACK_UNDERFLOW:
				strcpy( s, "GL_STACK_UNDERFLOW" );
				break;
#endif
			case GL_OUT_OF_MEMORY:
				strcpy( s, "GL_OUT_OF_MEMORY" );
				break;
			default:
				idStr::snPrintf( s, sizeof( s ), "%i", err );
				break;
		}
		//strcpy(s, (const char*)glErrorStringREGAL(err)); //GK: Better ?
		common->Printf( "caught OpenGL error: %d-%s in file %s line %i\n", err, s, filename, line );
	}
	
	return error;
}

/*
========================
DebugCallback

For ARB_debug_output
========================
*/
// RB: added const to userParam
static void CALLBACK DebugCallback( unsigned int source, unsigned int type,
									unsigned int id, unsigned int severity, int length, const char* message, const void* userParam )
{
#ifndef ANDROID
	// it probably isn't safe to do an idLib::Printf at this point
	idStr sourceStr = "";
	switch (source) {
	case GL_DEBUG_SOURCE_API:
		sourceStr = "OpenGL C/C++ API call";
		break;
	case GL_DEBUG_SOURCE_WINDOW_SYSTEM:
		sourceStr = "Window-system API call";
		break;
	case GL_DEBUG_SOURCE_SHADER_COMPILER:
		sourceStr = "Shader compilation";
		break;
	case GL_DEBUG_SOURCE_THIRD_PARTY:
		sourceStr = "Associate OpenGL Application";
		break;
	case GL_DEBUG_SOURCE_APPLICATION:
		sourceStr = "User Error";
		break;
	default:
		sourceStr = "Unknown";
		break;
	}

	idStr typeStr = "";
	switch (type) {
	case GL_DEBUG_TYPE_ERROR:
		typeStr = "OpenGL Error";
		break;
	case GL_DEBUG_TYPE_DEPRECATED_BEHAVIOR:
		typeStr = "Deprecated call(s) in use";
		break;
	case GL_DEBUG_TYPE_UNDEFINED_BEHAVIOR:
		typeStr = "Undefined Behavior";
		break;
	case GL_DEBUG_TYPE_PORTABILITY:
		typeStr = "Non portable functionallity reliance";
		break;
	case GL_DEBUG_TYPE_PERFORMANCE:
		typeStr = "Possible Performance issue";
		break;
	case GL_DEBUG_TYPE_MARKER:
		typeStr = "Marker";
		break;
	case GL_DEBUG_TYPE_PUSH_GROUP:
		typeStr = "Group Pushing";
		break;
	case GL_DEBUG_TYPE_POP_GROUP:
		typeStr = "Group Poping";
		break;
	default:
		typeStr = "Unknown";
		break;
	}

	idStr severityStr = "";
	switch (severity) {
	case GL_DEBUG_SEVERITY_HIGH:
		severityStr = "High";
		break;
	case GL_DEBUG_SEVERITY_MEDIUM:
		severityStr = "Medium";
		break;
	case GL_DEBUG_SEVERITY_LOW:
		severityStr = "Low";
		break;
	default:
		severityStr = "Notification";
		break;
	}
	// RB: printf should be thread safe on Linux
	idLib::Printf("caught OpenGL Error:\n\tSource:%s\n\tType: %s\n\tSeverity: %s\n\tMessage: %s\n%s", sourceStr.c_str(), typeStr.c_str(), severityStr.c_str(), message, callstack.c_str());
	// RB end
#endif
}

static void R_PrintExtensionStatus(bool extBool, const char* extName) {
	if (extBool) {
		common->Printf("...using %s\n", extName);
	}
	else
	{
		common->Printf("X..%s not found\n", extName);
	}
}

/*
==================
R_CheckPortableExtensions
==================
*/
// RB: replaced QGL with GLEW
static void R_CheckPortableExtensions()
{
#ifndef ANDROID
	glConfig.glVersion = atof( glConfig.version_string );
	const char* badVideoCard = idLocalization::GetString( "#str_06780" );
	if( glConfig.glVersion < 2.0f )
	{
		idLib::FatalError( "%s", badVideoCard );
	}
#endif
	
	if( idStr::Icmpn( glConfig.vendor_string, "ATI ", 4 ) == 0 || idStr::Icmpn( glConfig.vendor_string, "AMD ", 4 ) == 0 )
	{
		glConfig.vendor = VENDOR_AMD;
	}
	else if( idStr::Icmpn( glConfig.vendor_string, "NVIDIA", 6 ) == 0 )
	{
		glConfig.vendor = VENDOR_NVIDIA;
	}
	else if( idStr::Icmpn( glConfig.vendor_string, "Intel", 5 ) == 0 )
	{
		glConfig.vendor = VENDOR_INTEL;
	}

#ifndef ANDROID
	// RB: Mesa support
	if( idStr::Icmpn( glConfig.renderer_string, "Mesa", 4 ) == 0 || idStr::Icmpn( glConfig.renderer_string, "X.org", 5 ) == 0 || idStr::Icmpn( glConfig.renderer_string, "Gallium", 7 ) == 0 ||
			strcmp( glConfig.vendor_string, "X.Org" ) == 0 ||
			idStr::Icmpn( glConfig.renderer_string, "llvmpipe", 8 ) == 0 /*|| idStr::Icmpn( glConfig.renderer_string, "SVGA3D", 6 ) == 0*/ )
	{
		if( glConfig.driverType == GLDRV_OPENGL32_CORE_PROFILE )
		{
			glConfig.driverType = GLDRV_OPENGL_MESA_CORE_PROFILE;
		}
		else
		{
			glConfig.driverType = GLDRV_OPENGL_MESA;
		}
	}
#endif
	// RB end
#ifndef ANDROID
	// GL_ARB_multitexture
	if( glConfig.driverType != GLDRV_OPENGL3X )
	{
		glConfig.multitextureAvailable = true;
	}
	else
	{
		glConfig.multitextureAvailable = GLEW_ARB_multitexture != 0;
	}

	// GL_ARB_texture_compression + GL_S3_s3tc
	// DRI drivers may have GL_ARB_texture_compression but no GL_EXT_texture_compression_s3tc
	if( glConfig.driverType == GLDRV_OPENGL_MESA_CORE_PROFILE )
	{
		glConfig.textureCompressionAvailable = true;
	}
	else
	{
		glConfig.textureCompressionAvailable = GLEW_ARB_texture_compression != 0 && GLEW_EXT_texture_compression_s3tc != 0;
	}
	// GL_EXT_texture_filter_anisotropic
	glConfig.anisotropicFilterAvailable = (glConfig.glVersion > 4.5) ? GLEW_ARB_texture_filter_anisotropic != 0 : GLEW_EXT_texture_filter_anisotropic != 0;
#else
    glGetIntegerv(GL_MAX_SAMPLES, &glConfig.maxSupportedSamples);
	// multisampled render targets that resolve on the tile: GLES 3.0 has no multisample textures
	glConfig.hasMSAAEXT = GLAD_GL_EXT_multisampled_render_to_texture != 0 && glFramebufferTexture2DMultisampleEXT != nullptr;
    glConfig.textureCompressionAvailable = g_enableDXTSupport && IsDXTBCSupported();
    // ASTC LDR (core in ES 3.2): the DXT images without S3TC and the forced compression of the RGBA ones (Image_GL.cpp)
    common->Printf("ASTC LDR textures: yes; DXT: %s\n", glConfig.textureCompressionAvailable ? "in hardware" : "transcoded to ASTC");
	glConfig.anisotropicFilterAvailable = GLAD_GL_EXT_texture_filter_anisotropic;
#endif
	if( glConfig.anisotropicFilterAvailable )
	{
#ifndef ANDROID
		glGetFloatv((glConfig.glVersion > 4.5) ? GL_MAX_TEXTURE_MAX_ANISOTROPY : GL_MAX_TEXTURE_MAX_ANISOTROPY_EXT, &glConfig.maxTextureAnisotropy );
#else
		glGetFloatv(GL_MAX_TEXTURE_MAX_ANISOTROPY_EXT, &glConfig.maxTextureAnisotropy );
#endif
		common->Printf( "   maxTextureAnisotropy: %f\n", glConfig.maxTextureAnisotropy );
	}
	else
	{
		glConfig.maxTextureAnisotropy = 1;
	}

	// GL_ARB_direct_state_access
	//GK: Use the core direct State Access intead (what purpose the EXT has?)
#ifndef ANDROID
	glConfig.directStateAccess = (r_useOpenGLDSA.GetInteger() < 0) ? GLEW_ARB_direct_state_access != 0 && glConfig.glVersion >= 4.5 : r_useOpenGLDSA.GetBool();
	R_PrintExtensionStatus(glConfig.directStateAccess, "GL_ARB_direct_state_access");
#endif
	
	// GL_EXT_texture_lod_bias
	// The actual extension is broken as specificed, storing the state in the texture unit instead
	// of the texture object.  The behavior in GL 1.4 is the behavior we use.
#ifndef ANDROID
	glConfig.textureLODBiasAvailable = ( glConfig.glVersion >= 1.4 || GLEW_EXT_texture_lod_bias != 0 );
	R_PrintExtensionStatus(glConfig.textureLODBiasAvailable, "GL_EXT_texture_lod_bias");
#endif

#ifdef ANDROID
	// what is core in GLES 3.2 is a compile time constant of glconfig_t (RenderSystem.h); the optional extensions on
	// top of it, every one of them with a core fallback
	R_PrintExtensionStatus( glConfig.hasMSAAEXT, "GL_EXT_multisampled_render_to_texture" );
	R_PrintExtensionStatus( glConfig.hasMSAAEXT && GLAD_GL_EXT_multisampled_render_to_texture2 != 0, "GL_EXT_multisampled_render_to_texture2" );
	R_PrintExtensionStatus( GLAD_GL_EXT_buffer_storage != 0, "GL_EXT_buffer_storage" );
	// the shadow casters of every light and side of a shadow atlas pass in one instanced draw, each clipped to its tile
	glConfig.clipCullDistanceAvailable = false;
	if( GLAD_GL_EXT_clip_cull_distance != 0 )
	{
		GLint clipDistances = 0;
		glGetIntegerv( GL_MAX_CLIP_DISTANCES_EXT, &clipDistances );
		glConfig.clipCullDistanceAvailable = ( clipDistances >= 4 );
	}
	R_PrintExtensionStatus( glConfig.clipCullDistanceAvailable, "GL_EXT_clip_cull_distance" );
#endif

	// GL_ARB_seamless_cube_map
#ifndef ANDROID
	glConfig.seamlessCubeMapAvailable = GLEW_ARB_seamless_cube_map != 0;
	R_PrintExtensionStatus(glConfig.seamlessCubeMapAvailable, "GL_ARB_seamless_cube_map");
	r_useSeamlessCubeMap.SetModified();		// the CheckCvars() next frame will enable / disable it
	
	// GL_ARB_framebuffer_sRGB
	glConfig.sRGBFramebufferAvailable = GLEW_ARB_framebuffer_sRGB != 0;
	r_useSRGB.SetModified();		// the CheckCvars() next frame will enable / disable it
#endif

#ifndef ANDROID
	// GL_ARB_vertex_buffer_object
	if( glConfig.driverType == GLDRV_OPENGL_MESA_CORE_PROFILE )
	{
		glConfig.vertexBufferObjectAvailable = true;
	}
	else
	{
		glConfig.vertexBufferObjectAvailable = GLEW_ARB_vertex_buffer_object != 0;
	}
#endif
	
	// GL_ARB_map_buffer_range, map a section of a buffer object's data store
	//if( glConfig.driverType == GLDRV_OPENGL_MESA_CORE_PROFILE )
	//{
	//    glConfig.mapBufferRangeAvailable = true;
	//}
	//else
	{
#ifndef ANDROID
		glConfig.mapBufferRangeAvailable = GLEW_ARB_map_buffer_range != 0;
#endif
	}
	
	// GL_ARB_vertex_array_object
	//if( glConfig.driverType == GLDRV_OPENGL_MESA_CORE_PROFILE )
	//{
	//    glConfig.vertexArrayObjectAvailable = true;
	//}
	//else
#ifndef ANDROID
	{
		glConfig.vertexArrayObjectAvailable = GLEW_ARB_vertex_array_object != 0;
	}
	
	// GL_ARB_draw_elements_base_vertex
	glConfig.drawElementsBaseVertexAvailable = GLEW_ARB_draw_elements_base_vertex != 0;
	
	// GL_ARB_vertex_program / GL_ARB_fragment_program
	glConfig.fragmentProgramAvailable = GLEW_ARB_fragment_program != 0;
#endif
//	if( glConfig.fragmentProgramAvailable )
//	{
		//glGetInteger64v( GL_MAX_TEXTURE_COORDS, ( GLint64* )&glConfig.maxTextureCoords ); //DEPRECATED
		glGetIntegerv( GL_MAX_TEXTURE_IMAGE_UNITS, ( GLint* )&glConfig.maxTextureImageUnits );
//	}

#ifndef ANDROID
    // GLSL, core in OpenGL > 2.0
	glConfig.glslAvailable = ( glConfig.glVersion >= 2.0f );
#endif
	
	// GL_ARB_uniform_buffer_object
#ifndef ANDROID
	glConfig.uniformBufferAvailable = GLEW_ARB_uniform_buffer_object != 0;
#endif
	if( glConfig.uniformBufferAvailable )
	{
		glGetIntegerv( GL_UNIFORM_BUFFER_OFFSET_ALIGNMENT, ( GLint* )&glConfig.uniformBufferOffsetAlignment );
		if( glConfig.uniformBufferOffsetAlignment < 256 )
		{
			glConfig.uniformBufferOffsetAlignment = 256;
		}
	}
#ifndef ANDROID
	// RB: make GPU skinning optional for weak OpenGL drivers
	glConfig.gpuSkinningAvailable = glConfig.uniformBufferAvailable && ( glConfig.driverType == GLDRV_OPENGL3X || glConfig.driverType == GLDRV_OPENGL32_CORE_PROFILE || glConfig.driverType == GLDRV_OPENGL32_COMPATIBILITY_PROFILE );
#endif
	// ATI_separate_stencil / OpenGL 2.0 separate stencil
#ifndef ANDROID
	glConfig.twoSidedStencilAvailable = ( glConfig.glVersion >= 2.0f ) || GLEW_ATI_separate_stencil != 0;
	// GL_EXT_depth_bounds_test
	glConfig.depthBoundsTestAvailable = GLEW_EXT_depth_bounds_test != 0;
#endif

	// GL_ARB_sync
#ifndef ANDROID
	glConfig.syncAvailable = GLEW_ARB_sync &&
							 // as of 5/24/2012 (driver version 15.26.12.64.2761) sync objects
							 // do not appear to work for the Intel HD 4000 graphics
							 ( glConfig.vendor != VENDOR_INTEL || r_skipIntelWorkarounds.GetBool() );
							 
	// GL_ARB_occlusion_query
	glConfig.occlusionQueryAvailable = GLEW_ARB_occlusion_query != 0;

	// GL_ARB_timer_query
	glConfig.timerQueryAvailable = ( GLEW_ARB_timer_query != 0 || GLEW_EXT_timer_query != 0 ) && ( glConfig.vendor != VENDOR_INTEL || r_skipIntelWorkarounds.GetBool() ) && glConfig.driverType != GLDRV_OPENGL_MESA;
	
	// GREMEDY_string_marker
	glConfig.gremedyStringMarkerAvailable = GLEW_GREMEDY_string_marker != 0;
#else
	glConfig.occlusionQueryAvailable = false;
	glConfig.timerQueryAvailable = false;
	glConfig.gremedyStringMarkerAvailable = false;
#endif
	R_PrintExtensionStatus(glConfig.gremedyStringMarkerAvailable, "GL_GREMEDY_string_marker");
	
	// GL_ARB_framebuffer_object
#ifndef ANDROID
	glConfig.framebufferObjectAvailable = GLEW_ARB_framebuffer_object != 0;
	R_PrintExtensionStatus(glConfig.framebufferObjectAvailable, "GL_ARB_framebuffer_object");
#endif
	if( glConfig.framebufferObjectAvailable )
	{
		glGetIntegerv( GL_MAX_RENDERBUFFER_SIZE, &glConfig.maxRenderbufferSize );
		glGetIntegerv( GL_MAX_COLOR_ATTACHMENTS, &glConfig.maxColorAttachments );
	}
	
#ifndef ANDROID
	// GL_EXT_framebuffer_blit
	glConfig.framebufferBlitAvailable = GLEW_EXT_framebuffer_blit != 0;
	R_PrintExtensionStatus(glConfig.framebufferBlitAvailable, "GL_EXT_framebuffer_blit");
#endif
	
	// GL_ARB_debug_output
#ifndef ANDROID
	glConfig.debugOutputAvailable = GLEW_ARB_debug_output != 0 && glConfig.glVersion >= 4.3;
	if( glConfig.debugOutputAvailable )
	{
		if( r_debugContext.GetInteger() >= 1 )
		{
			if (r_debugContext.GetInteger() < 2) {
				glEnable(GL_DEBUG_OUTPUT);
			}
			glDebugMessageCallbackARB( ( GLDEBUGPROCARB ) DebugCallback, NULL );
		}
		if( r_debugContext.GetInteger() >= 2 )
		{
			// force everything to happen in the main thread instead of in a separate driver thread
			glEnable( GL_DEBUG_OUTPUT_SYNCHRONOUS_ARB );
		}
		if( r_debugContext.GetInteger() >= 3 )
		{
			// enable all the low priority messages
			glDebugMessageControlARB( GL_DONT_CARE,
									  GL_DONT_CARE,
									  GL_DONT_CARE,
									  0, NULL, true );
		}
	}
	// GL_ARB_multitexture
	if( !glConfig.multitextureAvailable )
	{
		idLib::Error( "GL_ARB_multitexture not available" );
	}
	// GL_ARB_texture_compression + GL_EXT_texture_compression_s3tc
	if( !glConfig.textureCompressionAvailable )
	{
		idLib::Error( "GL_ARB_texture_compression or GL_EXT_texture_compression_s3tc not available" );
	}
	// GL_ARB_vertex_buffer_object
	if( !glConfig.vertexBufferObjectAvailable )
	{
		idLib::Error( "GL_ARB_vertex_buffer_object not available" );
	}
	// GL_ARB_map_buffer_range
	if( !glConfig.mapBufferRangeAvailable )
	{
		idLib::Error( "GL_ARB_map_buffer_range not available" );
	}
	// GL_ARB_vertex_array_object
	if( !glConfig.vertexArrayObjectAvailable )
	{
		idLib::Error( "GL_ARB_vertex_array_object not available" );
	}
	// GL_ARB_draw_elements_base_vertex
	if( !glConfig.drawElementsBaseVertexAvailable )
	{
		idLib::Error( "GL_ARB_draw_elements_base_vertex not available" );
	}
	// GL_ARB_vertex_program / GL_ARB_fragment_program
	//if( !glConfig.fragmentProgramAvailable )
	//{
	//	idLib::Warning( "GL_ARB_fragment_program not available" );
	//}
	// GLSL
	if( !glConfig.glslAvailable )
	{
		idLib::Error( "GLSL not available" );
	}
	// GL_ARB_uniform_buffer_object
	if( !glConfig.uniformBufferAvailable )
	{
		idLib::Error( "GL_ARB_uniform_buffer_object not available" );
	}
	// GL_EXT_stencil_two_side
	if( !glConfig.twoSidedStencilAvailable )
	{
		idLib::Error( "GL_ATI_separate_stencil not available" );
	}

	// generate one global Vertex Array Object (VAO)
	if (glConfig.directStateAccess) {
		glCreateVertexArrays(1, &glConfig.global_vao);
	}
	else
#else
	glConfig.debugOutputAvailable = false;
#endif
	{
		glGenVertexArrays(1, &glConfig.global_vao);
		glBindVertexArray(glConfig.global_vao);
	}
}
// RB end

idStr extensions_string;
/*
==================
R_InitOpenGL

This function is responsible for initializing a valid OpenGL subsystem
for rendering.  This is done by calling the system specific GLimp_Init,
which gives us a working OGL subsystem, then setting all necessary openGL
state, including images, vertex programs, and display lists.

Changes to the vertex cache size or smp state require a vid_restart.

If R_IsInitialized() is false, no rendering can take place, but
all renderSystem functions will still operate properly, notably the material
and model information functions.
==================
*/

void idRenderBackend::Init()
{
	common->Printf( "----- R_InitOpenGL -----\n" );
#if defined(ANDROID) && !defined(USE_VULKAN)
	Mem_SetOutOfMemoryHandler( R_FreeMemoryOnOutOfMemory );
#endif

	if( tr.IsInitialized() )
	{
		common->FatalError( "R_InitOpenGL called while active" );
	}
	
	// DG: make sure SDL has setup video so getting supported modes in R_SetNewMode() works
	GLimp_PreInit();
	// DG end
	
	R_SetNewMode( true );
	
	// input and sound systems need to be tied to the new window
	Sys_InitInput();
	
	glConfig.forceGLSLGeneration = false;
	// get our config strings
	glConfig.vendor_string = ( const char* )glGetString( GL_VENDOR );
	glConfig.renderer_string = ( const char* )glGetString( GL_RENDERER );
	glConfig.version_string = ( const char* )glGetString( GL_VERSION );
	glConfig.shading_language_string = ( const char* )glGetString( GL_SHADING_LANGUAGE_VERSION );
	//glConfig.extensions_string = ( const char* )glGetString( GL_EXTENSIONS );
	//GL_CheckErrors();

#ifdef ANDROID
	// the renderer and its shaders are GLES 3.2 / GLSL ES 3.20 on every device (GLimp_Init refuses less)
	idLib::Printf( "GLES driver      : %s, GLSL %s\n", glConfig.version_string != NULL ? glConfig.version_string : "?",
				   glConfig.shading_language_string != NULL ? glConfig.shading_language_string : "?" );
	glConfig.version_string = "320 es";
	glConfig.shading_language_string = "320";
	// before R_CheckPortableExtensions makes the global vertex array object: the test leaves 0 bound
	R_MDI_TestDriver();
#endif

	//float glVersion = atof( idStr(glConfig.version_string).SubStr(0, 3) );
	float glslVersion = atof( glConfig.shading_language_string );
	idLib::Printf( "OpenGL Version   : %s\n", glConfig.version_string);
	idLib::Printf( "OpenGL Vendor    : %s\n", glConfig.vendor_string );
	idLib::Printf( "OpenGL Renderer  : %s\n", glConfig.renderer_string );
	idLib::Printf( "OpenGL GLSL      : %1.1f\n", glslVersion );
	if (r_showGLExt.GetBool()) {
		idLib::Printf("OpenGL Extensions: ");
		//GK: The number of extensions is ridiculusly long the idLib::Print can't output all of it
		// therefor print it one by one.

		// As of OpenGL 3.2, glGetStringi is required to obtain the available extensions
		//glGetStringi = ( PFNGLGETSTRINGIPROC )GLimp_ExtensionPointer( "glGetStringi" );

		// Build the extensions string
		GLint numExtensions;
		glGetIntegerv(GL_NUM_EXTENSIONS, &numExtensions);
		//extensions_string.Clear();
		for (int i = 0; i < numExtensions; i++)
		{
			//extensions_string.Append((const char*)glGetStringi(GL_EXTENSIONS, i));
			idLib::Printf("%s", (const char*)glGetStringi(GL_EXTENSIONS, i));
			// the now deprecated glGetString method usaed to create a single string with each extension separated by a space
			if (i < numExtensions - 1)
			{
				idLib::Printf(" ");
				//extensions_string.Append(' ');
			}
		}
		idLib::Printf("\n");
	}
#ifndef ANDROID	// GLSL ES 3.20 and its own shader cache (glsles-3_20) on Android
	if (glslVersion < 1.5f) { //GK: GLSL Version HACK. After GLSL 1.50 (GL 3.2) GLSL and GL Versions come in sync so there is no GLSL 3.00 but there is 3.00 es
		idLib::FatalError("System doesn't support minimum required OpenGL Version 3.2 or OpenGL ES 3.0");
	}
	if (r_oldGLSLVersion.GetFloat() != glslVersion) {
		idFileList* listOfGLSLProgs = fileSystem->ListFilesTree("renderprogs/glsl", "*");
		for (int i = 0; i < listOfGLSLProgs->GetNumFiles(); i++) {
			fileSystem->RemoveFile(listOfGLSLProgs->GetFile(i));
		}
	}
	r_oldGLSLVersion.SetFloat(glslVersion);
#endif
	// OpenGL driver constants
	GLint temp;
	glGetIntegerv( GL_MAX_TEXTURE_SIZE, &temp );
	glConfig.maxTextureSize = temp;

	
	
	// stubbed or broken drivers may have reported 0...
	if( glConfig.maxTextureSize <= 0 )
	{
		glConfig.maxTextureSize = 256;
	}
	
	// recheck all the extensions (FIXME: this might be dangerous)
	R_CheckPortableExtensions();

	//GL_CheckErrors();
	
	renderProgManager.Init();

#if defined(ANDROID) && !defined(USE_VULKAN)
	// Prepare asynchronous HDR exposure readback after the GLES context exists.
	RB_InitExposureReadback();
#endif

	//GL_CheckErrors();
	
	tr.SetInitialized();

	//GL_CheckErrors();
	
	// allocate the vertex array range or vertex objects
	vertexCache.Init( glConfig.uniformBufferOffsetAlignment );
	
	// allocate the frame data, which may be more if smp is enabled
	R_InitFrameData();
#if defined( ID_LOW_MEMORY )
	// the commands are small, their data is in the frame memory: a 32 bit process keeps its address space
	cmdBufferPool.Init(8 * 1024 * 1024);
#else
	cmdBufferPool.Init(24 * 1024 * 1024);
#endif
	currentCmdBuffer = cmdBufferPool.GetWriteBuffer();
	frameData->cmdHead = (emptyCommand_t *) currentCmdBuffer->Alloc(sizeof(emptyCommand_t));
	// Reset our gamma
	R_SetColorMappings();
#ifndef _WIN32
	//GK: I don't know why SDL2 on linux does this,
	// but apparently the engine has to re-set the mode (without initialization) after the rest of the rendering initialization proccess is done
	R_SetNewMode( false );
#endif
}

void idRenderBackend::Shutdown()
{
#if defined(ANDROID) && !defined(USE_VULKAN)
	Mem_SetOutOfMemoryHandler( NULL );
	// no queued draw for the wrappers to draw on a context going away
	R_MDI_Discard();
#endif
	cmdBufferPool.Shutdown();
#if defined(ANDROID) && !defined(USE_VULKAN)
    if (gpuInstanceBuffer != 0)
    {
        GLuint buffer = (GLuint)gpuInstanceBuffer;
        glDeleteBuffers(1, &buffer);
        gpuInstanceBuffer = 0;
    }
	// Delete PBOs and fences while the GLES context is still alive.
	RB_ShutdownExposureReadback();
	// the same for the streaming rings, they must not outlive the context in static destructors
	RB_ShutdownWorldMerge();
	R_ShutdownInstanceStream();
	R_ShutdownLightBatchStream();
	R_ShutdownLightBatchIndexStream();
	R_MDI_ShutdownStream();
	if( shadowCacheSampler != 0 )
	{
		GLuint sampler = shadowCacheSampler;
		glDeleteSamplers( 1, &sampler );
		shadowCacheSampler = 0;
	}
	ShadowCacheReset( 0 );
	for( int i = 0; i < MAX_SHADOW_CACHE_ENTRIES; i++ )
	{
		delete shadowCacheEntries[i].casters;
		shadowCacheEntries[i].casters = NULL;
	}
	for( int i = 0; i < MAX_SHADOW_CACHE_LEVELS; i++ )
	{
		delete shadowCacheFreeBlocks[i];
		shadowCacheFreeBlocks[i] = NULL;
	}
	shadowCacheSize = 0;
#endif
	// the frame fences and the swap fences while the context lives: g_frameFences is a global, its destructor ran
	// glDeleteSync in exit() on a context already gone
	g_frameFences.Shutdown();
	for( int i = 0; i < 2; i++ )
	{
		if( renderSync[i] != nullptr )
		{
			glDeleteSync( renderSync[i] );
			renderSync[i] = nullptr;
		}
	}
	GLimp_Shutdown();
}

#if defined(ANDROID) && !defined(USE_VULKAN)
/*
==============================================================================================

GL_EXT_multi_draw_indirect

Draws in a row that differ in nothing but their indexes and base vertex are queued and drawn by one
glMultiDrawElementsIndirectEXT (DrawElementsWithCounters, DrawStencilShadowPass). A queued draw has to
be drawn with the state it was queued with: every GL call made while draws are queued draws them first
(R_MDI_InstallFlushWrappers, MultiDrawFlush_GL.inc: a wrapper in front of each glad pointer), and the
swap, no GL call, does too. Draws of the same state make no GL call (the backend caches its state:
buffers, vertex layout, uniforms, textures, GL_State), so they stay queued; a state change, a bind, a
clear or a read draws them first. 7feef317 had flushed at a list of places instead (programs, uniforms,
textures, framebuffers, the stencil shadow modes) and missed GL_State, scissors, stencil functions and
clears: a batch drew with the state of a later draw, and it was turned off (215762da).

It is used where the driver lists the extension, gives its entry point, the context is ES 3.1 or more,
and a test draw of three commands comes out right (R_MDI_TestDriver): a native driver, or ANGLE (whose
Vulkan backend lists it at ES 3.1 and up on every device and loops the commands itself where Vulkan has
no multiDrawIndirect), may list it and still draw it wrong; glad's flag and pointer prove nothing.

==============================================================================================
*/
static idCVar r_useMultiDrawIndirect( "r_useMultiDrawIndirect", "1", CVAR_RENDERER | CVAR_BOOL,
	"draw indexed draws in a row of the same state with one glMultiDrawElementsIndirectEXT where the driver has "
	"GL_EXT_multi_draw_indirect and draws its test right" );
static idCVar r_showMultiDrawIndirectStats( "r_showMultiDrawIndirectStats", "0", CVAR_RENDERER | CVAR_BOOL,
	"print every frame the draws the multi draws indirect took" );

struct mdiCommand_t
{
	GLuint	count;
	GLuint	instanceCount;
	GLuint	firstIndex;
	GLint	baseVertex;
	GLuint	reservedMustBeZero;		// the base instance: EXT_base_instance's
};

static const int		MDI_MAX_COMMANDS = 256;
static const GLsizeiptr	MDI_STREAM_BYTES = 256 * 1024;
static mdiCommand_t		s_mdiCommands[MDI_MAX_COMMANDS];
static int				s_mdiNumCommands = 0;		// the wrappers read it: draws are queued
static bool				s_mdiAvailable = false;		// this context's driver passed R_MDI_TestDriver
static pthread_t		s_mdiThread;				// the thread with the context, which alone queues
static GLuint			s_mdiBuffer = 0;			// the commands' stream: appended, orphaned when full
// with GL_EXT_buffer_storage the stream instead: a slot per frame of g_frameFences, mapped for good, written and
// flushed explicitly (no map/unmap a multi draw); the frame that outgrows its slot gets a ring twice the size
static idGLBufferRing*	s_mdiRing = NULL;
static uint64_t			s_mdiRingFrame = ~( uint64_t )0;	// the frame s_mdiUsed counts in the ring's slot
static bool				s_mdiRingFailed = false;		// storage refused: the stream above
static GLuint			s_mdiBoundIndirect = 0;		// the buffer bound to GL_DRAW_INDIRECT_BUFFER (no other code binds it)
static bool				s_mdiIndexRebind = false;	// ANGLE: the index buffer bound again after a multi draw (R_MDI_DrawCommands)
static GLsizeiptr		s_mdiUsed = 0;
static int				s_mdiCalls = 0;				// the frame's multi draws
static int				s_mdiDraws = 0;				// and the draws they drew
static GLuint			s_mdiElementBuffer = 0;		// the index buffer the queued draws read
static bool				s_mdiBaseInstances = false;	// GL_EXT_base_instance listed and its test drawn right: commands with
													// their own instance (several geometries of one material, one call)

/*
=============
R_MDI_Flush

The queued draws: one draw as it is, more in one glMultiDrawElementsIndirectEXT, their commands appended
to the stream (unsynchronized: no earlier draw reads where they go) or the stream orphaned when full.
The queue is emptied first: the GL calls below go through the wrappers.
=============
*/
static void R_MDI_Flush()
{
	const int numCommands = s_mdiNumCommands;
	if( numCommands == 0 )
	{
		return;
	}
	s_mdiNumCommands = 0;
	if( numCommands == 1 )
	{
		const mdiCommand_t& c = s_mdiCommands[0];
		glDrawElementsBaseVertex( GL_TRIANGLES, ( GLsizei )c.count, GL_INDEX_TYPE,
			( const void* )( ( uintptr_t )c.firstIndex * sizeof( triIndex_t ) ), c.baseVertex );
		return;
	}
	R_MDI_DrawCommands( s_mdiCommands, numCommands, s_mdiElementBuffer );
}

/*
=============
R_MDI_DrawFromStream

The multi draw of numCommands commands at offset of the indirect buffer bound, and what follows it.
=============
*/
static void R_MDI_DrawFromStream( GLsizeiptr offset, int numCommands, GLuint elementBuffer )
{
	glMultiDrawElementsIndirectEXT( GL_TRIANGLES, GL_INDEX_TYPE, ( const void* )( uintptr_t )offset, numCommands, sizeof( mdiCommand_t ) );
	s_mdiCalls++;
	s_mdiDraws += numCommands;
	tr.backend.pc.c_multiDraws++;
	tr.backend.pc.c_multiDrawCommands += numCommands;

	// ANGLE (2.1.29500, ContextVk::multiDrawElementsIndirectHelper) binds the index buffer at offset 0 for
	// the indirect draw but keeps the byte offset of the last direct draw (mLastIndexBufferOffset): the next
	// glDrawElements* of the same buffer, type and offset then marks nothing dirty and reads its indexes from
	// the start of the buffer. The merged world draws (32 bit, RB_DrawStaticIndexRange) came out as fans of
	// garbage triangles over the floor (hell1, Adreno 830). An element buffer binding change makes ANGLE
	// forget that offset (VertexArrayVk::syncState -> onIndexBufferChange): the same buffer bound again
	// through 0, no state asked for. Native drivers (Mesa, Adreno, Mali) need none: on ANGLE alone (two GL calls a multi
	// draw)
	if( s_mdiIndexRebind )
	{
		glBindBuffer( GL_ELEMENT_ARRAY_BUFFER, 0 );
		glBindBuffer( GL_ELEMENT_ARRAY_BUFFER, elementBuffer );
	}
}

/*
=============
R_MDI_StreamPersistent

The commands into this frame's slot of the persistent ring, flushed explicitly, its buffer bound to
GL_DRAW_INDIRECT_BUFFER; false without GL_EXT_buffer_storage (the stream of R_MDI_DrawCommands then). The slot
is written again SLOT_COUNT frames later, when the GPU is done with the frame that wrote it; a frame that finds it
still read (g_frameFences.CurrentSlotFree) leaves it alone and goes to that stream as well, there is no wait.
Immutable storage can't grow: a frame that fills its slot gets a ring twice the size, the draws queued from the
old one keep it (GL deletes a buffer when the draws reading it are done).
=============
*/
static bool R_MDI_StreamPersistent( const mdiCommand_t* commands, GLsizeiptr bytes, GLsizeiptr& offset )
{
	if( s_mdiRingFailed || !R_HasBufferStorage() )
	{
		return false;
	}
	if( !g_frameFences.CurrentSlotFree() )
	{
		// s_mdiUsed counted in the ring's slot so far: the stream starts this frame from fresh storage
		if( g_frameFences.FrameIndex() != s_mdiRingFrame )
		{
			s_mdiRingFrame = g_frameFences.FrameIndex();
			s_mdiUsed = MDI_STREAM_BYTES;
		}
		return false;
	}
	if( g_frameFences.FrameIndex() != s_mdiRingFrame )
	{
		s_mdiRingFrame = g_frameFences.FrameIndex();
		s_mdiUsed = 0;
	}
	offset = ( s_mdiUsed + 15 ) & ~( GLsizeiptr )15;
	if( s_mdiRing == NULL || offset + bytes > s_mdiRing->Size() )
	{
		GLsizeiptr size = s_mdiRing != NULL ? s_mdiRing->Size() * 2 : MDI_STREAM_BYTES;
		while( size < bytes )
		{
			size *= 2;
		}
		if( s_mdiRing == NULL )
		{
			s_mdiRing = new idGLBufferRing;
		}
		else
		{
			s_mdiRing->Destroy();
		}
		// Create binds GL_DRAW_INDIRECT_BUFFER and leaves it unbound
		const bool created = s_mdiRing->Create( GL_DRAW_INDIRECT_BUFFER, size, true ) && s_mdiRing->IsPersistent();
		s_mdiBoundIndirect = 0;
		if( !created )
		{
			s_mdiRing->Destroy();
			delete s_mdiRing;
			s_mdiRing = NULL;
			s_mdiRingFailed = true;
			s_mdiUsed = 0;
			common->Printf( "R_MDI_StreamPersistent: no persistent indirect buffer, mapped every multi draw\n" );
			return false;
		}
		offset = 0;
	}
	const int slot = g_frameFences.CurrentSlot();
	byte* mapped = ( byte* )s_mdiRing->PersistentPointer( slot );
	const GLuint buffer = s_mdiRing->Buffer( slot );
	memcpy( mapped + offset, commands, ( size_t )bytes );
	if( s_mdiBoundIndirect != buffer )
	{
		glBindBuffer( GL_DRAW_INDIRECT_BUFFER, buffer );
		s_mdiBoundIndirect = buffer;
	}
	glFlushMappedBufferRange( GL_DRAW_INDIRECT_BUFFER, offset, bytes );
	s_mdiUsed = offset + bytes;
	return true;
}

/*
=============
R_MDI_ShutdownStream

idRenderBackend::Shutdown, while the context lives.
=============
*/
static void R_MDI_ShutdownStream()
{
	if( s_mdiRing != NULL )
	{
		s_mdiRing->Destroy();
		delete s_mdiRing;
		s_mdiRing = NULL;
	}
	if( s_mdiBuffer != 0 )
	{
		glDeleteBuffers( 1, &s_mdiBuffer );
		s_mdiBuffer = 0;
	}
	s_mdiBoundIndirect = 0;
	s_mdiRingFrame = ~( uint64_t )0;
	s_mdiUsed = 0;
}

/*
=============
R_MDI_DrawCommands

Commands of the bound index and vertex buffers in one glMultiDrawElementsIndirectEXT: written to the frame's slot
of the persistent ring (R_MDI_StreamPersistent) or, without GL_EXT_buffer_storage, appended to the command stream
(unsynchronized: no earlier draw reads where they go) or the stream orphaned when full. The queue is empty: the GL
calls below go through the wrappers.
=============
*/
static void R_MDI_DrawCommands( const mdiCommand_t* commands, int numCommands, GLuint elementBuffer )
{
	const GLsizeiptr bytes = ( GLsizeiptr )( numCommands * sizeof( mdiCommand_t ) );
	GLsizeiptr ringOffset = 0;
	if( R_MDI_StreamPersistent( commands, bytes, ringOffset ) )
	{
		R_MDI_DrawFromStream( ringOffset, numCommands, elementBuffer );
		return;
	}
	if( s_mdiBuffer == 0 )
	{
		glGenBuffers( 1, &s_mdiBuffer );
		glBindBuffer( GL_DRAW_INDIRECT_BUFFER, s_mdiBuffer );
		s_mdiBoundIndirect = s_mdiBuffer;
		glBufferData( GL_DRAW_INDIRECT_BUFFER, MDI_STREAM_BYTES, NULL, GL_STREAM_DRAW );
		s_mdiUsed = 0;
	}
	else if( s_mdiBoundIndirect != s_mdiBuffer )
	{
		glBindBuffer( GL_DRAW_INDIRECT_BUFFER, s_mdiBuffer );
		s_mdiBoundIndirect = s_mdiBuffer;
	}
	GLsizeiptr offset = ( s_mdiUsed + 15 ) & ~( GLsizeiptr )15;
	if( offset + bytes > MDI_STREAM_BYTES )
	{
		// fresh storage: the draws of the old one keep it until they are done
		glBufferData( GL_DRAW_INDIRECT_BUFFER, MDI_STREAM_BYTES, NULL, GL_STREAM_DRAW );
		offset = 0;
	}
	void* mapped = glMapBufferRange( GL_DRAW_INDIRECT_BUFFER, offset, bytes, GL_MAP_WRITE_BIT | GL_MAP_UNSYNCHRONIZED_BIT );
	if( mapped != NULL )
	{
		memcpy( mapped, commands, ( size_t )bytes );
		glUnmapBuffer( GL_DRAW_INDIRECT_BUFFER );
	}
	else
	{
		glBufferSubData( GL_DRAW_INDIRECT_BUFFER, offset, bytes, commands );
	}
	s_mdiUsed = offset + bytes;
	R_MDI_DrawFromStream( offset, numCommands, elementBuffer );
}

// a GL call with draws queued (the wrappers): they are drawn first, on the context's thread
static void R_MDI_FlushBeforeCall()
{
	if( pthread_equal( pthread_self(), s_mdiThread ) )
	{
		R_MDI_Flush();
	}
}

#include "MultiDrawFlush_GL.inc"

// r_passTrace: the render passes a tiler runs for a frame, counted on the phone (after the flush wrappers: its hooks
// go under them)
#include "PassTrace_GL.inc"

/*
=============
R_MDI_Queue

A draw of the bound index and vertex buffers queued for the next multi draw; false when it has to be drawn
now (no multi draw indirect, r_useMultiDrawIndirect 0, another thread).
=============
*/
static bool R_MDI_Queue( GLuint elementBuffer, GLsizei numIndexes, GLintptr indexOffset, GLint baseVertex )
{
	if( !s_mdiAvailable || !r_useMultiDrawIndirect.GetBool() || !pthread_equal( pthread_self(), s_mdiThread ) )
	{
		return false;
	}
	// (every queued draw reads the same index buffer: binding another draws the queue first)
	s_mdiElementBuffer = elementBuffer;
	mdiCommand_t& c = s_mdiCommands[s_mdiNumCommands];
	c.count = ( GLuint )numIndexes;
	c.instanceCount = 1;
	c.firstIndex = ( GLuint )( ( uintptr_t )indexOffset / sizeof( triIndex_t ) );
	c.baseVertex = baseVertex;
	c.reservedMustBeZero = 0;
	if( ++s_mdiNumCommands == MDI_MAX_COMMANDS )
	{
		R_MDI_Flush();
	}
	return true;
}

// the extension in the context's own list (glGetStringi), word for word
static bool R_MDI_ContextListsExtension( const char* name )
{
	GLint count = 0;
	glGetIntegerv( GL_NUM_EXTENSIONS, &count );
	for( GLint i = 0; i < count; i++ )
	{
		const char* extension = ( const char* )glGetStringi( GL_EXTENSIONS, ( GLuint )i );
		if( extension != NULL && idStr::Cmp( extension, name ) == 0 )
		{
			return true;
		}
	}
	return false;
}

static GLuint R_MDI_TestShader( GLenum type, const char* source )
{
	GLuint shader = glCreateShader( type );
	glShaderSource( shader, 1, &source, NULL );
	glCompileShader( shader );
	GLint compiled = GL_FALSE;
	glGetShaderiv( shader, GL_COMPILE_STATUS, &compiled );
	if( compiled != GL_TRUE )
	{
		glDeleteShader( shader );
		return 0;
	}
	return shader;
}

/*
=============
R_MDI_RunTest

Three commands of one glMultiDrawElementsIndirectEXT into a 6 x 1 target: quads over columns 0, 2 and 4,
the first from the start of the indexes, the second from its own (firstIndex 6), the third from the first's
indexes at base vertex 8, all in the index type the renderer draws with. Columns 0, 2, 4 white and 1, 3, 5
black, no GL error: NULL; else what went wrong. Its objects are its own, made and deleted here.
=============
*/
static const char* R_MDI_RunTest()
{
	static char failure[128];
	static const int WIDTH = 6;
	static const char* const vsSource = "#version 320 es\nlayout(location = 0) in vec4 a_position;\n"
		"void main() { gl_Position = a_position; }\n";
	static const char* const fsSource = "#version 320 es\nprecision mediump float;\nlayout(location = 0) out vec4 fragColor;\n"
		"void main() { fragColor = vec4( 1.0 ); }\n";

	const GLuint vs = R_MDI_TestShader( GL_VERTEX_SHADER, vsSource );
	const GLuint fs = R_MDI_TestShader( GL_FRAGMENT_SHADER, fsSource );
	GLuint program = 0;
	if( vs != 0 && fs != 0 )
	{
		program = glCreateProgram();
		glAttachShader( program, vs );
		glAttachShader( program, fs );
		glLinkProgram( program );
		GLint linked = GL_FALSE;
		glGetProgramiv( program, GL_LINK_STATUS, &linked );
		if( linked != GL_TRUE )
		{
			glDeleteProgram( program );
			program = 0;
		}
	}
	if( vs != 0 )
	{
		glDeleteShader( vs );
	}
	if( fs != 0 )
	{
		glDeleteShader( fs );
	}
	if( program == 0 )
	{
		return "its test program did not build";
	}

	float verts[12][4];
	static const int columns[3] = { 0, 2, 4 };
	for( int q = 0; q < 3; q++ )
	{
		const float x0 = -1.0f + columns[q] * ( 2.0f / WIDTH );
		const float x1 = x0 + 2.0f / WIDTH;
		const float corners[4][2] = { { x0, -1.0f }, { x1, -1.0f }, { x1, 1.0f }, { x0, 1.0f } };
		for( int c = 0; c < 4; c++ )
		{
			verts[q * 4 + c][0] = corners[c][0];
			verts[q * 4 + c][1] = corners[c][1];
			verts[q * 4 + c][2] = 0.0f;
			verts[q * 4 + c][3] = 1.0f;
		}
	}
	static const triIndex_t indexes[18] = { 0, 1, 2, 0, 2, 3, 4, 5, 6, 4, 6, 7, 0, 1, 2, 0, 2, 3 };
	static const mdiCommand_t commands[3] = { { 6, 1, 0, 0, 0 }, { 6, 1, 6, 0, 0 }, { 6, 1, 12, 8, 0 } };

	GLuint vao = 0;
	GLuint buffers[3] = { 0, 0, 0 };
	GLuint renderbuffer = 0;
	GLuint framebuffer = 0;
	glGenVertexArrays( 1, &vao );
	glBindVertexArray( vao );
	glGenBuffers( 3, buffers );
	glBindBuffer( GL_ARRAY_BUFFER, buffers[0] );
	glBufferData( GL_ARRAY_BUFFER, sizeof( verts ), verts, GL_STATIC_DRAW );
	glVertexAttribPointer( 0, 4, GL_FLOAT, GL_FALSE, 0, NULL );
	glEnableVertexAttribArray( 0 );
	glBindBuffer( GL_ELEMENT_ARRAY_BUFFER, buffers[1] );
	glBufferData( GL_ELEMENT_ARRAY_BUFFER, sizeof( indexes ), indexes, GL_STATIC_DRAW );
	glBindBuffer( GL_DRAW_INDIRECT_BUFFER, buffers[2] );
	glBufferData( GL_DRAW_INDIRECT_BUFFER, sizeof( commands ), commands, GL_STATIC_DRAW );
	glGenRenderbuffers( 1, &renderbuffer );
	glBindRenderbuffer( GL_RENDERBUFFER, renderbuffer );
	glRenderbufferStorage( GL_RENDERBUFFER, GL_RGBA8, WIDTH, 1 );
	glGenFramebuffers( 1, &framebuffer );
	glBindFramebuffer( GL_FRAMEBUFFER, framebuffer );
	glFramebufferRenderbuffer( GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, renderbuffer );

	const char* result = NULL;
	if( glCheckFramebufferStatus( GL_FRAMEBUFFER ) != GL_FRAMEBUFFER_COMPLETE )
	{
		result = "its test target was incomplete";
	}
	else
	{
		glViewport( 0, 0, WIDTH, 1 );
		glDisable( GL_SCISSOR_TEST );
		glDisable( GL_DEPTH_TEST );
		glDisable( GL_STENCIL_TEST );
		glDisable( GL_BLEND );
		glDisable( GL_CULL_FACE );
		glColorMask( GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE );
		glClearColor( 0.0f, 0.0f, 0.0f, 1.0f );
		glClear( GL_COLOR_BUFFER_BIT );
		glUseProgram( program );
		for( int i = 0; i < 32 && glGetError() != GL_NO_ERROR; i++ )
		{
		}
		glMultiDrawElementsIndirectEXT( GL_TRIANGLES, GL_INDEX_TYPE, NULL, 3, sizeof( mdiCommand_t ) );
		const GLenum error = glGetError();
		byte pixels[WIDTH * 4];
		memset( pixels, 0x7f, sizeof( pixels ) );
		glReadPixels( 0, 0, WIDTH, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixels );
		if( error != GL_NO_ERROR )
		{
			idStr::snPrintf( failure, sizeof( failure ), "its test draw raised GL error 0x%04x", error );
			result = failure;
		}
		else
		{
			for( int x = 0; x < WIDTH && result == NULL; x++ )
			{
				const int wanted = ( x & 1 ) == 0 ? 255 : 0;
				for( int c = 0; c < 3; c++ )
				{
					if( abs( pixels[x * 4 + c] - wanted ) > 16 )
					{
						idStr::snPrintf( failure, sizeof( failure ), "its test drew column %d wrong (%d %d %d)", x,
							pixels[x * 4 + 0], pixels[x * 4 + 1], pixels[x * 4 + 2] );
						result = failure;
						break;
					}
				}
			}
		}
	}

	glUseProgram( 0 );
	glBindFramebuffer( GL_FRAMEBUFFER, 0 );
	glDeleteFramebuffers( 1, &framebuffer );
	glBindRenderbuffer( GL_RENDERBUFFER, 0 );
	glDeleteRenderbuffers( 1, &renderbuffer );
	glBindBuffer( GL_DRAW_INDIRECT_BUFFER, 0 );
	glBindBuffer( GL_ARRAY_BUFFER, 0 );
	glBindVertexArray( 0 );
	glDeleteVertexArrays( 1, &vao );
	glDeleteBuffers( 3, buffers );
	glDeleteProgram( program );
	return result;
}

/*
=============
R_MDI_RunBaseInstanceTest

Two commands of one glMultiDrawElementsIndirectEXT into a 6 x 1 target, quads over columns 0 and 2 with base
instances 1 and 2 of an attribute with divisor 1 holding blue, red, green: column 0 red, column 2 green, the others
black, no GL error: NULL; else what went wrong (a driver that ignores the base instance draws both blue).
=============
*/
static const char* R_MDI_RunBaseInstanceTest()
{
	static char failure[128];
	static const int WIDTH = 6;
	static const char* const vsSource = "#version 320 es\nlayout(location = 0) in vec4 a_position;\nlayout(location = 1) in vec4 a_color;\n"
		"out vec4 v_color;\nvoid main() { gl_Position = a_position; v_color = a_color; }\n";
	static const char* const fsSource = "#version 320 es\nprecision mediump float;\nin vec4 v_color;\nlayout(location = 0) out vec4 fragColor;\n"
		"void main() { fragColor = v_color; }\n";

	const GLuint vs = R_MDI_TestShader( GL_VERTEX_SHADER, vsSource );
	const GLuint fs = R_MDI_TestShader( GL_FRAGMENT_SHADER, fsSource );
	GLuint program = 0;
	if( vs != 0 && fs != 0 )
	{
		program = glCreateProgram();
		glAttachShader( program, vs );
		glAttachShader( program, fs );
		glLinkProgram( program );
		GLint linked = GL_FALSE;
		glGetProgramiv( program, GL_LINK_STATUS, &linked );
		if( linked != GL_TRUE )
		{
			glDeleteProgram( program );
			program = 0;
		}
	}
	if( vs != 0 )
	{
		glDeleteShader( vs );
	}
	if( fs != 0 )
	{
		glDeleteShader( fs );
	}
	if( program == 0 )
	{
		return "its test program did not build";
	}

	float verts[8][4];
	static const int columns[2] = { 0, 2 };
	for( int q = 0; q < 2; q++ )
	{
		const float x0 = -1.0f + columns[q] * ( 2.0f / WIDTH );
		const float x1 = x0 + 2.0f / WIDTH;
		const float corners[4][2] = { { x0, -1.0f }, { x1, -1.0f }, { x1, 1.0f }, { x0, 1.0f } };
		for( int c = 0; c < 4; c++ )
		{
			verts[q * 4 + c][0] = corners[c][0];
			verts[q * 4 + c][1] = corners[c][1];
			verts[q * 4 + c][2] = 0.0f;
			verts[q * 4 + c][3] = 1.0f;
		}
	}
	static const float colors[3][4] = { { 0.0f, 0.0f, 1.0f, 1.0f }, { 1.0f, 0.0f, 0.0f, 1.0f }, { 0.0f, 1.0f, 0.0f, 1.0f } };
	static const triIndex_t indexes[12] = { 0, 1, 2, 0, 2, 3, 4, 5, 6, 4, 6, 7 };
	static const mdiCommand_t commands[2] = { { 6, 1, 0, 0, 1 }, { 6, 1, 6, 0, 2 } };

	GLuint vao = 0;
	GLuint buffers[4] = { 0, 0, 0, 0 };
	GLuint renderbuffer = 0;
	GLuint framebuffer = 0;
	glGenVertexArrays( 1, &vao );
	glBindVertexArray( vao );
	glGenBuffers( 4, buffers );
	glBindBuffer( GL_ARRAY_BUFFER, buffers[0] );
	glBufferData( GL_ARRAY_BUFFER, sizeof( verts ), verts, GL_STATIC_DRAW );
	glVertexAttribPointer( 0, 4, GL_FLOAT, GL_FALSE, 0, NULL );
	glEnableVertexAttribArray( 0 );
	glBindBuffer( GL_ARRAY_BUFFER, buffers[3] );
	glBufferData( GL_ARRAY_BUFFER, sizeof( colors ), colors, GL_STATIC_DRAW );
	glVertexAttribPointer( 1, 4, GL_FLOAT, GL_FALSE, 0, NULL );
	glVertexAttribDivisor( 1, 1 );
	glEnableVertexAttribArray( 1 );
	glBindBuffer( GL_ELEMENT_ARRAY_BUFFER, buffers[1] );
	glBufferData( GL_ELEMENT_ARRAY_BUFFER, sizeof( indexes ), indexes, GL_STATIC_DRAW );
	glBindBuffer( GL_DRAW_INDIRECT_BUFFER, buffers[2] );
	glBufferData( GL_DRAW_INDIRECT_BUFFER, sizeof( commands ), commands, GL_STATIC_DRAW );
	glGenRenderbuffers( 1, &renderbuffer );
	glBindRenderbuffer( GL_RENDERBUFFER, renderbuffer );
	glRenderbufferStorage( GL_RENDERBUFFER, GL_RGBA8, WIDTH, 1 );
	glGenFramebuffers( 1, &framebuffer );
	glBindFramebuffer( GL_FRAMEBUFFER, framebuffer );
	glFramebufferRenderbuffer( GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, renderbuffer );

	const char* result = NULL;
	if( glCheckFramebufferStatus( GL_FRAMEBUFFER ) != GL_FRAMEBUFFER_COMPLETE )
	{
		result = "its test target was incomplete";
	}
	else
	{
		glViewport( 0, 0, WIDTH, 1 );
		glDisable( GL_SCISSOR_TEST );
		glDisable( GL_DEPTH_TEST );
		glDisable( GL_STENCIL_TEST );
		glDisable( GL_BLEND );
		glDisable( GL_CULL_FACE );
		glColorMask( GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE );
		glClearColor( 0.0f, 0.0f, 0.0f, 1.0f );
		glClear( GL_COLOR_BUFFER_BIT );
		glUseProgram( program );
		for( int i = 0; i < 32 && glGetError() != GL_NO_ERROR; i++ )
		{
		}
		glMultiDrawElementsIndirectEXT( GL_TRIANGLES, GL_INDEX_TYPE, NULL, 2, sizeof( mdiCommand_t ) );
		const GLenum error = glGetError();
		byte pixels[WIDTH * 4];
		memset( pixels, 0x7f, sizeof( pixels ) );
		glReadPixels( 0, 0, WIDTH, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixels );
		static const int wanted[WIDTH][3] = { { 255, 0, 0 }, { 0, 0, 0 }, { 0, 255, 0 }, { 0, 0, 0 }, { 0, 0, 0 }, { 0, 0, 0 } };
		if( error != GL_NO_ERROR )
		{
			idStr::snPrintf( failure, sizeof( failure ), "its test draw raised GL error 0x%04x", error );
			result = failure;
		}
		else
		{
			for( int x = 0; x < WIDTH && result == NULL; x++ )
			{
				for( int c = 0; c < 3; c++ )
				{
					if( abs( pixels[x * 4 + c] - wanted[x][c] ) > 16 )
					{
						idStr::snPrintf( failure, sizeof( failure ), "its test drew column %d wrong (%d %d %d)", x,
							pixels[x * 4 + 0], pixels[x * 4 + 1], pixels[x * 4 + 2] );
						result = failure;
						break;
					}
				}
			}
		}
	}

	glUseProgram( 0 );
	glBindFramebuffer( GL_FRAMEBUFFER, 0 );
	glDeleteFramebuffers( 1, &framebuffer );
	glBindRenderbuffer( GL_RENDERBUFFER, 0 );
	glDeleteRenderbuffers( 1, &renderbuffer );
	glBindBuffer( GL_DRAW_INDIRECT_BUFFER, 0 );
	glBindBuffer( GL_ARRAY_BUFFER, 0 );
	glVertexAttribDivisor( 1, 0 );
	glBindVertexArray( 0 );
	glDeleteVertexArrays( 1, &vao );
	glDeleteBuffers( 4, buffers );
	glDeleteProgram( program );
	return result;
}

/*
=============
R_MDI_TestDriver

With every context (idRenderBackend::Init, before GL_SetDefaultState sets the caches): whether draws
are queued for multi draws indirect, and if so the flushing wrappers in front of glad's pointers (glad
loads them again with every context).
=============
*/
static void R_MDI_TestDriver()
{
	s_mdiNumCommands = 0;
	s_mdiBuffer = 0;
	s_mdiUsed = 0;
	s_mdiRingFailed = false;
	s_mdiRingFrame = ~( uint64_t )0;
	s_mdiAvailable = false;
	s_mdiThread = pthread_self();
	const char* failure = NULL;
	if( !R_MDI_ContextListsExtension( "GL_EXT_multi_draw_indirect" ) )
	{
		failure = "not listed by the driver";
	}
	else if( !GLAD_GL_EXT_multi_draw_indirect || glMultiDrawElementsIndirectEXT == NULL )
	{
		failure = "listed, but glMultiDrawElementsIndirectEXT did not load";
	}
	else
	{
		failure = R_MDI_RunTest();
	}
	s_mdiAvailable = failure == NULL;
	if( s_mdiAvailable )
	{
		R_MDI_InstallFlushWrappers();
	}
	common->Printf( "GL_EXT_multi_draw_indirect %s%s\n", s_mdiAvailable ? "used" : "not used: ", failure != NULL ? failure : "" );

	// a command's own instance (its base instance): the multi draws of several geometries of one material
	s_mdiBaseInstances = false;
	if( s_mdiAvailable )
	{
		const char* baseFailure = NULL;
		if( !R_MDI_ContextListsExtension( "GL_EXT_base_instance" ) )
		{
			baseFailure = "not listed by the driver";
		}
		else
		{
			baseFailure = R_MDI_RunBaseInstanceTest();
		}
		s_mdiBaseInstances = baseFailure == NULL;
		common->Printf( "GL_EXT_base_instance %s%s\n", s_mdiBaseInstances ? "used" : "not used: ", baseFailure != NULL ? baseFailure : "" );
	}
	// (the tests left GL_DRAW_INDIRECT_BUFFER unbound)
	s_mdiBoundIndirect = 0;
	s_mdiIndexRebind = glConfig.renderer_string != NULL && idStr::FindText( glConfig.renderer_string, "ANGLE", false ) >= 0;
}

// several geometries of one material as the commands of one multi draw, each reading its own instance: this context
// drew the base instance test right, multi draws are on (r_useMultiDrawIndirect) and this is the context's thread
bool R_MultiDrawBaseInstancesUsable()
{
	return s_mdiAvailable && s_mdiBaseInstances && r_useMultiDrawIndirect.GetBool() && pthread_equal( pthread_self(), s_mdiThread );
}

// the queue dropped and the multi draws off until the next context's test (the context is going away)
static void R_MDI_Discard()
{
	s_mdiNumCommands = 0;
	s_mdiAvailable = false;
	s_mdiBaseInstances = false;
}

// the frame's queued draws drawn (the swap is no GL call), its stats printed
static void R_MDI_EndFrame()
{
	R_MDI_Flush();
	if( r_showMultiDrawIndirectStats.GetBool() )
	{
		common->Printf( "multi draws indirect: %d, drawing %d draws (%d draw calls saved)%s\n", s_mdiCalls, s_mdiDraws,
			s_mdiDraws - s_mdiCalls, s_mdiAvailable ? "" : ", not used on this driver" );
	}
	s_mdiCalls = 0;
	s_mdiDraws = 0;
}
#endif

#if defined(ANDROID) && !defined(USE_VULKAN)
/*
=============
idRenderBackend::SetVertexAttribs

GLES 3.2: the attributes' formats are set when the layout changes (GLES 3.1 vertex attrib binding),
the vertex buffer is one glBindVertexBuffer kept at its phase (the vertices' offset modulo the
stride: the vertex cache's surfaces share a handful), and every draw starts at the surface's first
vertex as its base vertex (glDrawElementsBaseVertex, glDrawElementsInstancedBaseVertex). Going from
surface to surface of a buffer costs no GL call at all; on GLES 3.0 it was six glVertexAttribPointer
a surface.
=============
*/
static void R_VertexAttrib( GLuint attrib, GLint size, GLenum type, GLboolean normalized, size_t offset )
{
	glVertexAttribFormat( attrib, size, type, normalized, ( GLuint )offset );
	glVertexAttribBinding( attrib, VERTEX_BINDING );
}

void idRenderBackend::SetVertexAttribs( vertexLayoutType_t layout, unsigned int vertexBuffer, uintptr_t vertOffset )
{
	GLsizei stride;
	switch( layout )
	{
		case LAYOUT_DRAW_VERT:
			stride = sizeof( idDrawVert );
			break;
		case LAYOUT_DRAW_SHADOW_VERT:
			stride = sizeof( idShadowVert );
			break;
		case LAYOUT_DRAW_SHADOW_VERT_SKINNED:
			stride = sizeof( idShadowVertSkinned );
			break;
		default:
			assert( !"SetVertexAttribs: bad layout" );
			return;
	}
	const uintptr_t phase = vertOffset % ( uintptr_t )stride;
	currentBaseVertex = ( GLint )( vertOffset / ( uintptr_t )stride );

	const bool caching = r_useStateCaching.GetBool();
	if( vertexLayout != layout || !caching )
	{
		const bool drawVert = ( layout == LAYOUT_DRAW_VERT );
		const bool skinned = ( layout == LAYOUT_DRAW_SHADOW_VERT_SKINNED );

		glEnableVertexAttribArray( PC_ATTRIB_INDEX_VERTEX );
		if( drawVert )
		{
			glEnableVertexAttribArray( PC_ATTRIB_INDEX_NORMAL );
			glEnableVertexAttribArray( PC_ATTRIB_INDEX_ST );
			glEnableVertexAttribArray( PC_ATTRIB_INDEX_TANGENT );
		}
		else
		{
			glDisableVertexAttribArray( PC_ATTRIB_INDEX_NORMAL );
			glDisableVertexAttribArray( PC_ATTRIB_INDEX_ST );
			glDisableVertexAttribArray( PC_ATTRIB_INDEX_TANGENT );
		}
		if( drawVert || skinned )
		{
			glEnableVertexAttribArray( PC_ATTRIB_INDEX_COLOR );
			glEnableVertexAttribArray( PC_ATTRIB_INDEX_COLOR2 );
		}
		else
		{
			glDisableVertexAttribArray( PC_ATTRIB_INDEX_COLOR );
			glDisableVertexAttribArray( PC_ATTRIB_INDEX_COLOR2 );
		}

		switch( layout )
		{
			case LAYOUT_DRAW_VERT:
				R_VertexAttrib( PC_ATTRIB_INDEX_VERTEX, 3, GL_FLOAT, GL_FALSE, DRAWVERT_XYZ_OFFSET );
				R_VertexAttrib( PC_ATTRIB_INDEX_NORMAL, 4, GL_UNSIGNED_BYTE, GL_TRUE, DRAWVERT_NORMAL_OFFSET );
				R_VertexAttrib( PC_ATTRIB_INDEX_COLOR, 4, GL_UNSIGNED_BYTE, GL_TRUE, DRAWVERT_COLOR_OFFSET );
				R_VertexAttrib( PC_ATTRIB_INDEX_COLOR2, 4, GL_UNSIGNED_BYTE, GL_TRUE, DRAWVERT_COLOR2_OFFSET );
				R_VertexAttrib( PC_ATTRIB_INDEX_ST, 2, GL_HALF_FLOAT, GL_TRUE, DRAWVERT_ST_OFFSET );
				R_VertexAttrib( PC_ATTRIB_INDEX_TANGENT, 4, GL_UNSIGNED_BYTE, GL_TRUE, DRAWVERT_TANGENT_OFFSET );
				break;
			case LAYOUT_DRAW_SHADOW_VERT:
				R_VertexAttrib( PC_ATTRIB_INDEX_VERTEX, 4, GL_FLOAT, GL_FALSE, SHADOWVERT_XYZW_OFFSET );
				break;
			case LAYOUT_DRAW_SHADOW_VERT_SKINNED:
				R_VertexAttrib( PC_ATTRIB_INDEX_VERTEX, 4, GL_FLOAT, GL_FALSE, SHADOWVERTSKINNED_XYZW_OFFSET );
				R_VertexAttrib( PC_ATTRIB_INDEX_COLOR, 4, GL_UNSIGNED_BYTE, GL_TRUE, SHADOWVERTSKINNED_COLOR_OFFSET );
				R_VertexAttrib( PC_ATTRIB_INDEX_COLOR2, 4, GL_UNSIGNED_BYTE, GL_TRUE, SHADOWVERTSKINNED_COLOR2_OFFSET );
				break;
			default:
				break;
		}
		vertexLayout = layout;
	}

	if( currentVertexBuffer != vertexBuffer || currentVertOffset != phase || currentVertStride != stride || !caching )
	{
		glBindVertexBuffer( VERTEX_BINDING, vertexBuffer, ( GLintptr )phase, stride );
		currentVertexBuffer = vertexBuffer;
		currentVertOffset = phase;
		currentVertStride = stride;
	}
}

/*
=============
R_SetupInstanceAttributes

The per instance attributes of the USE_GPU_INSTANCING programs (gpuInstanceData_t): their formats, their binding and
its divisor are the vertex array object's for good; an instanced draw binds its instances' buffer and enables them
=============
*/
static void R_SetupInstanceAttributes();

/*
=============
idRenderBackend::BindIndexBuffer
=============
*/
void idRenderBackend::BindIndexBuffer( unsigned int indexBuffer )
{
	if( currentIndexBuffer != indexBuffer || !r_useStateCaching.GetBool() )
	{
		glBindBuffer( GL_ELEMENT_ARRAY_BUFFER, indexBuffer );
		currentIndexBuffer = indexBuffer;
	}
}

/*
=============
idRenderBackend::DrawWorldMergeRange

Draws merged world surfaces: 32 bit indexes from this frame's merge buffer
into the static vertex buffer, with whatever program and state is set up
=============
*/
void idRenderBackend::DrawWorldMergeRange( int firstIndex, int numIndexes )
{
	DrawStaticIndexRange( worldMergeIndexBuffer, firstIndex, numIndexes );
}

/*
=============
idRenderBackend::DrawStaticIndexRange

32 bit indexes counted from the first vertex of the static vertex buffer, from a buffer of this
frame: the world merge buffer or the merged world surfaces of the multi light draws
=============
*/
void idRenderBackend::DrawStaticIndexRange( unsigned int indexBuffer, int firstIndex, int numIndexes )
{
	if( numIndexes <= 0 || indexBuffer == 0 )
	{
		return;
	}

	idVertexBuffer* vertexBuffer = &vertexCache.staticData.vertexBuffer;

	renderProgManager.CommitUniforms( glStateBits );

	BindIndexBuffer( indexBuffer );

	// the indexes count from the first vertex of the static buffer
	SetVertexAttribs( LAYOUT_DRAW_VERT, ( unsigned int )vertexBuffer->GetAPIObject(), 0 );

	glDrawElementsBaseVertex( GL_TRIANGLES, numIndexes, GL_UNSIGNED_INT, ( const void* )( ( uintptr_t )firstIndex * sizeof( uint32 ) ), currentBaseVertex );

	pc.c_drawElements++;
	pc.c_drawIndexes += numIndexes;
	pc.c_drawsByCategory[drawCategory]++;
	pc.c_indexesByCategory[drawCategory] += numIndexes;
}

/*
=============
R_StreamInstanceData

Per instance data goes into a persistently mapped ring for the frame, where the
GPU is done with the slot, instead of a new glBufferData allocation per draw.
A frame whose slot the GPU still reads gets false like a driver without the ring:
the caller's orphaned buffer, no wait.
=============
*/
static idGLBufferRing*	s_instanceRing = NULL;		// destroyed in idRenderBackend::Shutdown
// the frame the ring's slot was last written in: a later frame starts it over (a slot compare missed a frame that comes
// back to the same slot after frames that streamed nothing, and went on appending until the slot was full)
static uint64_t			s_instanceRingFrame = ~( uint64_t )0;
static int				s_instanceRingSlot = -1;
static GLsizeiptr		s_instanceRingUsed = 0;
static const GLsizeiptr	INSTANCE_RING_SIZE = 1024 * 1024;

static bool R_StreamInstanceData( const void* data, GLsizeiptr bytes, GLuint& buffer, GLintptr& offset )
{
	if( !R_HasBufferStorage() || bytes > INSTANCE_RING_SIZE )
	{
		return false;
	}
	if( s_instanceRing == NULL )
	{
		s_instanceRing = new idGLBufferRing;
		if( !s_instanceRing->Create( GL_COPY_WRITE_BUFFER, INSTANCE_RING_SIZE, true ) || !s_instanceRing->IsPersistent() )
		{
			s_instanceRing->Destroy();
			// keep the object, so the check above fails fast from now on
			return false;
		}
	}
	if( !s_instanceRing->IsPersistent() || !g_frameFences.CurrentSlotFree() )
	{
		return false;
	}

	const int slot = g_frameFences.CurrentSlot();
	if( g_frameFences.FrameIndex() != s_instanceRingFrame )
	{
		s_instanceRingFrame = g_frameFences.FrameIndex();
		s_instanceRingSlot = slot;
		s_instanceRingUsed = 0;
	}
	if( s_instanceRingUsed + bytes > INSTANCE_RING_SIZE )
	{
		return false;
	}

	byte* mapped = ( byte* )s_instanceRing->PersistentPointer( slot );
	if( mapped == NULL )
	{
		return false;
	}
	memcpy( mapped + s_instanceRingUsed, data, bytes );
	s_instanceRing->FlushRange( slot, s_instanceRingUsed, bytes );

	buffer = s_instanceRing->Buffer( slot );
	offset = s_instanceRingUsed;
	s_instanceRingUsed += ( bytes + 255 ) & ~( GLsizeiptr )255;
	return true;
}

static void R_ShutdownInstanceStream()
{
	if( s_instanceRing != NULL )
	{
		s_instanceRing->Destroy();
		delete s_instanceRing;
		s_instanceRing = NULL;
	}
	s_instanceRingSlot = -1;
	s_instanceRingFrame = ~( uint64_t )0;
	s_instanceRingUsed = 0;
}

/*
=============
idRenderBackend::UploadLightBatchData

The light data of the multi light draws of a view, for glBindBufferRange at binding 1. A ring of
uniform buffers, a slot per frame the fences protect, persistently mapped when the driver has
EXT_buffer_storage; otherwise a buffer of its own that is orphaned for every upload.
=============
*/
static idGLBufferRing*	s_lightBatchRing = NULL;
static uint64_t			s_lightBatchRingFrame = ~( uint64_t )0;	// as s_instanceRingFrame
static int				s_lightBatchRingSlot = -1;
static GLsizeiptr		s_lightBatchRingUsed = 0;
static GLuint			s_lightBatchBuffer = 0;
static const GLsizeiptr	LIGHT_BATCH_RING_SIZE = 512 * 1024;

bool idRenderBackend::UploadLightBatchData( const float* data, int numVec4s, unsigned int& buffer, int& offset )
{
	const GLsizeiptr bytes = ( GLsizeiptr )numVec4s * 4 * sizeof( float );
	const GLsizeiptr alignment = Max( ( GLsizeiptr )glConfig.uniformBufferOffsetAlignment, ( GLsizeiptr )16 );

	if( R_HasBufferStorage() && bytes <= LIGHT_BATCH_RING_SIZE )
	{
		if( s_lightBatchRing == NULL )
		{
			s_lightBatchRing = new idGLBufferRing;
			if( !s_lightBatchRing->Create( GL_COPY_WRITE_BUFFER, LIGHT_BATCH_RING_SIZE, true ) || !s_lightBatchRing->IsPersistent() )
			{
				// keep the object, the persistent path is off from now on
				s_lightBatchRing->Destroy();
			}
		}
		// (a slot the GPU still reads is left to it: the orphaned buffer below)
		if( s_lightBatchRing->IsPersistent() && g_frameFences.CurrentSlotFree() )
		{
			const int slot = g_frameFences.CurrentSlot();
			if( g_frameFences.FrameIndex() != s_lightBatchRingFrame )
			{
				s_lightBatchRingFrame = g_frameFences.FrameIndex();
				s_lightBatchRingSlot = slot;
				s_lightBatchRingUsed = 0;
			}
			const GLsizeiptr start = ( s_lightBatchRingUsed + alignment - 1 ) / alignment * alignment;
			byte* mapped = ( byte* )s_lightBatchRing->PersistentPointer( slot );
			if( mapped != NULL && start + bytes <= LIGHT_BATCH_RING_SIZE )
			{
				memcpy( mapped + start, data, bytes );
				s_lightBatchRing->FlushRange( slot, start, bytes );
				s_lightBatchRingUsed = start + bytes;
				buffer = s_lightBatchRing->Buffer( slot );
				offset = ( int )start;
				return true;
			}
		}
	}

	// a fresh allocation, the driver renames the storage the GPU may still read
	if( s_lightBatchBuffer == 0 )
	{
		glGenBuffers( 1, &s_lightBatchBuffer );
	}
	glBindBuffer( GL_UNIFORM_BUFFER, s_lightBatchBuffer );
	glBufferData( GL_UNIFORM_BUFFER, bytes, data, GL_STREAM_DRAW );
	glBindBuffer( GL_UNIFORM_BUFFER, 0 );
	buffer = s_lightBatchBuffer;
	offset = 0;
	return s_lightBatchBuffer != 0;
}

static void R_ShutdownLightBatchStream()
{
	if( s_lightBatchRing != NULL )
	{
		s_lightBatchRing->Destroy();
		delete s_lightBatchRing;
		s_lightBatchRing = NULL;
	}
	if( s_lightBatchBuffer != 0 )
	{
		glDeleteBuffers( 1, &s_lightBatchBuffer );
		s_lightBatchBuffer = 0;
	}
	s_lightBatchRingSlot = -1;
	s_lightBatchRingFrame = ~( uint64_t )0;
	s_lightBatchRingUsed = 0;
}

/*
=============
idRenderBackend::UploadLightBatchIndexes

The merged world surfaces of the multi light draws of a view, 32 bit indexes counted from the
first vertex of the static vertex buffer like the world merge ones (DrawStaticIndexRange). A ring
with a slot per frame like the light data, or a buffer of its own orphaned for every upload.
=============
*/
static idGLBufferRing*	s_lightBatchIndexRing = NULL;
static uint64_t			s_lightBatchIndexRingFrame = ~( uint64_t )0;	// as s_instanceRingFrame
static int				s_lightBatchIndexRingSlot = -1;
static GLsizeiptr		s_lightBatchIndexRingUsed = 0;
static GLuint			s_lightBatchIndexBuffer = 0;
static const GLsizeiptr	LIGHT_BATCH_INDEX_RING_SIZE = 2 * 1024 * 1024;

bool idRenderBackend::UploadLightBatchIndexes( const uint32* indexes, int numIndexes, unsigned int& buffer, int& firstIndex )
{
	const GLsizeiptr bytes = ( GLsizeiptr )numIndexes * ( GLsizeiptr )sizeof( uint32 );
	if( bytes <= 0 )
	{
		return false;
	}

	if( R_HasBufferStorage() && bytes <= LIGHT_BATCH_INDEX_RING_SIZE )
	{
		if( s_lightBatchIndexRing == NULL )
		{
			// managed through the copy target, binding it as element buffer would change the VAO
			s_lightBatchIndexRing = new idGLBufferRing;
			if( !s_lightBatchIndexRing->Create( GL_COPY_WRITE_BUFFER, LIGHT_BATCH_INDEX_RING_SIZE, true ) || !s_lightBatchIndexRing->IsPersistent() )
			{
				// keep the object, the persistent path is off from now on
				s_lightBatchIndexRing->Destroy();
			}
		}
		if( s_lightBatchIndexRing->IsPersistent() && g_frameFences.CurrentSlotFree() )
		{
			const int slot = g_frameFences.CurrentSlot();
			if( g_frameFences.FrameIndex() != s_lightBatchIndexRingFrame )
			{
				s_lightBatchIndexRingFrame = g_frameFences.FrameIndex();
				s_lightBatchIndexRingSlot = slot;
				s_lightBatchIndexRingUsed = 0;
			}
			const GLsizeiptr start = ( s_lightBatchIndexRingUsed + 255 ) & ~( GLsizeiptr )255;
			byte* mapped = ( byte* )s_lightBatchIndexRing->PersistentPointer( slot );
			if( mapped != NULL && start + bytes <= LIGHT_BATCH_INDEX_RING_SIZE )
			{
				memcpy( mapped + start, indexes, bytes );
				s_lightBatchIndexRing->FlushRange( slot, start, bytes );
				s_lightBatchIndexRingUsed = start + bytes;
				buffer = s_lightBatchIndexRing->Buffer( slot );
				firstIndex = ( int )( start / ( GLsizeiptr )sizeof( uint32 ) );
				return true;
			}
		}
	}

	// a fresh allocation, the driver renames the storage the GPU may still read
	if( s_lightBatchIndexBuffer == 0 )
	{
		glGenBuffers( 1, &s_lightBatchIndexBuffer );
	}
	glBindBuffer( GL_COPY_WRITE_BUFFER, s_lightBatchIndexBuffer );
	glBufferData( GL_COPY_WRITE_BUFFER, bytes, indexes, GL_STREAM_DRAW );
	glBindBuffer( GL_COPY_WRITE_BUFFER, 0 );
	buffer = s_lightBatchIndexBuffer;
	firstIndex = 0;
	return s_lightBatchIndexBuffer != 0;
}

static void R_ShutdownLightBatchIndexStream()
{
	if( s_lightBatchIndexRing != NULL )
	{
		s_lightBatchIndexRing->Destroy();
		delete s_lightBatchIndexRing;
		s_lightBatchIndexRing = NULL;
	}
	if( s_lightBatchIndexBuffer != 0 )
	{
		glDeleteBuffers( 1, &s_lightBatchIndexBuffer );
		s_lightBatchIndexBuffer = 0;
	}
	s_lightBatchIndexRingSlot = -1;
	s_lightBatchIndexRingFrame = ~( uint64_t )0;
	s_lightBatchIndexRingUsed = 0;
}
#endif

/*
=============
R_GetDrawBuffers

The vertex and the index buffer of a vertex cache handle pair, NULL when the frame data is stale
=============
*/
static bool R_GetDrawBuffers( vertCacheHandle_t vbHandle, vertCacheHandle_t ibHandle, idVertexBuffer*& vertexBuffer, idIndexBuffer*& indexBuffer, const char* caller )
{
	if( vertexCache.CacheIsStatic( vbHandle ) )
	{
		vertexBuffer = &vertexCache.staticData.vertexBuffer;
	}
	else
	{
		const uint64 frameNum = ( int )( vbHandle >> VERTCACHE_FRAME_SHIFT ) & VERTCACHE_FRAME_MASK;
		if( vbHandle == 0 || frameNum != ( ( vertexCache.currentFrame - 1 ) & VERTCACHE_FRAME_MASK ) )	// (0: no allocation)
		{
			idLib::Warning( "%s, vertexBuffer == NULL", caller );
			return false;
		}
		vertexBuffer = &vertexCache.frameData[vertexCache.drawListNum].vertexBuffer;
	}

	if( vertexCache.CacheIsStatic( ibHandle ) )
	{
		indexBuffer = &vertexCache.staticData.indexBuffer;
	}
	else
	{
		const uint64 frameNum = ( int )( ibHandle >> VERTCACHE_FRAME_SHIFT ) & VERTCACHE_FRAME_MASK;
		if( ibHandle == 0 || frameNum != ( ( vertexCache.currentFrame - 1 ) & VERTCACHE_FRAME_MASK ) )
		{
			idLib::Warning( "%s, indexBuffer == NULL", caller );
			return false;
		}
		indexBuffer = &vertexCache.frameData[vertexCache.drawListNum].indexBuffer;
	}
	return true;
}

/*
=============
idRenderBackend::DrawElementsWithCounters
=============
*/
#if defined(ANDROID) && !defined(USE_VULKAN)
// the per instance attributes of the USE_GPU_INSTANCING programs, see gpuInstanceData_t
static const GLuint instanceMVPAttribs[4] = { 1, 5, 6, 7 };
static const GLuint instanceModelViewAttribs[4] = { 10, 11, 12, 13 };
static const GLuint instanceLocalViewOriginAttrib = 14;
static const GLuint instanceLocalLightOriginAttrib = 15;
static bool s_instanceAttribsOn = false;		// R_InstanceAttribsOn

/*
=============
R_UploadInstances

The per instance data into the persistent ring, or into a buffer of its own orphaned for every draw.
Leaves the buffer bound to GL_ARRAY_BUFFER.
=============
*/
static void R_UploadInstances( const gpuInstanceData_t* instances, int instanceCount, unsigned int& fallbackBuffer, GLuint& instanceBuffer, GLintptr& instanceOffset )
{
	const GLsizeiptr instanceBytes = sizeof( gpuInstanceData_t ) * instanceCount;
	if( !R_StreamInstanceData( instances, instanceBytes, instanceBuffer, instanceOffset ) )
	{
		// no persistent mapping: a fresh allocation per draw
		if( fallbackBuffer == 0 )
		{
			GLuint buffer = 0;
			glGenBuffers( 1, &buffer );
			fallbackBuffer = buffer;
		}
		instanceBuffer = ( GLuint )fallbackBuffer;
		instanceOffset = 0;
		glBindBuffer( GL_ARRAY_BUFFER, instanceBuffer );
		glBufferData( GL_ARRAY_BUFFER, instanceBytes, instances, GL_STREAM_DRAW );
	}
	// (no GL_ARRAY_BUFFER binding after: the draw takes the buffer by glBindVertexBuffer, every upload binds its own)
}

static void R_InstanceFormat( GLuint attrib, int firstFloat )
{
	glVertexAttribFormat( attrib, 4, GL_FLOAT, GL_FALSE, ( GLuint )( firstFloat * sizeof( float ) ) );
	glVertexAttribBinding( attrib, INSTANCE_BINDING );
}

static void R_SetupInstanceAttributes()
{
	for( int row = 0; row < 4; ++row )
	{
		R_InstanceFormat( instanceMVPAttribs[row], row * 4 );
		R_InstanceFormat( instanceModelViewAttribs[row], 16 + row * 4 );
	}
	R_InstanceFormat( instanceLocalViewOriginAttrib, 32 );
	R_InstanceFormat( instanceLocalLightOriginAttrib, 36 );
	glVertexBindingDivisor( INSTANCE_BINDING, 1 );
	s_instanceAttribsOn = false;
}

// the instances' data of an instanced draw: one binding for all of its attributes
static void R_BindInstances( GLuint instanceBuffer, GLintptr instanceOffset )
{
	glBindVertexBuffer( INSTANCE_BINDING, instanceBuffer, instanceOffset, sizeof( gpuInstanceData_t ) );
}

// The instance attribute arrays, enabled with the first instanced draw and left so: only the USE_GPU_INSTANCING
// programs have attributes at their locations (attribsPC), the others read nothing there, so no draw reads instances
// of a ring since reused. Enabled and disabled around every instanced draw they were 20 of the GL calls of each
// (stand, 2026-12-17: 182 a frame, the multi draws and instances cost more calls than they saved). The vertex array
// object's state: R_SetupInstanceAttributes (a new context's) forgets it.

static void R_InstanceAttribsOn()
{
	if( s_instanceAttribsOn )
	{
		return;
	}
	for( int row = 0; row < 4; ++row )
	{
		glEnableVertexAttribArray( instanceMVPAttribs[row] );
		glEnableVertexAttribArray( instanceModelViewAttribs[row] );
	}
	glEnableVertexAttribArray( instanceLocalViewOriginAttrib );
	glEnableVertexAttribArray( instanceLocalLightOriginAttrib );
	s_instanceAttribsOn = true;
}

/*
=============
idRenderBackend::DrawInstancedQuads

Six vertexes for every instance, the program makes them from gl_VertexID and the instances' data:
one glDrawArraysInstanced, no vertex array read
=============
*/
void idRenderBackend::DrawInstancedQuads( const gpuInstanceData_t* instances, int instanceCount )
{
	if( instances == NULL || instanceCount <= 0 )
	{
		return;
	}
	renderProgManager.CommitUniforms( glStateBits );

	GLuint instanceBuffer = 0;
	GLintptr instanceOffset = 0;
	R_UploadInstances( instances, instanceCount, gpuInstanceBuffer, instanceBuffer, instanceOffset );
	R_BindInstances( instanceBuffer, instanceOffset );
	R_InstanceAttribsOn();

	glDrawArraysInstanced( GL_TRIANGLES, 0, 6, instanceCount );
	pc.c_instancedDraws++;
	pc.c_instances += instanceCount;


	pc.c_drawElements++;
	pc.c_drawIndexes += 6 * instanceCount;
	pc.c_drawsByCategory[drawCategory]++;
	pc.c_indexesByCategory[drawCategory] += 6 * instanceCount;
}

void idRenderBackend::DrawElementsWithCounters( const drawSurf_t* surf, const gpuInstanceData_t* instances, int instanceCount,
		bool forceInstanced )
{
	// the first surface of a merged world group draws the whole group
	if( worldMergeSurf != NULL && surf == worldMergeSurf )
	{
		DrawWorldMergeRange( worldMergeFirstIndex, worldMergeNumIndexes );
		return;
	}

	const bool useInstancing = ( instances != NULL && ( instanceCount > 1 || ( forceInstanced && instanceCount == 1 ) ) );

	idVertexBuffer* vertexBuffer;
	idIndexBuffer* indexBuffer;
	if( !R_GetDrawBuffers( surf->ambientCache, surf->indexCache, vertexBuffer, indexBuffer, "RB_DrawElementsWithCounters" ) )
	{
		return;
	}
	const uintptr_t vertOffset = ( uintptr_t )( ( surf->ambientCache >> VERTCACHE_OFFSET_SHIFT ) & VERTCACHE_OFFSET_MASK );
	const GLintptr indexOffset = ( GLintptr )( ( surf->indexCache >> VERTCACHE_OFFSET_SHIFT ) & VERTCACHE_OFFSET_MASK );

	RENDERLOG_PRINTF( "Binding Buffers: %p:%i %p:%i\n", vertexBuffer, ( int )vertOffset, indexBuffer, ( int )indexOffset );

	if( surf->jointCache )
	{
		// DG: this happens all the time in the erebus1 map with blendlight.vfp,
		// so don't call assert (through verify) here until it's fixed (if fixable)
		// RB: it would require an additional blend light skinned shader
		if( !renderProgManager.ShaderUsesJoints() )
		{
			return;
		}

		idUniformBuffer jointBuffer;
		if( !vertexCache.GetJointBuffer( surf->jointCache, &jointBuffer ) )
		{
			idLib::Warning( "RB_DrawElementsWithCounters, jointBuffer == NULL" );
			return;
		}
		assert( ( jointBuffer.GetOffset() & ( glConfig.uniformBufferOffsetAlignment - 1 ) ) == 0 );
		glBindBufferRange( GL_UNIFORM_BUFFER, 0, jointBuffer.GetAPIObject(), jointBuffer.GetOffset(), jointBuffer.GetSize() );
	}
	else if( !verify( !renderProgManager.ShaderUsesJoints() || renderProgManager.ShaderHasOptionalSkinning() ) )
	{
		return;
	}

	renderProgManager.CommitUniforms( glStateBits );

	BindIndexBuffer( ( unsigned int )indexBuffer->GetAPIObject() );
	SetVertexAttribs( LAYOUT_DRAW_VERT, ( unsigned int )vertexBuffer->GetAPIObject(), vertOffset );

	const GLsizei numIndexes = r_singleTriangle.GetBool() ? 3 : surf->numIndexes;
	if( useInstancing && batchInstanceSurfs != NULL && instanceCount > 1 && instanceCount <= MDI_MAX_COMMANDS
			&& !surf->jointCache && R_MultiDrawBaseInstancesUsable() )
	{
		// Several geometries of one material, in these buffers at this vertex phase (R_BuildGPUInstanceBatch): a command
		// each, its instance the base instance, in one multi draw
		static mdiCommand_t commands[MDI_MAX_COMMANDS];
		int numDrawn = 0;
		for( int i = 0; i < instanceCount; i++ )
		{
			const drawSurf_t* s = batchInstanceSurfs[i];
			const uintptr_t vo = ( uintptr_t )( ( s->ambientCache >> VERTCACHE_OFFSET_SHIFT ) & VERTCACHE_OFFSET_MASK );
			const uintptr_t io = ( uintptr_t )( ( s->indexCache >> VERTCACHE_OFFSET_SHIFT ) & VERTCACHE_OFFSET_MASK );
			mdiCommand_t& c = commands[i];
			c.count = r_singleTriangle.GetBool() ? 3 : ( GLuint )s->numIndexes;
			c.instanceCount = 1;
			c.firstIndex = ( GLuint )( io / sizeof( triIndex_t ) );
			c.baseVertex = ( GLint )( vo / sizeof( idDrawVert ) );
			c.reservedMustBeZero = ( GLuint )i;
			numDrawn += s->numIndexes;
		}

		// (the queued draws first: they come before these)
		R_MDI_Flush();
		GLuint instanceBuffer = 0;
		GLintptr instanceOffset = 0;
		R_UploadInstances( instances, instanceCount, gpuInstanceBuffer, instanceBuffer, instanceOffset );
		R_BindInstances( instanceBuffer, instanceOffset );
		R_InstanceAttribsOn();

		R_MDI_DrawCommands( commands, instanceCount, ( GLuint )indexBuffer->GetAPIObject() );

		pc.c_drawElements += instanceCount;
		pc.c_drawIndexes += numDrawn;
		pc.c_drawsByCategory[drawCategory] += instanceCount;
		pc.c_indexesByCategory[drawCategory] += numDrawn;
		return;
	}
	if( useInstancing )
	{
		GLuint instanceBuffer = 0;
		GLintptr instanceOffset = 0;
		R_UploadInstances( instances, instanceCount, gpuInstanceBuffer, instanceBuffer, instanceOffset );
		R_BindInstances( instanceBuffer, instanceOffset );
		R_InstanceAttribsOn();

		glDrawElementsInstancedBaseVertex( GL_TRIANGLES, numIndexes, GL_INDEX_TYPE, ( triIndex_t* )indexOffset, instanceCount, currentBaseVertex );
		pc.c_instancedDraws++;
		pc.c_instances += instanceCount;

	}
	else if( !R_MDI_Queue( currentIndexBuffer, numIndexes, indexOffset, currentBaseVertex ) )
	{
		glDrawElementsBaseVertex( GL_TRIANGLES, numIndexes, GL_INDEX_TYPE, ( triIndex_t* )indexOffset, currentBaseVertex );
	}

	const int numDrawn = surf->numIndexes * ( useInstancing ? instanceCount : 1 );
	pc.c_drawElements++;
	pc.c_drawIndexes += numDrawn;
	pc.c_drawsByCategory[drawCategory]++;
	pc.c_indexesByCategory[drawCategory] += numDrawn;
}
#else
void idRenderBackend::DrawElementsWithCounters( const drawSurf_t* surf )
{
	idVertexBuffer* vertexBuffer;
	idIndexBuffer* indexBuffer;
	if( !R_GetDrawBuffers( surf->ambientCache, surf->indexCache, vertexBuffer, indexBuffer, "RB_DrawElementsWithCounters" ) )
	{
		return;
	}
	const int vertOffset = ( int )( surf->ambientCache >> VERTCACHE_OFFSET_SHIFT ) & VERTCACHE_OFFSET_MASK;
	// RB: 64 bit fixes, changed int to GLintptr
	const GLintptr indexOffset = ( GLintptr )( surf->indexCache >> VERTCACHE_OFFSET_SHIFT ) & VERTCACHE_OFFSET_MASK;
	// RB end

	RENDERLOG_PRINTF( "Binding Buffers: %p:%i %p:%i\n", vertexBuffer, vertOffset, indexBuffer, indexOffset );

	if( surf->jointCache )
	{
		// DG: this happens all the time in the erebus1 map with blendlight.vfp,
		// so don't call assert (through verify) here until it's fixed (if fixable)
		// else the game crashes on linux when using debug builds

		// FIXME: fix this properly if possible?
		// RB: yes but it would require an additional blend light skinned shader
		//if( !verify( renderProgManager.ShaderUsesJoints() ) )
		if( !renderProgManager.ShaderUsesJoints() )
			// DG end
		{
			return;
		}
	}
	else
	{
		if( !verify( !renderProgManager.ShaderUsesJoints() || renderProgManager.ShaderHasOptionalSkinning() ) )
		{
			return;
		}
	}

	if( surf->jointCache )
	{
		idUniformBuffer jointBuffer;
		if( !vertexCache.GetJointBuffer( surf->jointCache, &jointBuffer ) )
		{
			idLib::Warning( "RB_DrawElementsWithCounters, jointBuffer == NULL" );
			return;
		}
		assert( ( jointBuffer.GetOffset() & ( glConfig.uniformBufferOffsetAlignment - 1 ) ) == 0 );

		// RB: 64 bit fixes, changed GLuint to GLintptr
		const GLintptr ubo = jointBuffer.GetAPIObject();
		// RB end

		glBindBufferRange( GL_UNIFORM_BUFFER, 0, ubo, jointBuffer.GetOffset(), jointBuffer.GetSize() );
	}

	renderProgManager.CommitUniforms( glStateBits );

	if( glConfig.directStateAccess )
	{
		// RB: 64 bit fixes, changed GLuint to GLintptr
		if( ( GLintptr )currentIndexBuffer != ( GLintptr )indexBuffer->GetAPIObject() || !r_useStateCaching.GetBool() )
		{
			glVertexArrayElementBuffer( glConfig.global_vao, indexBuffer->GetAPIObject() );
			currentIndexBuffer = ( GLintptr )indexBuffer->GetAPIObject();
		}

		if( ( vertexLayout != LAYOUT_DRAW_VERT ) || ( ( GLintptr )currentVertexBuffer != ( GLintptr )vertexBuffer->GetAPIObject() ) || !r_useStateCaching.GetBool() )
		{
			glVertexArrayVertexBuffer( glConfig.global_vao, 0, vertexBuffer->GetAPIObject(), 0, sizeof( idDrawVert ) );
			currentVertexBuffer = ( GLintptr )vertexBuffer->GetAPIObject();

			glEnableVertexArrayAttrib( glConfig.global_vao, PC_ATTRIB_INDEX_VERTEX );
			glEnableVertexArrayAttrib( glConfig.global_vao, PC_ATTRIB_INDEX_NORMAL );
			glEnableVertexArrayAttrib( glConfig.global_vao, PC_ATTRIB_INDEX_COLOR );
			glEnableVertexArrayAttrib( glConfig.global_vao, PC_ATTRIB_INDEX_COLOR2 );
			glEnableVertexArrayAttrib( glConfig.global_vao, PC_ATTRIB_INDEX_ST );
			glEnableVertexArrayAttrib( glConfig.global_vao, PC_ATTRIB_INDEX_TANGENT );

			glVertexArrayAttribFormat( glConfig.global_vao, PC_ATTRIB_INDEX_VERTEX, 3, GL_FLOAT, GL_FALSE, DRAWVERT_XYZ_OFFSET );
			glVertexArrayAttribFormat( glConfig.global_vao, PC_ATTRIB_INDEX_NORMAL, 4, GL_UNSIGNED_BYTE, GL_TRUE, DRAWVERT_NORMAL_OFFSET );
			glVertexArrayAttribFormat( glConfig.global_vao, PC_ATTRIB_INDEX_COLOR, 4, GL_UNSIGNED_BYTE, GL_TRUE, DRAWVERT_COLOR_OFFSET );
			glVertexArrayAttribFormat( glConfig.global_vao, PC_ATTRIB_INDEX_COLOR2, 4, GL_UNSIGNED_BYTE, GL_TRUE, DRAWVERT_COLOR2_OFFSET );
			glVertexArrayAttribFormat( glConfig.global_vao, PC_ATTRIB_INDEX_ST, 2, GL_HALF_FLOAT, GL_TRUE, DRAWVERT_ST_OFFSET );
			glVertexArrayAttribFormat( glConfig.global_vao, PC_ATTRIB_INDEX_TANGENT, 4, GL_UNSIGNED_BYTE, GL_TRUE, DRAWVERT_TANGENT_OFFSET );

			glVertexArrayAttribBinding( glConfig.global_vao, PC_ATTRIB_INDEX_VERTEX, 0 );
			glVertexArrayAttribBinding( glConfig.global_vao, PC_ATTRIB_INDEX_NORMAL, 0 );
			glVertexArrayAttribBinding( glConfig.global_vao, PC_ATTRIB_INDEX_COLOR, 0 );
			glVertexArrayAttribBinding( glConfig.global_vao, PC_ATTRIB_INDEX_COLOR2, 0 );
			glVertexArrayAttribBinding( glConfig.global_vao, PC_ATTRIB_INDEX_ST, 0 );
			glVertexArrayAttribBinding( glConfig.global_vao, PC_ATTRIB_INDEX_TANGENT, 0 );

			vertexLayout = LAYOUT_DRAW_VERT;
		}
		glBindVertexArray( glConfig.global_vao );
	}
	else
	{
		// RB: 64 bit fixes, changed GLuint to GLintptr
		if( ( GLintptr )currentIndexBuffer != ( GLintptr )indexBuffer->GetAPIObject() || !r_useStateCaching.GetBool() )
		{
			glBindBuffer( GL_ELEMENT_ARRAY_BUFFER, ( GLintptr )indexBuffer->GetAPIObject() );
			currentIndexBuffer = ( GLintptr )indexBuffer->GetAPIObject();
		}

		if( ( vertexLayout != LAYOUT_DRAW_VERT ) || ( ( GLintptr )currentVertexBuffer != ( GLintptr )vertexBuffer->GetAPIObject() ) || !r_useStateCaching.GetBool() )
		{
			glBindBuffer( GL_ARRAY_BUFFER, ( GLintptr )vertexBuffer->GetAPIObject() );
			currentVertexBuffer = ( GLintptr )vertexBuffer->GetAPIObject();

			glEnableVertexAttribArray( PC_ATTRIB_INDEX_VERTEX );
			glEnableVertexAttribArray( PC_ATTRIB_INDEX_NORMAL );
			glEnableVertexAttribArray( PC_ATTRIB_INDEX_COLOR );
			glEnableVertexAttribArray( PC_ATTRIB_INDEX_COLOR2 );
			glEnableVertexAttribArray( PC_ATTRIB_INDEX_ST );
			glEnableVertexAttribArray( PC_ATTRIB_INDEX_TANGENT );

			glVertexAttribPointer( PC_ATTRIB_INDEX_VERTEX, 3, GL_FLOAT, GL_FALSE, sizeof( idDrawVert ), ( void* )( DRAWVERT_XYZ_OFFSET ) );
			glVertexAttribPointer( PC_ATTRIB_INDEX_NORMAL, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof( idDrawVert ), ( void* )( DRAWVERT_NORMAL_OFFSET ) );
			glVertexAttribPointer( PC_ATTRIB_INDEX_COLOR, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof( idDrawVert ), ( void* )( DRAWVERT_COLOR_OFFSET ) );
			glVertexAttribPointer( PC_ATTRIB_INDEX_COLOR2, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof( idDrawVert ), ( void* )( DRAWVERT_COLOR2_OFFSET ) );
			glVertexAttribPointer( PC_ATTRIB_INDEX_ST, 2, GL_HALF_FLOAT, GL_TRUE, sizeof( idDrawVert ), ( void* )( DRAWVERT_ST_OFFSET ) );
			glVertexAttribPointer( PC_ATTRIB_INDEX_TANGENT, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof( idDrawVert ), ( void* )( DRAWVERT_TANGENT_OFFSET ) );

			vertexLayout = LAYOUT_DRAW_VERT;
		}
	}
	// RB end

	glDrawElementsBaseVertex( GL_TRIANGLES, r_singleTriangle.GetBool() ? 3 : surf->numIndexes,
							  GL_INDEX_TYPE, ( triIndex_t* )indexOffset, vertOffset / sizeof( idDrawVert ) );
	pc.c_drawElements++;
	pc.c_drawIndexes += surf->numIndexes;
}
#endif


/*
=========================================================================================================

GL COMMANDS

=========================================================================================================
*/

/*
==================
idRenderBackend::GL_StartFrame
==================
*/
void idRenderBackend::GL_StartFrame()
{
	// The launcher's GL synchronization (off unless asked for): the CPU gives the GPU up to 16 ms, then up to 50 ms
	// more, to finish the last frame before this one is recorded. No pass is open here and nothing is flushed: the
	// fence is the last GL call before the swap, which sent it (GL_BlockingSwapBuffers). A frame the GPU takes longer
	// over is recorded all the same, no buffer depends on this wait (g_frameFences keeps those).
	if( renderSync[swapIndex] != nullptr )
	{
		const GLsync glSync = renderSync[swapIndex];
		if( glClientWaitSync( glSync, 0, 16 * 1000 * 1000 ) == GL_TIMEOUT_EXPIRED )
		{
			glClientWaitSync( glSync, 0, 50 * 1000 * 1000 );
		}
		glDeleteSync( glSync );
		renderSync[swapIndex] = nullptr;
	}

	// If we have a stereo pixel format, this will draw to both
	// the back left and back right buffers, which will have a
	// performance penalty.
#ifndef ANDROID
	if (glConfig.directStateAccess) {
		glNamedFramebufferDrawBuffer(0, GL_BACK);
	}
	else
	{
		glDrawBuffer(GL_BACK);
	}
#endif
}

/*
==================
idRenderBackend::GL_EndFrame
==================
*/
void idRenderBackend::GL_EndFrame()
{
	// Fix for the steam overlay not showing up while in game without Shell/Debug/Console/Menu also rendering
	glColorMask( 1, 1, 1, 1 );
	
	//glFlush();
}

/*
========================
GL_SetDefaultState

This should initialize all GL state that any part of the entire program
may touch, including the editor.
========================
*/
void idRenderBackend::GL_SetDefaultState()
{
	RENDERLOG_PRINTF( "--- GL_SetDefaultState ---\n" );

#ifndef ANDROID
	glClearDepth( 1.0f );
#else
    glClearDepthf( 1.0f );
#endif
	// make sure our GL state vector is set correctly
	memset( &glcontext.tmu, 0, sizeof( glcontext.tmu ) );
	glcontext.activeTextureUnit = -1;
	currenttmu = 0;
	currentVertexBuffer = 0;
	currentIndexBuffer = 0;
	currentFramebuffer = 0;
	vertexLayout = LAYOUT_UNKNOWN;
#if defined(ANDROID) && !defined(USE_VULKAN)
	currentVertOffset = ~( uintptr_t )0;
	currentVertStride = 0;
	currentBaseVertex = 0;
	R_SetupInstanceAttributes();
#endif
	polyOfsScale = 0.0f;
	polyOfsBias = 0.0f;
	glStateBits = 0;
	
	hdrAverageLuminance = 0;
	hdrMaxLuminance = 0;
	hdrTime = 0;
	hdrKey = 0;
	
	GL_State( 0, true );
	
	// RB begin
	Framebuffer::Unbind();
	// RB end
	
#if 0
	// These are changed by GL_Cull
	glCullFace( GL_FRONT_AND_BACK );
	glEnable( GL_CULL_FACE );
	
	// These are changed by GL_State
	glColorMask( GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE );
	glBlendFunc( GL_ONE, GL_ZERO );
	glDepthMask( GL_TRUE );
	glDepthFunc( GL_LESS );
	glDisable( GL_STENCIL_TEST );
	glDisable( GL_POLYGON_OFFSET_FILL );
	glDisable( GL_POLYGON_OFFSET_LINE );
	glPolygonMode( GL_FRONT_AND_BACK, GL_FILL );
#endif
	
	// These should never be changed
	// DG: deprecated in opengl 3.2 and not needed because we don't do fixed function pipeline
	// glShadeModel( GL_SMOOTH );
	// DG end
	glEnable( GL_DEPTH_TEST );
	glEnable( GL_BLEND );
	glEnable( GL_SCISSOR_TEST );
#ifndef ANDROID
	if (glConfig.directStateAccess) {
		glNamedFramebufferDrawBuffer(0, GL_BACK);
		glNamedFramebufferReadBuffer(0, GL_BACK);
	}
	else
#endif
	{
#ifndef ANDROID
		glDrawBuffer(GL_BACK);
#endif
		glReadBuffer(GL_BACK);
	}
	
	if( r_useScissor.GetBool() )
	{
		glScissor( 0, 0, renderSystem->GetWidth(), renderSystem->GetHeight() );
	}
	
	// RB: don't keep renderprogs that were enabled during level load
	renderProgManager.Unbind();
	// RB end
}

/*
====================
idRenderBackend::GL_State

This routine is responsible for setting the most commonly changed state
====================
*/
void idRenderBackend::GL_State( uint64 stateBits, bool forceGlState )
{
	uint64 diff = stateBits ^ glStateBits;
	
	if( !r_useStateCaching.GetBool() || forceGlState )
	{
		// make sure everything is set all the time, so we
		// can see if our delta checking is screwing up
		diff = 0xFFFFFFFFFFFFFFFF;
	}
	else if( diff == 0 )
	{
		return;
	}
	
	//
	// culling
	//
	if( diff & ( GLS_CULL_BITS ) )//| GLS_MIRROR_VIEW ) )
	{
		switch( stateBits & GLS_CULL_BITS )
		{
			case GLS_CULL_TWOSIDED:
				glDisable( GL_CULL_FACE );
				break;
				
			case GLS_CULL_BACKSIDED:
				glEnable( GL_CULL_FACE );
				if( viewDef != NULL && viewDef->isMirror )
				{
					stateBits |= GLS_MIRROR_VIEW;
					glCullFace( GL_FRONT );
				}
				else
				{
					glCullFace( GL_BACK );
				}
				break;
				
			case GLS_CULL_FRONTSIDED:
			default:
				glEnable( GL_CULL_FACE );
				if( viewDef != NULL && viewDef->isMirror )
				{
					stateBits |= GLS_MIRROR_VIEW;
					glCullFace( GL_BACK );
				}
				else
				{
					glCullFace( GL_FRONT );
				}
				break;
		}
	}
	
	//
	// check depthFunc bits
	//
	if( diff & GLS_DEPTHFUNC_BITS )
	{
		switch( stateBits & GLS_DEPTHFUNC_BITS )
		{
			case GLS_DEPTHFUNC_EQUAL:
				glDepthFunc( GL_EQUAL );
				break;
			case GLS_DEPTHFUNC_ALWAYS:
				glDepthFunc( GL_ALWAYS );
				break;
			case GLS_DEPTHFUNC_LESS:
				glDepthFunc( GL_LEQUAL );
				break;
			case GLS_DEPTHFUNC_GREATER:
				glDepthFunc( GL_GEQUAL );
				break;
		}
	}
	
	//
	// check blend bits
	//
	if( diff & ( GLS_SRCBLEND_BITS | GLS_DSTBLEND_BITS ) )
	{
		GLenum srcFactor = GL_ONE;
		GLenum dstFactor = GL_ZERO;
		
		switch( stateBits & GLS_SRCBLEND_BITS )
		{
			case GLS_SRCBLEND_ZERO:
				srcFactor = GL_ZERO;
				break;
			case GLS_SRCBLEND_ONE:
				srcFactor = GL_ONE;
				break;
			case GLS_SRCBLEND_DST_COLOR:
				srcFactor = GL_DST_COLOR;
				break;
			case GLS_SRCBLEND_ONE_MINUS_DST_COLOR:
				srcFactor = GL_ONE_MINUS_DST_COLOR;
				break;
			case GLS_SRCBLEND_SRC_ALPHA:
				srcFactor = GL_SRC_ALPHA;
				break;
			case GLS_SRCBLEND_ONE_MINUS_SRC_ALPHA:
				srcFactor = GL_ONE_MINUS_SRC_ALPHA;
				break;
			case GLS_SRCBLEND_DST_ALPHA:
				srcFactor = GL_DST_ALPHA;
				break;
			case GLS_SRCBLEND_ONE_MINUS_DST_ALPHA:
				srcFactor = GL_ONE_MINUS_DST_ALPHA;
				break;
			default:
				assert( !"GL_State: invalid src blend state bits\n" );
				break;
		}
		
		switch( stateBits & GLS_DSTBLEND_BITS )
		{
			case GLS_DSTBLEND_ZERO:
				dstFactor = GL_ZERO;
				break;
			case GLS_DSTBLEND_ONE:
				dstFactor = GL_ONE;
				break;
			case GLS_DSTBLEND_SRC_COLOR:
				dstFactor = GL_SRC_COLOR;
				break;
			case GLS_DSTBLEND_ONE_MINUS_SRC_COLOR:
				dstFactor = GL_ONE_MINUS_SRC_COLOR;
				break;
			case GLS_DSTBLEND_SRC_ALPHA:
				dstFactor = GL_SRC_ALPHA;
				break;
			case GLS_DSTBLEND_ONE_MINUS_SRC_ALPHA:
				dstFactor = GL_ONE_MINUS_SRC_ALPHA;
				break;
			case GLS_DSTBLEND_DST_ALPHA:
				dstFactor = GL_DST_ALPHA;
				break;
			case GLS_DSTBLEND_ONE_MINUS_DST_ALPHA:
				dstFactor = GL_ONE_MINUS_DST_ALPHA;
				break;
			default:
				assert( !"GL_State: invalid dst blend state bits\n" );
				break;
		}
		
		// Only actually update GL's blend func if blending is enabled.
		if( srcFactor == GL_ONE && dstFactor == GL_ZERO )
		{
			glDisable( GL_BLEND );
		}
		else
		{
			glEnable( GL_BLEND );
			glBlendFunc( srcFactor, dstFactor );
		}
	}
	
	//
	// check depthmask
	//
	if( diff & GLS_DEPTHMASK )
	{
		if( stateBits & GLS_DEPTHMASK )
		{
			glDepthMask( GL_FALSE );
		}
		else
		{
			glDepthMask( GL_TRUE );
		}
	}
	
	//
	// check colormask
	//
	if( diff & ( GLS_REDMASK | GLS_GREENMASK | GLS_BLUEMASK | GLS_ALPHAMASK ) )
	{
		GLboolean r = ( stateBits & GLS_REDMASK ) ? GL_FALSE : GL_TRUE;
		GLboolean g = ( stateBits & GLS_GREENMASK ) ? GL_FALSE : GL_TRUE;
		GLboolean b = ( stateBits & GLS_BLUEMASK ) ? GL_FALSE : GL_TRUE;
		GLboolean a = ( stateBits & GLS_ALPHAMASK ) ? GL_FALSE : GL_TRUE;
		glColorMask( r, g, b, a );
	}
	
	//
	// fill/line mode
	//
#ifndef ANDROID
	if( diff & GLS_POLYMODE_LINE )
	{
		if( stateBits & GLS_POLYMODE_LINE )
		{
			glPolygonMode( GL_FRONT_AND_BACK, GL_LINE );
		}
		else
		{
			glPolygonMode( GL_FRONT_AND_BACK, GL_FILL );
		}
	}
#endif

	//
	// polygon offset
	//

	if( diff & GLS_POLYGON_OFFSET )
	{
		if( stateBits & GLS_POLYGON_OFFSET )
		{
			glPolygonOffset( polyOfsScale, polyOfsBias );
			glEnable( GL_POLYGON_OFFSET_FILL );
#ifndef ANDROID
			glEnable( GL_POLYGON_OFFSET_LINE );
#endif
		}
		else
		{
			glDisable( GL_POLYGON_OFFSET_FILL );
#ifndef ANDROID
            glDisable( GL_POLYGON_OFFSET_LINE );
#endif
		}
	}
	
	//
	// stencil
	//
	if( diff & ( GLS_STENCIL_FUNC_BITS | GLS_STENCIL_OP_BITS ) )
	{
		if( ( stateBits & ( GLS_STENCIL_FUNC_BITS | GLS_STENCIL_OP_BITS ) ) != 0 )
		{
			glEnable( GL_STENCIL_TEST );
		}
		else
		{
			glDisable( GL_STENCIL_TEST );
		}
	}
	if( diff & ( GLS_STENCIL_FUNC_BITS | GLS_STENCIL_FUNC_REF_BITS | GLS_STENCIL_FUNC_MASK_BITS ) )
	{
		GLuint ref = GLuint( ( stateBits & GLS_STENCIL_FUNC_REF_BITS ) >> GLS_STENCIL_FUNC_REF_SHIFT );
		GLuint mask = GLuint( ( stateBits & GLS_STENCIL_FUNC_MASK_BITS ) >> GLS_STENCIL_FUNC_MASK_SHIFT );
		GLenum func = 0;
		
		switch( stateBits & GLS_STENCIL_FUNC_BITS )
		{
			case GLS_STENCIL_FUNC_NEVER:
				func = GL_NEVER;
				break;
			case GLS_STENCIL_FUNC_LESS:
				func = GL_LESS;
				break;
			case GLS_STENCIL_FUNC_EQUAL:
				func = GL_EQUAL;
				break;
			case GLS_STENCIL_FUNC_LEQUAL:
				func = GL_LEQUAL;
				break;
			case GLS_STENCIL_FUNC_GREATER:
				func = GL_GREATER;
				break;
			case GLS_STENCIL_FUNC_NOTEQUAL:
				func = GL_NOTEQUAL;
				break;
			case GLS_STENCIL_FUNC_GEQUAL:
				func = GL_GEQUAL;
				break;
			case GLS_STENCIL_FUNC_ALWAYS:
				func = GL_ALWAYS;
				break;
		}
		glStencilFunc( func, ref, mask );
	}
	if( diff & ( GLS_STENCIL_OP_FAIL_BITS | GLS_STENCIL_OP_ZFAIL_BITS | GLS_STENCIL_OP_PASS_BITS ) )
	{
		GLenum sFail = 0;
		GLenum zFail = 0;
		GLenum pass = 0;
		
		switch( stateBits & GLS_STENCIL_OP_FAIL_BITS )
		{
			case GLS_STENCIL_OP_FAIL_KEEP:
				sFail = GL_KEEP;
				break;
			case GLS_STENCIL_OP_FAIL_ZERO:
				sFail = GL_ZERO;
				break;
			case GLS_STENCIL_OP_FAIL_REPLACE:
				sFail = GL_REPLACE;
				break;
			case GLS_STENCIL_OP_FAIL_INCR:
				sFail = GL_INCR;
				break;
			case GLS_STENCIL_OP_FAIL_DECR:
				sFail = GL_DECR;
				break;
			case GLS_STENCIL_OP_FAIL_INVERT:
				sFail = GL_INVERT;
				break;
			case GLS_STENCIL_OP_FAIL_INCR_WRAP:
				sFail = GL_INCR_WRAP;
				break;
			case GLS_STENCIL_OP_FAIL_DECR_WRAP:
				sFail = GL_DECR_WRAP;
				break;
		}
		switch( stateBits & GLS_STENCIL_OP_ZFAIL_BITS )
		{
			case GLS_STENCIL_OP_ZFAIL_KEEP:
				zFail = GL_KEEP;
				break;
			case GLS_STENCIL_OP_ZFAIL_ZERO:
				zFail = GL_ZERO;
				break;
			case GLS_STENCIL_OP_ZFAIL_REPLACE:
				zFail = GL_REPLACE;
				break;
			case GLS_STENCIL_OP_ZFAIL_INCR:
				zFail = GL_INCR;
				break;
			case GLS_STENCIL_OP_ZFAIL_DECR:
				zFail = GL_DECR;
				break;
			case GLS_STENCIL_OP_ZFAIL_INVERT:
				zFail = GL_INVERT;
				break;
			case GLS_STENCIL_OP_ZFAIL_INCR_WRAP:
				zFail = GL_INCR_WRAP;
				break;
			case GLS_STENCIL_OP_ZFAIL_DECR_WRAP:
				zFail = GL_DECR_WRAP;
				break;
		}
		switch( stateBits & GLS_STENCIL_OP_PASS_BITS )
		{
			case GLS_STENCIL_OP_PASS_KEEP:
				pass = GL_KEEP;
				break;
			case GLS_STENCIL_OP_PASS_ZERO:
				pass = GL_ZERO;
				break;
			case GLS_STENCIL_OP_PASS_REPLACE:
				pass = GL_REPLACE;
				break;
			case GLS_STENCIL_OP_PASS_INCR:
				pass = GL_INCR;
				break;
			case GLS_STENCIL_OP_PASS_DECR:
				pass = GL_DECR;
				break;
			case GLS_STENCIL_OP_PASS_INVERT:
				pass = GL_INVERT;
				break;
			case GLS_STENCIL_OP_PASS_INCR_WRAP:
				pass = GL_INCR_WRAP;
				break;
			case GLS_STENCIL_OP_PASS_DECR_WRAP:
				pass = GL_DECR_WRAP;
				break;
		}
		glStencilOp( sFail, zFail, pass );
	}
	
	glStateBits = stateBits;
}

/*
====================
GL_InvalidateTextureBindings
====================
*/
void GL_InvalidateTextureBindings()
{
	// no texture is named 0, so nothing matches until bound again
	memset( glcontext.tmu, 0, sizeof( glcontext.tmu ) );
}

void R_DirectBindTexture( unsigned int target, unsigned int texture )
{
	glBindTexture( target, texture );
	GL_InvalidateTextureBindings();
}

void R_DirectDeleteTextures( int count, const unsigned int* textures )
{
	// a deleted texture is unbound from every unit, and its name comes back for new textures
	glDeleteTextures( count, textures );
	GL_InvalidateTextureBindings();
}

/*
====================
idRenderBackend::GL_ActivateTextureUnit
====================
*/
void idRenderBackend::GL_ActivateTextureUnit()
{
	if( glcontext.activeTextureUnit != currenttmu )
	{
		glActiveTexture( GL_TEXTURE0 + currenttmu );
		glcontext.activeTextureUnit = currenttmu;
	}
}

/*
====================
idRenderBackend::SelectTexture
====================
*/
void idRenderBackend::GL_SelectTexture( int unit )
{
	if( currenttmu == unit )
	{
		return;
	}
	
	if( unit < 0 || unit >= glConfig.maxTextureImageUnits )
	{
		common->Warning( "GL_SelectTexture: unit = %i", unit );
		return;
	}
	
	RENDERLOG_PRINTF( "GL_SelectTexture( %i );\n", unit );
	
	currenttmu = unit;
}



/*
====================
idRenderBackend::GL_Scissor
====================
*/
void idRenderBackend::GL_Scissor( int x /* left*/, int y /* bottom */, int w, int h )
{
#if defined(ANDROID) && !defined(USE_VULKAN)
	// a cropped gui view drawn into a target of its own: its corner of the window is the target's origin (BeginCropCapture)
	x -= targetOffsetX;
	y -= targetOffsetY;
#endif
	glScissor( x, y, w, h );
}

/*
====================
idRenderBackend::GL_Viewport
====================
*/
void idRenderBackend::GL_Viewport( int x /* left */, int y /* bottom */, int w, int h )
{
#if defined(ANDROID) && !defined(USE_VULKAN)
	x -= targetOffsetX;
	y -= targetOffsetY;
#endif
	glViewport( x, y, w, h );
}

/*
====================
idRenderBackend::GL_PolygonOffset
====================
*/
void idRenderBackend::GL_PolygonOffset( float scale, float bias )
{
	polyOfsScale = scale;
	polyOfsBias = bias;
	
	if( glStateBits & GLS_POLYGON_OFFSET )
	{
		glPolygonOffset( scale, bias );
	}
}

/*
========================
idRenderBackend::GL_DepthBoundsTest
========================
*/
void idRenderBackend::GL_DepthBoundsTest( const float zmin, const float zmax )
{
#ifndef ANDROID
	if( !glConfig.depthBoundsTestAvailable || zmin > zmax )
	{
		return;
	}
	
	if( zmin == 0.0f && zmax == 0.0f )
	{
		glDisable( GL_DEPTH_BOUNDS_TEST_EXT );
	}
	else
	{
		glEnable( GL_DEPTH_BOUNDS_TEST_EXT );
		glDepthBoundsEXT( zmin, zmax );
	}
#endif
}

/*
====================
idRenderBackend::GL_Color
====================
*/
void idRenderBackend::GL_Color( float r, float g, float b, float a )
{
	float parm[4];
	parm[0] = idMath::ClampFloat( 0.0f, 1.0f, r );
	parm[1] = idMath::ClampFloat( 0.0f, 1.0f, g );
	parm[2] = idMath::ClampFloat( 0.0f, 1.0f, b );
	parm[3] = idMath::ClampFloat( 0.0f, 1.0f, a );
	renderProgManager.SetRenderParm( RENDERPARM_COLOR, parm );
}

/*
========================
idRenderBackend::GL_Clear
========================
*/
void idRenderBackend::GL_Clear( bool color, bool depth, bool stencil, byte stencilValue, float r, float g, float b, float a, bool clearHDR )
{
	int clearFlags = 0;
	if( color )
	{
		glClearColor( r, g, b, a );
		clearFlags |= GL_COLOR_BUFFER_BIT;
	}
	if( depth )
	{
		clearFlags |= GL_DEPTH_BUFFER_BIT;
	}
	if( stencil )
	{
		glClearStencil( stencilValue );
		clearFlags |= GL_STENCIL_BUFFER_BIT;
	}
	glClear( clearFlags );
	
	// RB begin
	if( UseSceneFramebuffer() && clearHDR && globalFramebuffers.hdrFBO != NULL )
	{
		bool isDefaultFramebufferActive = Framebuffer::IsDefaultFramebufferActive();
		
		globalFramebuffers.hdrFBO->Bind();
		glClear( clearFlags );
		
		if( isDefaultFramebufferActive )
		{
			Framebuffer::Unbind();
		}
	}
	// RB end
}


/*
=================
idRenderBackend::GL_GetCurrentState
=================
*/
uint64 idRenderBackend::GL_GetCurrentState() const
{
	return glStateBits;
}

/*
========================
idRenderBackend::GL_GetCurrentStateMinusStencil
========================
*/
uint64 idRenderBackend::GL_GetCurrentStateMinusStencil() const
{
	return GL_GetCurrentState() & ~( GLS_STENCIL_OP_BITS | GLS_STENCIL_FUNC_BITS | GLS_STENCIL_FUNC_REF_BITS | GLS_STENCIL_FUNC_MASK_BITS );
}


/*
=============
idRenderBackend::CheckCVars

See if some cvars that we watch have changed
=============
*/
void idRenderBackend::CheckCVars()
{
	// gamma stuff
	if( r_gamma.IsModified() || r_brightness.IsModified() )
	{
		r_gamma.ClearModified();
		r_brightness.ClearModified();
		R_SetColorMappings();
	}
	
	// filtering
	if( r_maxAnisotropicFiltering.IsModified() || r_useTrilinearFiltering.IsModified() || r_lodBias.IsModified() )
	{
		idLib::Printf( "Updating texture filter parameters.\n" );
#ifdef ANDROID
		// r_lodBias is a shader uniform on gles (CommitUniforms), only filtering changes concern the textures
		const bool filteringChanged = r_maxAnisotropicFiltering.IsModified() || r_useTrilinearFiltering.IsModified();
#endif
		r_maxAnisotropicFiltering.ClearModified();
		r_useTrilinearFiltering.ClearModified();
		r_lodBias.ClearModified();
		
		for( int i = 0 ; i < globalImages->images.Num() ; i++ )
		{
			if( globalImages->images[i] )
			{
#ifdef ANDROID
				// Bind() loads images that aren't resident, i.e. every texture this session ever referenced, at once.
				// an image loaded later gets the current filtering from AllocImage() anyway.
				if( !filteringChanged || !globalImages->images[i]->IsLoaded() )
				{
					continue;
				}
#endif
				//GK: It sucks but some textures needs to be bound when altering their parameters (so much for DSA)
				globalImages->images[i]->Bind();
				GL_ActivateTextureUnit();
				globalImages->images[i]->SetTexParameters();
			}
		}
	}
	
	if( r_useSeamlessCubeMap.IsModified() )
	{
		r_useSeamlessCubeMap.ClearModified();
#ifndef ANDROID
		if( glConfig.seamlessCubeMapAvailable )
		{
			if( r_useSeamlessCubeMap.GetBool() )
			{
				glEnable( GL_TEXTURE_CUBE_MAP_SEAMLESS );
			}
			else
			{
				glDisable( GL_TEXTURE_CUBE_MAP_SEAMLESS );
			}
		}
#endif
	}
	
	if( r_useSRGB.IsModified() )
	{
		r_useSRGB.ClearModified();
		if( glConfig.sRGBFramebufferAvailable )
		{
#ifndef ANDROID
			if( r_useSRGB.GetBool() && r_useSRGB.GetInteger() != 3 )
			{
				glEnable( GL_FRAMEBUFFER_SRGB );
			}
			else
			{
				glDisable( GL_FRAMEBUFFER_SRGB );
			}
#endif
		}
	}

#ifndef ANDROID
	// GLES has no GL_MULTISAMPLE switch: a multisampled surface or render target always resolves
	if( r_antiAliasing.IsModified() )
	{
		switch( r_antiAliasing.GetInteger() )
		{
			case ANTI_ALIASING_MSAA_2X:
			case ANTI_ALIASING_MSAA_4X:
			case ANTI_ALIASING_MSAA_8X:
				if( r_antiAliasing.GetInteger() > 0 )
				{
					glEnable( GL_MULTISAMPLE );
				}
				break;
				
			default:
				glDisable( GL_MULTISAMPLE );
				break;
		}
	}
#endif

	if( r_useHDR.IsModified() || r_useHalfLambertLighting.IsModified() )
	{
		glConfig.forceGLSLGeneration = true;
		r_useHDR.ClearModified();
		r_useHalfLambertLighting.ClearModified();
		renderProgManager.KillAllShaders();
		renderProgManager.LoadAllShaders();
		glConfig.forceGLSLGeneration = false;
	}

#ifndef ANDROID
	// RB: turn off shadow mapping for OpenGL drivers that are too slow
	switch( glConfig.driverType )
	{
#if ANDROID
		case GLDRV_OPENGL_MESA:
			r_fullscreen.SetInteger( 1 );
			r_useSSAO.SetInteger(0);
			com_engineHz.SetInteger(r_displayRefresh.GetInteger());
            break;
#endif
		case GLDRV_OPENGL_ES2:
		case GLDRV_OPENGL_ES3:
			r_fullscreen.SetInteger( 1 );
			r_useSSAO.SetInteger(0);
			com_engineHz.SetInteger(r_displayRefresh.GetInteger());
			break;
			
		default:
			break;
	}
#else
	// SSAO and the motion blur are the player's: their depth comes from _currentDepth, see Framebuffer::CopyBackBufferDepth
	r_fullscreen.SetInteger( 1 );
	com_engineHz.SetInteger(r_displayRefresh.GetInteger());
    static const float targetFovValue = 86.0f;
    const auto currentFovValue = g_fov.GetFloat();

    if (currentFovValue < targetFovValue){
        g_fov.SetFloat(targetFovValue);
    }
#endif
	// RB end
}


/*
==============================================================================================

STENCIL SHADOW RENDERING

==============================================================================================
*/
extern idCVar r_useStencilShadowPreload;

/*
==================
idRenderBackend::DrawStencilShadowPass
==================
*/
#if defined(ANDROID) && !defined(USE_VULKAN)
/*
==================
idRenderBackend::DrawStencilShadowBatch

Up to 32 stencil volumes of the light in one draw: their shadow vertexes and indexes share the buffers,
their scissor and stencil operations are the same (StencilShadowPass picks them and sets both). Their
own draws changed the MVP and the local light origin between them, every volume flushed the multi draw
indirect queue: one GL draw a volume. _engine_shadowbatch reads each one's values from lightbatch_ubo
(the ones its own draw has as uniforms, the position the same to the bit) and finds a vertex's volume
by gl_VertexID, so nothing changes between their draws and the queue takes them as one draw where the
driver has multi draw indirect (and saves the uniform uploads everywhere). False: nothing was drawn.
==================
*/
bool idRenderBackend::DrawStencilShadowBatch( const drawSurf_t* const* surfs, int numSurfs, const viewLight_t* vLight )
{
	static const int SB_VOLUMES = 32;
	if( numSurfs < 2 || numSurfs > SB_VOLUMES || !renderProgManager.ShadowBatchShaderReady() )
	{
		return false;
	}
	idVertexBuffer* vertexBuffer;
	idIndexBuffer* indexBuffer;
	if( !R_GetDrawBuffers( surfs[0]->shadowCache, surfs[0]->indexCache, vertexBuffer, indexBuffer, "DrawStencilShadowBatch" ) )
	{
		return false;
	}

	// each volume's local light origin and MVP rows, then the first vertexes (ascending: the caller's order)
	float data[( SB_VOLUMES * 5 + SB_VOLUMES / 4 ) * 4];
	memset( data, 0, sizeof( data ) );
	float* bases = &data[SB_VOLUMES * 5 * 4];
	for( int k = 0; k < SB_VOLUMES; k++ )
	{
		bases[k] = 1.0e30f;		// past every vertex
	}
	for( int k = 0; k < numSurfs; k++ )
	{
		const drawSurf_t* surf = surfs[k];
		float* slot = &data[k * 5 * 4];
		idVec3 localLight;
		R_GlobalPointToLocal( surf->space->modelMatrix, vLight->globalLightOrigin, localLight );
		slot[0] = localLight.x;
		slot[1] = localLight.y;
		slot[2] = localLight.z;
		slot[3] = 0.0f;
		memcpy( slot + 4, surf->space->mvp[0], 16 * sizeof( float ) );
		const uintptr_t vertOffset = ( uintptr_t )( ( surf->shadowCache >> VERTCACHE_OFFSET_SHIFT ) & VERTCACHE_OFFSET_MASK );
		bases[k] = ( float )( vertOffset / sizeof( idShadowVert ) );
	}
	unsigned int dataBuffer = 0;
	int dataOffset = 0;
	if( !UploadLightBatchData( data, SB_VOLUMES * 5 + SB_VOLUMES / 4, dataBuffer, dataOffset ) )
	{
		return false;
	}

	renderProgManager.BindShader_ShadowBatch();
	glBindBufferRange( GL_UNIFORM_BUFFER, 1, dataBuffer, dataOffset, sizeof( data ) );
	renderProgManager.CommitUniforms( glStateBits );
	BindIndexBuffer( ( unsigned int )indexBuffer->GetAPIObject() );
	for( int k = 0; k < numSurfs; k++ )
	{
		const drawSurf_t* surf = surfs[k];
		const uintptr_t vertOffset = ( uintptr_t )( ( surf->shadowCache >> VERTCACHE_OFFSET_SHIFT ) & VERTCACHE_OFFSET_MASK );
		const GLintptr indexOffset = ( GLintptr )( ( surf->indexCache >> VERTCACHE_OFFSET_SHIFT ) & VERTCACHE_OFFSET_MASK );
		// the same buffer at the same phase: no GL call, the draw's base vertex is the volume's first vertex
		SetVertexAttribs( LAYOUT_DRAW_SHADOW_VERT, ( unsigned int )vertexBuffer->GetAPIObject(), vertOffset );
		const GLsizei numIndexes = r_singleTriangle.GetBool() ? 3 : surf->numIndexes;
		if( !R_MDI_Queue( currentIndexBuffer, numIndexes, indexOffset, currentBaseVertex ) )
		{
			glDrawElementsBaseVertex( GL_TRIANGLES, numIndexes, GL_INDEX_TYPE, ( triIndex_t* )indexOffset, currentBaseVertex );
		}
		pc.c_shadowElements++;
		pc.c_drawsByCategory[DRAW_CATEGORY_SHADOW]++;
		pc.c_shadowIndexes += surf->numIndexes;
	}
	pc.c_shadowVolumesBatched += numSurfs;
	pc.c_shadowVolumeBatches++;
	return true;
}

void idRenderBackend::DrawStencilShadowPass( const drawSurf_t* drawSurf, const bool renderZPass,
		const gpuInstanceData_t* instances, int instanceCount )
{
	const bool useInstancing = instances != NULL && instanceCount > 1 && !drawSurf->jointCache;

	idVertexBuffer* vertexBuffer;
	idIndexBuffer* indexBuffer;
	if( !R_GetDrawBuffers( drawSurf->shadowCache, drawSurf->indexCache, vertexBuffer, indexBuffer, "DrawStencilShadowPass" ) )
	{
		return;
	}
	const uintptr_t vertOffset = ( uintptr_t )( ( drawSurf->shadowCache >> VERTCACHE_OFFSET_SHIFT ) & VERTCACHE_OFFSET_MASK );
	// pointer sized: the offset becomes the index pointer, 32 bits on armeabi-v7a
	const GLintptr indexOffset = ( GLintptr )( ( drawSurf->indexCache >> VERTCACHE_OFFSET_SHIFT ) & VERTCACHE_OFFSET_MASK );

	RENDERLOG_PRINTF( "Binding Buffers: %p %p\n", vertexBuffer, indexBuffer );

	if( drawSurf->jointCache )
	{
		assert( renderProgManager.ShaderUsesJoints() );

		idUniformBuffer jointBuffer;
		if( !vertexCache.GetJointBuffer( drawSurf->jointCache, &jointBuffer ) )
		{
			idLib::Warning( "DrawStencilShadowPass, jointBuffer == NULL" );
			return;
		}
		assert( ( jointBuffer.GetOffset() & ( glConfig.uniformBufferOffsetAlignment - 1 ) ) == 0 );
		glBindBufferRange( GL_UNIFORM_BUFFER, 0, jointBuffer.GetAPIObject(), jointBuffer.GetOffset(), jointBuffer.GetSize() );
	}

	BindIndexBuffer( ( unsigned int )indexBuffer->GetAPIObject() );
	SetVertexAttribs( drawSurf->jointCache ? LAYOUT_DRAW_SHADOW_VERT_SKINNED : LAYOUT_DRAW_SHADOW_VERT, ( unsigned int )vertexBuffer->GetAPIObject(), vertOffset );

	if( useInstancing )
	{
		// shadow.vs with USE_GPU_INSTANCING reads the MVP rows and the local light origin
		GLuint instanceBuffer = 0;
		GLintptr instanceOffset = 0;
		R_UploadInstances( instances, instanceCount, gpuInstanceBuffer, instanceBuffer, instanceOffset );
		R_BindInstances( instanceBuffer, instanceOffset );
		R_InstanceAttribsOn();
	}

	renderProgManager.CommitUniforms( glStateBits );

	const GLsizei numIndexes = r_singleTriangle.GetBool() ? 3 : drawSurf->numIndexes;
	const int numDrawn = drawSurf->numIndexes * ( useInstancing ? instanceCount : 1 );
	const int numPasses = ( !renderZPass && r_useStencilShadowPreload.GetBool() ) ? 2 : 1;
	for( int pass = 0; pass < numPasses; pass++ )
	{
		if( pass == 1 )
		{
			// render again with Z-pass
			glStencilOpSeparate( GL_FRONT, GL_KEEP, GL_KEEP, GL_INCR );
			glStencilOpSeparate( GL_BACK, GL_KEEP, GL_KEEP, GL_DECR );
		}

		if( useInstancing )
		{
			glDrawElementsInstancedBaseVertex( GL_TRIANGLES, numIndexes, GL_INDEX_TYPE, ( triIndex_t* )indexOffset, instanceCount, currentBaseVertex );
			pc.c_instancedDraws++;
			pc.c_instances += instanceCount;
		}
		else if( !R_MDI_Queue( currentIndexBuffer, numIndexes, indexOffset, currentBaseVertex ) )
		{
			// (the preload's second pass sets its stencil operations with GL calls: the first is drawn before them)
			glDrawElementsBaseVertex( GL_TRIANGLES, numIndexes, GL_INDEX_TYPE, ( triIndex_t* )indexOffset, currentBaseVertex );
		}

		// RB: added stats
		pc.c_shadowElements++;
		pc.c_drawsByCategory[DRAW_CATEGORY_SHADOW]++;
		pc.c_shadowIndexes += numDrawn;
	}
}
#else
void idRenderBackend::DrawStencilShadowPass( const drawSurf_t* drawSurf, const bool renderZPass )
{
	idVertexBuffer* vertexBuffer;
	idIndexBuffer* indexBuffer;
	if( !R_GetDrawBuffers( drawSurf->shadowCache, drawSurf->indexCache, vertexBuffer, indexBuffer, "DrawStencilShadowPass" ) )
	{
		return;
	}
	const int vertOffset = ( int )( drawSurf->shadowCache >> VERTCACHE_OFFSET_SHIFT ) & VERTCACHE_OFFSET_MASK;
	const uint64 indexOffset = ( int )( drawSurf->indexCache >> VERTCACHE_OFFSET_SHIFT ) & VERTCACHE_OFFSET_MASK;

	RENDERLOG_PRINTF( "Binding Buffers: %p %p\n", vertexBuffer, indexBuffer );

	// RB: 64 bit fixes, changed GLuint to GLintptr
	if( ( GLintptr )currentIndexBuffer != ( GLintptr )indexBuffer->GetAPIObject() || !r_useStateCaching.GetBool() )
	{
		if( glConfig.directStateAccess )
		{
			glVertexArrayElementBuffer( glConfig.global_vao, indexBuffer->GetAPIObject() );
		}
		else
		{
			glBindBuffer( GL_ELEMENT_ARRAY_BUFFER, ( GLintptr )indexBuffer->GetAPIObject() );
		}
		currentIndexBuffer = ( GLintptr )indexBuffer->GetAPIObject();
	}

	if( drawSurf->jointCache )
	{
		assert( renderProgManager.ShaderUsesJoints() );

		idUniformBuffer jointBuffer;
		if( !vertexCache.GetJointBuffer( drawSurf->jointCache, &jointBuffer ) )
		{
			idLib::Warning( "DrawStencilShadowPass, jointBuffer == NULL" );
			return;
		}
		assert( ( jointBuffer.GetOffset() & ( glConfig.uniformBufferOffsetAlignment - 1 ) ) == 0 );

		const GLintptr ubo = jointBuffer.GetAPIObject();
		glBindBufferRange( GL_UNIFORM_BUFFER, 0, ubo, jointBuffer.GetOffset(), jointBuffer.GetSize() );

		if( ( vertexLayout != LAYOUT_DRAW_SHADOW_VERT_SKINNED ) || ( ( GLintptr )currentVertexBuffer != ( GLintptr )vertexBuffer->GetAPIObject() ) || !r_useStateCaching.GetBool() )
		{
			if( !glConfig.directStateAccess )
			{
				glBindBuffer( GL_ARRAY_BUFFER, ( GLintptr )vertexBuffer->GetAPIObject() );
				currentVertexBuffer = ( GLintptr )vertexBuffer->GetAPIObject();

				glEnableVertexAttribArray( PC_ATTRIB_INDEX_VERTEX );
				glDisableVertexAttribArray( PC_ATTRIB_INDEX_NORMAL );
				glEnableVertexAttribArray( PC_ATTRIB_INDEX_COLOR );
				glEnableVertexAttribArray( PC_ATTRIB_INDEX_COLOR2 );
				glDisableVertexAttribArray( PC_ATTRIB_INDEX_ST );
				glDisableVertexAttribArray( PC_ATTRIB_INDEX_TANGENT );

				glVertexAttribPointer( PC_ATTRIB_INDEX_VERTEX, 4, GL_FLOAT, GL_FALSE, sizeof( idShadowVertSkinned ), ( void* )( SHADOWVERTSKINNED_XYZW_OFFSET ) );
				glVertexAttribPointer( PC_ATTRIB_INDEX_COLOR, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof( idShadowVertSkinned ), ( void* )( SHADOWVERTSKINNED_COLOR_OFFSET ) );
				glVertexAttribPointer( PC_ATTRIB_INDEX_COLOR2, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof( idShadowVertSkinned ), ( void* )( SHADOWVERTSKINNED_COLOR2_OFFSET ) );
			}
			else
			{
				glVertexArrayVertexBuffer( glConfig.global_vao, 0, vertexBuffer->GetAPIObject(), 0, sizeof( idShadowVertSkinned ) );
				currentVertexBuffer = ( GLintptr )vertexBuffer->GetAPIObject();

				glEnableVertexArrayAttrib( glConfig.global_vao, PC_ATTRIB_INDEX_VERTEX );
				glEnableVertexArrayAttrib( glConfig.global_vao, PC_ATTRIB_INDEX_NORMAL );
				glEnableVertexArrayAttrib( glConfig.global_vao, PC_ATTRIB_INDEX_COLOR );
				glEnableVertexArrayAttrib( glConfig.global_vao, PC_ATTRIB_INDEX_COLOR2 );
				glEnableVertexArrayAttrib( glConfig.global_vao, PC_ATTRIB_INDEX_ST );
				glEnableVertexArrayAttrib( glConfig.global_vao, PC_ATTRIB_INDEX_TANGENT );

				glVertexArrayAttribFormat( glConfig.global_vao, PC_ATTRIB_INDEX_VERTEX, 4, GL_FLOAT, GL_FALSE, SHADOWVERTSKINNED_XYZW_OFFSET );
				glVertexArrayAttribFormat( glConfig.global_vao, PC_ATTRIB_INDEX_COLOR, 4, GL_UNSIGNED_BYTE, GL_TRUE, SHADOWVERTSKINNED_COLOR_OFFSET );
				glVertexArrayAttribFormat( glConfig.global_vao, PC_ATTRIB_INDEX_COLOR2, 4, GL_UNSIGNED_BYTE, GL_TRUE, SHADOWVERTSKINNED_COLOR2_OFFSET );

				glVertexArrayAttribBinding( glConfig.global_vao, PC_ATTRIB_INDEX_VERTEX, 0 );
				glVertexArrayAttribBinding( glConfig.global_vao, PC_ATTRIB_INDEX_COLOR, 0 );
				glVertexArrayAttribBinding( glConfig.global_vao, PC_ATTRIB_INDEX_COLOR2, 0 );
			}
			vertexLayout = LAYOUT_DRAW_SHADOW_VERT_SKINNED;
		}
		glBindVertexArray( glConfig.global_vao );
	}
	else
	{
		if( ( vertexLayout != LAYOUT_DRAW_SHADOW_VERT ) || ( ( GLintptr )currentVertexBuffer != ( GLintptr )vertexBuffer->GetAPIObject() ) || !r_useStateCaching.GetBool() )
		{
			if( !glConfig.directStateAccess )
			{
				glBindBuffer( GL_ARRAY_BUFFER, ( GLintptr )vertexBuffer->GetAPIObject() );
				currentVertexBuffer = ( GLintptr )vertexBuffer->GetAPIObject();

				glEnableVertexAttribArray( PC_ATTRIB_INDEX_VERTEX );
				glDisableVertexAttribArray( PC_ATTRIB_INDEX_NORMAL );
				glDisableVertexAttribArray( PC_ATTRIB_INDEX_COLOR );
				glDisableVertexAttribArray( PC_ATTRIB_INDEX_COLOR2 );
				glDisableVertexAttribArray( PC_ATTRIB_INDEX_ST );
				glDisableVertexAttribArray( PC_ATTRIB_INDEX_TANGENT );

				glVertexAttribPointer( PC_ATTRIB_INDEX_VERTEX, 4, GL_FLOAT, GL_FALSE, sizeof( idShadowVert ), ( void* )( SHADOWVERT_XYZW_OFFSET ) );
			}
			else
			{
				glVertexArrayVertexBuffer( glConfig.global_vao, 0, vertexBuffer->GetAPIObject(), 0, sizeof( idShadowVert ) );
				currentVertexBuffer = ( GLintptr )vertexBuffer->GetAPIObject();

				glEnableVertexArrayAttrib( glConfig.global_vao, PC_ATTRIB_INDEX_VERTEX );
				glEnableVertexArrayAttrib( glConfig.global_vao, PC_ATTRIB_INDEX_NORMAL );
				glEnableVertexArrayAttrib( glConfig.global_vao, PC_ATTRIB_INDEX_COLOR );
				glEnableVertexArrayAttrib( glConfig.global_vao, PC_ATTRIB_INDEX_COLOR2 );
				glEnableVertexArrayAttrib( glConfig.global_vao, PC_ATTRIB_INDEX_ST );
				glEnableVertexArrayAttrib( glConfig.global_vao, PC_ATTRIB_INDEX_TANGENT );

				glVertexArrayAttribFormat( glConfig.global_vao, PC_ATTRIB_INDEX_VERTEX, 4, GL_FLOAT, GL_FALSE, SHADOWVERT_XYZW_OFFSET );

				glVertexArrayAttribBinding( glConfig.global_vao, PC_ATTRIB_INDEX_VERTEX, 0 );
			}
			vertexLayout = LAYOUT_DRAW_SHADOW_VERT;
		}
	}
	// RB end

	renderProgManager.CommitUniforms( glStateBits );

	const GLint baseVertex = drawSurf->jointCache ? vertOffset / sizeof( idShadowVertSkinned ) : vertOffset / sizeof( idShadowVert );
	glDrawElementsBaseVertex( GL_TRIANGLES, r_singleTriangle.GetBool() ? 3 : drawSurf->numIndexes, GL_INDEX_TYPE, ( triIndex_t* )indexOffset, baseVertex );

	// RB: added stats
	pc.c_shadowElements++;
	pc.c_drawsByCategory[DRAW_CATEGORY_SHADOW]++;
	pc.c_shadowIndexes += drawSurf->numIndexes;
	// RB end

	if( !renderZPass && r_useStencilShadowPreload.GetBool() )
	{
		// render again with Z-pass
		glStencilOpSeparate( GL_FRONT, GL_KEEP, GL_KEEP, GL_INCR );
		glStencilOpSeparate( GL_BACK, GL_KEEP, GL_KEEP, GL_DECR );

		glDrawElementsBaseVertex( GL_TRIANGLES, r_singleTriangle.GetBool() ? 3 : drawSurf->numIndexes, GL_INDEX_TYPE, ( triIndex_t* )indexOffset, baseVertex );

		// RB: added stats
		pc.c_shadowElements++;
		pc.c_drawsByCategory[DRAW_CATEGORY_SHADOW]++;
		pc.c_shadowIndexes += drawSurf->numIndexes;
		// RB end
	}
}
#endif

/*
============================================================================

RENDER BACK END THREAD FUNCTIONS

============================================================================
*/

/*
=============
idRenderBackend::DrawFlickerBox
=============
*/
void idRenderBackend::DrawFlickerBox()
{
	if( !r_drawFlickerBox.GetBool() )
	{
		return;
	}
	if( tr.frameCount & 1 )
	{
		glClearColor( 1, 0, 0, 1 );
	}
	else
	{
		glClearColor( 0, 1, 0, 1 );
	}
	glScissor( 0, 0, 256, 256 );
	glClear( GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT );
}

/*
=============
idRenderBackend::SetBuffer
=============
*/
void idRenderBackend::SetBuffer( const void* data )
{
	// see which draw buffer we want to render the frame to
	
	const setBufferCommand_t* cmd = ( const setBufferCommand_t* )data;
	
	RENDERLOG_PRINTF( "---------- RB_SetBuffer ---------- to buffer # %d\n", cmd->buffer );
	
	GL_Scissor( 0, 0, tr.GetWidth(), tr.GetHeight() );

	// The HDR color target is cleared by the first HDR view of the frame, when it starts its
	// render pass. Clearing it here too would be a render pass of its own: on a tile based GPU
	// that writes the cleared target out, only for the view to read it back in.
	// The same goes for the back buffer when a HDR view's tonemap replaces all of it.
	if( skipBackBufferClear )
	{
		return;
	}

	// clear screen for debugging
	// automatically enable this with several other debug tools
	// that might leave unrendered portions of the screen
	if( r_clear.GetFloat() || idStr::Length( r_clear.GetString() ) != 1 || r_singleArea.GetBool() || r_showOverDraw.GetBool() )
	{
		float c[3];
		if( sscanf( r_clear.GetString(), "%f %f %f", &c[0], &c[1], &c[2] ) == 3 )
		{
			if (c[0] > 1.0f || c[1] > 1.0f || c[2] > 1.0f) {
				c[0] = c[0] / 255.0f;
				c[1] = c[1] / 255.0f;
				c[2] = c[2] / 255.0f;
			}
			GL_Clear( true, false, false, 0, c[0], c[1], c[2], 1.0f, false );
		}
		else if( r_clear.GetInteger() == 2 )
		{
			GL_Clear( true, false, false, 0, 0.0f, 0.0f,  0.0f, 1.0f, false );
		}
		else if( r_showOverDraw.GetBool() )
		{
			GL_Clear( true, false, false, 0, 1.0f, 1.0f, 1.0f, 1.0f, false );
		}
		else
		{
			GL_Clear( true, false, false, 0, 0.4f, 0.0f, 0.25f, 1.0f, false );
		}
	}
}

/*
=============
GL_BlockingSwapBuffers

We want to exit this with the GPU idle, right at vsync
=============
*/
void idRenderBackend::GL_BlockingSwapBuffers()
{
#if defined(ANDROID) && !defined(USE_VULKAN)
	// the frame's queued draws before the swap, which is no GL call
	R_MDI_EndFrame();
	// r_passTrace: the frame's render passes counted, its hooks in or out with the cvar
	R_PassTrace_EndFrame();
#endif
	// the launcher's GL synchronization: its fence as the frame's last GL call, the swap sends it (GL_StartFrame)
	if( gEnableGLSynchronization && glConfig.syncAvailable )
	{
		const int nextIndex = swapIndex ^ 1;
		if( renderSync[nextIndex] != nullptr )
		{
			glDeleteSync( renderSync[nextIndex] );
			renderSync[nextIndex] = nullptr;
		}
		renderSync[nextIndex] = glFenceSync( GL_SYNC_GPU_COMMANDS_COMPLETE, 0 );
		swapIndex = nextIndex;
	}
	GLimp_SwapBuffers();
	// no render pass is open here: the fences of earlier swaps asked once, this swap's frames fenced
	g_frameFences.Presented();
}
/*
=============
idRenderBackend::idRenderBackend
=============
*/
idRenderBackend::idRenderBackend()
{
	memset( glcontext.tmu, 0, sizeof( glcontext.tmu ) );
	memset( glcontext.stencilOperations, 0, sizeof( glcontext.stencilOperations ) );
	glcontext.activeTextureUnit = -1;

	numShadowAtlasLights = 0;
	shadowAtlasSize = 0;
	hdrTargetClearedThisFrame = false;
	subviewInPlace = false;
	skipBackBufferClear = false;
	bloomResultImage = NULL;
#if defined(ANDROID) && !defined(USE_VULKAN)
	frameStandIn = NULL;
	windowPending = false;
	cropCaptureImage = NULL;
	cropStandInImage = NULL;
	cropStandInIndex = 0;
	targetOffsetX = targetOffsetY = 0;
#endif
#if defined(ANDROID)
	worldMergeSurf = NULL;
	worldMergeFirstIndex = 0;
	worldMergeNumIndexes = 0;
	worldMergeIndexBuffer = 0;

	for( int i = 0; i < MAX_SHADOW_CACHE_ENTRIES; i++ )
	{
		shadowCacheEntries[i].generation = 0;
		shadowCacheEntries[i].lastUsedFrame = 0;
		shadowCacheEntries[i].missingFrames = 0;
		shadowCacheEntries[i].drawn = false;
		shadowCacheEntries[i].casters = NULL;
	}
	for( int i = 0; i < MAX_SHADOW_CACHE_LEVELS; i++ )
	{
		shadowCacheFreeBlocks[i] = NULL;
	}
	shadowCacheSize = 0;
	shadowCacheFrame = 0;
	shadowCacheSampler = 0;
	numLightBatchEntries = 0;
#endif
	drawCategory = DRAW_CATEGORY_SCENE;
}

/*
=============
idRenderBackend::~idRenderBackend
=============
*/
idRenderBackend::~idRenderBackend()
{

}

/*
====================
R_MakeStereoRenderImage
====================
*/
static void R_MakeStereoRenderImage( idImage* image )
{
	idImageOpts	opts;
	opts.width = renderSystem->GetWidth();
	opts.height = renderSystem->GetHeight();
	opts.numLevels = 1;
	opts.format = FMT_RGBA8;
	image->AllocImage( opts, TF_LINEAR, TR_CLAMP );
}

/*
====================
idRenderBackend::StereoRenderExecuteBackEndCommands

Renders the draw list twice, with slight modifications for left eye / right eye
====================
*/
void idRenderBackend::StereoRenderExecuteBackEndCommands( const emptyCommand_t* const allCmds )
{
	uint64 backEndStartTime = Sys_Microseconds();
	
	// If we are in a monoscopic context, this draws to the only buffer, and is
	// the same as GL_BACK.  In a quad-buffer stereo context, this is necessary
	// to prevent GL from forcing the rendering to go to both BACK_LEFT and
	// BACK_RIGHT at a performance penalty.
	// To allow stereo deghost processing, the views have to be copied to separate
	// textures anyway, so there isn't any benefit to rendering to BACK_RIGHT for
	// that eye.
#ifndef ANDROID
	glDrawBuffer( GL_BACK_LEFT );
#endif
	// create the stereoRenderImage if we haven't already
	static idImage* stereoRenderImages[2];
	for( int i = 0; i < 2; i++ )
	{
		if( stereoRenderImages[i] == NULL )
		{
			stereoRenderImages[i] = globalImages->ImageFromFunction( va( "_stereoRender%i", i ), R_MakeStereoRenderImage );
		}
		
		// resize the stereo render image if the main window has changed size
		if( stereoRenderImages[i]->GetUploadWidth() != renderSystem->GetWidth() ||
				stereoRenderImages[i]->GetUploadHeight() != renderSystem->GetHeight() )
		{
			stereoRenderImages[i]->Resize( renderSystem->GetWidth(), renderSystem->GetHeight() );
		}
	}
	
	// In stereoRender mode, the front end has generated two RC_DRAW_VIEW commands
	// with slightly different origins for each eye.
	
	// TODO: only do the copy after the final view has been rendered, not mirror subviews?
	
	// Render the 3D draw views from the screen origin so all the screen relative
	// texture mapping works properly, then copy the portion we are going to use
	// off to a texture.
	bool foundEye[2] = { false, false };
	
	for( int stereoEye = 1; stereoEye >= -1; stereoEye -= 2 )
	{
		// set up the target texture we will draw to
		const int targetEye = ( stereoEye == 1 ) ? 1 : 0;
		
		// Set the back end into a known default state to fix any stale render state issues
		GL_SetDefaultState();
		
		renderProgManager.Unbind();
		renderProgManager.ZeroUniforms();
		
		for( const emptyCommand_t* cmds = allCmds; cmds != NULL; cmds = ( const emptyCommand_t* )cmds->next )
		{
			switch( cmds->commandId )
			{
				case RC_NOP:
					break;
				case RC_DRAW_VIEW_GUI:
				case RC_DRAW_VIEW_3D:
				{
					const drawSurfsCommand_t* const dsc = ( const drawSurfsCommand_t* )cmds;
					const viewDef_t&			eyeViewDef = *dsc->viewDef;
					
					if( eyeViewDef.renderView.viewEyeBuffer && eyeViewDef.renderView.viewEyeBuffer != stereoEye )
					{
						// this is the render view for the other eye
						continue;
					}
					
					foundEye[ targetEye ] = true;
					DrawView( dsc, stereoEye );
					if( cmds->commandId == RC_DRAW_VIEW_GUI )
					{
					}
				}
				break;
				case RC_SET_BUFFER:
					SetBuffer( cmds );
					break;
				case RC_COPY_RENDER:
					CopyRender( cmds );
					break;
				case RC_POST_PROCESS:
				{
					postProcessCommand_t* cmd = ( postProcessCommand_t* )cmds;
					if( cmd->viewDef->renderView.viewEyeBuffer != stereoEye )
					{
						break;
					}
					PostProcess( cmds );
				}
				break;
				default:
					common->Error( "RB_ExecuteBackEndCommands: bad commandId" );
					break;
			}
		}
		
		// copy to the target
		stereoRenderImages[ targetEye ]->CopyFramebuffer( 0, 0, renderSystem->GetWidth(), renderSystem->GetHeight() );
	}
	
	// perform the final compositing / warping / deghosting to the actual framebuffer(s)
	assert( foundEye[0] && foundEye[1] );
	
	GL_SetDefaultState();
	
	RB_SetMVP( renderMatrix_identity );
	
	// If we are in quad-buffer pixel format but testing another 3D mode,
	// make sure we draw to both eyes.  This is likely to be sub-optimal
	// performance on most cards and drivers, but it is better than getting
	// a confusing, half-ghosted view.
#ifndef ANDROID
	if( renderSystem->GetStereo3DMode() != STEREO3D_QUAD_BUFFER )
	{
		glDrawBuffer( GL_BACK );
	}
#endif
	
	GL_State( GLS_DEPTHFUNC_ALWAYS | GLS_CULL_TWOSIDED );
	
	// We just want to do a quad pass - so make sure we disable any texgen and
	// set the texture matrix to the identity so we don't get anomalies from
	// any stale uniform data being present from a previous draw call
	const float texS[4] = { 1.0f, 0.0f, 0.0f, 0.0f };
	const float texT[4] = { 0.0f, 1.0f, 0.0f, 0.0f };
	renderProgManager.SetRenderParm( RENDERPARM_TEXTUREMATRIX_S, texS );
	renderProgManager.SetRenderParm( RENDERPARM_TEXTUREMATRIX_T, texT );
	
	// disable any texgen
	const float texGenEnabled[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
	renderProgManager.SetRenderParm( RENDERPARM_TEXGEN_0_ENABLED, texGenEnabled );
	
	renderProgManager.BindShader_Texture();
	GL_Color( 1, 1, 1, 1 );
	
	switch( renderSystem->GetStereo3DMode() )
	{
		case STEREO3D_QUAD_BUFFER:
#ifndef ANDROID
			glDrawBuffer( GL_BACK_RIGHT );
#endif
			GL_SelectTexture( 0 );
			stereoRenderImages[1]->Bind();
			GL_ActivateTextureUnit();
			GL_SelectTexture( 1 );
			stereoRenderImages[0]->Bind();
			GL_ActivateTextureUnit();
			DrawElementsWithCounters( &unitSquareSurface );
#ifndef ANDROID
			glDrawBuffer( GL_BACK_LEFT );
#endif
			GL_SelectTexture( 1 );
			stereoRenderImages[1]->Bind();
			GL_ActivateTextureUnit();
			GL_SelectTexture( 0 );
			stereoRenderImages[0]->Bind();
			GL_ActivateTextureUnit();
			DrawElementsWithCounters( &unitSquareSurface );
			break;
			
		case STEREO3D_HDMI_720:
			// HDMI 720P 3D
			GL_SelectTexture( 0 );
			stereoRenderImages[1]->Bind();
			GL_ActivateTextureUnit();
			GL_SelectTexture( 1 );
			stereoRenderImages[0]->Bind();
			GL_ActivateTextureUnit();
			GL_ViewportAndScissor( 0, 0, 1280, 720 );
			DrawElementsWithCounters( &unitSquareSurface );
			
			GL_SelectTexture( 0 );
			stereoRenderImages[0]->Bind();
			GL_ActivateTextureUnit();
			GL_SelectTexture( 1 );
			stereoRenderImages[1]->Bind();
			GL_ActivateTextureUnit();
			GL_ViewportAndScissor( 0, 750, 1280, 720 );
			DrawElementsWithCounters( &unitSquareSurface );
			
			// force the HDMI 720P 3D guard band to a constant color
			glScissor( 0, 720, 1280, 30 );
			glClear( GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT );
			break;
			
		default:
#ifdef USE_OPENXR
		case STEREO3D_VR: {
			if (xrSystem->IsInitialized()) {
				xrSystem->PollXREvents();
				
				renderProgManager.BindShader_StereoVRWarp();
				glScissor(0, 0, renderSystem->GetWidth(), renderSystem->GetHeight());
				glClearColor(0, 0, 0, 0);
				glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
				idVec4	color(stereoRender_warpCenterX.GetFloat(), stereoRender_warpCenterY.GetFloat(), stereoRender_warpParmZ.GetFloat(), stereoRender_warpParmW.GetFloat());
				renderProgManager.SetRenderParm(RENDERPARM_COLOR, color.ToFloatPtr());
				GL_SelectTexture(0);
				stereoRenderImages[0]->Bind();
				GL_ActivateTextureUnit();
				GL_SelectTexture(1);
				stereoRenderImages[1]->Bind();
				GL_ActivateTextureUnit();
				GLint xrFBO;
				xrSystem->StartFrame();
				glGetIntegerv(GL_FRAMEBUFFER_BINDING, &xrFBO);
				xrSystem->BindSwapchainImage(0);
				GL_ViewportAndScissor(0, 0, xrSystem->GetWidth(), xrSystem->GetHeight());
				DrawElementsWithCounters(&unitSquareSurface);

				xrSystem->RenderFrame(0, 0, xrSystem->GetWidth(), xrSystem->GetHeight());
				xrSystem->ReleaseSwapchainImage();
				if (glConfig.directStateAccess) {
					glBlitNamedFramebuffer(xrFBO, 0, 0, 0, xrSystem->GetWidth(), xrSystem->GetHeight(), 0, 0, renderSystem->GetWidth() / 2, renderSystem->GetHeight(), GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT, GL_NEAREST);
				}
				else {
					glBindFramebuffer(GL_READ_FRAMEBUFFER, xrFBO);
					glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
					glBlitFramebuffer(0, 0, xrSystem->GetWidth(), xrSystem->GetHeight(), 0, 0, renderSystem->GetWidth() / 2, renderSystem->GetHeight(), GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT, GL_NEAREST);
				}
				idVec4	color2(stereoRender_warpCenterX.GetFloat(), stereoRender_warpCenterY.GetFloat(), stereoRender_warpParmZ.GetFloat(), stereoRender_warpParmW.GetFloat());
				renderProgManager.SetRenderParm(RENDERPARM_COLOR, color2.ToFloatPtr());
				glScissor(0, 0, xrSystem->GetWidth(), xrSystem->GetHeight());
				glClearColor(0, 0, 0, 0);
				glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);

				GL_SelectTexture(0);
				stereoRenderImages[1]->Bind();
				GL_ActivateTextureUnit();
				GL_SelectTexture(1);
				stereoRenderImages[0]->Bind();
				GL_ActivateTextureUnit();
				xrSystem->BindSwapchainImage(1);
				GL_ViewportAndScissor(0, 0, xrSystem->GetWidth(), xrSystem->GetHeight());
				DrawElementsWithCounters(&unitSquareSurface);
				xrSystem->RenderFrame(0, 0, xrSystem->GetWidth(), xrSystem->GetHeight());
				xrSystem->ReleaseSwapchainImage();
				if (glConfig.directStateAccess) {
					glBlitNamedFramebuffer(xrFBO, 0, 0, 0, xrSystem->GetWidth(), xrSystem->GetHeight(), renderSystem->GetWidth() / 2, 0, renderSystem->GetWidth(), renderSystem->GetHeight(), GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT, GL_NEAREST);
				}
				else {
					glBindFramebuffer(GL_READ_FRAMEBUFFER, xrFBO);
					glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
					glBlitFramebuffer(0, 0, xrSystem->GetWidth(), xrSystem->GetHeight(), renderSystem->GetWidth() / 2, 0, renderSystem->GetWidth() , renderSystem->GetHeight(), GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT, GL_NEAREST);
				}
				glScissor(0, 0, xrSystem->GetWidth(), xrSystem->GetHeight());
				glClearColor(0, 0, 0, 0);
				glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
				xrSystem->EndFrame();
			}
			break;

		}
#endif
		case STEREO3D_SIDE_BY_SIDE:
			if( stereoRender_warp.GetBool() )
			{
				// this is the Rift warp
				// renderSystem->GetWidth() / GetHeight() have returned equal values (640 for initial Rift)
				// and we are going to warp them onto a symetric square region of each half of the screen
				
				renderProgManager.BindShader_StereoWarp();
				
				// clear the entire screen to black
				// we could be smart and only clear the areas we aren't going to draw on, but
				// clears are fast...
				glScissor( 0, 0, glConfig.nativeScreenWidth, glConfig.nativeScreenHeight );
				glClearColor( 0, 0, 0, 0 );
				glClear( GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT );
				
				// the size of the box that will get the warped pixels
				// With the 7" displays, this will be less than half the screen width
				const int pixelDimensions = ( glConfig.nativeScreenWidth >> 1 ) * stereoRender_warpTargetFraction.GetFloat();
				// Always scissor to the half-screen boundary, but the viewports
				// might cross that boundary if the lenses can be adjusted closer
				// together.
				glViewport( ( glConfig.nativeScreenWidth >> 1 ) - pixelDimensions,
							( glConfig.nativeScreenHeight >> 1 ) - ( pixelDimensions >> 1 ),
							pixelDimensions, pixelDimensions );
				glScissor( 0, 0, glConfig.nativeScreenWidth >> 1, glConfig.nativeScreenHeight );
				
				idVec4	color( stereoRender_warpCenterX.GetFloat(), stereoRender_warpCenterY.GetFloat(), stereoRender_warpParmZ.GetFloat(), stereoRender_warpParmW.GetFloat() );
				// don't use GL_Color(), because we don't want to clamp
				renderProgManager.SetRenderParm( RENDERPARM_COLOR, color.ToFloatPtr() );
				

				GL_SelectTexture( 0 );
				stereoRenderImages[0]->Bind();
				GL_ActivateTextureUnit();
#ifdef ANDROID //karin: using GL_CLAMP_TO_EDGE instead of GL_CLAMP_TO_BORDER in OpenGLES
                glTexParameterf( GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE );
				glTexParameterf( GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE );
#else
				glTexParameterf( GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_BORDER );
				glTexParameterf( GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_BORDER );
#endif
				DrawElementsWithCounters( &unitSquareSurface );
				
				idVec4	color2( stereoRender_warpCenterX.GetFloat(), stereoRender_warpCenterY.GetFloat(), stereoRender_warpParmZ.GetFloat(), stereoRender_warpParmW.GetFloat() );
				// don't use GL_Color(), because we don't want to clamp
				renderProgManager.SetRenderParm( RENDERPARM_COLOR, color2.ToFloatPtr() );
				
				glViewport( ( glConfig.nativeScreenWidth >> 1 ),
							( glConfig.nativeScreenHeight >> 1 ) - ( pixelDimensions >> 1 ),
							pixelDimensions, pixelDimensions );
				glScissor( glConfig.nativeScreenWidth >> 1, 0, glConfig.nativeScreenWidth >> 1, glConfig.nativeScreenHeight );
				
				GL_SelectTexture( 0 );
				stereoRenderImages[1]->Bind();
				GL_ActivateTextureUnit();
#ifdef ANDROID //karin: using GL_CLAMP_TO_EDGE instead of GL_CLAMP_TO_BORDER in OpenGLES
                glTexParameterf( GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE );
				glTexParameterf( GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE );
#else
				glTexParameterf( GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_BORDER );
				glTexParameterf( GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_BORDER );
#endif
				DrawElementsWithCounters( &unitSquareSurface );
				break;
			}
			
		// a non-warped side-by-side-uncompressed (dual input cable) is rendered
		// just like STEREO3D_SIDE_BY_SIDE_COMPRESSED, so fall through.
		case STEREO3D_SIDE_BY_SIDE_COMPRESSED:

			GL_SelectTexture( 0 );
			stereoRenderImages[0]->Bind();
			GL_ActivateTextureUnit();
			GL_SelectTexture( 1 );
			stereoRenderImages[1]->Bind();
			GL_ActivateTextureUnit();
			GL_ViewportAndScissor( 0, 0, renderSystem->GetWidth(), renderSystem->GetHeight() );
			DrawElementsWithCounters( &unitSquareSurface );

			GL_SelectTexture( 0 );
			stereoRenderImages[1]->Bind();
			GL_ActivateTextureUnit();
			GL_SelectTexture( 1 );
			stereoRenderImages[0]->Bind();
			GL_ActivateTextureUnit();
			GL_ViewportAndScissor( renderSystem->GetWidth(), 0, renderSystem->GetWidth(), renderSystem->GetHeight() );
			DrawElementsWithCounters( &unitSquareSurface );
			break;
			
		case STEREO3D_TOP_AND_BOTTOM_COMPRESSED:
			GL_SelectTexture( 1 );
			stereoRenderImages[0]->Bind();
			GL_ActivateTextureUnit();
			GL_SelectTexture( 0 );
			stereoRenderImages[1]->Bind();
			GL_ActivateTextureUnit();
			GL_ViewportAndScissor( 0, 0, renderSystem->GetWidth(), renderSystem->GetHeight() );
			DrawElementsWithCounters( &unitSquareSurface );
			
			GL_SelectTexture( 1 );
			stereoRenderImages[1]->Bind();
			GL_ActivateTextureUnit();
			GL_SelectTexture( 0 );
			stereoRenderImages[0]->Bind();
			GL_ActivateTextureUnit();
			GL_ViewportAndScissor( 0, renderSystem->GetHeight(), renderSystem->GetWidth(), renderSystem->GetHeight() );
			DrawElementsWithCounters( &unitSquareSurface );
			break;
			
		case STEREO3D_INTERLACED:
			// every other scanline
			GL_SelectTexture( 0 );
			stereoRenderImages[0]->Bind();
			GL_ActivateTextureUnit();
			glTexParameterf( GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST );
			glTexParameterf( GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST );
			
			GL_SelectTexture( 1 );
			stereoRenderImages[1]->Bind();
			GL_ActivateTextureUnit();
			glTexParameterf( GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST );
			glTexParameterf( GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST );
			
			GL_ViewportAndScissor( 0, 0, renderSystem->GetWidth(), renderSystem->GetHeight() * 2 );
			renderProgManager.BindShader_StereoInterlace();
			DrawElementsWithCounters( &unitSquareSurface );
			
			GL_SelectTexture( 0 );
			GL_ActivateTextureUnit();
			glTexParameterf( GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR );
			glTexParameterf( GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR );
			
			GL_SelectTexture( 1 );
			GL_ActivateTextureUnit();
			glTexParameterf( GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR );
			glTexParameterf( GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR );
			
			break;
	}
	
	// debug tool
	DrawFlickerBox();

#ifndef ANDROID
	// make sure the drawing is actually started
	glFlush();
#endif
	// we may choose to sync to the swapbuffers before the next frame
	
	// stop rendering on this thread
	uint64 backEndFinishTime = Sys_Microseconds();
	pc.totalMicroSec = backEndFinishTime - backEndStartTime;
}



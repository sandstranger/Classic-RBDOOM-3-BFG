/*
===========================================================================

Doom 3 BFG Edition GPL Source Code
Copyright (C) 1993-2012 id Software LLC, a ZeniMax Media company.
Copyright (C) 2013-2015 Robert Beckebans
Copyright (C) 2014 Carl Kenner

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

#pragma hdrstop
#include "precompiled.h"

#include "../framework/Common_local.h"
#include "RenderCommon.h"
#include "Framebuffer.h"

#define GL_READ_FRAMEBUFFER_EXT           0x8CA8
#define GL_DRAW_FRAMEBUFFER_EXT           0x8CA9

#if defined(ANDROID) && !defined(USE_VULKAN)
namespace
{
static const int RB_EXPOSURE_READBACK_COUNT = 3;
// _currentRenderHDR64 is RGBA8 on GLES: GLES 3.0 reads a normalized color buffer as RGBA unsigned
// bytes, GL_FLOAT is only for float buffers and fails with GL_INVALID_OPERATION on strict drivers
static const int RB_EXPOSURE_READBACK_VALUES = 64 * 64 * 4;
static const GLsizeiptr RB_EXPOSURE_READBACK_BYTES = RB_EXPOSURE_READBACK_VALUES;

struct rbExposureReadbackSlot_t
{
	GLuint buffer;
	bool pending;			// read into and not taken back yet
	uint64_t frame;			// the backend frame of that read (g_frameFences.FrameIndex)
};

static rbExposureReadbackSlot_t rbExposureReadbackSlots[RB_EXPOSURE_READBACK_COUNT] = {};
static int rbExposureReadbackWriteIndex = 0;
static bool rbExposureReadbackInitialized = false;
static bool rbExposureReadbackHasInitialSample = false;

// what a GL_FLOAT read of the normalized buffer would have given
static void RB_ExposureBytesToFloats( const byte* bytes, float* image )
{
	const float scale = 1.0f / 255.0f;
	for( int i = 0; i < RB_EXPOSURE_READBACK_VALUES; i++ )
	{
		image[i] = bytes[i] * scale;
	}
}

static void RB_ReadExposurePixelsNow( float* image )
{
	static byte bytes[RB_EXPOSURE_READBACK_VALUES];
	glReadPixels( 0, 0, 64, 64, GL_RGBA, GL_UNSIGNED_BYTE, bytes );
	RB_ExposureBytesToFloats( bytes, image );
}
}

void RB_InitExposureReadback()
{
	if ( rbExposureReadbackInitialized )
	{
		return;
	}

	// (nothing else binds GL_PIXEL_PACK_BUFFER: it is left at 0, no state query)
	GLuint buffers[RB_EXPOSURE_READBACK_COUNT] = {};
	glGenBuffers( RB_EXPOSURE_READBACK_COUNT, buffers );

	bool success = true;
	for ( int i = 0; i < RB_EXPOSURE_READBACK_COUNT; ++i )
	{
		if ( buffers[i] == 0 )
		{
			success = false;
			break;
		}

		glBindBuffer( GL_PIXEL_PACK_BUFFER, buffers[i] );
		glBufferData( GL_PIXEL_PACK_BUFFER, RB_EXPOSURE_READBACK_BYTES, NULL, GL_STREAM_READ );
		GLint allocatedBytes = 0;
		glGetBufferParameteriv( GL_PIXEL_PACK_BUFFER, GL_BUFFER_SIZE, &allocatedBytes );
		if ( allocatedBytes < RB_EXPOSURE_READBACK_BYTES )
		{
			success = false;
			break;
		}
	}

	glBindBuffer( GL_PIXEL_PACK_BUFFER, 0 );

	if ( !success )
	{
		glDeleteBuffers( RB_EXPOSURE_READBACK_COUNT, buffers );
		return;
	}

	for ( int i = 0; i < RB_EXPOSURE_READBACK_COUNT; ++i )
	{
		rbExposureReadbackSlots[i].buffer = buffers[i];
		rbExposureReadbackSlots[i].pending = false;
		rbExposureReadbackSlots[i].frame = 0;
	}

	rbExposureReadbackWriteIndex = 0;
	rbExposureReadbackHasInitialSample = false;
	rbExposureReadbackInitialized = true;
}

void RB_ShutdownExposureReadback()
{
	if ( !rbExposureReadbackInitialized )
	{
		return;
	}

	GLuint buffers[RB_EXPOSURE_READBACK_COUNT] = {};
	for ( int i = 0; i < RB_EXPOSURE_READBACK_COUNT; ++i )
	{
		buffers[i] = rbExposureReadbackSlots[i].buffer;
		rbExposureReadbackSlots[i].buffer = 0;
		rbExposureReadbackSlots[i].pending = false;
		rbExposureReadbackSlots[i].frame = 0;
	}

	glDeleteBuffers( RB_EXPOSURE_READBACK_COUNT, buffers );
	rbExposureReadbackWriteIndex = 0;
	rbExposureReadbackHasInitialSample = false;
	rbExposureReadbackInitialized = false;
}

static bool RB_ReadExposurePixelsAsync( float* image )
{
	if ( !rbExposureReadbackInitialized )
	{
		// Keep HDR working on drivers where PBO allocation is unavailable.
		RB_ReadExposurePixelsNow( image );
		return true;
	}

	if ( !rbExposureReadbackHasInitialSample )
	{
		// Seed exposure synchronously once so the first HDR frame never tonemaps
		// with uninitialized luminance while the asynchronous ring is warming up.
		RB_ReadExposurePixelsNow( image );
		rbExposureReadbackHasInitialSample = true;
		return true;
	}

	// A buffer is taken back when the GPU is done with the backend frame that read into it. g_frameFences knows that
	// from the fences of the swaps, asked between frames: no fence and no glClientWaitSync of its own here, in the
	// middle of a frame, and the map of a finished read doesn't wait. Never the current frame's read: until one
	// is done the previous exposure stays.
	int readyIndex = -1;
	uint64_t oldestReadyFrame = ~( uint64_t )0;
	for ( int i = 0; i < RB_EXPOSURE_READBACK_COUNT; ++i )
	{
		const rbExposureReadbackSlot_t& slot = rbExposureReadbackSlots[i];
		if ( slot.pending && slot.frame < oldestReadyFrame && g_frameFences.FrameDone( slot.frame ) )
		{
			oldestReadyFrame = slot.frame;
			readyIndex = i;
		}
	}

	bool hasSample = false;
	if ( readyIndex >= 0 )
	{
		rbExposureReadbackSlot_t& slot = rbExposureReadbackSlots[readyIndex];
		// (GL_PIXEL_PACK_BUFFER is this code's alone, left at 0: no state query a frame)
		glBindBuffer( GL_PIXEL_PACK_BUFFER, slot.buffer );

		const void* mapped = glMapBufferRange( GL_PIXEL_PACK_BUFFER, 0, RB_EXPOSURE_READBACK_BYTES, GL_MAP_READ_BIT );
		bool mapSucceeded = false;
		if ( mapped != nullptr )
		{
			RB_ExposureBytesToFloats( ( const byte* )mapped, image );
			mapSucceeded = ( glUnmapBuffer( GL_PIXEL_PACK_BUFFER ) == GL_TRUE );
		}

		glBindBuffer( GL_PIXEL_PACK_BUFFER, 0 );
		slot.pending = false;

		if ( !mapSucceeded )
		{
			// If a completed PBO cannot be mapped reliably, fall back to the
			// synchronous path instead of leaving exposure frozen indefinitely.
			RB_ShutdownExposureReadback();
			RB_ReadExposurePixelsNow( image );
			return true;
		}
		hasSample = true;
	}

	// Use a three-buffer ring. If the next slot is still in flight, skip this
	// submission rather than blocking the render thread or overwriting it.
	const int writeIndex = rbExposureReadbackWriteIndex;
	rbExposureReadbackSlot_t& writeSlot = rbExposureReadbackSlots[writeIndex];
	if ( !writeSlot.pending && writeSlot.buffer != 0 )
	{
		glBindBuffer( GL_PIXEL_PACK_BUFFER, writeSlot.buffer );
		glReadPixels( 0, 0, 64, 64, GL_RGBA, GL_UNSIGNED_BYTE, NULL );
		glBindBuffer( GL_PIXEL_PACK_BUFFER, 0 );

		writeSlot.pending = true;
		writeSlot.frame = g_frameFences.FrameIndex();
	}

	rbExposureReadbackWriteIndex = ( rbExposureReadbackWriteIndex + 1 ) % RB_EXPOSURE_READBACK_COUNT;
	return hasSample;
}
#endif


idCVar r_drawEyeColor( "r_drawEyeColor", "0", CVAR_RENDERER | CVAR_BOOL, "Draw a colored box, red = left eye, blue = right eye, grey = non-stereo" );
idCVar r_motionBlur( "r_motionBlur", "0", CVAR_RENDERER | CVAR_INTEGER | CVAR_ARCHIVE, "1 - 5, log2 of the number of motion blur samples" );
idCVar r_forceZPassStencilShadows( "r_forceZPassStencilShadows", "0", CVAR_RENDERER | CVAR_BOOL, "force Z-pass rendering for performance testing" );
idCVar r_useStencilShadowPreload( "r_useStencilShadowPreload", "0", CVAR_RENDERER | CVAR_BOOL, "use stencil shadow preload algorithm instead of Z-fail" );
idCVar r_skipShaderPasses( "r_skipShaderPasses", "0", CVAR_RENDERER | CVAR_BOOL, "" );
idCVar r_skipInteractionFastPath( "r_skipInteractionFastPath", "1", CVAR_RENDERER | CVAR_BOOL, "" );
idCVar r_useLightStencilSelect( "r_useLightStencilSelect", "0", CVAR_RENDERER | CVAR_BOOL, "use stencil select pass" );

idCVar r_clShaderScaler("r_clShaderScaler", "2.0f", CVAR_RENDERER | CVAR_FLOAT, "set resolution scale factor for Classic DOOM's screen shader");
//extern idCVar stereoRender_swapEyes;

/*
================
SetVertexParm
================
*/
static ID_INLINE void SetVertexParm( renderParm_t rp, const float* value )
{
	renderProgManager.SetUniformValue( rp, value );
}

/*
================
SetVertexParms
================
*/
static ID_INLINE void SetVertexParms( renderParm_t rp, const float* value, int num )
{
	for( int i = 0; i < num; i++ )
	{
		renderProgManager.SetUniformValue( ( renderParm_t )( rp + i ), value + ( i * 4 ) );
	}
}

/*
================
SetFragmentParm
================
*/
static ID_INLINE void SetFragmentParm( renderParm_t rp, const float* value )
{
	renderProgManager.SetUniformValue( rp, value );
}

/*
====================
PrintState
====================
*/
#if 0
void PrintState( uint64 stateBits, uint64* stencilBits )
{
	if( renderLog.Active() == 0 )
	{
		return;
	}
	
	renderLog.OpenBlock( "GL_State" );
	
	// culling
	renderLog.Printf( "Culling: " );
	switch( stateBits & GLS_CULL_BITS )
	{
		case GLS_CULL_FRONTSIDED:
			renderLog.Printf_NoIndent( "FRONTSIDED -> BACK" );
			break;
		case GLS_CULL_BACKSIDED:
			renderLog.Printf_NoIndent( "BACKSIDED -> FRONT" );
			break;
		case GLS_CULL_TWOSIDED:
			renderLog.Printf_NoIndent( "TWOSIDED" );
			break;
		default:
			renderLog.Printf_NoIndent( "NA" );
			break;
	}
	renderLog.Printf_NoIndent( "\n" );
	
	// polygon mode
	renderLog.Printf( "PolygonMode: %s\n", ( stateBits & GLS_POLYMODE_LINE ) ? "LINE" : "FILL" );
	
	// color mask
	renderLog.Printf( "ColorMask: " );
	renderLog.Printf_NoIndent( ( stateBits & GLS_REDMASK ) ? "_" : "R" );
	renderLog.Printf_NoIndent( ( stateBits & GLS_GREENMASK ) ? "_" : "G" );
	renderLog.Printf_NoIndent( ( stateBits & GLS_BLUEMASK ) ? "_" : "B" );
	renderLog.Printf_NoIndent( ( stateBits & GLS_ALPHAMASK ) ? "_" : "A" );
	renderLog.Printf_NoIndent( "\n" );
	
	// blend
	renderLog.Printf( "Blend: src=" );
	switch( stateBits & GLS_SRCBLEND_BITS )
	{
		case GLS_SRCBLEND_ZERO:
			renderLog.Printf_NoIndent( "ZERO" );
			break;
		case GLS_SRCBLEND_ONE:
			renderLog.Printf_NoIndent( "ONE" );
			break;
		case GLS_SRCBLEND_DST_COLOR:
			renderLog.Printf_NoIndent( "DST_COLOR" );
			break;
		case GLS_SRCBLEND_ONE_MINUS_DST_COLOR:
			renderLog.Printf_NoIndent( "ONE_MINUS_DST_COLOR" );
			break;
		case GLS_SRCBLEND_SRC_ALPHA:
			renderLog.Printf_NoIndent( "SRC_ALPHA" );
			break;
		case GLS_SRCBLEND_ONE_MINUS_SRC_ALPHA:
			renderLog.Printf_NoIndent( "ONE_MINUS_SRC_ALPHA" );
			break;
		case GLS_SRCBLEND_DST_ALPHA:
			renderLog.Printf_NoIndent( "DST_ALPHA" );
			break;
		case GLS_SRCBLEND_ONE_MINUS_DST_ALPHA:
			renderLog.Printf_NoIndent( "ONE_MINUS_DST_ALPHA" );
			break;
		default:
			renderLog.Printf_NoIndent( "NA" );
			break;
	}
	renderLog.Printf_NoIndent( ", dst=" );
	switch( stateBits & GLS_DSTBLEND_BITS )
	{
		case GLS_DSTBLEND_ZERO:
			renderLog.Printf_NoIndent( "ZERO" );
			break;
		case GLS_DSTBLEND_ONE:
			renderLog.Printf_NoIndent( "ONE" );
			break;
		case GLS_DSTBLEND_SRC_COLOR:
			renderLog.Printf_NoIndent( "SRC_COLOR" );
			break;
		case GLS_DSTBLEND_ONE_MINUS_SRC_COLOR:
			renderLog.Printf_NoIndent( "ONE_MINUS_SRC_COLOR" );
			break;
		case GLS_DSTBLEND_SRC_ALPHA:
			renderLog.Printf_NoIndent( "SRC_ALPHA" );
			break;
		case GLS_DSTBLEND_ONE_MINUS_SRC_ALPHA:
			renderLog.Printf_NoIndent( "ONE_MINUS_SRC_ALPHA" );
			break;
		case GLS_DSTBLEND_DST_ALPHA:
			renderLog.Printf_NoIndent( "DST_ALPHA" );
			break;
		case GLS_DSTBLEND_ONE_MINUS_DST_ALPHA:
			renderLog.Printf_NoIndent( "ONE_MINUS_DST_ALPHA" );
			break;
		default:
			renderLog.Printf_NoIndent( "NA" );
	}
	renderLog.Printf_NoIndent( "\n" );
	
	// depth func
	renderLog.Printf( "DepthFunc: " );
	switch( stateBits & GLS_DEPTHFUNC_BITS )
	{
		case GLS_DEPTHFUNC_EQUAL:
			renderLog.Printf_NoIndent( "EQUAL" );
			break;
		case GLS_DEPTHFUNC_ALWAYS:
			renderLog.Printf_NoIndent( "ALWAYS" );
			break;
		case GLS_DEPTHFUNC_LESS:
			renderLog.Printf_NoIndent( "LEQUAL" );
			break;
		case GLS_DEPTHFUNC_GREATER:
			renderLog.Printf_NoIndent( "GEQUAL" );
			break;
		default:
			renderLog.Printf_NoIndent( "NA" );
			break;
	}
	renderLog.Printf_NoIndent( "\n" );
	
	// depth mask
	renderLog.Printf( "DepthWrite: %s\n", ( stateBits & GLS_DEPTHMASK ) ? "FALSE" : "TRUE" );
	
	renderLog.Printf( "DepthBounds: %s\n", ( stateBits & GLS_DEPTH_TEST_MASK ) ? "TRUE" : "FALSE" );
	
	// depth bias
	renderLog.Printf( "DepthBias: %s\n", ( stateBits & GLS_POLYGON_OFFSET ) ? "TRUE" : "FALSE" );
	
	// stencil
	auto printStencil = [&]( stencilFace_t face, uint64 bits, uint64 mask, uint64 ref )
	{
		renderLog.Printf( "Stencil: %s, ", ( bits & ( GLS_STENCIL_FUNC_BITS | GLS_STENCIL_OP_BITS ) ) ? "ON" : "OFF" );
		renderLog.Printf_NoIndent( "Face=" );
		switch( face )
		{
			case STENCIL_FACE_FRONT:
				renderLog.Printf_NoIndent( "FRONT" );
				break;
			case STENCIL_FACE_BACK:
				renderLog.Printf_NoIndent( "BACK" );
				break;
			default:
				renderLog.Printf_NoIndent( "BOTH" );
				break;
		}
		renderLog.Printf_NoIndent( ", Func=" );
		switch( bits & GLS_STENCIL_FUNC_BITS )
		{
			case GLS_STENCIL_FUNC_NEVER:
				renderLog.Printf_NoIndent( "NEVER" );
				break;
			case GLS_STENCIL_FUNC_LESS:
				renderLog.Printf_NoIndent( "LESS" );
				break;
			case GLS_STENCIL_FUNC_EQUAL:
				renderLog.Printf_NoIndent( "EQUAL" );
				break;
			case GLS_STENCIL_FUNC_LEQUAL:
				renderLog.Printf_NoIndent( "LEQUAL" );
				break;
			case GLS_STENCIL_FUNC_GREATER:
				renderLog.Printf_NoIndent( "GREATER" );
				break;
			case GLS_STENCIL_FUNC_NOTEQUAL:
				renderLog.Printf_NoIndent( "NOTEQUAL" );
				break;
			case GLS_STENCIL_FUNC_GEQUAL:
				renderLog.Printf_NoIndent( "GEQUAL" );
				break;
			case GLS_STENCIL_FUNC_ALWAYS:
				renderLog.Printf_NoIndent( "ALWAYS" );
				break;
			default:
				renderLog.Printf_NoIndent( "NA" );
				break;
		}
		renderLog.Printf_NoIndent( ", OpFail=" );
		switch( bits & GLS_STENCIL_OP_FAIL_BITS )
		{
			case GLS_STENCIL_OP_FAIL_KEEP:
				renderLog.Printf_NoIndent( "KEEP" );
				break;
			case GLS_STENCIL_OP_FAIL_ZERO:
				renderLog.Printf_NoIndent( "ZERO" );
				break;
			case GLS_STENCIL_OP_FAIL_REPLACE:
				renderLog.Printf_NoIndent( "REPLACE" );
				break;
			case GLS_STENCIL_OP_FAIL_INCR:
				renderLog.Printf_NoIndent( "INCR" );
				break;
			case GLS_STENCIL_OP_FAIL_DECR:
				renderLog.Printf_NoIndent( "DECR" );
				break;
			case GLS_STENCIL_OP_FAIL_INVERT:
				renderLog.Printf_NoIndent( "INVERT" );
				break;
			case GLS_STENCIL_OP_FAIL_INCR_WRAP:
				renderLog.Printf_NoIndent( "INCR_WRAP" );
				break;
			case GLS_STENCIL_OP_FAIL_DECR_WRAP:
				renderLog.Printf_NoIndent( "DECR_WRAP" );
				break;
			default:
				renderLog.Printf_NoIndent( "NA" );
				break;
		}
		renderLog.Printf_NoIndent( ", ZFail=" );
		switch( bits & GLS_STENCIL_OP_ZFAIL_BITS )
		{
			case GLS_STENCIL_OP_ZFAIL_KEEP:
				renderLog.Printf_NoIndent( "KEEP" );
				break;
			case GLS_STENCIL_OP_ZFAIL_ZERO:
				renderLog.Printf_NoIndent( "ZERO" );
				break;
			case GLS_STENCIL_OP_ZFAIL_REPLACE:
				renderLog.Printf_NoIndent( "REPLACE" );
				break;
			case GLS_STENCIL_OP_ZFAIL_INCR:
				renderLog.Printf_NoIndent( "INCR" );
				break;
			case GLS_STENCIL_OP_ZFAIL_DECR:
				renderLog.Printf_NoIndent( "DECR" );
				break;
			case GLS_STENCIL_OP_ZFAIL_INVERT:
				renderLog.Printf_NoIndent( "INVERT" );
				break;
			case GLS_STENCIL_OP_ZFAIL_INCR_WRAP:
				renderLog.Printf_NoIndent( "INCR_WRAP" );
				break;
			case GLS_STENCIL_OP_ZFAIL_DECR_WRAP:
				renderLog.Printf_NoIndent( "DECR_WRAP" );
				break;
			default:
				renderLog.Printf_NoIndent( "NA" );
				break;
		}
		renderLog.Printf_NoIndent( ", OpPass=" );
		switch( bits & GLS_STENCIL_OP_PASS_BITS )
		{
			case GLS_STENCIL_OP_PASS_KEEP:
				renderLog.Printf_NoIndent( "KEEP" );
				break;
			case GLS_STENCIL_OP_PASS_ZERO:
				renderLog.Printf_NoIndent( "ZERO" );
				break;
			case GLS_STENCIL_OP_PASS_REPLACE:
				renderLog.Printf_NoIndent( "REPLACE" );
				break;
			case GLS_STENCIL_OP_PASS_INCR:
				renderLog.Printf_NoIndent( "INCR" );
				break;
			case GLS_STENCIL_OP_PASS_DECR:
				renderLog.Printf_NoIndent( "DECR" );
				break;
			case GLS_STENCIL_OP_PASS_INVERT:
				renderLog.Printf_NoIndent( "INVERT" );
				break;
			case GLS_STENCIL_OP_PASS_INCR_WRAP:
				renderLog.Printf_NoIndent( "INCR_WRAP" );
				break;
			case GLS_STENCIL_OP_PASS_DECR_WRAP:
				renderLog.Printf_NoIndent( "DECR_WRAP" );
				break;
			default:
				renderLog.Printf_NoIndent( "NA" );
				break;
		}
		renderLog.Printf_NoIndent( ", mask=%llu, ref=%llu\n", mask, ref );
	};
	
	uint32 mask = uint32( ( stateBits & GLS_STENCIL_FUNC_MASK_BITS ) >> GLS_STENCIL_FUNC_MASK_SHIFT );
	uint32 ref = uint32( ( stateBits & GLS_STENCIL_FUNC_REF_BITS ) >> GLS_STENCIL_FUNC_REF_SHIFT );
	if( stateBits & GLS_SEPARATE_STENCIL )
	{
		printStencil( STENCIL_FACE_FRONT, stencilBits[ 0 ], mask, ref );
		printStencil( STENCIL_FACE_BACK, stencilBits[ 1 ], mask, ref );
	}
	else
	{
		printStencil( STENCIL_FACE_NUM, stateBits, mask, ref );
	}
	
	renderLog.CloseBlock();
}
#endif

/*
================
RB_SetMVP
================
*/
void RB_SetMVP( const idRenderMatrix& mvp )
{
	SetVertexParms( RENDERPARM_MVPMATRIX_X, mvp[0], 4 );
}

/*
================
RB_SetMVPWithStereoOffset
================
*/
static void RB_SetMVPWithStereoOffset( const idRenderMatrix& mvp, const float stereoOffset )
{
	idRenderMatrix offset = mvp;
	offset[0][3] += stereoOffset;
	
	SetVertexParms( RENDERPARM_MVPMATRIX_X, offset[0], 4 );
}

static const float zero[4] = { 0, 0, 0, 0 };
static const float one[4] = { 1, 1, 1, 1 };
static const float negOne[4] = { -1, -1, -1, -1 };

/*
================
RB_SetVertexColorParms
================
*/
void RB_SetVertexColorParms( stageVertexColor_t svc )
{
	switch( svc )
	{
		case SVC_IGNORE:
			SetVertexParm( RENDERPARM_VERTEXCOLOR_MODULATE, zero );
			SetVertexParm( RENDERPARM_VERTEXCOLOR_ADD, one );
			break;
		case SVC_MODULATE:
			SetVertexParm( RENDERPARM_VERTEXCOLOR_MODULATE, one );
			SetVertexParm( RENDERPARM_VERTEXCOLOR_ADD, zero );
			break;
		case SVC_INVERSE_MODULATE:
			SetVertexParm( RENDERPARM_VERTEXCOLOR_MODULATE, negOne );
			SetVertexParm( RENDERPARM_VERTEXCOLOR_ADD, one );
			break;
	}
}



/*
======================
RB_GetShaderTextureMatrix
======================
*/
void RB_GetShaderTextureMatrix( const float* shaderRegisters, const textureStage_t* texture, float matrix[16] )
{
	matrix[0 * 4 + 0] = shaderRegisters[ texture->matrix[0][0] ];
	matrix[1 * 4 + 0] = shaderRegisters[ texture->matrix[0][1] ];
	matrix[2 * 4 + 0] = 0.0f;
	matrix[3 * 4 + 0] = shaderRegisters[ texture->matrix[0][2] ];
	
	matrix[0 * 4 + 1] = shaderRegisters[ texture->matrix[1][0] ];
	matrix[1 * 4 + 1] = shaderRegisters[ texture->matrix[1][1] ];
	matrix[2 * 4 + 1] = 0.0f;
	matrix[3 * 4 + 1] = shaderRegisters[ texture->matrix[1][2] ];
	
	// we attempt to keep scrolls from generating incredibly large texture values, but
	// center rotations and center scales can still generate offsets that need to be > 1
	if( matrix[3 * 4 + 0] < -40.0f || matrix[12] > 40.0f )
	{
		matrix[3 * 4 + 0] -= ( int )matrix[3 * 4 + 0];
	}
	if( matrix[13] < -40.0f || matrix[13] > 40.0f )
	{
		matrix[13] -= ( int )matrix[13];
	}
	
	matrix[0 * 4 + 2] = 0.0f;
	matrix[1 * 4 + 2] = 0.0f;
	matrix[2 * 4 + 2] = 1.0f;
	matrix[3 * 4 + 2] = 0.0f;
	
	matrix[0 * 4 + 3] = 0.0f;
	matrix[1 * 4 + 3] = 0.0f;
	matrix[2 * 4 + 3] = 0.0f;
	matrix[3 * 4 + 3] = 1.0f;
}

/*
======================
RB_LoadShaderTextureMatrix
======================
*/
void RB_LoadShaderTextureMatrix( const float* shaderRegisters, const textureStage_t* texture )
{
	float texS[4] = { 1.0f, 0.0f, 0.0f, 0.0f };
	float texT[4] = { 0.0f, 1.0f, 0.0f, 0.0f };
	
	if( texture->hasMatrix )
	{
		float matrix[16];
		RB_GetShaderTextureMatrix( shaderRegisters, texture, matrix );
		texS[0] = matrix[0 * 4 + 0];
		texS[1] = matrix[1 * 4 + 0];
		texS[2] = matrix[2 * 4 + 0];
		texS[3] = matrix[3 * 4 + 0];
		
		texT[0] = matrix[0 * 4 + 1];
		texT[1] = matrix[1 * 4 + 1];
		texT[2] = matrix[2 * 4 + 1];
		texT[3] = matrix[3 * 4 + 1];
		
		RENDERLOG_PRINTF( "Setting Texture Matrix\n" );
		renderLog.Indent();
		RENDERLOG_PRINTF( "Texture Matrix S : %4.3f, %4.3f, %4.3f, %4.3f\n", texS[0], texS[1], texS[2], texS[3] );
		RENDERLOG_PRINTF( "Texture Matrix T : %4.3f, %4.3f, %4.3f, %4.3f\n", texT[0], texT[1], texT[2], texT[3] );
		renderLog.Outdent();
	}
	
	SetVertexParm( RENDERPARM_TEXTUREMATRIX_S, texS );
	SetVertexParm( RENDERPARM_TEXTUREMATRIX_T, texT );
}

/*
=====================
RB_BakeTextureMatrixIntoTexgen
=====================
*/
void RB_BakeTextureMatrixIntoTexgen( idPlane lightProject[3], const float* textureMatrix )
{
	float genMatrix[16];
	float final[16];
	
	genMatrix[0 * 4 + 0] = lightProject[0][0];
	genMatrix[1 * 4 + 0] = lightProject[0][1];
	genMatrix[2 * 4 + 0] = lightProject[0][2];
	genMatrix[3 * 4 + 0] = lightProject[0][3];
	
	genMatrix[0 * 4 + 1] = lightProject[1][0];
	genMatrix[1 * 4 + 1] = lightProject[1][1];
	genMatrix[2 * 4 + 1] = lightProject[1][2];
	genMatrix[3 * 4 + 1] = lightProject[1][3];
	
	genMatrix[0 * 4 + 2] = 0.0f;
	genMatrix[1 * 4 + 2] = 0.0f;
	genMatrix[2 * 4 + 2] = 0.0f;
	genMatrix[3 * 4 + 2] = 0.0f;
	
	genMatrix[0 * 4 + 3] = lightProject[2][0];
	genMatrix[1 * 4 + 3] = lightProject[2][1];
	genMatrix[2 * 4 + 3] = lightProject[2][2];
	genMatrix[3 * 4 + 3] = lightProject[2][3];
	
	R_MatrixMultiply( genMatrix, textureMatrix, final );
	
	lightProject[0][0] = final[0 * 4 + 0];
	lightProject[0][1] = final[1 * 4 + 0];
	lightProject[0][2] = final[2 * 4 + 0];
	lightProject[0][3] = final[3 * 4 + 0];
	
	lightProject[1][0] = final[0 * 4 + 1];
	lightProject[1][1] = final[1 * 4 + 1];
	lightProject[1][2] = final[2 * 4 + 1];
	lightProject[1][3] = final[3 * 4 + 1];
}

/*
======================
idRenderBackend::BindVariableStageImage

Handles generating a cinematic frame if needed
======================
*/
void idRenderBackend::BindVariableStageImage( const textureStage_t* texture, const float* shaderRegisters )
{
	if( texture->cinematic )
	{
//#if defined(USE_VULKAN)
//	
//		// FIXME upload of video image sub resources
//		GL_SelectTexture( 0 );
//		globalImages->defaultImage->Bind();
//#else
		cinData_t cin;
		
		if( r_skipDynamicTextures.GetBool() )
		{
			globalImages->defaultImage->Bind();
			return;
		}
		
		// offset time by shaderParm[7] (FIXME: make the time offset a parameter of the shader?)
		// We make no attempt to optimize for multiple identical cinematics being in view, or
		// for cinematics going at a lower framerate than the renderer.
		cin = texture->cinematic->ImageForTime( viewDef->renderView.time[0] + idMath::Ftoi( 1000.0f * viewDef->renderView.shaderParms[11] ) );
		if( cin.imageY != NULL )
		{
			GL_SelectTexture( 0 );
			cin.imageY->Bind();
		
			GL_SelectTexture( 1 );
			cin.imageCr->Bind();
		
			GL_SelectTexture( 2 );
			cin.imageCb->Bind();
		
			// DG: imageY is only used for bink videos (with libbinkdec), so the bink shader must be used
			if( viewDef->is2Dgui )
			{
				renderProgManager.BindShader_BinkGUI();
			}
			else
			{
				renderProgManager.BindShader_Bink();
			}
		}
		else if( cin.image != NULL )
		{
			// Carl: A single RGB image works better with the FFMPEG BINK codec.
			GL_SelectTexture( 0 );
			cin.image->Bind();
		
			
			if( viewDef->is2Dgui )
			{
				renderProgManager.BindShader_TextureVertexColor_sRGB();
			}
			else
			{
				renderProgManager.BindShader_TextureVertexColor();
			}
			
		}
		else
		{
			globalImages->blackImage->Bind();
			// because the shaders may have already been set - we need to make sure we are not using a bink shader which would
			// display incorrectly.  We may want to get rid of RB_BindVariableStageImage and inline the code so that the
			// SWF GUI case is handled better, too
			renderProgManager.BindShader_TextureVertexColor();
		}
//#endif
	}
	else
	{
		// FIXME: see why image is invalid
		if( texture->image != NULL )
		{
			texture->image->Bind();
		}
	}
}

/*
================
idRenderBackend::PrepareStageTexturing
================
*/
void idRenderBackend::PrepareStageTexturing( const shaderStage_t* pStage,  const drawSurf_t* surf )
{
	float useTexGenParm[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
	
	// set the texture matrix if needed
	RB_LoadShaderTextureMatrix( surf->shaderRegisters, &pStage->texture );
	
	// texgens
	if( pStage->texture.texgen == TG_REFLECT_CUBE )
	{
	
		// see if there is also a bump map specified
		const shaderStage_t* bumpStage = surf->material->GetBumpStage();
		if( bumpStage != NULL )
		{
			// per-pixel reflection mapping with bump mapping
			GL_SelectTexture( 1 );
			bumpStage->texture.image->Bind();
			GL_SelectTexture( 0 );
			
			RENDERLOG_PRINTF( "TexGen: TG_REFLECT_CUBE: Bumpy Environment\n" );
			if( surf->jointCache )
			{
				renderProgManager.BindShader_BumpyEnvironmentSkinned();
			}
			else
			{
				renderProgManager.BindShader_BumpyEnvironment();
			}
		}
		else
		{
			RENDERLOG_PRINTF( "TexGen: TG_REFLECT_CUBE: Environment\n" );
			if( surf->jointCache )
			{
				renderProgManager.BindShader_EnvironmentSkinned();
			}
			else
			{
				renderProgManager.BindShader_Environment();
			}
		}
		
	}
	else if( pStage->texture.texgen == TG_SKYBOX_CUBE )
	{
	
		renderProgManager.BindShader_SkyBox();
		
	}
	else if( pStage->texture.texgen == TG_WOBBLESKY_CUBE )
	{
	
		const int* parms = surf->material->GetTexGenRegisters();
		
		float wobbleDegrees = surf->shaderRegisters[ parms[0] ] * ( idMath::PI / 180.0f );
		float wobbleSpeed = surf->shaderRegisters[ parms[1] ] * ( 2.0f * idMath::PI / 60.0f );
		float rotateSpeed = surf->shaderRegisters[ parms[2] ] * ( 2.0f * idMath::PI / 60.0f );
		
		idVec3 axis[3];
		{
			// very ad-hoc "wobble" transform
			float s, c;
			idMath::SinCos( wobbleSpeed * viewDef->renderView.time[0] * 0.001f, s, c );
			
			float ws, wc;
			idMath::SinCos( wobbleDegrees, ws, wc );
			
			axis[2][0] = ws * c;
			axis[2][1] = ws * s;
			axis[2][2] = wc;
			
			axis[1][0] = -s * s * ws;
			axis[1][2] = -s * ws * ws;
			axis[1][1] = idMath::Sqrt( idMath::Fabs( 1.0f - ( axis[1][0] * axis[1][0] + axis[1][2] * axis[1][2] ) ) );
			
			// make the second vector exactly perpendicular to the first
			axis[1] -= ( axis[2] * axis[1] ) * axis[2];
			axis[1].Normalize();
			
			// construct the third with a cross
			axis[0].Cross( axis[1], axis[2] );
		}
		
		// add the rotate
		float rs, rc;
		idMath::SinCos( rotateSpeed * viewDef->renderView.time[0] * 0.001f, rs, rc );
		
		float transform[12];
		transform[0 * 4 + 0] = axis[0][0] * rc + axis[1][0] * rs;
		transform[0 * 4 + 1] = axis[0][1] * rc + axis[1][1] * rs;
		transform[0 * 4 + 2] = axis[0][2] * rc + axis[1][2] * rs;
		transform[0 * 4 + 3] = 0.0f;
		
		transform[1 * 4 + 0] = axis[1][0] * rc - axis[0][0] * rs;
		transform[1 * 4 + 1] = axis[1][1] * rc - axis[0][1] * rs;
		transform[1 * 4 + 2] = axis[1][2] * rc - axis[0][2] * rs;
		transform[1 * 4 + 3] = 0.0f;
		
		transform[2 * 4 + 0] = axis[2][0];
		transform[2 * 4 + 1] = axis[2][1];
		transform[2 * 4 + 2] = axis[2][2];
		transform[2 * 4 + 3] = 0.0f;
		
		SetVertexParms( RENDERPARM_WOBBLESKY_X, transform, 3 );
		renderProgManager.BindShader_WobbleSky();
		
	}
	else if( ( pStage->texture.texgen == TG_SCREEN ) || ( pStage->texture.texgen == TG_SCREEN2 ) )
	{
	
		useTexGenParm[0] = 1.0f;
		useTexGenParm[1] = 1.0f;
		useTexGenParm[2] = 1.0f;
		useTexGenParm[3] = 1.0f;
		
		float mat[16];
		R_MatrixMultiply( surf->space->modelViewMatrix, viewDef->projectionMatrix, mat );
		
		RENDERLOG_PRINTF( "TexGen : %s\n", ( pStage->texture.texgen == TG_SCREEN ) ? "TG_SCREEN" : "TG_SCREEN2" );
		renderLog.Indent();
		
		float plane[4];
		plane[0] = mat[0 * 4 + 0];
		plane[1] = mat[1 * 4 + 0];
		plane[2] = mat[2 * 4 + 0];
		plane[3] = mat[3 * 4 + 0];
		SetVertexParm( RENDERPARM_TEXGEN_0_S, plane );
		RENDERLOG_PRINTF( "TEXGEN_S = %4.3f, %4.3f, %4.3f, %4.3f\n",  plane[0], plane[1], plane[2], plane[3] );
		
		plane[0] = mat[0 * 4 + 1];
		plane[1] = mat[1 * 4 + 1];
		plane[2] = mat[2 * 4 + 1];
		plane[3] = mat[3 * 4 + 1];
		SetVertexParm( RENDERPARM_TEXGEN_0_T, plane );
		RENDERLOG_PRINTF( "TEXGEN_T = %4.3f, %4.3f, %4.3f, %4.3f\n",  plane[0], plane[1], plane[2], plane[3] );
		
		plane[0] = mat[0 * 4 + 3];
		plane[1] = mat[1 * 4 + 3];
		plane[2] = mat[2 * 4 + 3];
		plane[3] = mat[3 * 4 + 3];
		SetVertexParm( RENDERPARM_TEXGEN_0_Q, plane );
		RENDERLOG_PRINTF( "TEXGEN_Q = %4.3f, %4.3f, %4.3f, %4.3f\n",  plane[0], plane[1], plane[2], plane[3] );
		
		renderLog.Outdent();
		
	}
	else if( pStage->texture.texgen == TG_DIFFUSE_CUBE )
	{
	
		// As far as I can tell, this is never used
		idLib::Warning( "Using Diffuse Cube! Please contact Brian!" );
		
	}
	else if( pStage->texture.texgen == TG_GLASSWARP )
	{
	
		// As far as I can tell, this is never used
		idLib::Warning( "Using GlassWarp! Please contact Brian!" );
	}
	
	SetVertexParm( RENDERPARM_TEXGEN_0_ENABLED, useTexGenParm );
}

/*
================
idRenderBackend::FinishStageTexturing
================
*/
void idRenderBackend::FinishStageTexturing( const shaderStage_t* pStage, const drawSurf_t* surf )
{
	if( pStage->texture.cinematic )
	{
		// unbind the extra bink textures
		GL_SelectTexture( 0 );
	}
	
	if( pStage->texture.texgen == TG_REFLECT_CUBE )
	{
		// see if there is also a bump map specified
		const shaderStage_t* bumpStage = surf->material->GetBumpStage();
		if( bumpStage != NULL )
		{
			// per-pixel reflection mapping with bump mapping
			GL_SelectTexture( 0 );
		}
		else
		{
			// per-pixel reflection mapping without bump mapping
		}
		renderProgManager.Unbind();
	}
}

// RB: moved this up because we need to call this several times for shadow mapping
void idRenderBackend::ResetViewportAndScissorToDefaultCamera( const viewDef_t* _viewDef )
{
	// set the window clipping
	GL_Viewport( _viewDef->viewport.x1,
				 _viewDef->viewport.y1,
				 _viewDef->viewport.x2 + 1 - _viewDef->viewport.x1,
				 _viewDef->viewport.y2 + 1 - _viewDef->viewport.y1 );
				 
	// the scissor may be smaller than the viewport for subviews
	GL_Scissor( viewDef->viewport.x1 + _viewDef->scissor.x1,
				viewDef->viewport.y1 + _viewDef->scissor.y1,
				_viewDef->scissor.x2 + 1 - _viewDef->scissor.x1,
				_viewDef->scissor.y2 + 1 - _viewDef->scissor.y1 );
				
	currentScissor = viewDef->scissor;
}
// RB end

#if defined(ANDROID) && !defined(USE_VULKAN)
extern idCVar rs_enable;
static idCVar r_postEffectTargets( "r_postEffectTargets", "1", CVAR_RENDERER | CVAR_BOOL, "motion blur, SMAA and the filmic effects read the frame as it was drawn, 0: copies of the back buffer" );
static idCVar r_postEffectFolding( "r_postEffectFolding", "1", CVAR_RENDERER | CVAR_BOOL, "the filmic effects in the pass of the frame's last effect (the tonemap, the motion blur or SMAA): no pass of their own (0: a pass)" );
static idCVar r_sceneRestart( "r_sceneRestart", "1", CVAR_RENDERER | CVAR_BOOL, "a view's capture of _currentRender ends the scene's render pass and the view goes on in fresh targets one draw starts from the old ones (nothing loaded, no copy); 0: the copy, the render pass resumed" );
// Image_GL.cpp: _currentRender / _currentDepth bound as the textures a capture left (RestartSceneForCapture)
void R_SetImageBindAlias( int slot, const idImage* image, GLuint texture, bool linear );
void R_ClearImageBindAliases();
// Image_GL.cpp: an image bound as another one where its copy was due (CopyRender)
void R_SetImageBindStandIn( int slot, const idImage* image, const idImage* standIn );
void R_ClearFrameImageStandIn();
static idCVar r_captureTargets( "r_captureTargets", "2", CVAR_RENDERER | CVAR_INTEGER, "captures without copies of the back buffer (the fullscreen effects of Resurrection of Evil): 1: the whole frame's right after the main view takes the frame's image as it is, 2: a cropped gui view captured into an image is drawn into a target of its own too; 0: the copies", 0, 2 );
#endif

/*
==================
idRenderBackend::UseSceneFramebuffer

The 3D views draw into hdrFBO for HDR, the tonemap takes its color to the back buffer. Without
HDR they draw straight into the back buffer, unless motion blur, SMAA or the filmic effects read
the finished frame (SetupPostChain).
==================
*/
bool idRenderBackend::UseSceneFramebuffer() const
{
#if defined(ANDROID) && !defined(USE_VULKAN)
	return r_useHDR.GetBool() || postChain.sceneLDR;
#else
	return r_useHDR.GetBool();
#endif
}

/*
=========================================================================================

DEPTH BUFFER RENDERING

=========================================================================================
*/

#if defined(ANDROID) && !defined(USE_VULKAN)
static idCVar r_gpuInstancingDebug( "r_gpuInstancingDebug", "0", CVAR_BOOL, "Log GPU instancing batch statistics" );
static const int MAX_GPU_INSTANCES_PER_DRAW = 128;
static bool R_GPUInstanceable( const drawSurf_t* surf, bool allowPerforated = false )
{
	// merged world surfaces are drawn with their group (see WorldMergePass)
	return surf != NULL && surf->mergedGroup == 0 && surf->space != NULL && surf->material != NULL
		&& surf->shaderRegisters != NULL
		&& surf->ambientCache != 0 && surf->indexCache != 0
		&& surf->numIndexes > 0 && surf->jointCache == 0
		&& !surf->space->isGuiSurface
		&& ( surf->material->Coverage() == MC_OPAQUE
			|| ( allowPerforated && surf->material->Coverage() == MC_PERFORATED ) )
		&& surf->material->Deform() == DFRM_NONE
		&& surf->material->GetSort() != SS_SUBVIEW;
}
// depthPass: the depth pre-pass, which sets no scissor, sort or extra state of a surface, and draws an opaque one with
// the depth program alone: the instances there need the same triangles only (and an alpha tested one the same
// material state), not the same scissor (the entities of other portal areas), material or registers
// scissorUnused: a pass that sets no scissor of a surface (the ambient pass, the motion blur mask)
// Batches of several geometries (R_MixedGeometryInstancing): the surfaces of one material and state in the same vertex and
// index buffers (the static ones, or the frame's) at the same vertex phase, drawn as the commands of one multi draw that
// each read their own instance (DrawElementsWithCounters, batchInstanceSurfs): one buffer binding serves them all
static ID_INLINE int R_InstanceVertexPhase( const drawSurf_t* surf )
{
	return ( int )( ( ( surf->ambientCache >> VERTCACHE_OFFSET_SHIFT ) & VERTCACHE_OFFSET_MASK ) % sizeof( idDrawVert ) );
}
static ID_INLINE bool R_SameInstanceBuffers( const drawSurf_t* a, const drawSurf_t* b )
{
	return ( a->ambientCache & VERTCACHE_STATIC ) == ( b->ambientCache & VERTCACHE_STATIC )
		&& ( a->indexCache & VERTCACHE_STATIC ) == ( b->indexCache & VERTCACHE_STATIC )
		&& R_InstanceVertexPhase( a ) == R_InstanceVertexPhase( b );
}
static ID_INLINE bool R_SameInstanceGeometry( const drawSurf_t* a, const drawSurf_t* b )
{
	return a->ambientCache == b->ambientCache && a->indexCache == b->indexCache && a->numIndexes == b->numIndexes;
}
// several geometries in one batch: GPU instancing and multi draws with base instances (GL_EXT_base_instance) are on
static bool R_MixedGeometryInstancing()
{
	return renderProgManager.GPUInstancingShadersReady() && R_MultiDrawBaseInstancesUsable();
}
// the instances of a batch are all of one geometry (one instanced draw), not several (a multi draw)
static bool R_InstancesShareGeometry( const drawSurf_t* const* surfs, int count )
{
	for( int i = 1; i < count; i++ )
	{
		if( !R_SameInstanceGeometry( surfs[0], surfs[i] ) )
		{
			return false;
		}
	}
	return true;
}

// mixedGeometry: a batch may hold several geometries of the same buffers (R_MixedGeometryInstancing)
static bool R_CanBatchGPUInstances( const drawSurf_t* first, const drawSurf_t* candidate,
		bool requireSameSort = true, bool allowPerforated = false, bool depthPass = false, bool scissorUnused = false,
		bool mixedGeometry = false )
{
	const bool anyMaterial = depthPass && first->material != NULL && first->material->Coverage() == MC_OPAQUE;

	// The batch builders ask this for the surfaces of a same geometry chain
	// (R_BuildGPUInstanceChains), the drawSurf fields are checked again all the same
	// before anything follows the material and space pointers.
	if( candidate == NULL || !( mixedGeometry ? R_SameInstanceBuffers( first, candidate ) : R_SameInstanceGeometry( first, candidate ) )
		|| ( !anyMaterial && first->material != candidate->material ) )
	{
		return false;
	}

	if( !R_GPUInstanceable( first, allowPerforated ) || !R_GPUInstanceable( candidate, allowPerforated )
		|| ( anyMaterial && candidate->material->Coverage() != MC_OPAQUE )
		|| ( !depthPass && requireSameSort && first->sort != candidate->sort )
		|| ( !depthPass && first->extraGLState != candidate->extraGLState )
		|| ( !depthPass && !scissorUnused && !first->scissorRect.Equals( candidate->scissorRect ) )
		|| first->space->weaponDepthHack != candidate->space->weaponDepthHack
		|| first->space->modelDepthHack != candidate->space->modelDepthHack
		|| ( !anyMaterial && first->material != candidate->material ) )
	{
		return false;
	}
	if( anyMaterial )
	{
		return true;
	}

	// Different entities can have separate register arrays. The batch is safe only
	// when the resulting material parameters are identical for every instance.
	const int numRegisters = first->material->GetNumRegisters();
	for( int i = 0; i < numRegisters; ++i )
	{
		if( first->shaderRegisters[i] != candidate->shaderRegisters[i] )
		{
			return false;
		}
	}
	return true;
}
static void R_FillGPUInstanceData( gpuInstanceData_t& instance, const drawSurf_t* surf, const idVec3& viewOrigin )
{
	memset( &instance, 0, sizeof( instance ) );
	memcpy( instance.mvp, surf->space->mvp[0], sizeof( instance.mvp ) );
	float modelViewMatrixTranspose[16];
	R_MatrixTranspose( surf->space->modelViewMatrix, modelViewMatrixTranspose );
	memcpy( instance.modelView, modelViewMatrixTranspose, sizeof( instance.modelView ) );
	idVec4 localViewOrigin( 1.0f );
	R_GlobalPointToLocal( surf->space->modelMatrix, viewOrigin, localViewOrigin.ToVec3() );
	memcpy( instance.localViewOrigin, localViewOrigin.ToFloatPtr(), sizeof( instance.localViewOrigin ) );
}
/*
==================
R_BuildGPUInstanceChains

The surfaces of a draw list that may be drawn as instances of one batch share their vertex and
index ranges and their material (stencil shadow volumes: their shadow vertex and index ranges).
chains[i] is the index of the next surface after i with the same ones, -1 after the last.

The batch builders walk these chains instead of testing every later surface of the list: that was
O(surfaces x 512) compares a pass, on the back end thread, and found nothing for almost every
surface (world, skinned models and shadow volumes are unique geometry). Walking a chain costs
only its matches, so a batch takes its instances from the whole list now, not from the next
512 surfaces: same material surfaces of one pass have no order between them (depth, additive
light, depth only shadow casters, stencil counts).
==================
*/
static int* gpuInstanceChainTable = NULL;		// back end thread only
static int gpuInstanceChainTableSize = 0;

static ID_INLINE bool R_SameGPUInstanceGeometry( const drawSurf_t* a, const drawSurf_t* b, bool stencilShadowVolumes, bool anyMaterial,
		bool mixedGeometry )
{
	if( stencilShadowVolumes )
	{
		return a->shadowCache == b->shadowCache && a->indexCache == b->indexCache && a->numIndexes == b->numIndexes;
	}
	return ( mixedGeometry ? R_SameInstanceBuffers( a, b ) : R_SameInstanceGeometry( a, b ) ) && ( anyMaterial || a->material == b->material );
}

// anyMaterial: the chains of the depth pre-pass's opaque surfaces, the geometry alone (see R_CanBatchGPUInstances)
// mixedGeometry: the chains of a material's surfaces in the same buffers at the same vertex phase, whatever their geometry
// (R_MixedGeometryInstancing)
static void R_BuildGPUInstanceChains( const drawSurf_t* const* drawSurfs, int numDrawSurfs, int* chains, bool stencilShadowVolumes,
		bool anyMaterial = false, bool mixedGeometry = false )
{
	if( numDrawSurfs <= 0 )
	{
		return;
	}
	if( !renderProgManager.GPUInstancingShadersReady() )
	{
		memset( chains, 0xff, numDrawSurfs * sizeof( int ) );	// no batches at all
		return;
	}

	int tableSize = 64;
	while( tableSize < numDrawSurfs * 2 )
	{
		tableSize <<= 1;
	}
	if( tableSize > gpuInstanceChainTableSize )
	{
		Mem_Free( gpuInstanceChainTable );
		gpuInstanceChainTable = ( int* )Mem_Alloc( tableSize * sizeof( int ), TAG_RENDER );
		gpuInstanceChainTableSize = tableSize;
	}
	int* table = gpuInstanceChainTable;
	memset( table, 0xff, tableSize * sizeof( int ) );
	const uint64 mask = ( uint64 )( tableSize - 1 );

	// from the end: a surface links to the nearest later one with its geometry, then takes its slot
	for( int i = numDrawSurfs - 1; i >= 0; --i )
	{
		chains[i] = -1;
		const drawSurf_t* surf = drawSurfs[i];
		if( surf == NULL )
		{
			continue;
		}

		uint64 hash;
		if( mixedGeometry && !stencilShadowVolumes )
		{
			hash = ( uint64 )( ( surf->ambientCache & VERTCACHE_STATIC ) * 2 + ( surf->indexCache & VERTCACHE_STATIC ) + 4 * R_InstanceVertexPhase( surf ) + 1 )
				   * 0x9E3779B97F4A7C15ULL;
		}
		else
		{
			hash = ( stencilShadowVolumes ? surf->shadowCache : surf->ambientCache ) * 0x9E3779B97F4A7C15ULL;
			hash ^= ( surf->indexCache + 0x632BE59BD9B4E019ULL ) + ( hash << 6 ) + ( hash >> 2 );
			hash ^= ( uint64 )( uint32 )surf->numIndexes * 0xC2B2AE3D27D4EB4FULL;
		}
		if( !stencilShadowVolumes && !anyMaterial )
		{
			hash ^= ( uint64 )( uintptr_t )surf->material * 0x165667B19E3779F9ULL;
		}
		hash ^= hash >> 29;

		for( uint64 slot = hash & mask; ; slot = ( slot + 1 ) & mask )
		{
			const int other = table[slot];
			if( other < 0 )
			{
				table[slot] = i;
				break;
			}
			if( R_SameGPUInstanceGeometry( surf, drawSurfs[other], stencilShadowVolumes, anyMaterial, mixedGeometry ) )
			{
				chains[i] = other;
				table[slot] = i;
				break;
			}
		}
	}
}

static int R_BuildGPUInstanceBatch( const drawSurf_t* const* drawSurfs, int numDrawSurfs, int firstIndex, const idVec3& viewOrigin, bool* consumed, const int* chains, gpuInstanceData_t* instances, bool allowPerforated = false, const drawSurf_t** instanceSurfs = NULL, bool depthPass = false, bool scissorUnused = false, bool mixedGeometry = false )
{
	if( !renderProgManager.GPUInstancingShadersReady() || firstIndex < 0 || firstIndex >= numDrawSurfs ) return 1;
	const drawSurf_t* first = drawSurfs[firstIndex];
	if( chains[firstIndex] < 0 || !R_GPUInstanceable( first, allowPerforated ) ) return 1;
	R_FillGPUInstanceData( instances[0], first, viewOrigin );
	if( instanceSurfs != NULL ) instanceSurfs[0] = first;
	int count = 1;

	// Repeated geometry is rarely adjacent in the draw-surface list: only the surfaces of the
	// chain of this one (same geometry and material) can join, the batch checks the rest.
	for( int i = chains[firstIndex]; i >= 0 && count < MAX_GPU_INSTANCES_PER_DRAW; i = chains[i] )
	{
		if( consumed[i] )
		{
			continue;
		}
		const drawSurf_t* candidate = drawSurfs[i];
		if( candidate == NULL )
		{
			continue;
		}
		if( !R_CanBatchGPUInstances( first, candidate, true, allowPerforated, depthPass, scissorUnused, mixedGeometry ) )
		{
			continue;
		}
		R_FillGPUInstanceData( instances[count], candidate, viewOrigin );
		if( instanceSurfs != NULL ) instanceSurfs[count] = candidate;
		consumed[i] = true;
		++count;
	}
	return count;
}

// Shadow maps use a per-light/cascade/face MVP rather than the camera MVP.
static void R_FillShadowGPUInstanceData( gpuInstanceData_t& instance, const drawSurf_t* surf,
		const idVec3& viewOrigin, const idRenderMatrix& lightViewRenderMatrix,
		const idRenderMatrix& lightProjectionRenderMatrix, const viewLight_t* vLight, int side )
{
	R_FillGPUInstanceData( instance, surf, viewOrigin );

	idRenderMatrix modelRenderMatrix;
	idRenderMatrix::Transpose( *( idRenderMatrix* )surf->space->modelMatrix, modelRenderMatrix );
	idRenderMatrix modelToLightRenderMatrix;
	idRenderMatrix::Multiply( lightViewRenderMatrix, modelRenderMatrix, modelToLightRenderMatrix );
	idRenderMatrix clipMVP;
	idRenderMatrix::Multiply( lightProjectionRenderMatrix, modelToLightRenderMatrix, clipMVP );

	if( !vLight->parallel && side < 0 )
	{
		idRenderMatrix MVP;
		idRenderMatrix::Multiply( renderMatrix_windowSpaceToClipSpace, clipMVP, MVP );
		memcpy( instance.mvp, MVP[0], sizeof( instance.mvp ) );
	}
	else
	{
		memcpy( instance.mvp, clipMVP[0], sizeof( instance.mvp ) );
	}
}

static int R_BuildShadowGPUInstanceBatch( const drawSurf_t* const* drawSurfs, int numDrawSurfs,
		int firstIndex, const idVec3& viewOrigin, bool* consumed, const int* chains, gpuInstanceData_t* instances,
		const idRenderMatrix& lightViewRenderMatrix, const idRenderMatrix& lightProjectionRenderMatrix,
		const viewLight_t* vLight, int side )
{
	if( !renderProgManager.GPUInstancingShadersReady() || firstIndex < 0 || firstIndex >= numDrawSurfs )
	{
		return 1;
	}

	const drawSurf_t* first = drawSurfs[firstIndex];
	if( chains[firstIndex] < 0 || !R_GPUInstanceable( first, true ) || first->shadowVolumeState != SHADOWVOLUME_DONE )
	{
		return 1;
	}

	R_FillShadowGPUInstanceData( instances[0], first, viewOrigin,
			lightViewRenderMatrix, lightProjectionRenderMatrix, vLight, side );
	int count = 1;
	for( int i = chains[firstIndex]; i >= 0 && count < MAX_GPU_INSTANCES_PER_DRAW; i = chains[i] )
	{
		if( consumed[i] )
		{
			continue;
		}
		const drawSurf_t* candidate = drawSurfs[i];
		// Let surfaces with unfinished async shadow work take their normal iteration.
		if( candidate == NULL || candidate->shadowVolumeState != SHADOWVOLUME_DONE
			|| !R_CanBatchGPUInstances( first, candidate, false, true ) )
		{
			continue;
		}

		R_FillShadowGPUInstanceData( instances[count], candidate, viewOrigin,
				lightViewRenderMatrix, lightProjectionRenderMatrix, vLight, side );
		consumed[i] = true;
		++count;
	}
	return count;
}

static bool R_CanBatchStencilShadowInstances( const drawSurf_t* first, const drawSurf_t* candidate )
{
	return first != NULL && candidate != NULL && first->space != NULL && candidate->space != NULL
		&& first->shadowCache != 0 && candidate->shadowCache == first->shadowCache
		&& candidate->indexCache == first->indexCache && candidate->numIndexes == first->numIndexes
		&& candidate->jointCache == 0 && first->jointCache == 0
		&& first->shadowVolumeState == SHADOWVOLUME_DONE && candidate->shadowVolumeState == SHADOWVOLUME_DONE
		&& candidate->renderZFail == first->renderZFail
		&& candidate->scissorRect.Equals( first->scissorRect );
	// (each volume's zmin / zmax differ, but they only feed the depth bounds test, which GLES has not:
	// GL_DepthBoundsTest does nothing on Android, so they kept volumes of the same geometry apart for nothing)
}

static int R_BuildStencilShadowGPUInstanceBatch( const drawSurf_t* const* drawSurfs, int numDrawSurfs,
		int firstIndex, const idVec3& viewOrigin, const idVec3& globalLightOrigin,
		bool* consumed, const int* chains, gpuInstanceData_t* instances )
{
	if( !renderProgManager.GPUInstancingShadersReady() || firstIndex < 0 || firstIndex >= numDrawSurfs ) return 1;
	const drawSurf_t* first = drawSurfs[firstIndex];
	if( chains[firstIndex] < 0 ) return 1;	// no other volume with its shadow geometry: the usual case
	if( first == NULL || first->space == NULL || first->jointCache != 0 || first->shadowCache == 0
		|| first->numIndexes <= 0 || first->shadowVolumeState != SHADOWVOLUME_DONE ) return 1;
	R_FillGPUInstanceData( instances[0], first, viewOrigin );
	idVec4 localLightOrigin( 0.0f );
	R_GlobalPointToLocal( first->space->modelMatrix, globalLightOrigin, localLightOrigin.ToVec3() );
	memcpy( instances[0].localLightOrigin, localLightOrigin.ToFloatPtr(), sizeof( instances[0].localLightOrigin ) );
	int count = 1;
	for( int i = chains[firstIndex]; i >= 0 && count < MAX_GPU_INSTANCES_PER_DRAW; i = chains[i] )
	{
		if( consumed[i] || !R_CanBatchStencilShadowInstances( first, drawSurfs[i] ) ) continue;
		const drawSurf_t* candidate = drawSurfs[i];
		R_FillGPUInstanceData( instances[count], candidate, viewOrigin );
		idVec4 instanceLocalLightOrigin( 0.0f );
		R_GlobalPointToLocal( candidate->space->modelMatrix, globalLightOrigin, instanceLocalLightOrigin.ToVec3() );
		memcpy( instances[count].localLightOrigin, instanceLocalLightOrigin.ToFloatPtr(), sizeof( instances[count].localLightOrigin ) );
		consumed[i] = true;
		++count;
	}
	return count;
}

static void R_FillInteractionGPUInstanceData( gpuInstanceData_t& instance, const drawSurf_t* surf,
		const idVec3& viewOrigin, const idVec3& globalLightOrigin, const idPlane globalLightProject[4],
		const float* lightTextureMatrix, bool hasLightTextureMatrix )
{
	R_FillGPUInstanceData( instance, surf, viewOrigin );

	idVec4 localLightOrigin( 0.0f );
	R_GlobalPointToLocal( surf->space->modelMatrix, globalLightOrigin, localLightOrigin.ToVec3() );
	memcpy( instance.localLightOrigin, localLightOrigin.ToFloatPtr(), sizeof( instance.localLightOrigin ) );

	idPlane localLightProject[4];
	for( int planeIndex = 0; planeIndex < 4; ++planeIndex )
	{
		R_GlobalPlaneToLocal( surf->space->modelMatrix, globalLightProject[planeIndex], localLightProject[planeIndex] );
	}
	if( hasLightTextureMatrix )
	{
		RB_BakeTextureMatrixIntoTexgen( localLightProject, lightTextureMatrix );
	}

	// The unshadowed interaction variants reinterpret these 4 vectors as local
	// light projection planes, not as the model-view matrix.
	for( int planeIndex = 0; planeIndex < 4; ++planeIndex )
	{
		memcpy( &instance.modelView[planeIndex * 4], localLightProject[planeIndex].ToFloatPtr(), 4 * sizeof( float ) );
	}
}


static void R_FillShadowInteractionGPUInstanceData( gpuInstanceData_t& instance, const drawSurf_t* surf,
		const idVec3& viewOrigin, const idVec3& globalLightOrigin )
{
	R_FillGPUInstanceData( instance, surf, viewOrigin );

	idVec4 localLightOrigin( 0.0f );
	R_GlobalPointToLocal( surf->space->modelMatrix, globalLightOrigin, localLightOrigin.ToVec3() );
	memcpy( instance.localLightOrigin, localLightOrigin.ToFloatPtr(), sizeof( instance.localLightOrigin ) );

	// Shadow-map interaction variants use modelView as the per-instance model
	// matrix. Light projection and shadow matrices are shared in world space.
	idRenderMatrix modelMatrix;
	idRenderMatrix::Transpose( *( idRenderMatrix* )surf->space->modelMatrix, modelMatrix );
	memcpy( instance.modelView, modelMatrix[0], sizeof( instance.modelView ) );
}

static void R_FillTexGenGPUInstanceData( gpuInstanceData_t& instance, const drawSurf_t* surf,
		const idVec3& viewOrigin, const idPlane globalPlanes[4] )
{
	R_FillGPUInstanceData( instance, surf, viewOrigin );
	idPlane localPlanes[4];
	for( int planeIndex = 0; planeIndex < 4; ++planeIndex )
	{
		R_GlobalPlaneToLocal( surf->space->modelMatrix, globalPlanes[planeIndex], localPlanes[planeIndex] );
		memcpy( &instance.modelView[planeIndex * 4], localPlanes[planeIndex].ToFloatPtr(), 4 * sizeof( float ) );
	}
}
static bool R_GPUShaderPassMaterialInstanceable( const idMaterial* material )
{
	if( material == NULL || material->GetSort() >= SS_POST_PROCESS
		|| ( material->Coverage() != MC_OPAQUE && material->Coverage() != MC_PERFORATED )
		|| material->Deform() != DFRM_NONE || material->HasSubview() )
	{
		return false;
	}
	for( int stageIndex = 0; stageIndex < material->GetNumStages(); ++stageIndex )
	{
		// blended stages too, but where a stage ignores the depth: an opaque or perforated material's stages reach a
		// pixel for the nearest surface alone, so the instances' order there changes nothing
		const shaderStage_t* stage = material->GetStage( stageIndex );
		if( stage->newStage != NULL || stage->texture.cinematic
			|| stage->texture.texgen != TG_EXPLICIT
			|| ( stage->drawStateBits & GLS_DEPTHFUNC_BITS ) == GLS_DEPTHFUNC_ALWAYS )
		{
			return false;
		}
		if( r_useClShader.GetBool() && stage->texture.image != NULL
			&& !idStr::Cmp( stage->texture.image->GetName(), "_doomClassic" ) )
		{
			return false;
		}
	}
	return material->GetNumStages() > 0;
}

/*
==============================================================================================

WORLD SURFACE MERGING

dmap gives every BSP area its own model with one surface per material, so the
visible world costs a draw call per area and material in the depth pass, in the
ambient pass, for every light and every shadow map side, even where the areas
share their materials. All area models have the identity transform and keep
their geometry in the static vertex buffer: any set of their surfaces can be
drawn with one call once their indexes sit next to each other, rebased to the
start of that buffer.

Before the first command of a frame WorldMergePass collects, for every 3D view
- the opaque world surfaces, ordered by material: the depth pass draws all of
  them with one call, the ambient pass one call per material
- per light, the lit world surfaces of the same material: one interaction draw
  per material instead of one per area
- per fog and blend light, all of its world surfaces: one draw, the material
  plays no part in their drawing
- per light shadow map side, the opaque world casters: one draw
and writes their 32 bit indexes into one buffer for the frame. Only surfaces
the front end put into the view or the light are merged, so nothing is drawn
that wasn't drawn before, and the old static batching's merged entities, which
were drawn whenever any area they spanned was visible and added shadow volumes
on top of the prelight ones, are not needed.

Entity models stay out: a copy of them in world space would differ from what
their own transform makes of them by float rounding, and the passes that still
draw them that way (stencil shadow volumes, depth equal tests against the depth
pass) would flicker against it. World areas are drawn with the same vertexes and
the same MVP either way.

==============================================================================================
*/

idCVar r_mergeWorldSurfaces( "r_mergeWorldSurfaces", "1", CVAR_RENDERER | CVAR_BOOL, "draw the visible world surfaces of a material together: in the depth and ambient passes, for each light and each shadow map side" );
idCVar r_mergeWorldSurfacesDebug( "r_mergeWorldSurfacesDebug", "0", CVAR_RENDERER | CVAR_BOOL, "print what WorldMergePass merged every frame" );

static const int WORLD_MERGE_SHADOW_CASTER = 0x7fffffff;	// drawSurf_t::mergedGroup of a caster drawn with its light's merged casters
static const int WORLD_MERGE_MIN_RING_SIZE = 1024 * 1024;
static const int WORLD_MERGE_MAX_RING_SIZE = 16 * 1024 * 1024;
static const int WORLD_MERGE_MAX_GROUPS = 4096;
static const int WORLD_MERGE_MAX_VIEWS = 16;
static const int WORLD_MERGE_MAX_CASTER_LIGHTS = 128;

struct worldMergeGroup_t
{
	int					firstIndex;		// in the merge buffer of the frame
	int					numIndexes;
	int					drawnStamp;		// the pass that drew the group already
};

struct worldMergeView_t
{
	const viewDef_t*	viewDef;
	const viewEntity_t*	space;			// any of the view's world areas, they share the MVP
	int					firstIndex;		// all opaque world surfaces of the view
	int					numIndexes;
};

struct worldMergeCasters_t
{
	const viewLight_t*	vLight;
	int					firstIndex[6];	// per shadow map side, a projected light only has the first
	int					numIndexes[6];
	bool				allStatic;		// every merged caster may be kept by the shadow cache
};

struct worldMergeWriter_t
{
	uint32*				indexes;		// the mapped merge buffer
	int					capacity;		// in indexes
	int					used;
	int					wanted;			// what all merges of the frame needed, the buffer grows to it
};

// plain arrays: nothing here may run a destructor at exit()
static worldMergeGroup_t	s_worldMergeGroups[WORLD_MERGE_MAX_GROUPS];
static int					s_numWorldMergeGroups;
static worldMergeView_t		s_worldMergeViews[WORLD_MERGE_MAX_VIEWS];
static int					s_numWorldMergeViews;
static worldMergeCasters_t	s_worldMergeCasters[WORLD_MERGE_MAX_CASTER_LIGHTS];
static int					s_numWorldMergeCasters;
static int					s_worldMergeStamp;
static idGLBufferRing*		s_worldMergeRing;			// allocated on first use, destroyed by RB_ShutdownWorldMerge
static int					s_worldMergeRingSize;		// bytes per frame slot
static int					s_worldMergeWantedBytes;

// nothing of the last frame may be found by a frame WorldMergePass doesn't run for
static void R_ResetWorldMerge()
{
	s_numWorldMergeGroups = 0;
	s_numWorldMergeViews = 0;
	s_numWorldMergeCasters = 0;
}

void RB_ShutdownWorldMerge()
{
	if( s_worldMergeRing != NULL )
	{
		s_worldMergeRing->Destroy();
		delete s_worldMergeRing;
		s_worldMergeRing = NULL;
	}
	s_worldMergeRingSize = 0;
	s_numWorldMergeGroups = 0;
	s_numWorldMergeViews = 0;
	s_numWorldMergeCasters = 0;
}

// see FORWARD MULTI LIGHT INTERACTIONS
static bool R_LightBatchCandidate( const viewLight_t* vLight );

// static world area geometry with a CPU copy of the indexes it draws
static bool R_WorldMergeable( const drawSurf_t* surf )
{
	if( surf->staticIndexes == NULL || surf->numIndexes <= 0 || surf->space == NULL || !surf->space->staticWorldArea
			|| surf->jointCache != 0 || surf->material == NULL
			|| !vertexCache.CacheIsStatic( surf->ambientCache ) || !vertexCache.CacheIsStatic( surf->indexCache )
			|| surf->shadowVolumeState != SHADOWVOLUME_DONE
			|| surf->material->Deform() != DFRM_NONE || surf->material->TestMaterialFlag( MF_POLYGONOFFSET ) )
	{
		return false;
	}

	// the merged indexes count idDrawVerts from the start of the static vertex buffer
	const int vertOffset = ( int )( surf->ambientCache >> VERTCACHE_OFFSET_SHIFT ) & VERTCACHE_OFFSET_MASK;
	return ( vertOffset % ( int )sizeof( idDrawVert ) ) == 0;
}

// surfaces drawn with exactly the same material state
static bool R_WorldMergeSameMaterial( const drawSurf_t* a, const drawSurf_t* b )
{
	if( a->material != b->material )
	{
		return false;
	}
	if( a->shaderRegisters == b->shaderRegisters )
	{
		return true;
	}
	if( a->shaderRegisters == NULL || b->shaderRegisters == NULL )
	{
		return false;
	}
	return memcmp( a->shaderRegisters, b->shaderRegisters, a->material->GetNumRegisters() * sizeof( float ) ) == 0;
}

// the indexes of the surfaces, rebased to the start of the static vertex buffer
static int R_WorldMergeWrite( uint32* out, const drawSurf_t* const* surfs, int numSurfs )
{
	int written = 0;
	for( int i = 0; i < numSurfs; i++ )
	{
		const drawSurf_t* surf = surfs[i];
		const uint32 baseVertex = ( uint32 )( ( ( surf->ambientCache >> VERTCACHE_OFFSET_SHIFT ) & VERTCACHE_OFFSET_MASK ) / sizeof( idDrawVert ) );
		const triIndex_t* in = surf->staticIndexes;
		uint32* dst = out + written;
		const int numIndexes = surf->numIndexes;
		for( int j = 0; j < numIndexes; j++ )
		{
			dst[j] = baseVertex + in[j];
		}
		written += numIndexes;
	}
	return written;
}

/*
=====================
R_WorldMergeGroups

Groups the surfaces by material, or all in one when their drawing ignores the
material, and writes every group with at least minGroupSize surfaces that still
fits, consecutively. A surface of a written group gets the group in
drawSurf_t::mergedGroup.
=====================
*/
static void R_WorldMergeGroups( worldMergeWriter_t& writer, const drawSurf_t** surfs, int numSurfs, int minGroupSize, bool byMaterial,
								int& firstIndex, int& numIndexes )
{
	firstIndex = writer.used;
	numIndexes = 0;

	int* groupOf = ( int* )_alloca( numSurfs * sizeof( int ) );
	const drawSurf_t** groupFirst = ( const drawSurf_t** )_alloca( numSurfs * sizeof( const drawSurf_t* ) );
	int* groupSurfs = ( int* )_alloca( numSurfs * sizeof( int ) );
	int* groupIndexes = ( int* )_alloca( numSurfs * sizeof( int ) );
	const drawSurf_t** members = ( const drawSurf_t** )_alloca( numSurfs * sizeof( const drawSurf_t* ) );
	int numGroups = 0;

	for( int i = 0; i < numSurfs; i++ )
	{
		int group = 0;
		if( byMaterial )
		{
			while( group < numGroups && !R_WorldMergeSameMaterial( groupFirst[group], surfs[i] ) )
			{
				group++;
			}
		}
		if( group == numGroups )
		{
			groupFirst[group] = surfs[i];
			groupSurfs[group] = 0;
			groupIndexes[group] = 0;
			numGroups++;
		}
		groupOf[i] = group;
		groupSurfs[group]++;
		groupIndexes[group] += surfs[i]->numIndexes;
	}

	for( int group = 0; group < numGroups; group++ )
	{
		if( groupSurfs[group] < minGroupSize )
		{
			continue;
		}

		writer.wanted += groupIndexes[group];
		if( s_numWorldMergeGroups == WORLD_MERGE_MAX_GROUPS || writer.used + groupIndexes[group] > writer.capacity )
		{
			// these surfaces are drawn one by one as before
			continue;
		}

		int numMembers = 0;
		for( int i = 0; i < numSurfs; i++ )
		{
			if( groupOf[i] == group )
			{
				members[numMembers++] = surfs[i];
			}
		}

		worldMergeGroup_t& mergeGroup = s_worldMergeGroups[s_numWorldMergeGroups++];
		mergeGroup.firstIndex = writer.used;
		mergeGroup.numIndexes = R_WorldMergeWrite( writer.indexes + writer.used, members, numMembers );
		mergeGroup.drawnStamp = 0;
		writer.used += mergeGroup.numIndexes;
		numIndexes += mergeGroup.numIndexes;

		for( int i = 0; i < numMembers; i++ )
		{
			const_cast<drawSurf_t*>( members[i] )->mergedGroup = s_numWorldMergeGroups;
		}
	}
}

// the lit world surfaces of a light chain, merged per material
static void R_WorldMergeInteractions( worldMergeWriter_t& writer, const drawSurf_t* chain )
{
	int numChain = 0;
	for( const drawSurf_t* surf = chain; surf != NULL; surf = surf->nextOnLight )
	{
		numChain++;
	}
	if( numChain < 2 )
	{
		return;
	}

	const drawSurf_t** candidates = ( const drawSurf_t** )_alloca( numChain * sizeof( const drawSurf_t* ) );
	int numCandidates = 0;
	for( const drawSurf_t* surf = chain; surf != NULL; surf = surf->nextOnLight )
	{
		if( R_WorldMergeable( surf ) )
		{
			candidates[numCandidates++] = surf;
		}
	}

	if( numCandidates >= 2 )
	{
		// a material lit on one area only keeps its own draw
		int firstIndex, numIndexes;
		R_WorldMergeGroups( writer, candidates, numCandidates, 2, true, firstIndex, numIndexes );
	}
}

// the world surfaces of a fog or blend light: FogPass and BlendLight draw both chains with one state
static void R_WorldMergeFogLight( worldMergeWriter_t& writer, const drawSurf_t* chain1, const drawSurf_t* chain2 )
{
	const drawSurf_t* chains[2] = { chain1, chain2 };
	int numChain = 0;
	for( int c = 0; c < 2; c++ )
	{
		for( const drawSurf_t* surf = chains[c]; surf != NULL; surf = surf->nextOnLight )
		{
			numChain++;
		}
	}
	if( numChain < 2 )
	{
		return;
	}

	const drawSurf_t** candidates = ( const drawSurf_t** )_alloca( numChain * sizeof( const drawSurf_t* ) );
	int numCandidates = 0;
	for( int c = 0; c < 2; c++ )
	{
		for( const drawSurf_t* surf = chains[c]; surf != NULL; surf = surf->nextOnLight )
		{
			// T_BasicFog and T_BlendLight skip the surfaces without a scissor rect
			if( !surf->scissorRect.IsEmpty() && R_WorldMergeable( surf ) )
			{
				candidates[numCandidates++] = surf;
			}
		}
	}

	if( numCandidates >= 2 )
	{
		int firstIndex, numIndexes;
		R_WorldMergeGroups( writer, candidates, numCandidates, 2, false, firstIndex, numIndexes );
	}
}

#if defined(ANDROID) && !defined(USE_VULKAN)
static bool R_TileCastersOn();
static bool R_TileCasterDrawable( const drawSurf_t* surf );
#endif

// the opaque world casters of a light's shadow map sides
static void R_WorldMergeCasters( worldMergeWriter_t& writer, const viewLight_t* vLight )
{
	int numChain = 0;
	for( const drawSurf_t* surf = vLight->globalShadows; surf != NULL; surf = surf->nextOnLight )
	{
		numChain++;
	}
	if( numChain < 2 || s_numWorldMergeCasters == WORLD_MERGE_MAX_CASTER_LIGHTS )
	{
		return;
	}

	// alpha tested casters need their own texture state
	const drawSurf_t** casters = ( const drawSurf_t** )_alloca( numChain * sizeof( const drawSurf_t* ) );
	int numCasters = 0;
	for( const drawSurf_t* surf = vLight->globalShadows; surf != NULL; surf = surf->nextOnLight )
	{
		if( surf->material != NULL && surf->material->Coverage() == MC_OPAQUE && R_WorldMergeable( surf ) )
		{
			casters[numCasters++] = surf;
		}
	}
	if( numCasters < 2 )
	{
		return;
	}

	const bool pointLightSides = vLight->pointLight && !vLight->parallel;
	int numSides = 1;
	if( vLight->parallel )
	{
		numSides = Min( r_shadowMapSplits.GetInteger() + 1, 6 );
	}
	else if( vLight->pointLight )
	{
		numSides = 6;
	}

#if defined(ANDROID) && !defined(USE_VULKAN)
	// A caster alone on every side it reaches gains nothing from the merge (a merged draw of one surface a side): it
	// stays out, and the tile casters draw it with the casters of its geometry, one draw for every side and light
	// (DrawTileCasters). PREY's stand: all of its single caster draws were those.
	if( R_TileCastersOn() )
	{
		int onSide[6] = { 0, 0, 0, 0, 0, 0 };
		for( int i = 0; i < numCasters; i++ )
		{
			for( int side = 0; side < numSides; side++ )
			{
				onSide[side] += ( !pointLightSides || !( casters[i]->shadowMapCulledSides & ( 1 << side ) ) ) ? 1 : 0;
			}
		}
		int kept = 0;
		for( int i = 0; i < numCasters; i++ )
		{
			bool alone = R_TileCasterDrawable( casters[i] );
			for( int side = 0; side < numSides && alone; side++ )
			{
				const bool reaches = !pointLightSides || !( casters[i]->shadowMapCulledSides & ( 1 << side ) );
				alone = !reaches || onSide[side] == 1;
			}
			if( !alone )
			{
				casters[kept++] = casters[i];
			}
		}
		numCasters = kept;
		if( numCasters < 2 )
		{
			return;
		}
	}
#endif

	// all sides fit, or the light keeps drawing its casters one by one
	int total = 0;
	for( int side = 0; side < numSides; side++ )
	{
		for( int i = 0; i < numCasters; i++ )
		{
			if( !pointLightSides || !( casters[i]->shadowMapCulledSides & ( 1 << side ) ) )
			{
				total += casters[i]->numIndexes;
			}
		}
	}
	writer.wanted += total;
	if( writer.used + total > writer.capacity )
	{
		return;
	}

	worldMergeCasters_t& merged = s_worldMergeCasters[s_numWorldMergeCasters++];
	merged.vLight = vLight;
	merged.allStatic = true;
	for( int i = 0; i < numCasters; i++ )
	{
		if( casters[i]->shadowCacheId == 0 )
		{
			merged.allStatic = false;
		}
	}

	const drawSurf_t** sideCasters = ( const drawSurf_t** )_alloca( numCasters * sizeof( const drawSurf_t* ) );
	for( int side = 0; side < 6; side++ )
	{
		merged.firstIndex[side] = writer.used;
		merged.numIndexes[side] = 0;
		if( side >= numSides )
		{
			continue;
		}

		int numSideCasters = 0;
		for( int i = 0; i < numCasters; i++ )
		{
			if( !pointLightSides || !( casters[i]->shadowMapCulledSides & ( 1 << side ) ) )
			{
				sideCasters[numSideCasters++] = casters[i];
			}
		}
		merged.numIndexes[side] = R_WorldMergeWrite( writer.indexes + writer.used, sideCasters, numSideCasters );
		writer.used += merged.numIndexes[side];
	}

	for( int i = 0; i < numCasters; i++ )
	{
		const_cast<drawSurf_t*>( casters[i] )->mergedGroup = WORLD_MERGE_SHADOW_CASTER;
	}
}

static const worldMergeView_t* R_FindWorldMergeView( const viewDef_t* viewDef )
{
	for( int i = 0; i < s_numWorldMergeViews; i++ )
	{
		if( s_worldMergeViews[i].viewDef == viewDef )
		{
			return &s_worldMergeViews[i];
		}
	}
	return NULL;
}

static const worldMergeCasters_t* R_FindWorldMergeCasters( const viewLight_t* vLight )
{
	for( int i = 0; i < s_numWorldMergeCasters; i++ )
	{
		if( s_worldMergeCasters[i].vLight == vLight )
		{
			return &s_worldMergeCasters[i];
		}
	}
	return NULL;
}

/*
=====================
idRenderBackend::WorldMergePass
=====================
*/
void idRenderBackend::WorldMergePass( const emptyCommand_t* cmds )
{
	s_numWorldMergeGroups = 0;
	s_numWorldMergeViews = 0;
	s_numWorldMergeCasters = 0;
	worldMergeSurf = NULL;
	worldMergeIndexBuffer = 0;

	if( !r_mergeWorldSurfaces.GetBool() || r_skipRender.GetBool() )
	{
		return;
	}

	bool anyView = false;
	for( const emptyCommand_t* cmd = cmds; cmd != NULL && !anyView; cmd = ( const emptyCommand_t* )cmd->next )
	{
		if( cmd->commandId == RC_DRAW_VIEW_3D )
		{
			const viewDef_t* view = ( ( const drawSurfsCommand_t* )cmd )->viewDef;
			anyView = ( view != NULL && view->viewEntitys != NULL && view->numDrawSurfs > 0 );
		}
	}
	if( !anyView )
	{
		return;
	}

	// the buffer grows to what the frames need
	const int wantedSize = Min( Max( WORLD_MERGE_MIN_RING_SIZE, idMath::CeilPowerOfTwo( s_worldMergeWantedBytes ) ), WORLD_MERGE_MAX_RING_SIZE );
	if( s_worldMergeRing == NULL || s_worldMergeRingSize < wantedSize )
	{
		if( s_worldMergeRing == NULL )
		{
			s_worldMergeRing = new idGLBufferRing;
		}
		else
		{
			s_worldMergeRing->Destroy();
		}

		// managed through the copy target, binding it as element buffer would change the VAO
#if defined( ID_LOW_MEMORY )
		// a 32 bit process: one buffer that gets the written indexes, not four of up to 16 MB
		if( !s_worldMergeRing->CreateStreaming( GL_COPY_WRITE_BUFFER, wantedSize, false ) )
#else
		if( !s_worldMergeRing->Create( GL_COPY_WRITE_BUFFER, wantedSize, R_HasBufferStorage() ) )
#endif
		{
			delete s_worldMergeRing;
			s_worldMergeRing = NULL;
			s_worldMergeRingSize = 0;
			return;
		}
		s_worldMergeRingSize = wantedSize;
		idLib::Printf( "World surface merging: %d KB of indexes per frame, %s\n", wantedSize / 1024,
					   s_worldMergeRing->IsPersistent() ? "persistently mapped" : ( s_worldMergeRing->IsStreaming() ? "uploaded every frame" : "mapped every frame" ) );
	}

	// the slot of this frame, or of the streaming ring
	const int slot = s_worldMergeRing->AcquireSlot();
	uint32* mapped = ( uint32* )s_worldMergeRing->MapForWrite( slot );
	if( mapped == NULL )
	{
		return;
	}

	worldMergeWriter_t writer;
	writer.indexes = mapped;
	writer.capacity = s_worldMergeRingSize / sizeof( uint32 );
	writer.used = 0;
	writer.wanted = 0;

	const bool mergeCasters = r_useShadowMapping.GetBool() && !r_skipShadows.GetBool();

	for( const emptyCommand_t* cmd = cmds; cmd != NULL && s_numWorldMergeViews < WORLD_MERGE_MAX_VIEWS; cmd = ( const emptyCommand_t* )cmd->next )
	{
		if( cmd->commandId != RC_DRAW_VIEW_3D )
		{
			continue;
		}
		const viewDef_t* view = ( ( const drawSurfsCommand_t* )cmd )->viewDef;
		if( view == NULL || view->viewEntitys == NULL || view->numDrawSurfs == 0 )
		{
			continue;
		}

		// the opaque world surfaces of the view, for the depth and the ambient pass
		const drawSurf_t** candidates = ( const drawSurf_t** )_alloca( view->numDrawSurfs * sizeof( const drawSurf_t* ) );
		int numCandidates = 0;
		const viewEntity_t* worldSpace = NULL;
		for( int i = 0; i < view->numDrawSurfs; i++ )
		{
			const drawSurf_t* surf = view->drawSurfs[i];
			if( surf->material != NULL && surf->material->Coverage() == MC_OPAQUE && surf->material->GetSort() != SS_SUBVIEW && R_WorldMergeable( surf ) )
			{
				candidates[numCandidates++] = surf;
				worldSpace = surf->space;
			}
		}
		if( numCandidates >= 2 )
		{
			int firstIndex, numIndexes;
			R_WorldMergeGroups( writer, candidates, numCandidates, 1, true, firstIndex, numIndexes );
			if( numIndexes > 0 )
			{
				worldMergeView_t& mergeView = s_worldMergeViews[s_numWorldMergeViews++];
				mergeView.viewDef = view;
				mergeView.space = worldSpace;
				mergeView.firstIndex = firstIndex;
				mergeView.numIndexes = numIndexes;
			}
		}

		// the alpha tested world (grates, fences, foliage): a group a material state, its alpha tested stages the
		// members' own, for the depth pass (FillDepthBufferGeneric) and the ambient pass
		int numPerforated = 0;
		for( int i = 0; i < view->numDrawSurfs; i++ )
		{
			const drawSurf_t* surf = view->drawSurfs[i];
			if( surf->material != NULL && surf->material->Coverage() == MC_PERFORATED && surf->material->GetSort() != SS_SUBVIEW
					&& R_WorldMergeable( surf ) )
			{
				candidates[numPerforated++] = surf;
			}
		}
		if( numPerforated >= 2 )
		{
			int firstIndex, numIndexes;
			R_WorldMergeGroups( writer, candidates, numPerforated, 2, true, firstIndex, numIndexes );
		}

		// the lights, as DrawInteractions, FogAllLights and the shadow maps draw them
		for( const viewLight_t* vLight = view->viewLights; vLight != NULL; vLight = vLight->next )
		{
			if( vLight->lightShader->IsFogLight() || vLight->lightShader->IsBlendLight() )
			{
				if( !r_skipFogLights.GetBool() )
				{
					R_WorldMergeFogLight( writer, vLight->globalInteractions, vLight->localInteractions );
				}
				continue;
			}

			// the multi light draws merge the world surfaces of the lights they take, by material
			// and lights (DrawForwardLightBatches)
			if( !R_LightBatchCandidate( vLight ) )
			{
				R_WorldMergeInteractions( writer, vLight->localInteractions );
				R_WorldMergeInteractions( writer, vLight->globalInteractions );
			}

			if( mergeCasters && vLight->globalShadows != NULL && !vLight->lightShader->IsAmbientLight() )
			{
				R_WorldMergeCasters( writer, vLight );
			}
		}
	}

	s_worldMergeRing->Unmap( slot, writer.used * sizeof( uint32 ) );
	s_worldMergeWantedBytes = writer.wanted * ( int )sizeof( uint32 );
	worldMergeIndexBuffer = ( writer.used > 0 ) ? s_worldMergeRing->Buffer( slot ) : 0;

	if( r_mergeWorldSurfacesDebug.GetBool() )
	{
		idLib::Printf( "World surface merging: %d views, %d material groups, %d lights' casters, %d of %d indexes fit\n",
					   s_numWorldMergeViews, s_numWorldMergeGroups, s_numWorldMergeCasters, writer.used, writer.wanted );
	}
}

/*
=====================
idRenderBackend::BeginWorldMergeGroup

The next draws of surf draw its whole merged group
=====================
*/
void idRenderBackend::BeginWorldMergeGroup( const drawSurf_t* surf )
{
	const worldMergeGroup_t& group = s_worldMergeGroups[surf->mergedGroup - 1];
	worldMergeSurf = surf;
	worldMergeFirstIndex = group.firstIndex;
	worldMergeNumIndexes = group.numIndexes;
}

// a member of one of this frame's merged material groups
static bool R_IsWorldMergeGroupMember( const drawSurf_t* surf )
{
	return surf->mergedGroup > 0 && surf->mergedGroup <= s_numWorldMergeGroups;
}

// true when surf belongs to a merged group another surface of the pass drew already;
// otherwise the group, if any, is drawn with surf's draws
static bool R_WorldMergeSkip( const drawSurf_t* surf )
{
	if( !R_IsWorldMergeGroupMember( surf ) )
	{
		return false;
	}
	worldMergeGroup_t& group = s_worldMergeGroups[surf->mergedGroup - 1];
	if( group.drawnStamp == s_worldMergeStamp )
	{
		return true;
	}
	group.drawnStamp = s_worldMergeStamp;
	return false;
}

#endif


/*
==================
idRenderBackend::FillDepthBufferGeneric
==================
*/
void idRenderBackend::FillDepthBufferGeneric( const drawSurf_t* const* drawSurfs, int numDrawSurfs )
{
#if defined(ANDROID) && !defined(USE_VULKAN)
	bool* gpuGenericConsumed = (bool*)_alloca( numDrawSurfs * sizeof( bool ) );
	memset( gpuGenericConsumed, 0, numDrawSurfs * sizeof( bool ) );
	int* gpuGenericChains = (int*)_alloca( ( numDrawSurfs > 0 ? numDrawSurfs : 1 ) * sizeof( int ) );
	R_BuildGPUInstanceChains( drawSurfs, numDrawSurfs, gpuGenericChains, false );
	int gpuGenericBatchCount = 0;
	int gpuGenericDrawCallsSaved = 0;
	// a new pass for the merged groups (R_WorldMergeSkip)
	++s_worldMergeStamp;
#endif
	for( int i = 0; i < numDrawSurfs; i++ )
	{
#if defined(ANDROID) && !defined(USE_VULKAN)
		if( gpuGenericConsumed[i] )
		{
			continue;
		}
		gpuInstanceData_t gpuGenericInstances[MAX_GPU_INSTANCES_PER_DRAW];
		const gpuInstanceData_t* gpuGenericInstanceData = NULL;
		int gpuGenericInstanceCount = 1;
#endif
		const drawSurf_t* drawSurf = drawSurfs[i];
		const idMaterial* shader = drawSurf->material;
		
		// translucent surfaces don't put anything in the depth buffer and don't
		// test against it, which makes them fail the mirror clip plane operation
		if( shader->Coverage() == MC_TRANSLUCENT )
		{
			continue;
		}
		
		// get the expressions for conditionals / color / texcoords
		const float* regs = drawSurf->shaderRegisters;
		
		// if all stages of a material have been conditioned off, don't do anything
		int stage = 0;
		for( ; stage < shader->GetNumStages(); stage++ )
		{
			const shaderStage_t* pStage = shader->GetStage( stage );
			// check the stage enable condition
			if( regs[ pStage->conditionRegister ] != 0 )
			{
				break;
			}
		}
		if( stage == shader->GetNumStages() )
		{
			continue;
		}

#if defined(ANDROID) && !defined(USE_VULKAN)
		// an alpha tested world surface draws its whole material group (WorldMergePass), the rest of the group is done then
		worldMergeSurf = NULL;
		if( R_WorldMergeSkip( drawSurf ) )
		{
			continue;
		}
		if( R_IsWorldMergeGroupMember( drawSurf ) )
		{
			BeginWorldMergeGroup( drawSurf );
		}

		if( shader->Coverage() == MC_PERFORATED )
		{
			// the depth pass sets no scissor or sort of a surface: the same material state is all an alpha tested batch needs
			gpuGenericInstanceCount = R_BuildGPUInstanceBatch( drawSurfs, numDrawSurfs, i,
					viewDef->renderView.vieworg, gpuGenericConsumed, gpuGenericChains, gpuGenericInstances, true, NULL, true );
			if( gpuGenericInstanceCount > 1 )
			{
				gpuGenericInstanceData = gpuGenericInstances;
				++gpuGenericBatchCount;
			}
		}
#endif
		
		// change the matrix if needed
		if( drawSurf->space != currentSpace )
		{
			RB_SetMVP( drawSurf->space->mvp );
			
			currentSpace = drawSurf->space;
		}
		
		uint64 surfGLState = 0;
		
		// set polygon offset if necessary
		if( shader->TestMaterialFlag( MF_POLYGONOFFSET ) )
		{
			surfGLState |= GLS_POLYGON_OFFSET;
			GL_PolygonOffset( r_offsetFactor.GetFloat(), r_offsetUnits.GetFloat() * shader->GetPolygonOffset() );
		}
		
		// subviews will just down-modulate the color buffer
		idVec4 color;
		if( shader->GetSort() == SS_SUBVIEW )
		{
			surfGLState |= GLS_SRCBLEND_DST_COLOR | GLS_DSTBLEND_ZERO | GLS_DEPTHFUNC_LESS;
			color[0] = 1.0f;
			color[1] = 1.0f;
			color[2] = 1.0f;
			color[3] = 1.0f;
		}
		else
		{
			// others just draw black
			color[0] = 0.0f;
			color[1] = 0.0f;
			color[2] = 0.0f;
			color[3] = 1.0f;
		}
		
		renderLog.OpenBlock( shader->GetName() );
		
		bool drawSolid = false;
		if( shader->Coverage() == MC_OPAQUE )
		{
			drawSolid = true;
		}
		else if( shader->Coverage() == MC_PERFORATED )
		{
			// we may have multiple alpha tested stages
			// if the only alpha tested stages are condition register omitted,
			// draw a normal opaque surface
			bool didDraw = false;
			
			// perforated surfaces may have multiple alpha tested stages
			for( stage = 0; stage < shader->GetNumStages(); stage++ )
			{
				const shaderStage_t* pStage = shader->GetStage( stage );
				
				if( !pStage->hasAlphaTest )
				{
					continue;
				}
				
				// check the stage enable condition
				if( regs[ pStage->conditionRegister ] == 0 )
				{
					continue;
				}
				
				// if we at least tried to draw an alpha tested stage,
				// we won't draw the opaque surface
				didDraw = true;
				
				// set the alpha modulate
				color[3] = regs[ pStage->color.registers[3] ];
				
				// skip the entire stage if alpha would be black
				if( color[3] <= 0.0f )
				{
					continue;
				}
				
				uint64 stageGLState = surfGLState;
				
				// set privatePolygonOffset if necessary
				if( pStage->privatePolygonOffset )
				{
					GL_PolygonOffset( r_offsetFactor.GetFloat(), r_offsetUnits.GetFloat() * pStage->privatePolygonOffset );
					stageGLState |= GLS_POLYGON_OFFSET;
				}
				
				GL_Color( color );
				
				GL_State( stageGLState );
				idVec4 alphaTestValue( regs[ pStage->alphaTestRegister ] );
				SetFragmentParm( RENDERPARM_ALPHA_TEST, alphaTestValue.ToFloatPtr() );
				
				// the alpha test variants: the plain texture_color programs have no discard on GLES
				if( drawSurf->jointCache )
				{
					renderProgManager.BindShader_TextureVertexColorSkinnedAlphaTest();
				}
				else
				{
#if defined(ANDROID) && !defined(USE_VULKAN)
					if( gpuGenericInstanceCount > 1 )
					{
						renderProgManager.BindShader_TextureVertexColorInstancedAlphaTest();
					}
					else
#endif
					{
						renderProgManager.BindShader_TextureVertexColorAlphaTest();
					}
				}
				
				RB_SetVertexColorParms( SVC_IGNORE );
				
				// bind the texture
				GL_SelectTexture( 0 );
				pStage->texture.image->Bind();
				
				// set texture matrix and texGens
				PrepareStageTexturing( pStage, drawSurf );
				
				// must render with less-equal for Z-Cull to work properly
				assert( ( GL_GetCurrentState() & GLS_DEPTHFUNC_BITS ) == GLS_DEPTHFUNC_LESS );
				
				// draw it
#if defined(ANDROID) && !defined(USE_VULKAN)
				DrawElementsWithCounters( drawSurf, gpuGenericInstanceData, gpuGenericInstanceCount );
				if( gpuGenericInstanceCount > 1 )
				{
					gpuGenericDrawCallsSaved += gpuGenericInstanceCount - 1;
				}
#else
				DrawElementsWithCounters( drawSurf );
#endif
				
				// clean up
				FinishStageTexturing( pStage, drawSurf );
				
				// unset privatePolygonOffset if necessary
				if( pStage->privatePolygonOffset )
				{
					GL_PolygonOffset( r_offsetFactor.GetFloat(), r_offsetUnits.GetFloat() * shader->GetPolygonOffset() );
				}
			}
			
			if( !didDraw )
			{
				drawSolid = true;
			}
		}
		
		// draw the entire surface solid
		if( drawSolid )
		{
			if( shader->GetSort() == SS_SUBVIEW )
			{
				renderProgManager.BindShader_Color();
				GL_Color( color );
				GL_State( surfGLState );
			}
			else
			{
				if( drawSurf->jointCache )
				{
					renderProgManager.BindShader_DepthSkinned();
				}
				else
				{
#if defined(ANDROID) && !defined(USE_VULKAN)
					if( gpuGenericInstanceCount > 1 )
					{
						renderProgManager.BindShader_DepthInstanced();
					}
					else
#endif
					{
						renderProgManager.BindShader_Depth();
					}
				}
				GL_State( surfGLState | GLS_ALPHAMASK );
			}
			
			// must render with less-equal for Z-Cull to work properly
			assert( ( GL_GetCurrentState() & GLS_DEPTHFUNC_BITS ) == GLS_DEPTHFUNC_LESS );
			
			// draw it
#if defined(ANDROID) && !defined(USE_VULKAN)
			DrawElementsWithCounters( drawSurf, gpuGenericInstanceData, gpuGenericInstanceCount );
			if( gpuGenericInstanceCount > 1 )
			{
				gpuGenericDrawCallsSaved += gpuGenericInstanceCount - 1;
			}
#else
			DrawElementsWithCounters( drawSurf );
#endif
		}
		
		renderLog.CloseBlock();
	}
	
#if defined(ANDROID) && !defined(USE_VULKAN)
	worldMergeSurf = NULL;
	if( r_gpuInstancingDebug.GetBool() && numDrawSurfs > 1 && gpuGenericBatchCount > 0 )
	{
		idLib::Printf( "GPU instancing generic depth pass: %d batches, %d draw calls saved\n",
				gpuGenericBatchCount, gpuGenericDrawCallsSaved );
	}
#endif
	SetFragmentParm( RENDERPARM_ALPHA_TEST, vec4_zero.ToFloatPtr() );
}

/*
=====================
idRenderBackend::FillDepthBufferFast

Optimized fast path code.

If there are subview surfaces, they must be guarded in the depth buffer to allow
the mirror / subview to show through underneath the current view rendering.

Surfaces with perforated shaders need the full shader setup done, but should be
drawn after the opaque surfaces.

The bulk of the surfaces should be simple opaque geometry that can be drawn very rapidly.

If there are no subview surfaces, we could clear to black and use fast-Z rendering
on the 360.
=====================
*/
void idRenderBackend::FillDepthBufferFast( drawSurf_t** drawSurfs, int numDrawSurfs )
{
	if( numDrawSurfs == 0 )
	{
		return;
	}
	
	// if we are just doing 2D rendering, no need to fill the depth buffer
	if( viewDef->viewEntitys == NULL )
	{
		return;
	}

#if defined(ANDROID) && !defined(USE_VULKAN)
	bool* gpuInstanceConsumed = (bool*)_alloca( numDrawSurfs * sizeof(bool) );
	memset( gpuInstanceConsumed, 0, numDrawSurfs * sizeof(bool) );
	int* gpuInstanceChains = (int*)_alloca( ( numDrawSurfs > 0 ? numDrawSurfs : 1 ) * sizeof( int ) );
	// the depth program draws an opaque surface whatever its material: one chain a geometry, or with multi draws of base
	// instances one chain for the opaque surfaces of the same buffers whatever their geometry
	const bool gpuMixedGeometry = R_MixedGeometryInstancing();
	R_BuildGPUInstanceChains( (const drawSurf_t* const*)drawSurfs, numDrawSurfs, gpuInstanceChains, false, true, gpuMixedGeometry );
	int gpuInstanceBatchCount = 0;
	int gpuInstanceDrawCallsSaved = 0;
#endif
	
	renderLog.OpenMainBlock( MRB_FILL_DEPTH_BUFFER );
	renderLog.OpenBlock( "RB_FillDepthBufferFast" );
	
	// force MVP change on first surface
	currentSpace = NULL;
	
	// draw all the subview surfaces, which will already be at the start of the sorted list,
	// with the general purpose path
	GL_State( GLS_DEFAULT );
	
	int	surfNum;
	for( surfNum = 0; surfNum < numDrawSurfs; surfNum++ )
	{
		if( drawSurfs[surfNum]->material->GetSort() != SS_SUBVIEW )
		{
			break;
		}
		
		FillDepthBufferGeneric( &drawSurfs[surfNum], 1 );
	}
	
	const drawSurf_t** perforatedSurfaces = ( const drawSurf_t** )_alloca( numDrawSurfs * sizeof( drawSurf_t* ) );
	int numPerforatedSurfaces = 0;
	
	// draw all the opaque surfaces and build up a list of perforated surfaces that
	// we will defer drawing until all opaque surfaces are done
	GL_State( GLS_DEFAULT );

#if defined(ANDROID) && !defined(USE_VULKAN)
	// the opaque world surfaces of all visible areas, all materials, with one call
	const worldMergeView_t* mergedView = R_FindWorldMergeView( viewDef );
	if( mergedView != NULL )
	{
		renderLog.OpenBlock( "Merged World Surfaces" );

		renderProgManager.BindShader_Depth();
		RB_SetMVP( mergedView->space->mvp );
		currentSpace = mergedView->space;
		DrawWorldMergeRange( mergedView->firstIndex, mergedView->numIndexes );

		renderLog.CloseBlock();
	}
#endif

	// continue checking past the subview surfaces
	for( ; surfNum < numDrawSurfs; surfNum++ )
	{
#if defined(ANDROID) && !defined(USE_VULKAN)
		if( gpuInstanceConsumed[surfNum] )
		{
			continue;
		}
#endif
		const drawSurf_t* surf = drawSurfs[ surfNum ];
		const idMaterial* shader = surf->material;

		// translucent surfaces don't put anything in the depth buffer
		if( shader->Coverage() == MC_TRANSLUCENT )
		{
			continue;
		}

#if defined(ANDROID) && !defined(USE_VULKAN)
		// drawn with the merged world surfaces above (the opaque ones: the alpha tested groups go to FillDepthBufferGeneric)
		if( mergedView != NULL && R_IsWorldMergeGroupMember( surf ) && shader->Coverage() == MC_OPAQUE )
		{
			continue;
		}
#endif
		if( shader->Coverage() == MC_PERFORATED )
		{
			// save for later drawing
			perforatedSurfaces[ numPerforatedSurfaces ] = surf;
			numPerforatedSurfaces++;
			continue;
		}
		
		// Batch only identical static opaque meshes (and, with multi draws of base instances, any opaque surfaces of the
		// same buffers: a command each)
#if defined(ANDROID) && !defined(USE_VULKAN)
		gpuInstanceData_t gpuInstances[MAX_GPU_INSTANCES_PER_DRAW];
		const drawSurf_t* gpuInstanceSurfs[MAX_GPU_INSTANCES_PER_DRAW];
		const gpuInstanceData_t* gpuInstanceData = NULL;
		int gpuInstanceCount = 1;
		{
			gpuInstanceCount = R_BuildGPUInstanceBatch( (const drawSurf_t* const*)drawSurfs, numDrawSurfs, surfNum, viewDef->renderView.vieworg, gpuInstanceConsumed, gpuInstanceChains, gpuInstances, false, gpuInstanceSurfs, true, false, gpuMixedGeometry );
			if( gpuInstanceCount > 1 )
			{
				gpuInstanceData = gpuInstances;
				++gpuInstanceBatchCount;
				gpuInstanceDrawCallsSaved += gpuInstanceCount - 1;
			}
		}
#endif
		// set polygon offset?
		
		// set mvp matrix
		if( surf->space != currentSpace )
		{
			RB_SetMVP( surf->space->mvp );
			currentSpace = surf->space;
		}
		
		renderLog.OpenBlock( shader->GetName() );
		
		if( surf->jointCache )
		{
			renderProgManager.BindShader_DepthSkinned();
		}
		else
		{
#if defined(ANDROID) && !defined(USE_VULKAN)
			if( gpuInstanceCount > 1 ) renderProgManager.BindShader_DepthInstanced();
			else
#endif
			{
				renderProgManager.BindShader_Depth();
			}
		}
		// must render with less-equal for Z-Cull to work properly
		assert( ( GL_GetCurrentState() & GLS_DEPTHFUNC_BITS ) == GLS_DEPTHFUNC_LESS );
		// draw it solid
#if defined(ANDROID) && !defined(USE_VULKAN)
		batchInstanceSurfs = ( gpuInstanceCount > 1 && gpuMixedGeometry && !R_InstancesShareGeometry( gpuInstanceSurfs, gpuInstanceCount ) ) ? gpuInstanceSurfs : NULL;
		DrawElementsWithCounters( surf, gpuInstanceData, gpuInstanceCount );
		batchInstanceSurfs = NULL;
#else
		DrawElementsWithCounters( surf );
#endif
		
		renderLog.CloseBlock();
	}
	
	// draw all perforated surfaces with the general code path
	if( numPerforatedSurfaces > 0 )
	{
		FillDepthBufferGeneric( perforatedSurfaces, numPerforatedSurfaces );
	}

#if defined(ANDROID) && !defined(USE_VULKAN)
	if( r_gpuInstancingDebug.GetBool() )
	{
		idLib::Printf( "GPU instancing depth pass: %d batches, %d draw calls saved\n", gpuInstanceBatchCount, gpuInstanceDrawCallsSaved );
	}
#endif
	
	renderLog.CloseBlock();
	renderLog.CloseMainBlock();
}

/*
=========================================================================================

GENERAL INTERACTION RENDERING

=========================================================================================
*/

const int INTERACTION_TEXUNIT_BUMP			= 0;
const int INTERACTION_TEXUNIT_SPECULARMIX	= 1;
const int INTERACTION_TEXUNIT_BASECOLOR		= 2;
const int INTERACTION_TEXUNIT_FALLOFF		= 3;
const int INTERACTION_TEXUNIT_PROJECTION	= 4;
const int INTERACTION_TEXUNIT_SHADOWMAPS	= 5;
const int INTERACTION_TEXUNIT_JITTER		= 6;

/*
==================
idRenderBackend::SetupInteractionStage
==================
*/
void idRenderBackend::SetupInteractionStage( const shaderStage_t* surfaceStage, const float* surfaceRegs, const float lightColor[4],
		idVec4 matrix[2], float color[4] )
{

	if( surfaceStage->texture.hasMatrix )
	{
		matrix[0][0] = surfaceRegs[surfaceStage->texture.matrix[0][0]];
		matrix[0][1] = surfaceRegs[surfaceStage->texture.matrix[0][1]];
		matrix[0][2] = 0.0f;
		matrix[0][3] = surfaceRegs[surfaceStage->texture.matrix[0][2]];
		
		matrix[1][0] = surfaceRegs[surfaceStage->texture.matrix[1][0]];
		matrix[1][1] = surfaceRegs[surfaceStage->texture.matrix[1][1]];
		matrix[1][2] = 0.0f;
		matrix[1][3] = surfaceRegs[surfaceStage->texture.matrix[1][2]];
		
		// we attempt to keep scrolls from generating incredibly large texture values, but
		// center rotations and center scales can still generate offsets that need to be > 1
		if( matrix[0][3] < -40.0f || matrix[0][3] > 40.0f )
		{
			matrix[0][3] -= idMath::Ftoi( matrix[0][3] );
		}
		if( matrix[1][3] < -40.0f || matrix[1][3] > 40.0f )
		{
			matrix[1][3] -= idMath::Ftoi( matrix[1][3] );
		}
	}
	else
	{
		matrix[0][0] = 1.0f;
		matrix[0][1] = 0.0f;
		matrix[0][2] = 0.0f;
		matrix[0][3] = 0.0f;
		
		matrix[1][0] = 0.0f;
		matrix[1][1] = 1.0f;
		matrix[1][2] = 0.0f;
		matrix[1][3] = 0.0f;
	}
	
	if( color != NULL )
	{
		for( int i = 0; i < 4; i++ )
		{
			// clamp here, so cards with a greater range don't look different.
			// we could perform overbrighting like we do for lights, but
			// it doesn't currently look worth it.
			color[i] = idMath::ClampFloat( 0.0f, 1.0f, surfaceRegs[surfaceStage->color.registers[i]] ) * lightColor[i];
		}
	}
}

/*
=================
idRenderBackend::DrawSingleInteraction
=================
*/
void idRenderBackend::DrawSingleInteraction( drawInteraction_t* din, const gpuInstanceData_t* instances, int instanceCount )
{
	if( din->bumpImage == NULL )
	{
		// stage wasn't actually an interaction
		return;
	}
	
	if( din->diffuseImage == NULL || r_skipDiffuse.GetBool() )
	{
		// this isn't a YCoCg black, but it doesn't matter, because
		// the diffuseColor will also be 0
		din->diffuseImage = globalImages->blackImage;
	}
	if( din->specularImage == NULL || r_skipSpecular.GetBool() || din->ambientLight )
	{
		din->specularImage = globalImages->blackImage;
	}
	if( r_skipBump.GetBool() )
	{
		din->bumpImage = globalImages->flatNormalMap;
	}
	
	// if we wouldn't draw anything, don't call the Draw function
	const bool diffuseIsBlack = ( din->diffuseImage == globalImages->blackImage )
								|| ( ( din->diffuseColor[0] <= 0 ) && ( din->diffuseColor[1] <= 0 ) && ( din->diffuseColor[2] <= 0 ) );
	const bool specularIsBlack = ( din->specularImage == globalImages->blackImage )
								 || ( ( din->specularColor[0] <= 0 ) && ( din->specularColor[1] <= 0 ) && ( din->specularColor[2] <= 0 ) );
	if( diffuseIsBlack && specularIsBlack )
	{
		return;
	}
	
	// bump matrix
	SetVertexParm( RENDERPARM_BUMPMATRIX_S, din->bumpMatrix[0].ToFloatPtr() );
	SetVertexParm( RENDERPARM_BUMPMATRIX_T, din->bumpMatrix[1].ToFloatPtr() );
	
	// diffuse matrix
	SetVertexParm( RENDERPARM_DIFFUSEMATRIX_S, din->diffuseMatrix[0].ToFloatPtr() );
	SetVertexParm( RENDERPARM_DIFFUSEMATRIX_T, din->diffuseMatrix[1].ToFloatPtr() );
	
	// specular matrix
	SetVertexParm( RENDERPARM_SPECULARMATRIX_S, din->specularMatrix[0].ToFloatPtr() );
	SetVertexParm( RENDERPARM_SPECULARMATRIX_T, din->specularMatrix[1].ToFloatPtr() );
	
	RB_SetVertexColorParms( din->vertexColor );
	
	SetFragmentParm( RENDERPARM_DIFFUSEMODIFIER, din->diffuseColor.ToFloatPtr() );
	SetFragmentParm( RENDERPARM_SPECULARMODIFIER, din->specularColor.ToFloatPtr() );
	
	// texture 0 will be the per-surface bump map
	GL_SelectTexture( INTERACTION_TEXUNIT_BUMP );
	din->bumpImage->Bind();
	
	// texture 1 is the per-surface specular map
	GL_SelectTexture( INTERACTION_TEXUNIT_SPECULARMIX );
	din->specularImage->Bind();
	
	// texture 2 is the per-surface diffuse map
	GL_SelectTexture( INTERACTION_TEXUNIT_BASECOLOR );
	din->diffuseImage->Bind();

#if defined(ANDROID) && !defined(USE_VULKAN)
	if( instances != NULL && instanceCount > 1 ) DrawElementsWithCounters( din->surf, instances, instanceCount );
	else
#endif
	{
		DrawElementsWithCounters( din->surf );
	}
	pc.c_interactionDraws++;
}

/*
=================
RB_SetupForFastPathInteractions

These are common for all fast path surfaces
=================
*/
static void RB_SetupForFastPathInteractions( const idVec4& diffuseColor, const idVec4& specularColor )
{
	const idVec4 sMatrix( 1, 0, 0, 0 );
	const idVec4 tMatrix( 0, 1, 0, 0 );
	
	// bump matrix
	SetVertexParm( RENDERPARM_BUMPMATRIX_S, sMatrix.ToFloatPtr() );
	SetVertexParm( RENDERPARM_BUMPMATRIX_T, tMatrix.ToFloatPtr() );
	
	// diffuse matrix
	SetVertexParm( RENDERPARM_DIFFUSEMATRIX_S, sMatrix.ToFloatPtr() );
	SetVertexParm( RENDERPARM_DIFFUSEMATRIX_T, tMatrix.ToFloatPtr() );
	
	// specular matrix
	SetVertexParm( RENDERPARM_SPECULARMATRIX_S, sMatrix.ToFloatPtr() );
	SetVertexParm( RENDERPARM_SPECULARMATRIX_T, tMatrix.ToFloatPtr() );
	
	RB_SetVertexColorParms( SVC_IGNORE );
	
	SetFragmentParm( RENDERPARM_DIFFUSEMODIFIER, diffuseColor.ToFloatPtr() );
	SetFragmentParm( RENDERPARM_SPECULARMODIFIER, specularColor.ToFloatPtr() );
}

/*
=============
idRenderBackend::RenderInteractions

With added sorting and trivial path work.
=============
*/
void idRenderBackend::RenderInteractions( const drawSurf_t* surfList, const viewLight_t* vLight, int depthFunc, bool performStencilTest, bool useLightDepthBounds )
{
	if( surfList == NULL )
	{
		return;
	}

	
	// change the scissor if needed, it will be constant across all the surfaces lit by the light
	if( !currentScissor.Equals( vLight->scissorRect ) && r_useScissor.GetBool() )
	{
		GL_Scissor( viewDef->viewport.x1 + vLight->scissorRect.x1,
					viewDef->viewport.y1 + vLight->scissorRect.y1,
					vLight->scissorRect.x2 + 1 - vLight->scissorRect.x1,
					vLight->scissorRect.y2 + 1 - vLight->scissorRect.y1 );
					
		currentScissor = vLight->scissorRect;
	}
	
	// perform setup here that will be constant for all interactions
	if( performStencilTest )
	{
		GL_State( GLS_SRCBLEND_ONE | GLS_DSTBLEND_ONE | GLS_DEPTHMASK | depthFunc | GLS_STENCIL_FUNC_EQUAL | GLS_STENCIL_MAKE_REF( STENCIL_SHADOW_TEST_VALUE ) | GLS_STENCIL_MAKE_MASK( STENCIL_SHADOW_MASK_VALUE ) );
		
	}
	else
	{
		GL_State( GLS_SRCBLEND_ONE | GLS_DSTBLEND_ONE | GLS_DEPTHMASK | depthFunc | GLS_STENCIL_FUNC_ALWAYS );
	}
	
	// some rare lights have multiple animating stages, loop over them outside the surface list
	const idMaterial* lightShader = vLight->lightShader;
	const float* lightRegs = vLight->shaderRegisters;
	
	drawInteraction_t inter = {};
	inter.ambientLight = lightShader->IsAmbientLight();
	
	//---------------------------------
	// Split out the complex surfaces from the fast-path surfaces
	// so we can do the fast path ones all in a row.
	// The surfaces should already be sorted by space because they
	// are added single-threaded, and there is only a negligable amount
	// of benefit to trying to sort by materials.
	//---------------------------------
	static const int MAX_INTERACTIONS_PER_LIGHT = 1024;
	static const int MAX_COMPLEX_INTERACTIONS_PER_LIGHT = 256;
	idStaticList< const drawSurf_t*, MAX_INTERACTIONS_PER_LIGHT > allSurfaces;
	idStaticList< const drawSurf_t*, MAX_COMPLEX_INTERACTIONS_PER_LIGHT > complexSurfaces;
	for( const drawSurf_t* walk = surfList; walk != NULL; walk = walk->nextOnLight )
	{

		// make sure the triangle culling is done
		if( walk->shadowVolumeState != SHADOWVOLUME_DONE )
		{
			assert( walk->shadowVolumeState == SHADOWVOLUME_UNFINISHED || walk->shadowVolumeState == SHADOWVOLUME_DONE );

			uint64 start = Sys_Microseconds();
			while( walk->shadowVolumeState == SHADOWVOLUME_UNFINISHED )
			{
				Sys_Yield();
			}
			uint64 end = Sys_Microseconds();

			pc.shadowMicroSec += end - start;
		}

#if defined(ANDROID) && !defined(USE_VULKAN)
		// a multi light draw lit it with this light, see DrawForwardLightBatches
		if( walk->forwardBatched )
		{
			continue;
		}
#endif

		const idMaterial* surfaceShader = walk->material;
		if( surfaceShader->GetFastPathBumpImage() )
		{
			allSurfaces.Append( walk );
		}
		else
		{
			complexSurfaces.Append( walk );
		}
	}
	for( int i = 0; i < complexSurfaces.Num(); i++ )
	{
		allSurfaces.Append( complexSurfaces[i] );
	}

#if defined(ANDROID) && !defined(USE_VULKAN)
	if( allSurfaces.Num() == 0 )
	{
		// the multi light draws lit them all
		return;
	}

	const int gpuInteractionSurfaceCount = allSurfaces.Num();
	const drawSurf_t** gpuInteractionSurfs = (const drawSurf_t**)_alloca(
			MAX_INTERACTIONS_PER_LIGHT * sizeof( const drawSurf_t* ) );
	bool* gpuInteractionConsumed = (bool*)_alloca( MAX_INTERACTIONS_PER_LIGHT * sizeof( bool ) );
	for( int i = 0; i < gpuInteractionSurfaceCount; ++i )
	{
		gpuInteractionSurfs[i] = allSurfaces[i];
	}
	int* gpuInteractionChains = (int*)_alloca( MAX_INTERACTIONS_PER_LIGHT * sizeof( int ) );
	// (with multi draws of base instances a chain holds a material's surfaces of the same buffers, whatever their geometry)
	const bool gpuInteractionMixedGeometry = R_MixedGeometryInstancing();
	R_BuildGPUInstanceChains( gpuInteractionSurfs, gpuInteractionSurfaceCount, gpuInteractionChains, false, false, gpuInteractionMixedGeometry );
	int gpuInteractionBatchCount = 0;
	int gpuInteractionDrawCallsSaved = 0;
#endif
	
	bool lightDepthBoundsDisabled = false;

	// shadow map lookup: world space -> 0..1 shadow map texture space and depth for every side,
	// the per surface model matrix is applied below
	const bool useShadowMaps = r_useShadowMapping.GetBool() && vLight->globalShadows != NULL && !lightShader->IsAmbientLight();
#if !defined(USE_VULKAN)
	const shadowAtlasLight_t* atlasLight = useShadowMaps ? FindShadowAtlasLight( vLight ) : NULL;
#endif
	idRenderMatrix lightWorldToShadow[6];
	int numShadowSides = 0;
	if( useShadowMaps )
	{
#if !defined(USE_VULKAN)
		if( atlasLight != NULL )
		{
			numShadowSides = atlasLight->numSides;
			for( int i = 0; i < numShadowSides; i++ )
			{
				lightWorldToShadow[i] = atlasLight->worldToShadow[i];
			}
		}
		else
#endif
		{
			// ShadowMapPass left the matrices of this light in shadowV / shadowP
			if( vLight->parallel )
			{
				numShadowSides = r_shadowMapSplits.GetInteger() + 1;
			}
			else if( vLight->pointLight )
			{
				numShadowSides = 6;
			}
			else
			{
				numShadowSides = 1;
			}
			for( int i = 0; i < numShadowSides; i++ )
			{
				idRenderMatrix lightViewProjection;
				idRenderMatrix::Multiply( shadowP[i], shadowV[i], lightViewProjection );
				if( vLight->parallel || vLight->pointLight )
				{
					idRenderMatrix::Multiply( renderMatrix_clipSpaceToWindowSpace, lightViewProjection, lightWorldToShadow[i] );
				}
				else
				{
					// the base light projection of a projected light is 0..1 already
					lightWorldToShadow[i] = lightViewProjection;
				}
			}
		}
	}

	// RB begin
	if( r_useShadowMapping.GetBool() )
	{
		const static int JITTER_SIZE = 128;

		// default high quality
		float jitterSampleScale = 1.0f;
		float shadowMapSamples = r_shadowMapSamples.GetInteger();

		// screen power of two correction factor
		float screenCorrectionParm[4];
		screenCorrectionParm[0] = 1.0f / ( JITTER_SIZE * shadowMapSamples ) ;
		screenCorrectionParm[1] = 1.0f / JITTER_SIZE;
		// texel size for the PCF taps, the atlas texel is as big as a texel of the light's own resolution
#if !defined(USE_VULKAN)
		screenCorrectionParm[2] = ( atlasLight != NULL ) ? 1.0f / atlasLight->atlasSize : 1.0f / shadowMapResolutions[vLight->shadowLOD];
#else
		screenCorrectionParm[2] = 1.0f / shadowMapResolutions[vLight->shadowLOD];
#endif
		screenCorrectionParm[3] = vLight->parallel ? r_shadowMapSunDepthBiasScale.GetFloat() : r_shadowMapRegularDepthBiasScale.GetFloat();
		SetFragmentParm( RENDERPARM_SCREENCORRECTIONFACTOR, screenCorrectionParm ); // rpScreenCorrectionFactor
		
		float jitterTexScale[4];
		jitterTexScale[0] = r_shadowMapJitterScale.GetFloat() * jitterSampleScale;	// TODO shadow buffer size fraction shadowMapSize / maxShadowMapSize
		jitterTexScale[1] = r_shadowMapJitterScale.GetFloat() * jitterSampleScale;
		jitterTexScale[2] = -r_shadowMapBiasScale.GetFloat();
		jitterTexScale[3] = r_shadowMapNormalOffset.GetFloat();	// texels of the normal offset (interactionSM)
		SetFragmentParm( RENDERPARM_JITTERTEXSCALE, jitterTexScale ); // rpJitterTexScale
		
		float jitterTexOffset[4];
		if( r_shadowMapRandomizeJitter.GetBool() )
		{
			jitterTexOffset[0] = ( rand() & 255 ) / 255.0;
			jitterTexOffset[1] = ( rand() & 255 ) / 255.0;
		}
		else
		{
			jitterTexOffset[0] = 0;
			jitterTexOffset[1] = 0;
		}
		jitterTexOffset[2] = 0.0f;
		jitterTexOffset[3] = 0.0f;
		SetFragmentParm( RENDERPARM_JITTERTEXOFFSET, jitterTexOffset ); // rpJitterTexOffset
		
		if( vLight->parallel )
		{
			float cascadeDistances[4];
			cascadeDistances[0] = viewDef->frustumSplitDistances[0];
			cascadeDistances[1] = viewDef->frustumSplitDistances[1];
			cascadeDistances[2] = viewDef->frustumSplitDistances[2];
			cascadeDistances[3] = viewDef->frustumSplitDistances[3];
			SetFragmentParm( RENDERPARM_CASCADEDISTANCES, cascadeDistances ); // rpCascadeDistances
		}
		
	}
	// RB end
	
	float lightScale = /*r_useHDR.GetBool() ? 3.0f :*/ r_lightScale.GetFloat(); //GK: Allow the ldr lightlevels to work also on HDR
	
	for( int lightStageNum = 0; lightStageNum < lightShader->GetNumStages(); lightStageNum++ )
	{
		const shaderStage_t*	lightStage = lightShader->GetStage( lightStageNum );
		
		// ignore stages that fail the condition
		if( !lightRegs[ lightStage->conditionRegister ] )
		{
			continue;
		}

#if defined(ANDROID) && !defined(USE_VULKAN)
		memset( gpuInteractionConsumed, 0, gpuInteractionSurfaceCount * sizeof( bool ) );
#endif
		
		const idVec4 lightColor(
			lightScale * lightRegs[ lightStage->color.registers[0] ],
			lightScale * lightRegs[ lightStage->color.registers[1] ],
			lightScale * lightRegs[ lightStage->color.registers[2] ],
			lightRegs[ lightStage->color.registers[3] ] );
		// apply the world-global overbright and the 2x factor for specular
		const idVec4 diffuseColor = lightColor;
		const idVec4 specularColor = lightColor * 2.0f;
		
		float lightTextureMatrix[16];
		if( lightStage->texture.hasMatrix )
		{
			RB_GetShaderTextureMatrix( lightRegs, &lightStage->texture, lightTextureMatrix );
		}
		
		// texture 1 will be the light falloff texture
		GL_SelectTexture( INTERACTION_TEXUNIT_FALLOFF );
		vLight->falloffImage->Bind();
		
		// texture 2 will be the light projection texture
		GL_SelectTexture( INTERACTION_TEXUNIT_PROJECTION );
		lightStage->texture.image->Bind();
		
		if( r_useShadowMapping.GetBool() )
		{
			// texture 5 will be the shadow maps array
			GL_SelectTexture( INTERACTION_TEXUNIT_SHADOWMAPS );
#if !defined(USE_VULKAN)
			if( atlasLight != NULL )
			{
				// the frame atlas, or the shadow cache for a light without dynamic casters
				atlasLight->image->Bind();
			}
			else
#endif
			{
				globalImages->shadowImage[vLight->shadowLOD]->Bind();
			}
			
			// texture 6 will be the jitter texture for soft shadowing
			GL_SelectTexture( INTERACTION_TEXUNIT_JITTER );
			if( r_shadowMapSamples.GetInteger() == 16 )
			{
				globalImages->jitterImage16->Bind();
			}
			else if( r_shadowMapSamples.GetInteger() == 4 )
			{
				globalImages->jitterImage4->Bind();
			}
			else
			{
				globalImages->jitterImage1->Bind();
			}
		}
		
		// force the light textures to not use anisotropic filtering, which is wasted on them
		// all of the texture sampler parms should be constant for all interactions, only
		// the actual texture image bindings will change
		
		//----------------------------------
		// For all surfaces on this light list, generate an interaction for this light stage
		//----------------------------------
		
		// setup renderparms assuming we will be drawing trivial surfaces first
		RB_SetupForFastPathInteractions( diffuseColor, specularColor );
		
		// even if the space does not change between light stages, each light stage may need a different lightTextureMatrix baked in
		currentSpace = NULL;

		// instanced shadow map batches take world space light parameters, single draws model space ones,
		// so a change between the two must set them up again even for the same space
		bool currentSpaceShadowInstanced = false;

#if defined(ANDROID) && !defined(USE_VULKAN)
		// every merged world group is drawn once per light stage
		++s_worldMergeStamp;
#endif

		for( int sortedSurfNum = 0; sortedSurfNum < allSurfaces.Num(); sortedSurfNum++ )
		{
#if defined(ANDROID) && !defined(USE_VULKAN)
			if( gpuInteractionConsumed[sortedSurfNum] )
			{
				continue;
			}

			// a merged world surface draws all of its material group this light reaches
			worldMergeSurf = NULL;
			batchInstanceSurfs = NULL;
			if( R_WorldMergeSkip( allSurfaces[ sortedSurfNum ] ) )
			{
				continue;
			}
			if( R_IsWorldMergeGroupMember( allSurfaces[ sortedSurfNum ] ) )
			{
				BeginWorldMergeGroup( allSurfaces[ sortedSurfNum ] );
			}

			gpuInstanceData_t gpuInteractionInstances[MAX_GPU_INSTANCES_PER_DRAW];
			const drawSurf_t* gpuInteractionInstanceSurfs[MAX_GPU_INSTANCES_PER_DRAW];
			const gpuInstanceData_t* gpuInteractionInstanceData = NULL;
			int gpuInteractionInstanceCount = 1;
#endif
			const drawSurf_t* const surf = allSurfaces[ sortedSurfNum ];
			bool gpuShadowInteractionInstanced = false;

#if defined(ANDROID) && !defined(USE_VULKAN)
			const bool useShadowMapInteraction = !lightShader->IsAmbientLight()
					&& r_useShadowMapping.GetBool() && vLight->globalShadows != NULL;
			if( !surf->jointCache )
			{
				gpuInteractionInstanceCount = R_BuildGPUInstanceBatch( gpuInteractionSurfs,
						gpuInteractionSurfaceCount, sortedSurfNum, viewDef->renderView.vieworg,
						gpuInteractionConsumed, gpuInteractionChains, gpuInteractionInstances, true, gpuInteractionInstanceSurfs,
						false, false, gpuInteractionMixedGeometry );
				if( gpuInteractionInstanceCount > 1 )
				{
					// several geometries: the draws of this surface are a multi draw, a command an instance
					if( gpuInteractionMixedGeometry && !R_InstancesShareGeometry( gpuInteractionInstanceSurfs, gpuInteractionInstanceCount ) )
					{
						batchInstanceSurfs = gpuInteractionInstanceSurfs;
					}
					gpuShadowInteractionInstanced = useShadowMapInteraction;
					for( int instanceIndex = 0; instanceIndex < gpuInteractionInstanceCount; ++instanceIndex )
					{
						if( useShadowMapInteraction )
						{
							R_FillShadowInteractionGPUInstanceData( gpuInteractionInstances[instanceIndex],
									gpuInteractionInstanceSurfs[instanceIndex], viewDef->renderView.vieworg,
									vLight->globalLightOrigin );
						}
						else
						{
							R_FillInteractionGPUInstanceData( gpuInteractionInstances[instanceIndex],
									gpuInteractionInstanceSurfs[instanceIndex], viewDef->renderView.vieworg,
									vLight->globalLightOrigin, vLight->lightProject,
									lightTextureMatrix, lightStage->texture.hasMatrix );
						}
					}
					gpuInteractionInstanceData = gpuInteractionInstances;
					++gpuInteractionBatchCount;
					gpuInteractionDrawCallsSaved += gpuInteractionInstanceCount - 1;
				}
			}
#endif
			
			// select the render prog
			if( lightShader->IsAmbientLight() )
			{
				if( surf->jointCache )
				{
					renderProgManager.BindShader_InteractionAmbientSkinned();
				}
				else
				{
#if defined(ANDROID) && !defined(USE_VULKAN)
					if( gpuInteractionInstanceCount > 1 )
					{
						renderProgManager.BindShader_InteractionAmbientInstanced();
					}
					else
#endif
					{
						renderProgManager.BindShader_InteractionAmbient();
					}
				}
			}
			else
			{
				if( r_useShadowMapping.GetBool() && vLight->globalShadows )
				{
					// RB: we have shadow mapping enabled and shadow maps so do a shadow compare
					
					if( vLight->parallel )
					{
						if( surf->jointCache )
						{
							renderProgManager.BindShader_Interaction_ShadowMapping_Parallel_Skinned();
						}
						else
						{
#if defined(ANDROID) && !defined(USE_VULKAN)
							if( gpuInteractionInstanceCount > 1 )
							{
								renderProgManager.BindShader_Interaction_ShadowMapping_Parallel_Instanced();
							}
							else
#endif
							{
								renderProgManager.BindShader_Interaction_ShadowMapping_Parallel();
							}
						}
					}
					else if( vLight->pointLight )
					{
						if( surf->jointCache )
						{
							renderProgManager.BindShader_Interaction_ShadowMapping_Point_Skinned();
						}
						else
						{
#if defined(ANDROID) && !defined(USE_VULKAN)
							if( gpuInteractionInstanceCount > 1 )
							{
								renderProgManager.BindShader_Interaction_ShadowMapping_Point_Instanced();
							}
							else
#endif
							{
								renderProgManager.BindShader_Interaction_ShadowMapping_Point();
							}
						}
					}
					else
					{
						if( surf->jointCache )
						{
							renderProgManager.BindShader_Interaction_ShadowMapping_Spot_Skinned();
						}
						else
						{
#if defined(ANDROID) && !defined(USE_VULKAN)
							if( gpuInteractionInstanceCount > 1 )
							{
								renderProgManager.BindShader_Interaction_ShadowMapping_Spot_Instanced();
							}
							else
#endif
							{
								renderProgManager.BindShader_Interaction_ShadowMapping_Spot();
							}
						}
					}
				}
				else
				{
					if( surf->jointCache )
					{
						renderProgManager.BindShader_InteractionSkinned();
					}
					else
					{
#if defined(ANDROID) && !defined(USE_VULKAN)
						if( gpuInteractionInstanceCount > 1 )
						{
							renderProgManager.BindShader_InteractionInstanced();
						}
						else
#endif
						{
							renderProgManager.BindShader_Interaction();
						}
					}
				}
			}
			
			const idMaterial* surfaceShader = surf->material;
			const float* surfaceRegs = surf->shaderRegisters;
			
			inter.surf = surf;
			
			// change the MVP matrix, view/light origin and light projection vectors if needed
			if( surf->space != currentSpace || gpuShadowInteractionInstanced != currentSpaceShadowInstanced )
			{
				currentSpace = surf->space;
				currentSpaceShadowInstanced = gpuShadowInteractionInstanced;

				// turn off the light depth bounds test if this model is rendered with a depth hack
				if( useLightDepthBounds )
				{
					if( !surf->space->weaponDepthHack && surf->space->modelDepthHack == 0.0f )
					{
						if( lightDepthBoundsDisabled )
						{
							GL_DepthBoundsTest( vLight->scissorRect.zmin, vLight->scissorRect.zmax );
							lightDepthBoundsDisabled = false;
						}
					}
					else
					{
						if( !lightDepthBoundsDisabled )
						{
							GL_DepthBoundsTest( 0.0f, 0.0f );
							lightDepthBoundsDisabled = true;
						}
					}
				}
				
				// model-view-projection
				RB_SetMVP( surf->space->mvp );
				
				// RB begin
				idRenderMatrix modelMatrix;
				idRenderMatrix::Transpose( *( idRenderMatrix* )surf->space->modelMatrix, modelMatrix );
				
				SetVertexParms( RENDERPARM_MODELMATRIX_X, modelMatrix[0], 4 );
				
				// for determining the shadow mapping cascades
				idRenderMatrix modelViewMatrix, tmp;
				idRenderMatrix::Transpose( *( idRenderMatrix* )surf->space->modelViewMatrix, modelViewMatrix );
				if( gpuShadowInteractionInstanced )
				{
					idRenderMatrix inverseModelMatrix;
					idRenderMatrix viewMatrix;
					if( idRenderMatrix::Inverse( modelMatrix, inverseModelMatrix ) )
					{
						idRenderMatrix::Multiply( modelViewMatrix, inverseModelMatrix, viewMatrix );
						SetVertexParms( RENDERPARM_MODELVIEWMATRIX_X, viewMatrix[0], 4 );
					}
					else
					{
						SetVertexParms( RENDERPARM_MODELVIEWMATRIX_X, modelViewMatrix[0], 4 );
					}
				}
				else
				{
					SetVertexParms( RENDERPARM_MODELVIEWMATRIX_X, modelViewMatrix[0], 4 );
				}
				
				idVec4 globalLightOrigin( vLight->globalLightOrigin.x, vLight->globalLightOrigin.y, vLight->globalLightOrigin.z, 1.0f );
				SetVertexParm( RENDERPARM_GLOBALLIGHTORIGIN, globalLightOrigin.ToFloatPtr() );
				// RB end
				
				// tranform the light/view origin into model local space
				idVec4 localLightOrigin( 0.0f );
				idVec4 localViewOrigin( 1.0f );
				R_GlobalPointToLocal( surf->space->modelMatrix, vLight->globalLightOrigin, localLightOrigin.ToVec3() );
				R_GlobalPointToLocal( surf->space->modelMatrix, viewDef->renderView.vieworg, localViewOrigin.ToVec3() );
				
				// set the local light/view origin
				SetVertexParm( RENDERPARM_LOCALLIGHTORIGIN, localLightOrigin.ToFloatPtr() );
				SetVertexParm( RENDERPARM_LOCALVIEWORIGIN, localViewOrigin.ToFloatPtr() );
				
				// transform the light project into model local space
				idPlane lightProjection[4];
				for( int i = 0; i < 4; i++ )
				{
					if( gpuShadowInteractionInstanced )
					{
						lightProjection[i] = vLight->lightProject[i];
					}
					else
					{
						R_GlobalPlaneToLocal( surf->space->modelMatrix, vLight->lightProject[i], lightProjection[i] );
					}
				}
				
				// optionally multiply the local light projection by the light texture matrix
				if( lightStage->texture.hasMatrix )
				{
					RB_BakeTextureMatrixIntoTexgen( lightProjection, lightTextureMatrix );
				}
				
				// set the light projection
				SetVertexParm( RENDERPARM_LIGHTPROJECTION_S, lightProjection[0].ToFloatPtr() );
				SetVertexParm( RENDERPARM_LIGHTPROJECTION_T, lightProjection[1].ToFloatPtr() );
				SetVertexParm( RENDERPARM_LIGHTPROJECTION_Q, lightProjection[2].ToFloatPtr() );
				SetVertexParm( RENDERPARM_LIGHTFALLOFF_S, lightProjection[3].ToFloatPtr() );
				
				// RB begin
				for( int i = 0; i < numShadowSides; i++ )
				{
					if( gpuShadowInteractionInstanced )
					{
						// the instanced shaders look up world space positions
						SetVertexParms( ( renderParm_t )( RENDERPARM_SHADOW_MATRIX_0_X + i * 4 ), lightWorldToShadow[i][0], 4 );
					}
					else
					{
						idRenderMatrix modelToShadowMatrix;
						idRenderMatrix::Multiply( lightWorldToShadow[i], modelMatrix, modelToShadowMatrix );
						SetVertexParms( ( renderParm_t )( RENDERPARM_SHADOW_MATRIX_0_X + i * 4 ), modelToShadowMatrix[0], 4 );
					}
				}
				// RB end
			}
			
			// check for the fast path
			if( surfaceShader->GetFastPathBumpImage() && !r_skipInteractionFastPath.GetBool() )
			{
				renderLog.OpenBlock( surf->material->GetName() );
				
				// texture 0 will be the per-surface bump map
				GL_SelectTexture( INTERACTION_TEXUNIT_BUMP );
				surfaceShader->GetFastPathBumpImage()->Bind();
				
				// texture 1 is the per-surface specular map
				GL_SelectTexture( INTERACTION_TEXUNIT_SPECULARMIX );
				surfaceShader->GetFastPathSpecularImage()->Bind();
				
				// texture 2 is the per-surface diffuse map
				GL_SelectTexture( INTERACTION_TEXUNIT_BASECOLOR );
				surfaceShader->GetFastPathDiffuseImage()->Bind();
				
#if defined(ANDROID) && !defined(USE_VULKAN)
				DrawElementsWithCounters( surf, gpuInteractionInstanceData, gpuInteractionInstanceCount );
#else
				DrawElementsWithCounters( surf );
#endif
				pc.c_interactionDraws++;

				renderLog.CloseBlock();
				continue;
			}
			
			renderLog.OpenBlock( surf->material->GetName() );
			
			inter.bumpImage = NULL;
			inter.specularImage = NULL;
			inter.diffuseImage = NULL;
			inter.diffuseColor[0] = inter.diffuseColor[1] = inter.diffuseColor[2] = inter.diffuseColor[3] = 0;
			inter.specularColor[0] = inter.specularColor[1] = inter.specularColor[2] = inter.specularColor[3] = 0;
			
			// go through the individual surface stages
			//
			// This is somewhat arcane because of the old support for video cards that had to render
			// interactions in multiple passes.
			//
			// We also have the very rare case of some materials that have conditional interactions
			// for the "hell writing" that can be shined on them.
			for( int surfaceStageNum = 0; surfaceStageNum < surfaceShader->GetNumStages(); surfaceStageNum++ )
			{
				const shaderStage_t*	surfaceStage = surfaceShader->GetStage( surfaceStageNum );
				
				switch( surfaceStage->lighting )
				{
					case SL_COVERAGE:
					{
						// ignore any coverage stages since they should only be used for the depth fill pass
						// for diffuse stages that use alpha test.
						break;
					}
					case SL_AMBIENT:
					{
						// ignore ambient stages while drawing interactions
						break;
					}
					case SL_BUMP:
					{
						// ignore stage that fails the condition
						if( !surfaceRegs[ surfaceStage->conditionRegister ] )
						{
							break;
						}
						// draw any previous interaction
						if( inter.bumpImage != NULL )
						{
							#if defined(ANDROID) && !defined(USE_VULKAN)
							DrawSingleInteraction( &inter, gpuInteractionInstanceData, gpuInteractionInstanceCount );
							#else
							DrawSingleInteraction( &inter );
							#endif
						}
						inter.bumpImage = surfaceStage->texture.image;
						inter.diffuseImage = NULL;
						inter.specularImage = NULL;
						SetupInteractionStage( surfaceStage, surfaceRegs, NULL, inter.bumpMatrix, NULL );
						break;
					}
					case SL_DIFFUSE:
					{
						// ignore stage that fails the condition
						if( !surfaceRegs[ surfaceStage->conditionRegister ] )
						{
							break;
						}
						// draw any previous interaction
						if( inter.diffuseImage != NULL )
						{
							#if defined(ANDROID) && !defined(USE_VULKAN)
							DrawSingleInteraction( &inter, gpuInteractionInstanceData, gpuInteractionInstanceCount );
							#else
							DrawSingleInteraction( &inter );
							#endif
						}
						inter.diffuseImage = surfaceStage->texture.image;
						inter.vertexColor = surfaceStage->vertexColor;
						SetupInteractionStage( surfaceStage, surfaceRegs, diffuseColor.ToFloatPtr(),
											   inter.diffuseMatrix, inter.diffuseColor.ToFloatPtr() );
						break;
					}
					case SL_SPECULAR:
					{
						// ignore stage that fails the condition
						if( !surfaceRegs[ surfaceStage->conditionRegister ] )
						{
							break;
						}
						// draw any previous interaction
						if( inter.specularImage != NULL )
						{
							#if defined(ANDROID) && !defined(USE_VULKAN)
							DrawSingleInteraction( &inter, gpuInteractionInstanceData, gpuInteractionInstanceCount );
							#else
							DrawSingleInteraction( &inter );
							#endif
						}
						inter.specularImage = surfaceStage->texture.image;
						inter.vertexColor = surfaceStage->vertexColor;
						SetupInteractionStage( surfaceStage, surfaceRegs, specularColor.ToFloatPtr(),
											   inter.specularMatrix, inter.specularColor.ToFloatPtr() );
						break;
					}
				}
			}
			
			// draw the final interaction
			#if defined(ANDROID) && !defined(USE_VULKAN)
			DrawSingleInteraction( &inter, gpuInteractionInstanceData, gpuInteractionInstanceCount );
			#else
			DrawSingleInteraction( &inter );
			#endif
			
			renderLog.CloseBlock();
		}
	}
	
#if defined(ANDROID) && !defined(USE_VULKAN)
	batchInstanceSurfs = NULL;
#endif
	if( useLightDepthBounds && lightDepthBoundsDisabled )
	{
		GL_DepthBoundsTest( vLight->scissorRect.zmin, vLight->scissorRect.zmax );
	}

#if defined(ANDROID) && !defined(USE_VULKAN)
	if( r_gpuInstancingDebug.GetBool() && gpuInteractionBatchCount > 0 )
	{
		idLib::Printf( "GPU instancing interaction pass: %d batches, at least %d draw calls saved\n",
				gpuInteractionBatchCount, gpuInteractionDrawCallsSaved );
	}
	worldMergeSurf = NULL;
#endif

	renderProgManager.Unbind();
}

// RB begin

/*
=========================================================================================

AMBIENT PASS RENDERING

=========================================================================================
*/

/*
==================
idRenderBackend::AmbientPass
==================
*/
void idRenderBackend::AmbientPass( const drawSurf_t* const* drawSurfs, int numDrawSurfs, bool fillGbuffer )
{
	if( fillGbuffer )
	{
		if( !r_useSSGI.GetBool() && !r_useSSAO.GetBool() )
		{
			return;
		}
	}
	else
	{
		if( r_forceAmbient.GetFloat() <= 0 || r_skipAmbient.GetBool() )
		{
			return;
		}
	}
	
	if( numDrawSurfs == 0 )
	{
		return;
	}
	
	// if we are just doing 2D rendering, no need to fill the depth buffer
	if( viewDef->viewEntitys == NULL )
	{
		return;
	}

#if defined(ANDROID) && !defined(USE_VULKAN)
	bool* gpuInstanceConsumed = (bool*)_alloca( numDrawSurfs * sizeof(bool) );
	memset( gpuInstanceConsumed, 0, numDrawSurfs * sizeof(bool) );
	int* gpuInstanceChains = (int*)_alloca( ( numDrawSurfs > 0 ? numDrawSurfs : 1 ) * sizeof( int ) );
	// (with multi draws of base instances a chain holds a material's surfaces of the same buffers, whatever their geometry)
	const bool gpuAmbientMixedGeometry = R_MixedGeometryInstancing();
	R_BuildGPUInstanceChains( drawSurfs, numDrawSurfs, gpuInstanceChains, false, false, gpuAmbientMixedGeometry );
	int gpuInstanceBatchCount = 0;
	int gpuInstanceDrawCallsSaved = 0;

	// every merged world group is drawn once in this pass
	++s_worldMergeStamp;
#endif

	const bool hdrIsActive = ( globalFramebuffers.hdrFBO != NULL && globalFramebuffers.hdrFBO->IsBound() );

	renderLog.OpenMainBlock(MRB_AMBIENT_PASS);
	renderLog.OpenBlock("RB_AmbientPass");

	if( fillGbuffer )
	{
#if !defined(USE_VULKAN)
		// the normals of SSAO / SSGI get their storage when one of them is on
		if( !Framebuffer::EnsureGeometryBufferTargets() )
		{
			renderLog.CloseBlock();
			renderLog.CloseMainBlock();
			return;
		}
#endif
		globalFramebuffers.geometryBufferFBO->Bind();

		GL_Clear(true, false, false, 0, 0.0f, 0.0f, 0.0f, 1.0f, false);
	}
	
	
	// RB: not needed
	// GL_StartDepthPass( backEnd.viewDef->scissor );
	
	// force MVP change on first surface
	currentSpace = NULL;
	
	// draw all the subview surfaces, which will already be at the start of the sorted list,
	// with the general purpose path
	GL_State( GLS_DEFAULT );
	
#define BLEND_NORMALS 1
	//if( fillGbuffer )
	{
		GL_State( GLS_SRCBLEND_ONE | GLS_DSTBLEND_ZERO | GLS_DEPTHMASK | GLS_DEPTHFUNC_EQUAL );
	}
	/*else
	{
		GL_State( GLS_SRCBLEND_ONE | GLS_DSTBLEND_ONE | GLS_DEPTHMASK | GLS_DEPTHFUNC_EQUAL );
	}*/
	
	GL_Color( colorWhite );
	
	const float lightScale = r_lightScale.GetFloat();
	const idVec4 lightColor = colorWhite * lightScale;
	// apply the world-global overbright and the 2x factor for specular
	const idVec4 diffuseColor = lightColor;
	const idVec4 specularColor = lightColor * 2.0f;
	
	idVec4 ambientColor;
	float ambientBoost = 1.0f;
	ambientBoost += r_useSSAO.GetBool() ? 0.2f : 0.0f;
	ambientBoost *= r_useHDR.GetBool() ? 1.1f : 1.0f;
	ambientColor.x = r_forceAmbient.GetFloat() * ambientBoost;
	ambientColor.y = r_forceAmbient.GetFloat() * ambientBoost;
	ambientColor.z = r_forceAmbient.GetFloat() * ambientBoost;
	ambientColor.w = 1;
	
	renderProgManager.SetRenderParm( RENDERPARM_AMBIENT_COLOR, ambientColor.ToFloatPtr() );
	
	// setup renderparms assuming we will be drawing trivial surfaces first
	RB_SetupForFastPathInteractions( diffuseColor, specularColor );
	
	for( int i = 0; i < numDrawSurfs; i++ )
	{
#if defined(ANDROID) && !defined(USE_VULKAN)
		if( gpuInstanceConsumed[i] )
		{
			continue;
		}
#endif
		const drawSurf_t* drawSurf = drawSurfs[i];
		const idMaterial* surfaceMaterial = drawSurf->material;
		
		// translucent surfaces don't put anything in the depth buffer and don't
		// test against it, which makes them fail the mirror clip plane operation
		if( surfaceMaterial->Coverage() == MC_TRANSLUCENT )
		{
			continue;
		}
		
		// get the expressions for conditionals / color / texcoords
		const float* surfaceRegs = drawSurf->shaderRegisters;
		
		// if all stages of a material have been conditioned off, don't do anything
		int stage = 0;
		for( ; stage < surfaceMaterial->GetNumStages(); stage++ )
		{
			const shaderStage_t* pStage = surfaceMaterial->GetStage( stage );
			// check the stage enable condition
			if( surfaceRegs[ pStage->conditionRegister ] != 0 )
			{
				break;
			}
		}
		if( stage == surfaceMaterial->GetNumStages() )
		{
			continue;
		}

#if defined(ANDROID) && !defined(USE_VULKAN)
		// a merged world surface draws its whole material group, the rest of the group is done then
		worldMergeSurf = NULL;
		if( R_WorldMergeSkip( drawSurf ) )
		{
			continue;
		}
		if( R_IsWorldMergeGroupMember( drawSurf ) )
		{
			BeginWorldMergeGroup( drawSurf );
		}
#endif

		const gpuInstanceData_t* gpuInstanceData = NULL;
		int gpuInstanceCount = 1;
#if defined(ANDROID) && !defined(USE_VULKAN)
		gpuInstanceData_t gpuInstances[MAX_GPU_INSTANCES_PER_DRAW];
		const drawSurf_t* gpuInstanceSurfs[MAX_GPU_INSTANCES_PER_DRAW];
		batchInstanceSurfs = NULL;
		{
			// the ambient pass sets no scissor of a surface: the entities of other portal areas batch too
			gpuInstanceCount = R_BuildGPUInstanceBatch( drawSurfs, numDrawSurfs, i, viewDef->renderView.vieworg, gpuInstanceConsumed, gpuInstanceChains, gpuInstances, surfaceMaterial->Coverage() == MC_PERFORATED, gpuInstanceSurfs, false, true, gpuAmbientMixedGeometry );
			if( gpuInstanceCount > 1 )
			{
				gpuInstanceData = gpuInstances;
				++gpuInstanceBatchCount;
				gpuInstanceDrawCallsSaved += gpuInstanceCount - 1;
				// several geometries: the draws of this surface are a multi draw, a command an instance
				if( gpuAmbientMixedGeometry && !R_InstancesShareGeometry( gpuInstanceSurfs, gpuInstanceCount ) )
				{
					batchInstanceSurfs = gpuInstanceSurfs;
				}
			}
		}
#endif
		
		//bool isWorldModel = ( drawSurf->space->entityDef->parms.origin == vec3_origin );
		
		//if( isWorldModel )
		//{
		//	renderProgManager.BindShader_VertexLighting();
		//}
		//else
		{
#if 1
			if( fillGbuffer )
			{
				// fill geometry buffer with normal/roughness information
				if( drawSurf->jointCache )
				{
					renderProgManager.BindShader_SmallGeometryBufferSkinned();
				}
				else
				{
#if defined(ANDROID) && !defined(USE_VULKAN)
					if( gpuInstanceCount > 1 ) renderProgManager.BindShader_SmallGeometryBufferInstanced();
					else
#endif
					{
						renderProgManager.BindShader_SmallGeometryBuffer();
					}
				}
			}
			else
#endif
			{
				// draw Quake 4 style ambient
				if( drawSurf->jointCache )
				{
					renderProgManager.BindShader_AmbientLightingSkinned();
				}
				else
				{
#if defined(ANDROID) && !defined(USE_VULKAN)
					if( gpuInstanceCount > 1 ) renderProgManager.BindShader_AmbientLightingInstanced();
					else
#endif
					{
						renderProgManager.BindShader_AmbientLighting();
					}
				}
			}
		}
		
		// change the matrix if needed
		if( drawSurf->space != currentSpace )
		{
			currentSpace = drawSurf->space;
			
			RB_SetMVP( drawSurf->space->mvp );
			
			// tranform the view origin into model local space
			idVec4 localViewOrigin( 1.0f );
			R_GlobalPointToLocal( drawSurf->space->modelMatrix, viewDef->renderView.vieworg, localViewOrigin.ToVec3() );
			SetVertexParm( RENDERPARM_LOCALVIEWORIGIN, localViewOrigin.ToFloatPtr() );
			
			//if( !isWorldModel )
			//{
			//	// tranform the light direction into model local space
			//	idVec3 globalLightDirection( 0.0f, 0.0f, -1.0f ); // HACK
			//	idVec4 localLightDirection( 0.0f );
			//	R_GlobalVectorToLocal( drawSurf->space->modelMatrix, globalLightDirection, localLightDirection.ToVec3() );
			//
			//	SetVertexParm( RENDERPARM_LOCALLIGHTORIGIN, localLightDirection.ToFloatPtr() );
			//}
			
			// RB: if we want to store the normals in world space so we need the model -> world matrix
			idRenderMatrix modelMatrix;
			idRenderMatrix::Transpose( *( idRenderMatrix* )drawSurf->space->modelMatrix, modelMatrix );
			
			SetVertexParms( RENDERPARM_MODELMATRIX_X, modelMatrix[0], 4 );
			
			// RB: if we want to store the normals in camera space so we need the model -> camera matrix
			float modelViewMatrixTranspose[16];
			R_MatrixTranspose( drawSurf->space->modelViewMatrix, modelViewMatrixTranspose );
			SetVertexParms( RENDERPARM_MODELVIEWMATRIX_X, modelViewMatrixTranspose, 4 );
		}
		
#if 0
		if( !isWorldModel )
		{
			idVec4 directedColor;
			directedColor.x = drawSurf->space->gridDirectedLight.x;
			directedColor.y = drawSurf->space->gridDirectedLight.y;
			directedColor.z = drawSurf->space->gridDirectedLight.z;
			directedColor.w = 1;
			
			idVec4 ambientColor;
			ambientColor.x = drawSurf->space->gridAmbientLight.x;
			ambientColor.y = drawSurf->space->gridAmbientLight.y;
			ambientColor.z = drawSurf->space->gridAmbientLight.z;
			ambientColor.w = 1;
			
			renderProgManager.SetRenderParm( RENDERPARM_COLOR, directedColor.ToFloatPtr() );
			renderProgManager.SetRenderParm( RENDERPARM_AMBIENT_COLOR, ambientColor.ToFloatPtr() );
		}
#endif
		
		/*
		uint64 surfGLState = 0;
		
		// set polygon offset if necessary
		if( surfaceMaterial->TestMaterialFlag( MF_POLYGONOFFSET ) )
		{
			surfGLState |= GLS_POLYGON_OFFSET;
			GL_PolygonOffset( r_offsetFactor.GetFloat(), r_offsetUnits.GetFloat() * surfaceMaterial->GetPolygonOffset() );
		}
		
		// subviews will just down-modulate the color buffer
		idVec4 color;
		if( surfaceMaterial->GetSort() == SS_SUBVIEW )
		{
			surfGLState |= GLS_SRCBLEND_DST_COLOR | GLS_DSTBLEND_ZERO | GLS_DEPTHFUNC_LESS;
			color[0] = 1.0f;
			color[1] = 1.0f;
			color[2] = 1.0f;
			color[3] = 1.0f;
		}
		else
		{
			// others just draw black
		#if 0
			color[0] = 0.0f;
			color[1] = 0.0f;
			color[2] = 0.0f;
			color[3] = 1.0f;
		#else
			color = colorWhite;
		#endif
		}
		*/
		
		// check for the fast path
		if( surfaceMaterial->GetFastPathBumpImage() && !r_skipInteractionFastPath.GetBool() )
		{
			renderLog.OpenBlock( surfaceMaterial->GetName() );
			
			// texture 0 will be the per-surface bump map
			GL_SelectTexture( INTERACTION_TEXUNIT_BUMP );
			surfaceMaterial->GetFastPathBumpImage()->Bind();
			
			// texture 1 is the per-surface specular map
			GL_SelectTexture( INTERACTION_TEXUNIT_SPECULARMIX );
			surfaceMaterial->GetFastPathSpecularImage()->Bind();
			
			// texture 2 is the per-surface diffuse map
			GL_SelectTexture( INTERACTION_TEXUNIT_BASECOLOR );
			surfaceMaterial->GetFastPathDiffuseImage()->Bind();
			
#if defined(ANDROID) && !defined(USE_VULKAN)
			DrawElementsWithCounters( drawSurf, gpuInstanceData, gpuInstanceCount );
#else
			DrawElementsWithCounters( drawSurf );
#endif
			
			renderLog.CloseBlock();
			continue;
		}
		
		renderLog.OpenBlock( surfaceMaterial->GetName() );
		
		//bool drawSolid = false;
		
		
		// we may have multiple alpha tested stages
		// if the only alpha tested stages are condition register omitted,
		// draw a normal opaque surface
		//bool didDraw = false;
		
		drawInteraction_t inter = {};
		inter.surf = drawSurf;
		inter.bumpImage = NULL;
		inter.specularImage = NULL;
		inter.diffuseImage = NULL;
		
		inter.diffuseColor[0] = inter.diffuseColor[1] = inter.diffuseColor[2] = inter.diffuseColor[3] = 1;
		inter.specularColor[0] = inter.specularColor[1] = inter.specularColor[2] = inter.specularColor[3] = 0;
		
		// perforated surfaces may have multiple alpha tested stages
		for( stage = 0; stage < surfaceMaterial->GetNumStages(); stage++ )
		{
			const shaderStage_t* surfaceStage = surfaceMaterial->GetStage( stage );
			
			switch( surfaceStage->lighting )
			{
				case SL_COVERAGE:
				{
					// ignore any coverage stages since they should only be used for the depth fill pass
					// for diffuse stages that use alpha test.
					break;
				}
				
				case SL_AMBIENT:
				{
					// ignore ambient stages while drawing interactions
					break;
				}
				
				case SL_BUMP:
				{
					// ignore stage that fails the condition
					if( !surfaceRegs[ surfaceStage->conditionRegister ] )
					{
						break;
					}
					// draw any previous interaction
					if( inter.bumpImage != NULL )
					{
#if BLEND_NORMALS
						if (inter.vertexColor == SVC_IGNORE)
						{
							GL_State(GLS_SRCBLEND_ONE | GLS_DSTBLEND_ZERO | GLS_DEPTHMASK | GLS_DEPTHFUNC_EQUAL);
						}
						else
						{
							// RB: this is a bit hacky: use additive blending to blend the normals
							GL_State(GLS_SRCBLEND_ONE | GLS_DSTBLEND_ONE | GLS_DEPTHMASK | GLS_DEPTHFUNC_EQUAL);
						}
#endif
						DrawSingleInteraction( &inter, gpuInstanceData, gpuInstanceCount );
					}
					inter.bumpImage = surfaceStage->texture.image;
					inter.diffuseImage = NULL;
					inter.specularImage = NULL;
					SetupInteractionStage( surfaceStage, surfaceRegs, NULL,
										   inter.bumpMatrix, NULL );
					break;
				}
				
				case SL_DIFFUSE:
				{
					// ignore stage that fails the condition
					if( !surfaceRegs[ surfaceStage->conditionRegister ] )
					{
						break;
					}
					
					// draw any previous interaction
					if( inter.diffuseImage != NULL )
					{
#if BLEND_NORMALS
						if (inter.vertexColor == SVC_IGNORE)
						{
							GL_State(GLS_SRCBLEND_ONE | GLS_DSTBLEND_ZERO | GLS_DEPTHMASK | GLS_DEPTHFUNC_EQUAL);
						}
						else
						{
							// RB: this is a bit hacky: use additive blending to blend the normals
							GL_State(GLS_SRCBLEND_ONE | GLS_DSTBLEND_ONE | GLS_DEPTHMASK | GLS_DEPTHFUNC_EQUAL);
						}
#endif
						DrawSingleInteraction( &inter, gpuInstanceData, gpuInstanceCount );
					}
					
					inter.diffuseImage = surfaceStage->texture.image;
					inter.vertexColor = surfaceStage->vertexColor;
					SetupInteractionStage( surfaceStage, surfaceRegs, diffuseColor.ToFloatPtr(),
										   inter.diffuseMatrix, inter.diffuseColor.ToFloatPtr() );
					break;
				}
				
				case SL_SPECULAR:
				{
					// ignore stage that fails the condition
					if( !surfaceRegs[ surfaceStage->conditionRegister ] )
					{
						break;
					}
					// draw any previous interaction
					if( inter.specularImage != NULL )
					{
#if BLEND_NORMALS
						if (inter.vertexColor == SVC_IGNORE)
						{
							GL_State(GLS_SRCBLEND_ONE | GLS_DSTBLEND_ZERO | GLS_DEPTHMASK | GLS_DEPTHFUNC_EQUAL);
						}
						else
						{
							// RB: this is a bit hacky: use additive blending to blend the normals
							GL_State(GLS_SRCBLEND_ONE | GLS_DSTBLEND_ONE | GLS_DEPTHMASK | GLS_DEPTHFUNC_EQUAL);
						}
#endif
						DrawSingleInteraction( &inter, gpuInstanceData, gpuInstanceCount );
					}
					inter.specularImage = surfaceStage->texture.image;
					inter.vertexColor = surfaceStage->vertexColor;
					SetupInteractionStage( surfaceStage, surfaceRegs, specularColor.ToFloatPtr(),
										   inter.specularMatrix, inter.specularColor.ToFloatPtr() );
					break;
				}
			}
		}
		
		// draw the final interaction
#if BLEND_NORMALS
						if( inter.vertexColor == SVC_IGNORE )
						{
							GL_State( GLS_SRCBLEND_ONE | GLS_DSTBLEND_ZERO | GLS_DEPTHMASK | GLS_DEPTHFUNC_EQUAL );
						}
						else
						{
							// RB: this is a bit hacky: use additive blending to blend the normals
							GL_State( GLS_SRCBLEND_ONE | GLS_DSTBLEND_ONE | GLS_DEPTHMASK | GLS_DEPTHFUNC_EQUAL );
						}
#endif
		DrawSingleInteraction( &inter, gpuInstanceData, gpuInstanceCount );
		
		renderLog.CloseBlock();
	}
#if defined(ANDROID) && !defined(USE_VULKAN)
	batchInstanceSurfs = NULL;
#endif
	
	SetFragmentParm( RENDERPARM_ALPHA_TEST, vec4_zero.ToFloatPtr() );
	
	renderLog.CloseBlock();
	renderLog.CloseMainBlock();
	
	GL_SelectTexture( 0 );
	
	if( fillGbuffer )
	{
		if( hdrIsActive )
		{
			globalFramebuffers.hdrFBO->Bind();
		}
		else
		{
			Framebuffer::Unbind();
		}
	}
	
#if defined(ANDROID) && !defined(USE_VULKAN)
	if( r_gpuInstancingDebug.GetBool() )
	{
		idLib::Printf( "GPU instancing ambient pass: %d batches, %d draw calls saved\n", gpuInstanceBatchCount, gpuInstanceDrawCallsSaved );
	}
	worldMergeSurf = NULL;
#endif
	renderProgManager.Unbind();
}

// RB end

/*
==============================================================================================

STENCIL SHADOW RENDERING

==============================================================================================
*/

/*
=====================
idRenderBackend::StencilShadowPass

The stencil buffer should have been set to 128 on any surfaces that might receive shadows.
=====================
*/
#if defined(ANDROID) && !defined(USE_VULKAN)
// Off by default: the pass takes longer with it. On the Linux build of these paths (Mesa, the draws cut to a triangle
// each) 276 to 284 us a view with the batches and 260 to 268 without, for 12 draws saved a view; the same batching in
// openPR06 measured slower on a phone (Adreno 830, ANGLE). Gathering them and the data of 32 volumes outweigh the draws.
static idCVar r_stencilShadowBatching( "r_stencilShadowBatching", "0", CVAR_RENDERER | CVAR_BOOL,
	"the stencil volumes of a light that share their buffers, scissor and stencil operations drawn as one (DrawStencilShadowBatch; measured slower)" );

/*
==================
R_GatherStencilShadowBatch

The volumes from first on that DrawStencilShadowBatch can draw with it: the run of the same scissor, unskinned, and
the same z-pass or z-fail (StencilShadowPass sorted them so), their shadow vertexes and indexes in the same buffers
at the vertex size's phase (gl_VertexID counts from it), none an instance chain's (instancing draws those), each
vertex block once (two volumes of one block would be two volumes in one range), 32 at most. How many, in their order.
==================
*/
static int R_GatherStencilShadowBatch( const drawSurf_t* const* surfs, int numSurfs, int first, const bool* consumed,
		const bool* chained, const drawSurf_t** batch, int* batchIndex )
{
	const drawSurf_t* head = surfs[first];
	const bool forceZPass = r_forceZPassStencilShadows.GetBool();
	const bool headZPass = ( head->renderZFail == 0 ) || forceZPass;
	// the vertex cache's static buffers, or the frame's
	const bool headStaticVerts = vertexCache.CacheIsStatic( head->shadowCache );
	const bool headStaticIndexes = vertexCache.CacheIsStatic( head->indexCache );
	if( head->shadowCache == 0 || head->indexCache == 0 )
	{
		return 0;
	}
	int n = 0;
	for( int j = first; j < numSurfs && n < 32; j++ )
	{
		const drawSurf_t* surf = surfs[j];
		const bool zPass = ( surf->renderZFail == 0 ) || forceZPass;
		if( !surf->scissorRect.Equals( head->scissorRect ) || surf->jointCache != 0 || zPass != headZPass )
		{
			break;	// the sorted run ends
		}
		if( consumed[j] || chained[j] || surf->numIndexes == 0 || surf->shadowVolumeState != SHADOWVOLUME_DONE )
		{
			continue;
		}
		if( surf->shadowCache == 0 || surf->indexCache == 0 || vertexCache.CacheIsStatic( surf->shadowCache ) != headStaticVerts
				|| vertexCache.CacheIsStatic( surf->indexCache ) != headStaticIndexes )
		{
			continue;
		}
		const uintptr_t vertOffset = ( uintptr_t )( ( surf->shadowCache >> VERTCACHE_OFFSET_SHIFT ) & VERTCACHE_OFFSET_MASK );
		if( ( vertOffset % sizeof( idShadowVert ) ) != 0 )
		{
			continue;
		}
		bool twice = false;
		for( int m = 0; m < n && !twice; m++ )
		{
			twice = ( batch[m]->shadowCache == surf->shadowCache );
		}
		if( twice )
		{
			continue;
		}
		batch[n] = surf;
		batchIndex[n] = j;
		n++;
	}
	// ascending first vertexes, the program's search
	for( int i = 1; i < n; i++ )
	{
		const drawSurf_t* surf = batch[i];
		const int index = batchIndex[i];
		const uint64 key = ( surf->shadowCache >> VERTCACHE_OFFSET_SHIFT ) & VERTCACHE_OFFSET_MASK;
		int j = i - 1;
		for( ; j >= 0 && ( ( batch[j]->shadowCache >> VERTCACHE_OFFSET_SHIFT ) & VERTCACHE_OFFSET_MASK ) > key; j-- )
		{
			batch[j + 1] = batch[j];
			batchIndex[j + 1] = batchIndex[j];
		}
		batch[j + 1] = surf;
		batchIndex[j + 1] = index;
	}
	return n;
}
#endif

void idRenderBackend::StencilShadowPass( const drawSurf_t* drawSurfs, const viewLight_t* vLight )
{
	if( r_skipShadows.GetBool() )
	{
		return;
	}
	
	if( drawSurfs == NULL )
	{
		return;
	}
	
	RENDERLOG_PRINTF( "---------- RB_StencilShadowPass ----------\n" );
	
	renderProgManager.BindShader_Shadow();
	
	GL_SelectTexture( 0 );
	
	uint64 glState = 0;
	
	// for visualizing the shadows
	if( r_showShadows.GetInteger() )
	{
		// set the debug shadow color
		SetFragmentParm( RENDERPARM_COLOR, colorMagenta.ToFloatPtr() );
		if( r_showShadows.GetInteger() == 2 )
		{
			// draw filled in
			glState = GLS_DEPTHMASK | GLS_SRCBLEND_ONE | GLS_DSTBLEND_ONE | GLS_DEPTHFUNC_LESS;
		}
		else
		{
			// draw as lines, filling the depth buffer
			glState = GLS_SRCBLEND_ONE | GLS_DSTBLEND_ZERO | GLS_POLYMODE_LINE | GLS_DEPTHFUNC_ALWAYS;
		}
	}
	else
	{
		// don't write to the color or depth buffer, just the stencil buffer
		glState = GLS_DEPTHMASK | GLS_COLORMASK | GLS_ALPHAMASK | GLS_DEPTHFUNC_LESS;
	}
	
	GL_PolygonOffset( r_shadowPolygonFactor.GetFloat(), -r_shadowPolygonOffset.GetFloat() );
	
	// the actual stencil func will be set in the draw code, but we need to make sure it isn't
	// disabled here, and that the value will get reset for the interactions without looking
	// like a no-change-required
	
	// Two Sided Stencil reduces two draw calls to one for slightly faster shadows
#if defined(ANDROID) && !defined(USE_VULKAN)
	// the pixels StencilClearLight left at 0 (outside the light's depth bounds) fail the stencil test before the depth
	// test: the volumes leave them alone, as the depth bounds test did on the desktop (the counts never reach 0 from 128)
	const uint64 stencilTest = ( r_showShadows.GetInteger() == 0 ) ? ( GLS_STENCIL_FUNC_NOTEQUAL | GLS_STENCIL_MAKE_REF( 0 ) ) : GLS_STENCIL_MAKE_REF( STENCIL_SHADOW_TEST_VALUE );
#else
	const uint64 stencilTest = GLS_STENCIL_MAKE_REF( STENCIL_SHADOW_TEST_VALUE );
#endif
	GL_State(
		glState |
		GLS_STENCIL_OP_FAIL_KEEP |
		GLS_STENCIL_OP_ZFAIL_KEEP |
		GLS_STENCIL_OP_PASS_INCR |
		stencilTest |
		GLS_STENCIL_MAKE_MASK( STENCIL_SHADOW_MASK_VALUE ) |
		GLS_POLYGON_OFFSET |
		GLS_CULL_TWOSIDED );
		
	// process the chain of shadows with the current rendering state
	currentSpace = NULL;
#if defined(ANDROID) && !defined(USE_VULKAN)
    // Cache stencil mode for this draw list so same-state surfaces can batch.
    int previousStencilShadowMode = -1;
#endif

#if defined(ANDROID) && !defined(USE_VULKAN)
	int numStencilShadowSurfs = 0;
	for( const drawSurf_t* scan = drawSurfs; scan != NULL; scan = scan->nextOnLight ) ++numStencilShadowSurfs;
	const int stencilShadowAllocCount = numStencilShadowSurfs > 0 ? numStencilShadowSurfs : 1;
	const drawSurf_t** stencilShadowSurfs = (const drawSurf_t**)_alloca( stencilShadowAllocCount * sizeof( const drawSurf_t* ) );
	bool* stencilShadowConsumed = (bool*)_alloca( stencilShadowAllocCount * sizeof( bool ) );
	int stencilShadowArrayIndex = 0;
	for( const drawSurf_t* scan = drawSurfs; scan != NULL; scan = scan->nextOnLight ) stencilShadowSurfs[stencilShadowArrayIndex++] = scan;

	// All volumes finished first (their jobs ran during the front end), then drawn grouped by scissor rect, program and
	// z-pass / z-fail: the state changes between them as rarely as possible and the multi draw indirect queue goes on.
	// The stencil counts add up the same in any order (from 128 they never saturate).
	{
		const uint64 waitStart = Sys_Microseconds();
		bool waited = false;
		for( int i = 0; i < numStencilShadowSurfs; ++i )
		{
			while( stencilShadowSurfs[i]->shadowVolumeState == SHADOWVOLUME_UNFINISHED )
			{
				Sys_Yield();
				waited = true;
			}
		}
		if( waited )
		{
			pc.shadowMicroSec += Sys_Microseconds() - waitStart;
		}
		const bool forceZPass = r_forceZPassStencilShadows.GetBool();
		std::stable_sort( stencilShadowSurfs, stencilShadowSurfs + numStencilShadowSurfs, [forceZPass]( const drawSurf_t* a, const drawSurf_t* b )
		{
			const idScreenRect& ra = a->scissorRect;
			const idScreenRect& rb = b->scissorRect;
			if( ra.x1 != rb.x1 ) return ra.x1 < rb.x1;
			if( ra.y1 != rb.y1 ) return ra.y1 < rb.y1;
			if( ra.x2 != rb.x2 ) return ra.x2 < rb.x2;
			if( ra.y2 != rb.y2 ) return ra.y2 < rb.y2;
			const bool skinnedA = a->jointCache != 0;
			const bool skinnedB = b->jointCache != 0;
			if( skinnedA != skinnedB ) return skinnedB;
			const bool zFailA = !forceZPass && a->renderZFail != 0;
			const bool zFailB = !forceZPass && b->renderZFail != 0;
			return !zFailA && zFailB;
		} );
	}
	memset( stencilShadowConsumed, 0, stencilShadowAllocCount * sizeof( bool ) );
	int* stencilShadowChains = (int*)_alloca( stencilShadowAllocCount * sizeof( int ) );
	R_BuildGPUInstanceChains( stencilShadowSurfs, numStencilShadowSurfs, stencilShadowChains, true );
	// the volumes instancing may take: left to it
	bool* stencilShadowChained = ( bool* )_alloca( stencilShadowAllocCount * sizeof( bool ) );
	memset( stencilShadowChained, 0, stencilShadowAllocCount * sizeof( bool ) );
	for( int i = 0; i < numStencilShadowSurfs; ++i )
	{
		if( stencilShadowChains[i] >= 0 )
		{
			stencilShadowChained[i] = true;
			stencilShadowChained[stencilShadowChains[i]] = true;
		}
	}
	pc.c_shadowVolumes += numStencilShadowSurfs;
	int stencilShadowBatchCount = 0;
	int stencilShadowDrawCallsSaved = 0;
	for( int stencilShadowIndex = 0; stencilShadowIndex < numStencilShadowSurfs; ++stencilShadowIndex )
	{
		if( stencilShadowConsumed[stencilShadowIndex] ) continue;
		const drawSurf_t* drawSurf = stencilShadowSurfs[stencilShadowIndex];
#else
	for( const drawSurf_t* drawSurf = drawSurfs; drawSurf != NULL; drawSurf = drawSurf->nextOnLight )
	{
#endif
		if( drawSurf->scissorRect.IsEmpty() )
		{
			continue;	// !@# FIXME: find out why this is sometimes being hit!
			// temporarily jump over the scissor and draw so the gl error callback doesn't get hit
		}
		
		// make sure the shadow volume is done
		if( drawSurf->shadowVolumeState != SHADOWVOLUME_DONE )
		{
			assert( drawSurf->shadowVolumeState == SHADOWVOLUME_UNFINISHED || drawSurf->shadowVolumeState == SHADOWVOLUME_DONE );
			
			uint64 start = Sys_Microseconds();
			while( drawSurf->shadowVolumeState == SHADOWVOLUME_UNFINISHED )
			{
				Sys_Yield();
			}
			uint64 end = Sys_Microseconds();
			
			pc.shadowMicroSec += end - start;
		}
		
		if( drawSurf->numIndexes == 0 )
		{
			continue;	// a job may have created an empty shadow volume
		}

#if defined(ANDROID) && !defined(USE_VULKAN)
		gpuInstanceData_t stencilShadowInstances[MAX_GPU_INSTANCES_PER_DRAW];
		const gpuInstanceData_t* stencilShadowInstanceData = NULL;
		int stencilShadowInstanceCount = 1;
		if( r_showShadows.GetInteger() == 0 && !drawSurf->jointCache )
		{
			stencilShadowInstanceCount = R_BuildStencilShadowGPUInstanceBatch( stencilShadowSurfs,
					numStencilShadowSurfs, stencilShadowIndex, viewDef->renderView.vieworg,
					vLight->globalLightOrigin, stencilShadowConsumed, stencilShadowChains, stencilShadowInstances );
			if( stencilShadowInstanceCount > 1 )
			{
				stencilShadowInstanceData = stencilShadowInstances;
				++stencilShadowBatchCount;
				stencilShadowDrawCallsSaved += stencilShadowInstanceCount - 1;
			}
		}

		// one draw with the volumes that share its buffers, scissor and stencil operations (DrawStencilShadowBatch)
		const bool batchZPass = ( drawSurf->renderZFail == 0 ) || r_forceZPassStencilShadows.GetBool();
		if( stencilShadowInstanceCount == 1 && r_stencilShadowBatching.GetBool() && r_showShadows.GetInteger() == 0
				&& !drawSurf->jointCache && !stencilShadowChained[stencilShadowIndex] && ( batchZPass || !r_useStencilShadowPreload.GetBool() ) )
		{
			const drawSurf_t* batch[32];
			int batchIndex[32];
			const int numBatch = R_GatherStencilShadowBatch( stencilShadowSurfs, numStencilShadowSurfs, stencilShadowIndex,
										 stencilShadowConsumed, stencilShadowChained, batch, batchIndex );
			if( numBatch >= 2 )
			{
				if( !currentScissor.Equals( drawSurf->scissorRect ) && r_useScissor.GetBool() )
				{
					GL_Scissor( viewDef->viewport.x1 + drawSurf->scissorRect.x1,
								viewDef->viewport.y1 + drawSurf->scissorRect.y1,
								drawSurf->scissorRect.x2 + 1 - drawSurf->scissorRect.x1,
								drawSurf->scissorRect.y2 + 1 - drawSurf->scissorRect.y1 );
					currentScissor = drawSurf->scissorRect;
				}
				const int batchMode = batchZPass ? 0 : 2;
				if( batchMode != previousStencilShadowMode )
				{
					if( batchZPass )
					{
						glStencilOpSeparate( GL_FRONT, GL_KEEP, GL_KEEP, GL_INCR );
						glStencilOpSeparate( GL_BACK, GL_KEEP, GL_KEEP, GL_DECR );
					}
					else
					{
						glStencilOpSeparate( GL_FRONT, GL_KEEP, GL_DECR, GL_KEEP );
						glStencilOpSeparate( GL_BACK, GL_KEEP, GL_INCR, GL_KEEP );
					}
					previousStencilShadowMode = batchMode;
				}
				if( DrawStencilShadowBatch( batch, numBatch, vLight ) )
				{
					for( int m = 0; m < numBatch; m++ )
					{
						stencilShadowConsumed[batchIndex[m]] = true;
					}
					pc.c_shadowVolumePixels += drawSurf->scissorRect.GetArea() * numBatch;
					continue;
				}
			}
		}
#endif
		
		if( !currentScissor.Equals( drawSurf->scissorRect ) && r_useScissor.GetBool() )
		{
			// change the scissor
			GL_Scissor( viewDef->viewport.x1 + drawSurf->scissorRect.x1,
						viewDef->viewport.y1 + drawSurf->scissorRect.y1,
						drawSurf->scissorRect.x2 + 1 - drawSurf->scissorRect.x1,
						drawSurf->scissorRect.y2 + 1 - drawSurf->scissorRect.y1 );
						
			currentScissor = drawSurf->scissorRect;
		}
		
		if( drawSurf->space != currentSpace )
		{
			// change the matrix
			RB_SetMVP( drawSurf->space->mvp );
			
			// set the local light position to allow the vertex program to project the shadow volume end cap to infinity
			idVec4 localLight( 0.0f );
			R_GlobalPointToLocal( drawSurf->space->modelMatrix, vLight->globalLightOrigin, localLight.ToVec3() );
			SetVertexParm( RENDERPARM_LOCALLIGHTORIGIN, localLight.ToFloatPtr() );
			
			currentSpace = drawSurf->space;
		}
		
		if( r_showShadows.GetInteger() == 0 )
		{
			if( drawSurf->jointCache )
			{
				renderProgManager.BindShader_ShadowSkinned();
			}
			else
			{
				renderProgManager.BindShader_Shadow();
			}
		}
		else
		{
			if( drawSurf->jointCache )
			{
				renderProgManager.BindShader_ShadowDebugSkinned();
			}
			else
			{
				renderProgManager.BindShader_ShadowDebug();
			}
		}
		
		// set depth bounds per shadow
		if( r_useShadowDepthBounds.GetBool() )
		{
			GL_DepthBoundsTest( drawSurf->scissorRect.zmin, drawSurf->scissorRect.zmax );
		}
		
		// Determine whether or not the shadow volume needs to be rendered with Z-pass or
		// Z-fail. It is worthwhile to spend significant resources to reduce the number of
		// cases where shadow volumes need to be rendered with Z-fail because Z-fail
		// rendering can be significantly slower even on today's hardware. For instance,
		// on NVIDIA hardware Z-fail rendering causes the Z-Cull to be used in reverse:
		// Z-near becomes Z-far (trivial accept becomes trivial reject). Using the Z-Cull
		// in reverse is far less efficient because the Z-Cull only stores Z-near per 16x16
		// pixels while the Z-far is stored per 4x2 pixels. (The Z-near coallesce buffer
		// which has 4x4 granularity is only used when updating the depth which is not the
		// case for shadow volumes.) Note that it is also important to NOT use a Z-Cull
		// reconstruct because that would clear the Z-near of the Z-Cull which results in
		// no trivial rejection for Z-fail stencil shadow rendering.
		
		const bool renderZPass = ( drawSurf->renderZFail == 0 ) || r_forceZPassStencilShadows.GetBool();
		
		
#if !defined(USE_VULKAN)
#if defined(ANDROID) && !defined(USE_VULKAN)
        const bool usePreload = !renderZPass && r_useStencilShadowPreload.GetBool();
        const int stencilShadowMode = usePreload ? 1 : (renderZPass ? 0 : 2);
        if (usePreload || stencilShadowMode != previousStencilShadowMode)
        {
            if (renderZPass)
            {
                glStencilOpSeparate(GL_FRONT, GL_KEEP, GL_KEEP, GL_INCR);
                glStencilOpSeparate(GL_BACK, GL_KEEP, GL_KEEP, GL_DECR);
            }
            else if (usePreload)
            {
                glStencilOpSeparate(GL_FRONT, GL_KEEP, GL_DECR, GL_DECR);
                glStencilOpSeparate(GL_BACK, GL_KEEP, GL_INCR, GL_INCR);
            }
            else
            {
                glStencilOpSeparate(GL_FRONT, GL_KEEP, GL_DECR, GL_KEEP);
                glStencilOpSeparate(GL_BACK, GL_KEEP, GL_INCR, GL_KEEP);
            }
            // The preload draw rewrites the stencil ops internally; reapply
            // them for every preload surface rather than caching that mode.
            previousStencilShadowMode = usePreload ? -1 : stencilShadowMode;
        }
#else
        if (renderZPass)
        {
            glStencilOpSeparate(GL_FRONT, GL_KEEP, GL_KEEP, GL_INCR);
            glStencilOpSeparate(GL_BACK, GL_KEEP, GL_KEEP, GL_DECR);
        }
        else if (r_useStencilShadowPreload.GetBool())
        {
            glStencilOpSeparate(GL_FRONT, GL_KEEP, GL_DECR, GL_DECR);
            glStencilOpSeparate(GL_BACK, GL_KEEP, GL_INCR, GL_INCR);
        }
        else
        {
            glStencilOpSeparate(GL_FRONT, GL_KEEP, GL_DECR, GL_KEEP);
            glStencilOpSeparate(GL_BACK, GL_KEEP, GL_INCR, GL_KEEP);
        }
#endif
#endif
		
#if defined(ANDROID) && !defined(USE_VULKAN)
		pc.c_shadowVolumePixels += drawSurf->scissorRect.GetArea() * stencilShadowInstanceCount;
		if( stencilShadowInstanceCount > 1 )
		{
			renderProgManager.BindShader_ShadowInstanced();
			DrawStencilShadowPass( drawSurf, renderZPass, stencilShadowInstanceData, stencilShadowInstanceCount );
		}
		else
		{
			DrawStencilShadowPass( drawSurf, renderZPass );
		}
#else
		DrawStencilShadowPass( drawSurf, renderZPass );
#endif
	}

#if defined(ANDROID) && !defined(USE_VULKAN)
	if( r_gpuInstancingDebug.GetBool() && stencilShadowBatchCount > 0 )
	{
		idLib::Printf( "GPU instancing stencil-shadow pass: %d batches, %d draw calls saved\n",
				stencilShadowBatchCount, stencilShadowDrawCallsSaved );
	}
#endif
	
	// cleanup the shadow specific rendering state
	
	GL_State( glStateBits & ~( GLS_CULL_MASK ) | GLS_CULL_FRONTSIDED );
	
	// reset depth bounds
	if( r_useShadowDepthBounds.GetBool() )
	{
		if( r_useLightDepthBounds.GetBool() )
		{
			GL_DepthBoundsTest( vLight->scissorRect.zmin, vLight->scissorRect.zmax );
		}
		else
		{
			GL_DepthBoundsTest( 0.0f, 0.0f );
		}
	}
}

/*
==================
idRenderBackend::StencilSelectLight

Deform the zeroOneCubeModel to exactly cover the light volume. Render the deformed cube model to the stencil buffer in
such a way that only fragments that are directly visible and contained within the volume will be written creating a
mask to be used by the following stencil shadow and draw interaction passes.
==================
*/
void idRenderBackend::StencilSelectLight( const viewLight_t* vLight )
{
	renderLog.OpenBlock( "Stencil Select" );
	
	// enable the light scissor
	if( !currentScissor.Equals( vLight->scissorRect ) && r_useScissor.GetBool() )
	{
		GL_Scissor( viewDef->viewport.x1 + vLight->scissorRect.x1,
					viewDef->viewport.y1 + vLight->scissorRect.y1,
					vLight->scissorRect.x2 + 1 - vLight->scissorRect.x1,
					vLight->scissorRect.y2 + 1 - vLight->scissorRect.y1 );
					
		currentScissor = vLight->scissorRect;
	}
	
	// clear stencil buffer to 0 (not drawable)
	uint64 glStateMinusStencil = GL_GetCurrentStateMinusStencil();
	GL_State( glStateMinusStencil | GLS_STENCIL_FUNC_ALWAYS | GLS_STENCIL_MAKE_REF( STENCIL_SHADOW_TEST_VALUE ) | GLS_STENCIL_MAKE_MASK( STENCIL_SHADOW_MASK_VALUE ) );	// make sure stencil mask passes for the clear
	GL_Clear( false, false, true, 0, 0.0f, 0.0f, 0.0f, 0.0f, false );	// clear to 0 for stencil select
	
	// set the depthbounds
	GL_DepthBoundsTest( vLight->scissorRect.zmin, vLight->scissorRect.zmax );
	
	
	GL_State(
		GLS_COLORMASK |
		GLS_ALPHAMASK |
		GLS_CULL_TWOSIDED |
		GLS_DEPTHMASK |
		GLS_DEPTHFUNC_LESS |
		GLS_STENCIL_FUNC_ALWAYS |
		GLS_STENCIL_MAKE_REF( STENCIL_SHADOW_TEST_VALUE ) |
		GLS_STENCIL_MAKE_MASK( STENCIL_SHADOW_MASK_VALUE ) );
		
	renderProgManager.BindShader_Depth();
	
	// set the matrix for deforming the 'zeroOneCubeModel' into the frustum to exactly cover the light volume
	idRenderMatrix invProjectMVPMatrix;
	idRenderMatrix::Multiply( viewDef->worldSpace.mvp, vLight->inverseBaseLightProject, invProjectMVPMatrix );
	RB_SetMVP( invProjectMVPMatrix );
	
#if !defined(USE_VULKAN)
	// two-sided stencil test
	glStencilOpSeparate( GL_FRONT, GL_KEEP, GL_REPLACE, GL_ZERO );
	glStencilOpSeparate( GL_BACK, GL_KEEP, GL_ZERO, GL_REPLACE );
#endif
	
	DrawElementsWithCounters( &zeroOneCubeSurface );
	
	// reset stencil state
	GL_State( glStateBits & ~( GLS_CULL_MASK ) | GLS_CULL_FRONTSIDED );
	
	renderProgManager.Unbind();
	
	
	// unset the depthbounds
	GL_DepthBoundsTest( 0.0f, 0.0f );
	
	renderLog.CloseBlock();
}

#if defined(ANDROID) && !defined(USE_VULKAN)
/*
==================
idRenderBackend::StencilClearLight

The stencil clear of a light with shadow volumes, in the scissor rect that is set. GLES has no depth bounds test
(GL_DepthBoundsTest does nothing): the light's depth bounds go into the stencil buffer instead. Pixels whose depth is
behind the light's volume or in front of it get 0, the others STENCIL_SHADOW_TEST_VALUE: the shadow volumes skip the
0 pixels (StencilShadowPass) and so do the interactions (equal 128), in the early stencil test before their fragment
programs run, as glDepthBoundsEXT did with r_useLightDepthBounds on the desktop. Two quads that only test the depth,
at the light's zmax (the clear at once) and at its zmin; each only where its bound cuts something.
==================
*/
void idRenderBackend::StencilClearLight( const viewLight_t* vLight )
{
	// a few steps of the 24 bit depth buffer outward: the bounds are rounded to it, they keep what the test kept
	const float depthStep = 4.0f / 16777215.0f;
	const float zmin = vLight->scissorRect.zmin - depthStep;
	const float zmax = vLight->scissorRect.zmax + depthStep;
	bool nearBound = r_useLightDepthBounds.GetBool() && zmin > 0.0f;
	bool farBound = r_useLightDepthBounds.GetBool() && zmax < 1.0f;

	// surfaces drawn with a depth hack (the view weapon) are in front of their real depth: the desktop turns the depth
	// bounds off for them (RenderInteractions), so does this for their lights
	const drawSurf_t* const chains[2] = { vLight->localInteractions, vLight->globalInteractions };
	for( int i = 0; i < 2 && ( nearBound || farBound ); i++ )
	{
		for( const drawSurf_t* surf = chains[i]; surf != NULL; surf = surf->nextOnLight )
		{
			if( surf->space->weaponDepthHack || surf->space->modelDepthHack != 0.0f )
			{
				nearBound = farBound = false;
				break;
			}
		}
	}

	if( !farBound )
	{
		GL_State( GLS_DEFAULT );	// make sure stencil mask passes for the clear
		GL_Clear( false, false, true, STENCIL_SHADOW_TEST_VALUE, 0.0f, 0.0f, 0.0f, 0.0f, false );
		if( !nearBound )
		{
			return;
		}
	}

	// a quad over the viewport at a window depth, the scissor keeps it to the light's rect: the shadow volume program
	// (no fragment outputs) with the light origin 0 draws the positions with the matrix
	renderProgManager.BindShader_Shadow();
	const idVec4 noLightOrigin( 0.0f, 0.0f, 0.0f, 0.0f );
	SetVertexParm( RENDERPARM_LOCALLIGHTORIGIN, noLightOrigin.ToFloatPtr() );
	auto setQuadDepth = []( float windowDepth )
	{
		idRenderMatrix quad;
		quad.Identity();
#if defined( CLIP_SPACE_D3D )
		quad[2][3] = windowDepth;
#else
		quad[2][3] = windowDepth * 2.0f - 1.0f;
#endif
		quad[2][2] = 0.0f;
		RB_SetMVP( quad );
	};
	const uint64 quadState = GLS_COLORMASK | GLS_ALPHAMASK | GLS_DEPTHMASK | GLS_CULL_TWOSIDED | GLS_STENCIL_FUNC_ALWAYS |
							 GLS_STENCIL_MAKE_REF( STENCIL_SHADOW_TEST_VALUE ) | GLS_STENCIL_MAKE_MASK( STENCIL_SHADOW_MASK_VALUE );
	if( farBound )
	{
		// every pixel of the rect: 0 where the depth is behind zmax, 128 elsewhere
		setQuadDepth( zmax );
		GL_State( quadState | GLS_DEPTHFUNC_LESS | GLS_STENCIL_OP_FAIL_KEEP | GLS_STENCIL_OP_ZFAIL_REPLACE | GLS_STENCIL_OP_PASS_ZERO );
		DrawElementsWithCounters( &unitSquareSurface );
	}
	if( nearBound )
	{
		// 0 where the depth is in front of zmin
		setQuadDepth( zmin );
		GL_State( quadState | GLS_DEPTHFUNC_GREATER | GLS_STENCIL_OP_FAIL_KEEP | GLS_STENCIL_OP_ZFAIL_KEEP | GLS_STENCIL_OP_PASS_ZERO );
		DrawElementsWithCounters( &unitSquareSurface );
	}
	currentSpace = NULL;
	pc.c_lightDepthBoundsQuads += ( nearBound ? 1 : 0 ) + ( farBound ? 1 : 0 );
}
#endif

/*
==============================================================================================

SHADOW MAPS RENDERING

==============================================================================================
*/

/*
same as D3DXMatrixOrthoOffCenterRH

http://msdn.microsoft.com/en-us/library/bb205348(VS.85).aspx
*/
static void MatrixOrthogonalProjectionRH( float m[16], float left, float right, float bottom, float top, float zNear, float zFar )
{
	m[0] = 2 / ( right - left );
	m[4] = 0;
	m[8] = 0;
	m[12] = ( left + right ) / ( left - right );
	m[1] = 0;
	m[5] = 2 / ( top - bottom );
	m[9] = 0;
	m[13] = ( top + bottom ) / ( bottom - top );
	m[2] = 0;
	m[6] = 0;
	m[10] = 1 / ( zNear - zFar );
	m[14] = zNear / ( zNear - zFar );
	m[3] = 0;
	m[7] = 0;
	m[11] = 0;
	m[15] = 1;
}

void MatrixCrop( float m[16], const idVec3 mins, const idVec3 maxs )
{
	float			scaleX, scaleY, scaleZ;
	float			offsetX, offsetY, offsetZ;
	
	scaleX = 2.0f / ( maxs[0] - mins[0] );
	scaleY = 2.0f / ( maxs[1] - mins[1] );
	
	offsetX = -0.5f * ( maxs[0] + mins[0] ) * scaleX;
	offsetY = -0.5f * ( maxs[1] + mins[1] ) * scaleY;
	
	scaleZ = 1.0f / ( maxs[2] - mins[2] );
	offsetZ = -mins[2] * scaleZ;
	
	m[ 0] = scaleX;
	m[ 4] = 0;
	m[ 8] = 0;
	m[12] = offsetX;
	m[ 1] = 0;
	m[ 5] = scaleY;
	m[ 9] = 0;
	m[13] = offsetY;
	m[ 2] = 0;
	m[ 6] = 0;
	m[10] = scaleZ;
	m[14] = offsetZ;
	m[ 3] = 0;
	m[ 7] = 0;
	m[11] = 0;
	m[15] = 1;
}

void MatrixLookAtRH( float m[16], const idVec3& eye, const idVec3& dir, const idVec3& up )
{
	idVec3 dirN;
	idVec3 upN;
	idVec3 sideN;
	
	sideN = dir.Cross( up );
	sideN.Normalize();
	
	upN = sideN.Cross( dir );
	upN.Normalize();
	
	dirN = dir;
	dirN.Normalize();
	
	m[ 0] = sideN[0];
	m[ 4] = sideN[1];
	m[ 8] = sideN[2];
	m[12] = -( sideN * eye );
	m[ 1] = upN[0];
	m[ 5] = upN[1];
	m[ 9] = upN[2];
	m[13] = -( upN * eye );
	m[ 2] = -dirN[0];
	m[ 6] = -dirN[1];
	m[10] = -dirN[2];
	m[14] = ( dirN * eye );
	m[ 3] = 0;
	m[ 7] = 0;
	m[11] = 0;
	m[15] = 1;
}

/*
=====================
idRenderBackend::BeginShadowMapSide

Depth only state every shadow map side starts with
=====================
*/
void idRenderBackend::BeginShadowMapSide()
{
	renderProgManager.BindShader_Depth();

	GL_SelectTexture( 0 );

	uint64 glState = 0;

	// the actual stencil func will be set in the draw code, but we need to make sure it isn't
	// disabled here, and that the value will get reset for the interactions without looking
	// like a no-change-required
	GL_State( glState | GLS_POLYGON_OFFSET );

	switch( r_shadowMapOccluderFacing.GetInteger() )
	{
		case 0:
			GL_State( glStateBits & ~( GLS_CULL_MASK ) | GLS_CULL_FRONTSIDED );
			GL_PolygonOffset( r_shadowMapPolygonFactor.GetFloat(), r_shadowMapPolygonOffset.GetFloat() );
			break;

		case 1:
			GL_State( glStateBits & ~( GLS_CULL_MASK ) | GLS_CULL_BACKSIDED );
			GL_PolygonOffset( -r_shadowMapPolygonFactor.GetFloat(), -r_shadowMapPolygonOffset.GetFloat() );
			break;

		default:
			GL_State( glStateBits & ~( GLS_CULL_MASK ) | GLS_CULL_TWOSIDED );
			GL_PolygonOffset( r_shadowMapPolygonFactor.GetFloat(), r_shadowMapPolygonOffset.GetFloat() );
			break;
	}
}

/*
=====================
idRenderBackend::SetupShadowMapMatrices

Light view and projection of one shadow map side, also kept in shadowV / shadowP
=====================
*/
void idRenderBackend::SetupShadowMapMatrices( const viewLight_t* vLight, int side, idRenderMatrix& lightViewRenderMatrix, idRenderMatrix& lightProjectionRenderMatrix )
{
	if( vLight->parallel && side >= 0 )
	{
		assert( side >= 0 && side < 6 );
		
		// original light direction is from surface to light origin
		idVec3 lightDir = -vLight->lightCenter;
		if( lightDir.Normalize() == 0.0f )
		{
			lightDir[2] = -1.0f;
		}
		
		idMat3 rotation = lightDir.ToMat3();
		//idAngles angles = lightDir.ToAngles();
		//idMat3 rotation = angles.ToMat3();
		
		const idVec3 viewDir = viewDef->renderView.viewaxis[0];
		const idVec3 viewPos = viewDef->renderView.vieworg;
		
#if 1
		idRenderMatrix::CreateViewMatrix( viewDef->renderView.vieworg, rotation, lightViewRenderMatrix );
#else
		float lightViewMatrix[16];
		MatrixLookAtRH( lightViewMatrix, viewPos, lightDir, viewDir );
		idRenderMatrix::Transpose( *( idRenderMatrix* )lightViewMatrix, lightViewRenderMatrix );
#endif
		
		idBounds lightBounds;
		lightBounds.Clear();
		
		ALIGNTYPE16 frustumCorners_t corners;
		idRenderMatrix::GetFrustumCorners( corners, vLight->inverseBaseLightProject, bounds_zeroOneCube );
		
		idVec4 point, transf;
		for( int j = 0; j < 8; j++ )
		{
			point[0] = corners.x[j];
			point[1] = corners.y[j];
			point[2] = corners.z[j];
			point[3] = 1;
			
			lightViewRenderMatrix.TransformPoint( point, transf );
			transf[0] /= transf[3];
			transf[1] /= transf[3];
			transf[2] /= transf[3];
			
			lightBounds.AddPoint( transf.ToVec3() );
		}
		
		float lightProjectionMatrix[16];
		MatrixOrthogonalProjectionRH( lightProjectionMatrix, lightBounds[0][0], lightBounds[1][0], lightBounds[0][1], lightBounds[1][1], -lightBounds[1][2], -lightBounds[0][2] );
		idRenderMatrix::Transpose( *( idRenderMatrix* )lightProjectionMatrix, lightProjectionRenderMatrix );
		
		
		// 	'frustumMVP' goes from global space -> camera local space -> camera projective space
		// invert the MVP projection so we can deform zero-to-one cubes into the frustum pyramid shape and calculate global bounds
		
		idRenderMatrix splitFrustumInverse;
		if( !idRenderMatrix::Inverse( viewDef->frustumMVPs[FRUSTUM_CASCADE1 + side], splitFrustumInverse ) )
		{
			idLib::Warning( "splitFrustumMVP invert failed" );
		}
		
		// splitFrustumCorners in global space
		ALIGNTYPE16 frustumCorners_t splitFrustumCorners;
		idRenderMatrix::GetFrustumCorners( splitFrustumCorners, splitFrustumInverse, bounds_unitCube );
		
#if 0
		idBounds splitFrustumBounds;
		splitFrustumBounds.Clear();
		for( int j = 0; j < 8; j++ )
		{
			point[0] = splitFrustumCorners.x[j];
			point[1] = splitFrustumCorners.y[j];
			point[2] = splitFrustumCorners.z[j];
			
			splitFrustumBounds.AddPoint( point.ToVec3() );
		}
		
		idVec3 center = splitFrustumBounds.GetCenter();
		float radius = splitFrustumBounds.GetRadius( center );
		
		//ALIGNTYPE16 frustumCorners_t splitFrustumCorners;
		splitFrustumBounds[0] = idVec3( -radius, -radius, -radius );
		splitFrustumBounds[1] = idVec3( radius, radius, radius );
		splitFrustumBounds.TranslateSelf( viewPos );
		idVec3 splitFrustumCorners2[8];
		splitFrustumBounds.ToPoints( splitFrustumCorners2 );
		
		for( int j = 0; j < 8; j++ )
		{
			splitFrustumCorners.x[j] = splitFrustumCorners2[j].x;
			splitFrustumCorners.y[j] = splitFrustumCorners2[j].y;
			splitFrustumCorners.z[j] = splitFrustumCorners2[j].z;
		}
#endif
		
		
		idRenderMatrix lightViewProjectionRenderMatrix;
		idRenderMatrix::Multiply( lightProjectionRenderMatrix, lightViewRenderMatrix, lightViewProjectionRenderMatrix );
		
		// find the bounding box of the current split in the light's clip space
		idBounds cropBounds;
		cropBounds.Clear();
		for( int j = 0; j < 8; j++ )
		{
			point[0] = splitFrustumCorners.x[j];
			point[1] = splitFrustumCorners.y[j];
			point[2] = splitFrustumCorners.z[j];
			point[3] = 1;
			
			lightViewRenderMatrix.TransformPoint( point, transf );
			transf[0] /= transf[3];
			transf[1] /= transf[3];
			transf[2] /= transf[3];
			
			cropBounds.AddPoint( transf.ToVec3() );
		}
		
		// don't let the frustum AABB be bigger than the light AABB
		if( cropBounds[0][0] < lightBounds[0][0] )
		{
			cropBounds[0][0] = lightBounds[0][0];
		}
		
		if( cropBounds[0][1] < lightBounds[0][1] )
		{
			cropBounds[0][1] = lightBounds[0][1];
		}
		
		if( cropBounds[1][0] > lightBounds[1][0] )
		{
			cropBounds[1][0] = lightBounds[1][0];
		}
		
		if( cropBounds[1][1] > lightBounds[1][1] )
		{
			cropBounds[1][1] = lightBounds[1][1];
		}
		
		cropBounds[0][2] = lightBounds[0][2];
		cropBounds[1][2] = lightBounds[1][2];
		
		//float cropMatrix[16];
		//MatrixCrop(cropMatrix, cropBounds[0], cropBounds[1]);
		
		//idRenderMatrix cropRenderMatrix;
		//idRenderMatrix::Transpose( *( idRenderMatrix* )cropMatrix, cropRenderMatrix );
		
		//idRenderMatrix tmp = lightProjectionRenderMatrix;
		//idRenderMatrix::Multiply( cropRenderMatrix, tmp, lightProjectionRenderMatrix );
		
		MatrixOrthogonalProjectionRH( lightProjectionMatrix, cropBounds[0][0], cropBounds[1][0], cropBounds[0][1], cropBounds[1][1], -cropBounds[1][2], -cropBounds[0][2] );
		idRenderMatrix::Transpose( *( idRenderMatrix* )lightProjectionMatrix, lightProjectionRenderMatrix );
		
		shadowV[side] = lightViewRenderMatrix;
		shadowP[side] = lightProjectionRenderMatrix;
	}
	else if( vLight->pointLight && side >= 0 )
	{
		assert( side >= 0 && side < 6 );
		
		// FIXME OPTIMIZE no memset
		
		float	viewMatrix[16];
		
		idVec3	vec;
		idVec3	origin = vLight->globalLightOrigin;
		
		// side of a point light
		memset( viewMatrix, 0, sizeof( viewMatrix ) );
		switch( side )
		{
			case 0:
				viewMatrix[0] = 1;
				viewMatrix[9] = 1;
				viewMatrix[6] = -1;
				break;
			case 1:
				viewMatrix[0] = -1;
				viewMatrix[9] = -1;
				viewMatrix[6] = -1;
				break;
			case 2:
				viewMatrix[4] = 1;
				viewMatrix[1] = -1;
				viewMatrix[10] = 1;
				break;
			case 3:
				viewMatrix[4] = -1;
				viewMatrix[1] = -1;
				viewMatrix[10] = -1;
				break;
			case 4:
				viewMatrix[8] = 1;
				viewMatrix[1] = -1;
				viewMatrix[6] = -1;
				break;
			case 5:
				viewMatrix[8] = -1;
				viewMatrix[1] = 1;
				viewMatrix[6] = -1;
				break;
		}
		
		viewMatrix[12] = -origin[0] * viewMatrix[0] + -origin[1] * viewMatrix[4] + -origin[2] * viewMatrix[8];
		viewMatrix[13] = -origin[0] * viewMatrix[1] + -origin[1] * viewMatrix[5] + -origin[2] * viewMatrix[9];
		viewMatrix[14] = -origin[0] * viewMatrix[2] + -origin[1] * viewMatrix[6] + -origin[2] * viewMatrix[10];
		
		viewMatrix[3] = 0;
		viewMatrix[7] = 0;
		viewMatrix[11] = 0;
		viewMatrix[15] = 1;
		
		// from world space to light origin, looking down the X axis
		float	unflippedLightViewMatrix[16];
		
		// from world space to OpenGL view space, looking down the negative Z axis
		float	lightViewMatrix[16];
		
		static float	s_flipMatrix[16] =
		{
			// convert from our coordinate system (looking down X)
			// to OpenGL's coordinate system (looking down -Z)
			0, 0, -1, 0,
			-1, 0, 0, 0,
			0, 1, 0, 0,
			0, 0, 0, 1
		};
		
		memcpy( unflippedLightViewMatrix, viewMatrix, sizeof( unflippedLightViewMatrix ) );
		R_MatrixMultiply( viewMatrix, s_flipMatrix, lightViewMatrix );
		
		idRenderMatrix::Transpose( *( idRenderMatrix* )lightViewMatrix, lightViewRenderMatrix );
		
		// set up 90 degree projection matrix
		const float zNear = 4;
		const float	fov = r_shadowMapFrustumFOV.GetFloat();
		
		float ymax = zNear * tan( fov * idMath::PI / 360.0f );
		float ymin = -ymax;
		
		float xmax = zNear * tan( fov * idMath::PI / 360.0f );
		float xmin = -xmax;
		
		const float width = xmax - xmin;
		const float height = ymax - ymin;
		
		// from OpenGL view space to OpenGL NDC ( -1 : 1 in XYZ )
		float lightProjectionMatrix[16];
		
		lightProjectionMatrix[0 * 4 + 0] = 2.0f * zNear / width;
		lightProjectionMatrix[1 * 4 + 0] = 0.0f;
		lightProjectionMatrix[2 * 4 + 0] = ( xmax + xmin ) / width;	// normally 0
		lightProjectionMatrix[3 * 4 + 0] = 0.0f;
		
		lightProjectionMatrix[0 * 4 + 1] = 0.0f;
		lightProjectionMatrix[1 * 4 + 1] = 2.0f * zNear / height;
		lightProjectionMatrix[2 * 4 + 1] = ( ymax + ymin ) / height;	// normally 0
		lightProjectionMatrix[3 * 4 + 1] = 0.0f;
		
		// this is the far-plane-at-infinity formulation, and
		// crunches the Z range slightly so w=0 vertexes do not
		// rasterize right at the wraparound point
		lightProjectionMatrix[0 * 4 + 2] = 0.0f;
		lightProjectionMatrix[1 * 4 + 2] = 0.0f;
		lightProjectionMatrix[2 * 4 + 2] = -0.999f; // adjust value to prevent imprecision issues
		lightProjectionMatrix[3 * 4 + 2] = -2.0f * zNear;
		
		lightProjectionMatrix[0 * 4 + 3] = 0.0f;
		lightProjectionMatrix[1 * 4 + 3] = 0.0f;
		lightProjectionMatrix[2 * 4 + 3] = -1.0f;
		lightProjectionMatrix[3 * 4 + 3] = 0.0f;
		
		idRenderMatrix::Transpose( *( idRenderMatrix* )lightProjectionMatrix, lightProjectionRenderMatrix );
		
		shadowV[side] = lightViewRenderMatrix;
		shadowP[side] = lightProjectionRenderMatrix;
	}
	else
	{
		lightViewRenderMatrix.Identity();
		lightProjectionRenderMatrix = vLight->baseLightProject;
		
		shadowV[0] = lightViewRenderMatrix;
		shadowP[0] = lightProjectionRenderMatrix;
	}
}

/*
=====================
R_SortedContains / R_SortShadowCacheIds
=====================
*/
static bool R_SortedContains( const idList<uint32>& list, uint32 value )
{
	int low = 0;
	int high = list.Num() - 1;
	while( low <= high )
	{
		const int mid = ( low + high ) >> 1;
		if( list[mid] == value )
		{
			return true;
		}
		if( list[mid] < value )
		{
			low = mid + 1;
		}
		else
		{
			high = mid - 1;
		}
	}
	return false;
}

static int R_CompareShadowCacheIds( const void* a, const void* b )
{
	const uint32 ia = *( const uint32* )a;
	const uint32 ib = *( const uint32* )b;
	return ( ia < ib ) ? -1 : ( ( ia > ib ) ? 1 : 0 );
}

static void R_SortShadowCacheIds( idList<uint32>& list )
{
	if( list.Num() > 1 )
	{
		qsort( list.Ptr(), list.Num(), sizeof( uint32 ), R_CompareShadowCacheIds );
	}
}

/*
=====================
idRenderBackend::DrawShadowMapCasters

Draws the casters of one shadow map side into the bound target and viewport
=====================
*/
#if defined(ANDROID) && !defined(USE_VULKAN)
/*
=====================
Shadow casters in tiles

Every light side of a shadow atlas pass (and of a shadow cache rebuild) drew its casters with draws
of its own, so a model casting into six point light sides and three lights was eighteen draws,
instanced only with the other casters of the same side. DrawShadowMapCasters keeps the casters that
_engine_tilecasters can draw instead, with the side's MVP and tile, and DrawTileCasters draws them
after every side of the pass: one instanced draw per geometry (and alpha tested stage), an instance
a caster, light and side, its clip space mapped into its tile of the whole target and clipped to it
(GL_EXT_clip_cull_distance), as the side's own viewport and scissor kept it. The merged world casters
of a side stay one draw of their own; skinned casters, polygon offset materials and alpha tested
stages with a texgen, a cinematic or a polygon offset of their own are drawn by their side as before.
Shadow maps take nothing but depth (LESS), so the order of the draws changes nothing.
=====================
*/
static idCVar r_shadowTileInstancing( "r_shadowTileInstancing", "1", CVAR_RENDERER | CVAR_BOOL, "the shadow casters of every light and side of a shadow atlas pass in one instanced draw per geometry, each clipped to its tile (GL_EXT_clip_cull_distance)" );

struct tileCaster_t
{
	const drawSurf_t*	surf;
	int					stage;		// its alpha tested stage, -1: the opaque depth
	gpuInstanceData_t	instance;	// the side's MVP, the tile (modelView rows 0 and 1)
};

// grown, never freed: nothing here may run a destructor at exit()
static tileCaster_t*	s_tileCasters = NULL;
static int				s_tileCasterCapacity = 0;
static int				s_numTileCasters = 0;

static bool R_TileCastersOn()
{
	return r_shadowTileInstancing.GetBool() && glConfig.clipCullDistanceAvailable && renderProgManager.TileCastersShadersReady();
}

// a caster the tile casters can draw: no skinning, no polygon offset, its alpha tested stages plain
static bool R_TileCasterDrawable( const drawSurf_t* surf )
{
	const idMaterial* shader = surf->material;
	if( surf->jointCache != 0 || surf->ambientCache == 0 || surf->indexCache == 0 || surf->space == NULL || shader == NULL
			|| shader->TestMaterialFlag( MF_POLYGONOFFSET ) )
	{
		return false;
	}
	if( shader->Coverage() == MC_PERFORATED )
	{
		const float* regs = surf->shaderRegisters;
		for( int stage = 0; stage < shader->GetNumStages(); stage++ )
		{
			const shaderStage_t* pStage = shader->GetStage( stage );
			if( !pStage->hasAlphaTest || regs[ pStage->conditionRegister ] == 0 )
			{
				continue;
			}
			if( pStage->privatePolygonOffset || pStage->texture.texgen != TG_EXPLICIT || pStage->texture.cinematic
					|| pStage->texture.image == NULL )
			{
				return false;
			}
		}
	}
	return true;
}

static void R_AddTileCaster( const drawSurf_t* surf, int stage, const idRenderMatrix& lightViewRenderMatrix,
							 const idRenderMatrix& lightProjectionRenderMatrix, const viewLight_t* vLight, int side,
							 const shadowTile_t& tile )
{
	if( s_numTileCasters == s_tileCasterCapacity )
	{
		const int capacity = Max( 1024, s_tileCasterCapacity * 2 );
		tileCaster_t* grown = ( tileCaster_t* )Mem_Alloc( capacity * sizeof( tileCaster_t ), TAG_RENDER );
		if( s_tileCasters != NULL )
		{
			memcpy( grown, s_tileCasters, s_numTileCasters * sizeof( tileCaster_t ) );
			Mem_Free( s_tileCasters );
		}
		s_tileCasters = grown;
		s_tileCasterCapacity = capacity;
	}
	tileCaster_t& caster = s_tileCasters[s_numTileCasters++];
	caster.surf = surf;
	caster.stage = stage;
	gpuInstanceData_t& instance = caster.instance;
	memset( &instance, 0, sizeof( instance ) );

	// the side's MVP, as DrawShadowMapCasters sets it for a single draw
	idRenderMatrix modelRenderMatrix;
	idRenderMatrix::Transpose( *( idRenderMatrix* )surf->space->modelMatrix, modelRenderMatrix );
	idRenderMatrix modelToLightRenderMatrix;
	idRenderMatrix::Multiply( lightViewRenderMatrix, modelRenderMatrix, modelToLightRenderMatrix );
	idRenderMatrix clipMVP;
	idRenderMatrix::Multiply( lightProjectionRenderMatrix, modelToLightRenderMatrix, clipMVP );
	if( !vLight->parallel && side < 0 )
	{
		// from OpenGL view space to OpenGL NDC ( -1 : 1 in XYZ )
		idRenderMatrix MVP;
		idRenderMatrix::Multiply( renderMatrix_windowSpaceToClipSpace, clipMVP, MVP );
		memcpy( instance.mvp, MVP[0], sizeof( instance.mvp ) );
	}
	else
	{
		memcpy( instance.mvp, clipMVP[0], sizeof( instance.mvp ) );
	}

	// the tile: its share of the target's clip space and its centre there, then the rectangle it is clipped to
	const float target = ( float )tile.targetSize;
	instance.modelView[0] = ( float )tile.size / target;
	instance.modelView[1] = ( float )tile.size / target;
	instance.modelView[2] = ( 2.0f * tile.x + tile.size ) / target - 1.0f;
	instance.modelView[3] = ( 2.0f * tile.y + tile.size ) / target - 1.0f;
	instance.modelView[4] = 2.0f * tile.x / target - 1.0f;
	instance.modelView[5] = 2.0f * tile.y / target - 1.0f;
	instance.modelView[6] = 2.0f * ( tile.x + tile.size ) / target - 1.0f;
	instance.modelView[7] = 2.0f * ( tile.y + tile.size ) / target - 1.0f;
}

// the same triangles drawn alike: the geometry, and an alpha tested stage's material state
static int R_CompareTileCasters( const void* a, const void* b )
{
	const tileCaster_t* ca = ( const tileCaster_t* )a;
	const tileCaster_t* cb = ( const tileCaster_t* )b;
	const drawSurf_t* sa = ca->surf;
	const drawSurf_t* sb = cb->surf;
	if( sa->ambientCache != sb->ambientCache )
	{
		return sa->ambientCache < sb->ambientCache ? -1 : 1;
	}
	if( sa->indexCache != sb->indexCache )
	{
		return sa->indexCache < sb->indexCache ? -1 : 1;
	}
	if( sa->numIndexes != sb->numIndexes )
	{
		return sa->numIndexes < sb->numIndexes ? -1 : 1;
	}
	if( ca->stage != cb->stage )
	{
		return ca->stage < cb->stage ? -1 : 1;
	}
	if( ca->stage >= 0 )
	{
		if( sa->material != sb->material )
		{
			return ( uintptr_t )sa->material < ( uintptr_t )sb->material ? -1 : 1;
		}
		if( sa->shaderRegisters != sb->shaderRegisters )
		{
			const int c = memcmp( sa->shaderRegisters, sb->shaderRegisters, sa->material->GetNumRegisters() * sizeof( float ) );
			if( c != 0 )
			{
				return c;
			}
		}
	}
	return 0;
}

/*
=====================
idRenderBackend::DrawTileCasters

The casters DrawShadowMapCasters kept for the sides of the pass, into the target bound now (the
frame atlas, the shadow cache) whose whole is the viewport: one instanced draw per geometry and
stage, 128 instances at most a draw.
=====================
*/
void idRenderBackend::DrawTileCasters( int targetSize )
{
	const int count = s_numTileCasters;
	s_numTileCasters = 0;
	if( count == 0 )
	{
		return;
	}
	qsort( s_tileCasters, count, sizeof( tileCaster_t ), R_CompareTileCasters );

	// the side state of BeginShadowMapSide: culling and the shadow map polygon offset
	BeginShadowMapSide();
	const uint64 sideGLState = glStateBits;
	GL_ViewportAndScissor( 0, 0, targetSize, targetSize );
	for( int i = 0; i < 4; i++ )
	{
		glEnable( GL_CLIP_DISTANCE0_EXT + i );
	}

	static gpuInstanceData_t instances[MAX_GPU_INSTANCES_PER_DRAW];
	for( int first = 0; first < count; )
	{
		int last = first + 1;
		while( last < count && R_CompareTileCasters( &s_tileCasters[first], &s_tileCasters[last] ) == 0 )
		{
			last++;
		}
		const tileCaster_t& head = s_tileCasters[first];
		const drawSurf_t* surf = head.surf;
		const shaderStage_t* pStage = NULL;
		if( head.stage >= 0 )
		{
			// as DrawShadowMapCasters draws an alpha tested stage
			pStage = surf->material->GetStage( head.stage );
			const float* regs = surf->shaderRegisters;
			idVec4 color( 0, 0, 0, regs[ pStage->color.registers[3] ] );
			GL_Color( color );
			GL_State( 0 );
			idVec4 alphaTestValue( regs[ pStage->alphaTestRegister ] );
			SetFragmentParm( RENDERPARM_ALPHA_TEST, alphaTestValue.ToFloatPtr() );
			renderProgManager.BindShader_TileCasters( true );
			RB_SetVertexColorParms( SVC_IGNORE );
			GL_SelectTexture( 0 );
			pStage->texture.image->Bind();
			PrepareStageTexturing( pStage, surf );
		}
		else
		{
			GL_State( sideGLState );
			renderProgManager.BindShader_TileCasters( false );
		}

		for( int chunk = first; chunk < last; chunk += MAX_GPU_INSTANCES_PER_DRAW )
		{
			const int numInstances = Min( MAX_GPU_INSTANCES_PER_DRAW, last - chunk );
			for( int k = 0; k < numInstances; k++ )
			{
				instances[k] = s_tileCasters[chunk + k].instance;
			}
			DrawElementsWithCounters( surf, instances, numInstances, true );
			pc.c_shadowCasterDraws++;
		}

		if( pStage != NULL )
		{
			FinishStageTexturing( pStage, surf );
		}
		first = last;
	}

	for( int i = 0; i < 4; i++ )
	{
		glDisable( GL_CLIP_DISTANCE0_EXT + i );
	}
	currentSpace = NULL;
	SetFragmentParm( RENDERPARM_ALPHA_TEST, vec4_zero.ToFloatPtr() );
}
#else
void idRenderBackend::DrawTileCasters( int targetSize )
{
}
#endif

void idRenderBackend::DrawShadowMapCasters( const drawSurf_t* drawSurfs, const viewLight_t* vLight, int side,
		const idRenderMatrix& lightViewRenderMatrix, const idRenderMatrix& lightProjectionRenderMatrix, int casterFilter,
		const idList<uint32>* cachedCasters, const shadowTile_t* tile )
{
	// the front end flags the point light sides a caster can't reach
	const int culledSideBit = ( vLight->pointLight && !vLight->parallel && side >= 0 ) ? ( 1 << side ) : 0;
#if defined(ANDROID) && !defined(USE_VULKAN)
	// the casters DrawTileCasters can draw are kept for it, with this side's MVP and tile
	const bool tileCasters = ( tile != NULL ) && R_TileCastersOn();
#endif

	// the shadow cache holds the static casters (drawSurf_t::shadowCacheId), the frame atlas the dynamic ones on top,
	// with the static ones the cache entry doesn't have yet
	auto casterPasses = [casterFilter, cachedCasters]( const drawSurf_t * surf ) -> bool
	{
		if( casterFilter == SHADOW_CASTERS_STATIC )
		{
			return surf->shadowCacheId != 0;
		}
		if( casterFilter == SHADOW_CASTERS_DYNAMIC )
		{
			return surf->shadowCacheId == 0 || ( cachedCasters != NULL && !R_SortedContains( *cachedCasters, surf->shadowCacheId ) );
		}
		return true;
	};

	// process the chain of shadows with the current rendering state
	currentSpace = NULL;

	pc.c_shadowMapSides++;

#if defined(ANDROID) && !defined(USE_VULKAN)
	// the opaque world casters of this side with one call, in the identity transform of the world areas
	const worldMergeCasters_t* mergedCasters = R_FindWorldMergeCasters( vLight );
	const int mergedSide = ( side < 0 ) ? 0 : side;

	// the merged block holds whole sets of casters: drawn when the filter wants any of them, else the
	// filter picks the merged casters one by one below
	bool mergedHandled = false;
	if( mergedCasters != NULL )
	{
		if( casterFilter == SHADOW_CASTERS_ALL )
		{
			mergedHandled = true;
		}
		else if( casterFilter == SHADOW_CASTERS_STATIC )
		{
			mergedHandled = mergedCasters->allStatic;
		}
		else
		{
			// drawing cached casters again only rewrites their depth
			mergedHandled = !mergedCasters->allStatic;
			for( const drawSurf_t* scan = drawSurfs; scan != NULL && !mergedHandled; scan = scan->nextOnLight )
			{
				mergedHandled = ( scan->mergedGroup == WORLD_MERGE_SHADOW_CASTER && casterPasses( scan ) );
			}
		}
	}
	if( mergedHandled && mergedSide < 6 && mergedCasters->numIndexes[mergedSide] > 0 )
	{
		idRenderMatrix clipMVP;
		idRenderMatrix::Multiply( lightProjectionRenderMatrix, lightViewRenderMatrix, clipMVP );
		if( !vLight->parallel && side < 0 )
		{
			// from OpenGL view space to OpenGL NDC ( -1 : 1 in XYZ )
			idRenderMatrix MVP;
			idRenderMatrix::Multiply( renderMatrix_windowSpaceToClipSpace, clipMVP, MVP );
			RB_SetMVP( MVP );
		}
		else
		{
			RB_SetMVP( clipMVP );
		}
		
		renderProgManager.BindShader_Depth();
		DrawWorldMergeRange( mergedCasters->firstIndex[mergedSide], mergedCasters->numIndexes[mergedSide] );
		pc.c_shadowCasterDraws++;
	}

	int numShadowDrawSurfs = 0;
	for( const drawSurf_t* scan = drawSurfs; scan != NULL; scan = scan->nextOnLight )
	{
		if( !( scan->shadowMapCulledSides & culledSideBit ) && !( mergedHandled && scan->mergedGroup == WORLD_MERGE_SHADOW_CASTER ) && casterPasses( scan ) )
		{
			++numShadowDrawSurfs;
		}
	}
	if( numShadowDrawSurfs == 0 )
	{
		return;
	}
	const drawSurf_t** shadowDrawSurfs = (const drawSurf_t**)_alloca( numShadowDrawSurfs * sizeof( const drawSurf_t* ) );
	bool* gpuShadowConsumed = (bool*)_alloca( numShadowDrawSurfs * sizeof( bool ) );
	int shadowArrayIndex = 0;
	for( const drawSurf_t* scan = drawSurfs; scan != NULL; scan = scan->nextOnLight )
	{
		if( !( scan->shadowMapCulledSides & culledSideBit ) && !( mergedHandled && scan->mergedGroup == WORLD_MERGE_SHADOW_CASTER ) && casterPasses( scan ) )
		{
			shadowDrawSurfs[shadowArrayIndex++] = scan;
		}
	}
	memset( gpuShadowConsumed, 0, numShadowDrawSurfs * sizeof( bool ) );
	int* gpuShadowChains = (int*)_alloca( numShadowDrawSurfs * sizeof( int ) );
	R_BuildGPUInstanceChains( shadowDrawSurfs, numShadowDrawSurfs, gpuShadowChains, false );
	int gpuShadowBatchCount = 0;
	int gpuShadowDrawCallsSaved = 0;
	for( int shadowIndex = 0; shadowIndex < numShadowDrawSurfs; ++shadowIndex )
	{
		if( gpuShadowConsumed[shadowIndex] )
		{
			continue;
		}
		const drawSurf_t* drawSurf = shadowDrawSurfs[shadowIndex];
#else
	for( const drawSurf_t* drawSurf = drawSurfs; drawSurf != NULL; drawSurf = drawSurf->nextOnLight )
	{
		if( ( drawSurf->shadowMapCulledSides & culledSideBit ) || !casterPasses( drawSurf ) )
		{
			continue;
		}
#endif

#if 1
		// make sure the shadow occluder geometry is done
		if( drawSurf->shadowVolumeState != SHADOWVOLUME_DONE )
		{
			assert( drawSurf->shadowVolumeState == SHADOWVOLUME_UNFINISHED || drawSurf->shadowVolumeState == SHADOWVOLUME_DONE );

			uint64 start = Sys_Microseconds();
			while( drawSurf->shadowVolumeState == SHADOWVOLUME_UNFINISHED )
			{
				Sys_Yield();
			}
			uint64 end = Sys_Microseconds();

			pc.shadowMicroSec += end - start;
		}
#endif

		if( drawSurf->numIndexes == 0 )
		{
			continue;	// a job may have created an empty shadow geometry
		}

#if defined(ANDROID) && !defined(USE_VULKAN)
		if( tileCasters && R_TileCasterDrawable( drawSurf ) )
		{
			// kept for DrawTileCasters, what the stages below would draw: every alpha tested stage that is on
			// (one with no alpha left draws nothing), else the opaque depth
			const idMaterial* shader = drawSurf->material;
			bool alphaTested = false;
			if( shader->Coverage() == MC_PERFORATED )
			{
				const float* regs = drawSurf->shaderRegisters;
				for( int stage = 0; stage < shader->GetNumStages(); stage++ )
				{
					const shaderStage_t* pStage = shader->GetStage( stage );
					if( !pStage->hasAlphaTest || regs[ pStage->conditionRegister ] == 0 )
					{
						continue;
					}
					alphaTested = true;
					if( regs[ pStage->color.registers[3] ] <= 0.0f )
					{
						continue;
					}
					R_AddTileCaster( drawSurf, stage, lightViewRenderMatrix, lightProjectionRenderMatrix, vLight, side, *tile );
				}
			}
			if( !alphaTested )
			{
				R_AddTileCaster( drawSurf, -1, lightViewRenderMatrix, lightProjectionRenderMatrix, vLight, side, *tile );
			}
			continue;
		}

		gpuInstanceData_t gpuShadowInstances[MAX_GPU_INSTANCES_PER_DRAW];
		const gpuInstanceData_t* gpuShadowInstanceData = NULL;
		int gpuShadowInstanceCount = 1;
		{
			gpuShadowInstanceCount = R_BuildShadowGPUInstanceBatch( shadowDrawSurfs, numShadowDrawSurfs,
					shadowIndex, viewDef->renderView.vieworg, gpuShadowConsumed, gpuShadowChains, gpuShadowInstances,
					lightViewRenderMatrix, lightProjectionRenderMatrix, vLight, side );
			if( gpuShadowInstanceCount > 1 )
			{
				gpuShadowInstanceData = gpuShadowInstances;
				++gpuShadowBatchCount;
			}
		}
#endif
		
		if( drawSurf->space != currentSpace )
		{
			idRenderMatrix modelRenderMatrix;
			idRenderMatrix::Transpose( *( idRenderMatrix* )drawSurf->space->modelMatrix, modelRenderMatrix );
			
			idRenderMatrix modelToLightRenderMatrix;
			idRenderMatrix::Multiply( lightViewRenderMatrix, modelRenderMatrix, modelToLightRenderMatrix );
			
			idRenderMatrix clipMVP;
			idRenderMatrix::Multiply( lightProjectionRenderMatrix, modelToLightRenderMatrix, clipMVP );
			
			if( vLight->parallel )
			{
				idRenderMatrix MVP;
				idRenderMatrix::Multiply( renderMatrix_clipSpaceToWindowSpace, clipMVP, MVP );
				
				RB_SetMVP( clipMVP );
			}
			else if( side < 0 )
			{
				// from OpenGL view space to OpenGL NDC ( -1 : 1 in XYZ )
				idRenderMatrix MVP;
				idRenderMatrix::Multiply( renderMatrix_windowSpaceToClipSpace, clipMVP, MVP );
				
				RB_SetMVP( MVP );
			}
			else
			{
				RB_SetMVP( clipMVP );
			}
			
			// set the local light position to allow the vertex program to project the shadow volume end cap to infinity
			/*
			idVec4 localLight( 0.0f );
			R_GlobalPointToLocal( drawSurf->space->modelMatrix, vLight->globalLightOrigin, localLight.ToVec3() );
			SetVertexParm( RENDERPARM_LOCALLIGHTORIGIN, localLight.ToFloatPtr() );
			*/
			
			currentSpace = drawSurf->space;
		}
		
		bool didDraw = false;
		
		const idMaterial* shader = drawSurf->material;
		
		// get the expressions for conditionals / color / texcoords
		const float* regs = drawSurf->shaderRegisters;
		idVec4 color( 0, 0, 0, 1 );
		
		uint64 surfGLState = 0;
		
		// set polygon offset if necessary
		if( shader && shader->TestMaterialFlag( MF_POLYGONOFFSET ) )
		{
			surfGLState |= GLS_POLYGON_OFFSET;
			GL_PolygonOffset( r_offsetFactor.GetFloat(), r_offsetUnits.GetFloat() * shader->GetPolygonOffset() );
		}
		
#if 1
		if( shader && shader->Coverage() == MC_PERFORATED )
		{
			// perforated surfaces may have multiple alpha tested stages
			for( int stage = 0; stage < shader->GetNumStages(); stage++ )
			{
				const shaderStage_t* pStage = shader->GetStage( stage );
				
				if( !pStage->hasAlphaTest )
				{
					continue;
				}
				
				// check the stage enable condition
				if( regs[ pStage->conditionRegister ] == 0 )
				{
					continue;
				}
				
				// if we at least tried to draw an alpha tested stage,
				// we won't draw the opaque surface
				didDraw = true;
				
				// set the alpha modulate
				color[3] = regs[ pStage->color.registers[3] ];
				
				// skip the entire stage if alpha would be black
				if( color[3] <= 0.0f )
				{
					continue;
				}
				
				uint64 stageGLState = surfGLState;
				
				// set privatePolygonOffset if necessary
				if( pStage->privatePolygonOffset )
				{
					GL_PolygonOffset( r_offsetFactor.GetFloat(), r_offsetUnits.GetFloat() * pStage->privatePolygonOffset );
					stageGLState |= GLS_POLYGON_OFFSET;
				}
				
				GL_Color( color );
				
				GL_State( stageGLState );
				idVec4 alphaTestValue( regs[ pStage->alphaTestRegister ] );
				SetFragmentParm( RENDERPARM_ALPHA_TEST, alphaTestValue.ToFloatPtr() );
				
				// the alpha test variants: the plain texture_color programs have no discard on GLES
				if( drawSurf->jointCache )
				{
					renderProgManager.BindShader_TextureVertexColorSkinnedAlphaTest();
				}
				else
				{
#if defined(ANDROID) && !defined(USE_VULKAN)
					if( gpuShadowInstanceCount > 1 )
					{
						renderProgManager.BindShader_TextureVertexColorInstancedAlphaTest();
					}
					else
#endif
					{
						renderProgManager.BindShader_TextureVertexColorAlphaTest();
					}
				}
				
				RB_SetVertexColorParms( SVC_IGNORE );
				
				// bind the texture
				GL_SelectTexture( 0 );
				pStage->texture.image->Bind();
				
				// set texture matrix and texGens
				PrepareStageTexturing( pStage, drawSurf );
				
				// must render with less-equal for Z-Cull to work properly
				assert( ( GL_GetCurrentState() & GLS_DEPTHFUNC_BITS ) == GLS_DEPTHFUNC_LESS );
				
				// draw it
#if defined(ANDROID) && !defined(USE_VULKAN)
				DrawElementsWithCounters( drawSurf, gpuShadowInstanceData, gpuShadowInstanceCount );
				if( gpuShadowInstanceCount > 1 )
				{
					gpuShadowDrawCallsSaved += gpuShadowInstanceCount - 1;
				}
#else
				DrawElementsWithCounters( drawSurf );
#endif
				pc.c_shadowCasterDraws++;
				
				// clean up
				FinishStageTexturing( pStage, drawSurf );
				
				// unset privatePolygonOffset if necessary
				if( pStage->privatePolygonOffset )
				{
					GL_PolygonOffset( r_offsetFactor.GetFloat(), r_offsetUnits.GetFloat() * shader->GetPolygonOffset() );
				}
			}
		}
#endif
		
		if( !didDraw )
		{
			if( drawSurf->jointCache )
			{
				renderProgManager.BindShader_DepthSkinned();
			}
			else
			{
#if defined(ANDROID) && !defined(USE_VULKAN)
				if( gpuShadowInstanceCount > 1 )
				{
					renderProgManager.BindShader_DepthInstanced();
				}
				else
#endif
				{
					renderProgManager.BindShader_Depth();
				}
			}
			
#if defined(ANDROID) && !defined(USE_VULKAN)
			DrawElementsWithCounters( drawSurf, gpuShadowInstanceData, gpuShadowInstanceCount );
			if( gpuShadowInstanceCount > 1 )
			{
				gpuShadowDrawCallsSaved += gpuShadowInstanceCount - 1;
			}
#else
			DrawElementsWithCounters( drawSurf );
#endif
			pc.c_shadowCasterDraws++;
		}
	}

#if defined(ANDROID) && !defined(USE_VULKAN)
	if( r_gpuInstancingDebug.GetBool() && gpuShadowBatchCount > 0 )
	{
		idLib::Printf( "GPU instancing shadow-map pass (side %d): %d batches, %d draw calls saved\n",
				side, gpuShadowBatchCount, gpuShadowDrawCallsSaved );
	}
#endif
}

/*
=====================
idRenderBackend::ShadowMapPass

Renders one side into the per resolution shadow map array right before the
light's interactions. Only used for lights that didn't get a place in the
shadow atlas, every call interrupts the main render pass on tile based GPUs.
=====================
*/
void idRenderBackend::ShadowMapPass( const drawSurf_t* drawSurfs, const viewLight_t* vLight, int side, bool restoreFramebuffer )
{
	if( r_skipShadows.GetBool() )
	{
		return;
	}

	if( drawSurfs == NULL )
	{
		return;
	}

	RENDERLOG_PRINTF( "---------- RB_ShadowMapPass( side = %i ) ----------\n", side );

	BeginShadowMapSide();

	idRenderMatrix lightProjectionRenderMatrix;
	idRenderMatrix lightViewRenderMatrix;
	SetupShadowMapMatrices( vLight, side, lightViewRenderMatrix, lightProjectionRenderMatrix );

	// FIXME
#if !defined(USE_VULKAN)
	// the array of the light's resolution gets its storage the first time a light needs it
	if( !Framebuffer::EnsureShadowMapTargets( vLight->shadowLOD ) )
	{
		return;
	}
	drawCategory = DRAW_CATEGORY_SHADOW;
	globalFramebuffers.shadowFBO[vLight->shadowLOD]->Bind();

	if( side < 0 )
	{
		globalFramebuffers.shadowFBO[vLight->shadowLOD]->AttachImageDepthLayer( globalImages->shadowImage[vLight->shadowLOD], 0 );
	}
	else
	{
		globalFramebuffers.shadowFBO[vLight->shadowLOD]->AttachImageDepthLayer( globalImages->shadowImage[vLight->shadowLOD], side );
	}

	globalFramebuffers.shadowFBO[vLight->shadowLOD]->Check();

	GL_ViewportAndScissor( 0, 0, shadowMapResolutions[vLight->shadowLOD], shadowMapResolutions[vLight->shadowLOD] );


	glClear( GL_DEPTH_BUFFER_BIT );
#endif

	DrawShadowMapCasters( drawSurfs, vLight, side, lightViewRenderMatrix, lightProjectionRenderMatrix );
#if !defined(USE_VULKAN)
	drawCategory = DRAW_CATEGORY_LIGHTING;
#endif

	// Restore the main target only when requested. For cubemap/directional shadow
	// sets, the caller keeps the shadow FBO active across all faces/splits and
	// restores the main target once after the final pass.
	if( restoreFramebuffer )
	{
		if( UseSceneFramebuffer() /*&& !viewDef->is2Dgui*/ )
		{
			globalFramebuffers.hdrFBO->Bind();
		}
		else
		{
			Framebuffer::Unbind();
		}
	}
	renderProgManager.Unbind();

	GL_State( GLS_DEFAULT );

	SetFragmentParm( RENDERPARM_ALPHA_TEST, vec4_zero.ToFloatPtr() );
}

#if !defined( USE_VULKAN )

/*
==============================================================================================

SHADOW ATLAS

A tile based GPU keeps the color, depth and stencil of the render pass in tile
memory and writes them out only when the render pass ends. Rendering a light's
shadow maps right before its interactions ends the main render pass for every
shadowed light: the whole frame is written to memory, the shadow map rendered
and the frame read back again.

Instead, the shadow maps of all lights of all views of a frame are rendered
first, into one depth atlas, in one render pass. Every side of every light is a
square tile of the light's shadowMapResolutions size. The interaction shaders
need no change: the atlas is a 2D array with a single layer, so the layer they
pick from the side index is clamped to it, and each side's matrix already maps
into that side's tile.

Lights the atlas has no room for go to its next page (MAX_SHADOW_ATLAS_PAGES, each a
target of its own drawn before the frame too). On the last page the least important lights'
tiles go down to SHADOW_ATLAS_MIN_TILE, not only to half of their LOD's: a smaller shadow map
of a far light costs nothing next to the per light shadow maps, which end the main render pass
in the middle of the view and load the whole scene back, for every light. Only a light that has
no room even alone on a page, or the ones after the last page, keep them.

==============================================================================================
*/

idCVar r_shadowAtlasSize( "r_shadowAtlasSize", "2048", CVAR_RENDERER | CVAR_INTEGER, "size of the atlas the shadow maps of all lights are rendered into before the views, so they don't interrupt the main render pass of tile based GPUs; 0 renders every light's shadow maps right before its interactions", 0, 8192 );

// guard texels around every side, the PCF taps of one side never reach the next tile
static const int SHADOW_ATLAS_TILE_BORDER = 4;

// tiles are allocated in Morton order, which packs squares of descending power of two sizes without gaps
static int R_MortonCompactBits( int v )
{
	v &= 0x55555555;
	v = ( v ^ ( v >> 1 ) ) & 0x33333333;
	v = ( v ^ ( v >> 2 ) ) & 0x0f0f0f0f;
	v = ( v ^ ( v >> 4 ) ) & 0x00ff00ff;
	v = ( v ^ ( v >> 8 ) ) & 0x0000ffff;
	return v;
}

/*
=====================
idRenderBackend::FindShadowAtlasLight
=====================
*/
const idRenderBackend::shadowAtlasLight_t* idRenderBackend::FindShadowAtlasLight( const viewLight_t* vLight ) const
{
	for( int i = 0; i < numShadowAtlasLights; i++ )
	{
		if( shadowAtlasLights[i].vLight == vLight )
		{
			return &shadowAtlasLights[i];
		}
	}
	return NULL;
}

#if defined(ANDROID)
// 4096: an entry keeps all six sides of a point light at its LOD size, 512 for a light that fills the screen
// (shadowMapResolutions): 2048 held two such lights, the others drew their static casters every frame again (stand:
// 62 caster draws a frame against 16 with 4096). 32 MB with 16 bit depth
idCVar r_shadowCacheSize( "r_shadowCacheSize", "4096", CVAR_RENDERER | CVAR_ARCHIVE | CVAR_INTEGER, "GLES: size of the depth atlas that keeps the shadow maps of the static casters of stationary lights between frames: a light without moving casters renders no shadow map at all, one with moving casters copies its cached depth and draws only those. 0 renders all casters every frame", 0, 8192 );
idCVar r_showShadowCache( "r_showShadowCache", "0", CVAR_RENDERER | CVAR_BOOL, "print every frame what the shadow cache and the shadow atlas did" );
idCVar r_shadowMapReceiverSides( "r_shadowMapReceiverSides", "1", CVAR_RENDERER | CVAR_BOOL, "a point light draws only the sides of its frame shadow map a visible lit surface is in: no pixel reads the others (its shadow cache entry keeps all of them)" );
idCVar r_shadowCacheRebuildFrames( "r_shadowCacheRebuildFrames", "30", CVAR_RENDERER | CVAR_INTEGER, "frames in a row a light draws static casters its shadow cache entry misses on top of it, before the entry is drawn again with them", 0, 10000 );
idCVar r_shadowCacheScratch( "r_shadowCacheScratch", "1", CVAR_RENDERER | CVAR_BOOL, "GLES: the shadow cache's entries that are drawn again go into a scratch atlas cleared whole and are copied into the cache (glCopyImageSubData); 0: drawn in a render pass over the cache, which loads the whole cache into the tiles" );
// the scratch atlas: what the sides drawn again in a frame need, at most this (a 1024 tile on its own above it)
static const int SHADOW_CACHE_SCRATCH_MAX = 2048;

/*
==============================================================================================

SHADOW CACHE

The static casters of a light are drawn once into tiles of a persistent depth atlas, the cache
(r_shadowCacheSize). A caster is static when the front end found it through a static interaction
(drawSurf_t::shadowCacheId): such an interaction only exists while neither the entity nor the
light changed since the level was loaded, and freeing it, or changing the light, gives the light
a new shadowCacheGeneration (see idInteraction::FreeSurfaces, UpdateLightDef). An entry of the
cache belongs to one generation, so a moved light, a moved, removed or added static caster can
never be shadowed by an old entry.

Every frame, for every shadowed light:
- the casters the view needs are not all in its entry (the camera moved and a caster now casts
  into the view): the entry is drawn again with the casters of this frame
- no dynamic casters: the light reads its cache tiles directly, nothing is rendered
- dynamic casters: its frame atlas tiles get the cached depth copied in (one quad per side,
  gl_FragDepth from the cache) and only the dynamic casters drawn on top

A moving character only makes the lights it is near render it, the static world of those lights
comes from the cache; lights it doesn't reach aren't touched. Parallel lights follow the camera
with their cascades and are never cached.

An entry drawn again is drawn into the scratch atlas (_shadowCacheScratch, cleared whole) and copied
into its blocks of the cache with glCopyImageSubData: a render pass over the cache itself would load
the whole cache into the tiles of a tile based GPU to keep the other entries, and write it all out
again, for the few tiles drawn (r_shadowCacheScratch 0 does that).

The tiles are allocated with a buddy allocator of power of two squares, the least recently used
entries make room. An entry used by a view of this frame is never evicted or rebuilt in the same
frame, a second view with other casters renders that light the uncached way.

==============================================================================================
*/

/*
=====================
idRenderBackend::ShadowCacheReset

Drops every entry, the cache is size texels big now (0 = no cache)
=====================
*/
void idRenderBackend::ShadowCacheReset( int size )
{
	// heap lists: nothing here may run a destructor at exit(), Shutdown deletes them
	for( int i = 0; i < MAX_SHADOW_CACHE_ENTRIES; i++ )
	{
		if( shadowCacheEntries[i].casters == NULL )
		{
			shadowCacheEntries[i].casters = new idList<uint32>();
		}
		shadowCacheEntries[i].generation = 0;
		shadowCacheEntries[i].missingFrames = 0;
		shadowCacheEntries[i].drawn = false;
		shadowCacheEntries[i].casters->Clear();
	}
	for( int level = 0; level < MAX_SHADOW_CACHE_LEVELS; level++ )
	{
		if( shadowCacheFreeBlocks[level] == NULL )
		{
			shadowCacheFreeBlocks[level] = new idList<int>();
		}
		( *shadowCacheFreeBlocks[level] ).Clear();
	}
	shadowCacheSize = size;
	if( size > 0 )
	{
		( *shadowCacheFreeBlocks[0] ).Append( 0 );
	}
}

int idRenderBackend::ShadowCacheAllocBlock( int level, int& x, int& y )
{
	int from = level;
	while( from >= 0 && ( *shadowCacheFreeBlocks[from] ).Num() == 0 )
	{
		from--;
	}
	if( from < 0 )
	{
		return false;
	}

	const int packed = ( *shadowCacheFreeBlocks[from] )[( *shadowCacheFreeBlocks[from] ).Num() - 1];
	( *shadowCacheFreeBlocks[from] ).RemoveIndex( ( *shadowCacheFreeBlocks[from] ).Num() - 1 );
	x = packed >> 16;
	y = packed & 0xffff;

	// split down to the level, the three other quarters are free
	while( from < level )
	{
		from++;
		const int half = shadowCacheSize >> from;
		( *shadowCacheFreeBlocks[from] ).Append( ( ( x + half ) << 16 ) | y );
		( *shadowCacheFreeBlocks[from] ).Append( ( x << 16 ) | ( y + half ) );
		( *shadowCacheFreeBlocks[from] ).Append( ( ( x + half ) << 16 ) | ( y + half ) );
	}
	return true;
}

void idRenderBackend::ShadowCacheFreeBlock( int level, int x, int y )
{
	// merge with the three free buddies into the parent
	while( level > 0 )
	{
		const int size = shadowCacheSize >> level;
		const int parentX = ( x / ( size * 2 ) ) * ( size * 2 );
		const int parentY = ( y / ( size * 2 ) ) * ( size * 2 );
		int buddies[3];
		int numBuddies = 0;
		for( int i = 0; i < 4; i++ )
		{
			const int bx = parentX + ( i & 1 ) * size;
			const int by = parentY + ( i >> 1 ) * size;
			if( bx == x && by == y )
			{
				continue;
			}
			if( ( *shadowCacheFreeBlocks[level] ).FindIndex( ( bx << 16 ) | by ) == -1 )
			{
				break;
			}
			buddies[numBuddies++] = ( bx << 16 ) | by;
		}
		if( numBuddies != 3 )
		{
			break;
		}
		for( int i = 0; i < 3; i++ )
		{
			( *shadowCacheFreeBlocks[level] ).Remove( buddies[i] );
		}
		x = parentX;
		y = parentY;
		level--;
	}
	( *shadowCacheFreeBlocks[level] ).Append( ( x << 16 ) | y );
}

void idRenderBackend::ShadowCacheFreeEntry( shadowCacheEntry_t& entry )
{
	if( entry.generation == 0 )
	{
		return;
	}
	for( int side = 0; side < entry.numSides; side++ )
	{
		ShadowCacheFreeBlock( entry.level, entry.blockX[side], entry.blockY[side] );
	}
	entry.generation = 0;
	entry.drawn = false;
	entry.casters->Clear();
}

idRenderBackend::shadowCacheEntry_t* idRenderBackend::ShadowCacheFind( int generation )
{
	for( int i = 0; i < MAX_SHADOW_CACHE_ENTRIES; i++ )
	{
		if( shadowCacheEntries[i].generation == generation )
		{
			return &shadowCacheEntries[i];
		}
	}
	return NULL;
}

/*
=====================
idRenderBackend::ShadowCacheAlloc

Tiles for a light, the least recently used entries of earlier frames make room. NULL when even
that isn't enough.
=====================
*/
idRenderBackend::shadowCacheEntry_t* idRenderBackend::ShadowCacheAlloc( int generation, int tileSize, int numSides )
{
	if( shadowCacheSize <= 0 || tileSize > shadowCacheSize || tileSize <= 0 )
	{
		return NULL;
	}
	int level = 0;
	while( ( shadowCacheSize >> level ) > tileSize && level < MAX_SHADOW_CACHE_LEVELS - 1 )
	{
		level++;
	}
	if( ( shadowCacheSize >> level ) != tileSize )
	{
		return NULL;
	}

	// Not an entry of this frame or the one before: the lights of a view that the cache cannot hold all would
	// evict each other every frame, each drawing its static casters into the cache again every frame (more work
	// than not caching them). The lights left out render all their casters in the frame atlas.
	auto evictOne = [this]() -> bool
	{
		shadowCacheEntry_t* oldest = NULL;
		for( int i = 0; i < MAX_SHADOW_CACHE_ENTRIES; i++ )
		{
			shadowCacheEntry_t& entry = shadowCacheEntries[i];
			if( entry.generation != 0 && entry.lastUsedFrame + 1 < shadowCacheFrame && ( oldest == NULL || entry.lastUsedFrame < oldest->lastUsedFrame ) )
			{
				oldest = &entry;
			}
		}
		if( oldest == NULL )
		{
			return false;
		}
		ShadowCacheFreeEntry( *oldest );
		return true;
	};

	// a free slot
	shadowCacheEntry_t* entry = NULL;
	while( entry == NULL )
	{
		for( int i = 0; i < MAX_SHADOW_CACHE_ENTRIES && entry == NULL; i++ )
		{
			if( shadowCacheEntries[i].generation == 0 )
			{
				entry = &shadowCacheEntries[i];
			}
		}
		if( entry == NULL && !evictOne() )
		{
			return NULL;
		}
	}

	// the tiles of all sides
	for( ;; )
	{
		int allocated = 0;
		for( ; allocated < numSides; allocated++ )
		{
			if( !ShadowCacheAllocBlock( level, entry->blockX[allocated], entry->blockY[allocated] ) )
			{
				break;
			}
		}
		if( allocated == numSides )
		{
			break;
		}
		for( int i = 0; i < allocated; i++ )
		{
			ShadowCacheFreeBlock( level, entry->blockX[i], entry->blockY[i] );
		}
		if( !evictOne() )
		{
			return NULL;
		}
	}

	entry->generation = generation;
	entry->tileSize = tileSize;
	entry->numSides = numSides;
	entry->level = level;
	entry->lastUsedFrame = shadowCacheFrame;
	entry->missingFrames = 0;
	entry->drawn = false;
	entry->casters->Clear();
	return entry;
}

/*
=====================
idRenderBackend::DrawShadowCacheCopy

The cached depth of one side into the frame atlas tile, before its dynamic casters. A tile smaller
than the entry's (the frame atlas took it a step below the light's LOD) reads the entry scaled:
the cache texel at the centre of each of its texels.
=====================
*/
void idRenderBackend::DrawShadowCacheCopy( int cacheX, int cacheY, int cacheSize, int frameX, int frameY, int size )
{
	if( shadowCacheSampler == 0 )
	{
		GLuint sampler = 0;
		glGenSamplers( 1, &sampler );
		glSamplerParameteri( sampler, GL_TEXTURE_MIN_FILTER, GL_NEAREST );
		glSamplerParameteri( sampler, GL_TEXTURE_MAG_FILTER, GL_NEAREST );
		glSamplerParameteri( sampler, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE );
		glSamplerParameteri( sampler, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE );
		glSamplerParameteri( sampler, GL_TEXTURE_COMPARE_MODE, GL_NONE );
		shadowCacheSampler = sampler;
	}

	GL_ViewportAndScissor( frameX, frameY, size, size );

	// depth writes with the test off: the copy is the first thing in the tile
	GL_State( GLS_DEPTHFUNC_ALWAYS | GLS_CULL_TWOSIDED );
	renderProgManager.BindShader_ShadowCacheCopy();

	const float scale = size > 0 && cacheSize > size ? ( float )cacheSize / ( float )size : 1.0f;
	const float offset[4] = { ( float )cacheX - ( float )frameX * scale, ( float )cacheY - ( float )frameY * scale, scale, 0.0f };
	SetFragmentParm( RENDERPARM_USER0, offset );

	// a plain fetch of the depth: the sampler object overrides the compare mode of the texture
	GL_SelectTexture( 0 );
	globalImages->shadowCacheImage->Bind();
	glBindSampler( 0, shadowCacheSampler );

	DrawElementsWithCounters( &unitSquareSurface );

	glBindSampler( 0, 0 );
	pc.c_shadowCacheCopies++;
}

/*
=====================
idRenderBackend::DrawShadowCacheCopies

The cache copies of a frame atlas pass, before any caster: one instanced draw of a quad a frame tile,
each reading its cache entry as DrawShadowCacheCopy does; one by one without the instanced program.
=====================
*/
void idRenderBackend::DrawShadowCacheCopies( const shadowCacheCopy_t* copies, int numCopies, int atlasSize )
{
	if( numCopies <= 0 )
	{
		return;
	}
	if( numCopies == 1 || !renderProgManager.ShadowCacheCopyInstancedShaderReady() )
	{
		for( int i = 0; i < numCopies; i++ )
		{
			const shadowCacheCopy_t& copy = copies[i];
			DrawShadowCacheCopy( copy.cacheX, copy.cacheY, copy.cacheSize, copy.frameX, copy.frameY, copy.size );
		}
		return;
	}
	if( shadowCacheSampler == 0 )
	{
		GLuint sampler = 0;
		glGenSamplers( 1, &sampler );
		glSamplerParameteri( sampler, GL_TEXTURE_MIN_FILTER, GL_NEAREST );
		glSamplerParameteri( sampler, GL_TEXTURE_MAG_FILTER, GL_NEAREST );
		glSamplerParameteri( sampler, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE );
		glSamplerParameteri( sampler, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE );
		glSamplerParameteri( sampler, GL_TEXTURE_COMPARE_MODE, GL_NONE );
		shadowCacheSampler = sampler;
	}

	GL_ViewportAndScissor( 0, 0, atlasSize, atlasSize );
	GL_State( GLS_DEPTHFUNC_ALWAYS | GLS_CULL_TWOSIDED );
	renderProgManager.BindShader_ShadowCacheCopyInstanced();
	GL_SelectTexture( 0 );
	globalImages->shadowCacheImage->Bind();
	glBindSampler( 0, shadowCacheSampler );

	static gpuInstanceData_t instances[MAX_GPU_INSTANCES_PER_DRAW];
	const float target = ( float )atlasSize;
	for( int first = 0; first < numCopies; first += MAX_GPU_INSTANCES_PER_DRAW )
	{
		const int count = Min( MAX_GPU_INSTANCES_PER_DRAW, numCopies - first );
		for( int k = 0; k < count; k++ )
		{
			const shadowCacheCopy_t& copy = copies[first + k];
			gpuInstanceData_t& instance = instances[k];
			memset( &instance, 0, sizeof( instance ) );
			// the frame tile in the target's clip space
			instance.mvp[0] = 2.0f * copy.frameX / target - 1.0f;
			instance.mvp[1] = 2.0f * copy.frameY / target - 1.0f;
			instance.mvp[2] = 2.0f * ( copy.frameX + copy.size ) / target - 1.0f;
			instance.mvp[3] = 2.0f * ( copy.frameY + copy.size ) / target - 1.0f;
			// DrawShadowCacheCopy's rpUser0
			const float scale = copy.size > 0 && copy.cacheSize > copy.size ? ( float )copy.cacheSize / ( float )copy.size : 1.0f;
			instance.mvp[4] = ( float )copy.cacheX - ( float )copy.frameX * scale;
			instance.mvp[5] = ( float )copy.cacheY - ( float )copy.frameY * scale;
			instance.mvp[6] = scale;
		}
		DrawInstancedQuads( instances, count );
		pc.c_shadowCacheCopies += count;
	}

	glBindSampler( 0, 0 );
}
#endif // ANDROID

/*
=====================
R_AtlasTileMatrix

World space -> 0..1 texture coordinates and depth of the inner part of a tile, before the divide by w
=====================
*/
static void R_AtlasTileMatrix( int side, const idRenderMatrix& lightViewRenderMatrix, const idRenderMatrix& lightProjectionRenderMatrix,
							   int innerX, int innerY, int innerSize, int atlasSize, idRenderMatrix& worldToShadow )
{
	idRenderMatrix lightViewProjection;
	idRenderMatrix::Multiply( lightProjectionRenderMatrix, lightViewRenderMatrix, lightViewProjection );

	idRenderMatrix worldToWindow;
	if( side < 0 )
	{
		// the base light projection of a projected light is 0..1 already
		worldToWindow = lightViewProjection;
	}
	else
	{
		idRenderMatrix::Multiply( renderMatrix_clipSpaceToWindowSpace, lightViewProjection, worldToWindow );
	}

	const float tileScale = ( float )innerSize / ( float )atlasSize;
	const idRenderMatrix tileMatrix(
		tileScale, 0.0f, 0.0f, ( float )innerX / ( float )atlasSize,
		0.0f, tileScale, 0.0f, ( float )innerY / ( float )atlasSize,
		0.0f, 0.0f, 1.0f, 0.0f,
		0.0f, 0.0f, 0.0f, 1.0f );
	idRenderMatrix::Multiply( tileMatrix, worldToWindow, worldToShadow );
}

// the frame atlas's pages: the first is _shadowAtlas, the others _shadowAtlas1.. (ShadowAtlasPass)
static idImage* R_ShadowAtlasPageImage( int page )
{
	return ( page <= 0 ) ? globalImages->shadowAtlasImage : globalImages->shadowAtlasPageImages[page - 1];
}

static Framebuffer* R_ShadowAtlasPageFBO( int page )
{
	return ( page <= 0 ) ? globalFramebuffers.shadowAtlasFBO : globalFramebuffers.shadowAtlasPageFBO[page - 1];
}

/*
=====================
idRenderBackend::ShadowAtlasPass

Runs before the first command of the frame, while nothing is bound that a
render pass switch would have to write out.

Admission: the lights are placed by priority (r_shadowedLightBudget's importance when it is on,
else the screen area). When their sides at the resolution of their LOD don't fit, the tiles of
the least important lights are halved, one step below their LOD at most, then the least important
lights move to the next page of the atlas at their full resolution and the halved tiles of the
others grow back into the room they left; each page is fitted the same way. A light left to its
per light shadow maps renders them in the middle of its view: that ends the view's render pass (the
whole target written out and loaded again on a tile based GPU) and, with MSAA through
EXT_multisampled_render_to_texture, ANGLE then loses the depth samples the EQUAL test of the
interactions after it needs (its render-to-texture renderbuffers are single sampled images,
RenderbufferVk). Only a light no page has room for even alone, or the ones after the last page,
keep them.
=====================
*/
void idRenderBackend::ShadowAtlasPass( const emptyCommand_t* cmds )
{
	numShadowAtlasLights = 0;
#if defined(ANDROID)
	shadowCacheFrame++;
#endif

	if( !r_useShadowMapping.GetBool() || r_skipShadows.GetBool() || r_skipInteractions.GetBool() || r_skipRender.GetBool() )
	{
		return;
	}

	// the debug single side mode leaves the other sides as they are, keep it on the per light path
	if( r_shadowMapSingleSide.GetInteger() != -1 )
	{
		return;
	}

	int atlasSize = r_shadowAtlasSize.GetInteger();
	if( glConfig.maxTextureSize > 0 )
	{
		atlasSize = Min( atlasSize, glConfig.maxTextureSize );
	}
	if( atlasSize < SHADOW_ATLAS_MIN_TILE )
	{
		return;
	}
	atlasSize = idMath::FloorPowerOfTwo( atlasSize );

	//-------------------------------------------------
	// gather the lights that DrawInteractions renders shadow maps for
	//-------------------------------------------------
	struct atlasRequest_t
	{
		const viewDef_t*	view;
		const viewLight_t*	vLight;
		int					lodSize;		// the side resolution of the light's LOD
		int					size;			// the side resolution of its frame atlas tiles, lodSize or smaller
		int					numSides;
		int					sideMask;		// the sides it gets frame atlas tiles for
		int					numTiles;		// as many as sideMask has bits
		float				priority;
		int					cacheEntry;		// shadowCacheEntries index, -1 = the light isn't cached
		bool				cacheDirect;	// no dynamic casters: sampled from the cache, no frame tiles
		bool				cacheRebuild;	// the cache entry is drawn this frame
		bool				cacheCopy;		// its frame atlas tiles start with a copy of the cache entry
		bool				placed;			// has frame atlas tiles
	};
	atlasRequest_t requests[MAX_SHADOW_ATLAS_LIGHTS];
	int numRequests = 0;
	const int minTileSize = SHADOW_ATLAS_MIN_TILE;

	for( const emptyCommand_t* cmd = cmds; cmd != NULL && numRequests < MAX_SHADOW_ATLAS_LIGHTS; cmd = ( const emptyCommand_t* )cmd->next )
	{
		if( cmd->commandId != RC_DRAW_VIEW_3D )
		{
			continue;
		}

		// DrawView skips views without surfaces, and guis don't have lights
		const viewDef_t* view = ( ( const drawSurfsCommand_t* )cmd )->viewDef;
		if( view == NULL || view->numDrawSurfs == 0 || view->viewEntitys == NULL )
		{
			continue;
		}

		const float viewArea = Max( 1.0f, ( float )view->viewport.GetWidth() * ( float )view->viewport.GetHeight() );
		for( const viewLight_t* vLight = view->viewLights; vLight != NULL && numRequests < MAX_SHADOW_ATLAS_LIGHTS; vLight = vLight->next )
		{
			if( vLight->lightShader->IsFogLight() || vLight->lightShader->IsBlendLight() )
			{
				continue;
			}
			if( vLight->localInteractions == NULL && vLight->globalInteractions == NULL && vLight->translucentInteractions == NULL )
			{
				continue;
			}
			// ambient lights are drawn without shadows
			if( vLight->globalShadows == NULL || vLight->lightShader->IsAmbientLight() )
			{
				continue;
			}

			atlasRequest_t& request = requests[numRequests++];
			request.view = view;
			request.vLight = vLight;
			request.lodSize = shadowMapResolutions[vLight->shadowLOD];
			request.size = request.lodSize;
			if( vLight->parallel )
			{
				request.numSides = Min( r_shadowMapSplits.GetInteger() + 1, 6 );
			}
			else if( vLight->pointLight )
			{
				request.numSides = 6;
			}
			else
			{
				request.numSides = 1;
			}
			// a point light's sides that no visible lit surface is in are never read: no tiles, nothing drawn
			request.sideMask = ( 1 << request.numSides ) - 1;
			if( vLight->pointLight && !vLight->parallel && vLight->shadowReceiverSides != 0 && r_shadowMapReceiverSides.GetBool() )
			{
				request.sideMask = vLight->shadowReceiverSides & request.sideMask;
			}
			request.numTiles = 0;
			for( int side = 0; side < request.numSides; side++ )
			{
				request.numTiles += ( request.sideMask >> side ) & 1;
			}
			// parallel lights have their own priority: the sun is placed first
			request.priority = vLight->parallel ? 1e30f : ( vLight->shadowPriority > 0.0f ? vLight->shadowPriority : ( float )vLight->scissorRect.GetArea() / viewArea );
			request.cacheEntry = -1;
			request.cacheDirect = false;
			request.cacheRebuild = false;
			request.cacheCopy = false;
			request.placed = false;
		}
	}
	pc.c_shadowedLights += numRequests;
	if( numRequests == 0 )
	{
		return;
	}

	renderLog.OpenBlock( "RB_ShadowAtlasPass" );

	//-------------------------------------------------
	// the shadow cache: which lights reuse their static casters
	//-------------------------------------------------
#if defined(ANDROID)
	int cacheSize = 0;
	if( r_shadowCacheSize.GetInteger() > 0 && renderProgManager.ShadowCacheCopyShaderReady() )
	{
		cacheSize = idMath::FloorPowerOfTwo( Min( r_shadowCacheSize.GetInteger(), glConfig.maxTextureSize > 0 ? glConfig.maxTextureSize : 2048 ) );
		cacheSize = ( cacheSize >= 256 ) ? cacheSize : 0;
	}
	// a new size, or the storage went (UpdateOptionalTargets frees it when idle): the entries are gone
	if( cacheSize != shadowCacheSize || ( shadowCacheSize > 0 && !globalImages->shadowCacheImage->IsLoaded() ) )
	{
		ShadowCacheReset( cacheSize );
	}

	bool anyCacheRebuild = false;
	if( cacheSize > 0 )
	{
		idList<uint32> staticCasters;
		for( int i = 0; i < numRequests; i++ )
		{
			atlasRequest_t& request = requests[i];
			const viewLight_t* vLight = request.vLight;
			if( vLight->parallel || request.lodSize > cacheSize )
			{
				continue;
			}

			staticCasters.SetNum( 0 );
			bool hasDynamic = false;
			for( const drawSurf_t* caster = vLight->globalShadows; caster != NULL; caster = caster->nextOnLight )
			{
				if( caster->shadowCacheId != 0 )
				{
					staticCasters.Append( caster->shadowCacheId );
				}
				else
				{
					hasDynamic = true;
				}
			}
			if( staticCasters.Num() == 0 )
			{
				// nothing to keep
				continue;
			}
			R_SortShadowCacheIds( staticCasters );

			// an entry is only read once its tiles were drawn, or when a view of this frame allocated it
			// (the update below draws it before anything reads it): tiles that were never drawn hold the
			// depth of whatever had them before, and an entry used every frame is never evicted
			shadowCacheEntry_t* entry = ShadowCacheFind( vLight->shadowCacheGeneration );
			const bool valid = ( entry != NULL && entry->tileSize == request.lodSize && entry->numSides == request.numSides
								 && ( entry->drawn || entry->lastUsedFrame == shadowCacheFrame ) );

			// static casters the entry doesn't hold yet (the camera moved, now they cast into the view):
			// drawn on top of the copy like dynamic ones, the entry is only drawn again when they stay
			bool missingStatic = false;
			for( int c = 0; c < staticCasters.Num() && valid && !missingStatic; c++ )
			{
				missingStatic = !R_SortedContains( *entry->casters, staticCasters[c] );
			}
			bool rebuild = !valid;
			if( valid )
			{
				entry->missingFrames = missingStatic ? entry->missingFrames + 1 : 0;
				rebuild = ( entry->missingFrames > r_shadowCacheRebuildFrames.GetInteger() );
			}

			if( rebuild && entry != NULL )
			{
				if( entry->lastUsedFrame == shadowCacheFrame )
				{
					// another view of this frame reads the entry: this one renders all of its casters
					continue;
				}
				ShadowCacheFreeEntry( *entry );
				pc.c_shadowCacheInvalidations++;
				entry = NULL;
			}
			if( entry == NULL )
			{
				entry = ShadowCacheAlloc( vLight->shadowCacheGeneration, request.lodSize, request.numSides );
				if( entry == NULL )
				{
					continue;
				}
				*entry->casters = staticCasters;
				entry->missingFrames = 0;
				missingStatic = false;
				request.cacheRebuild = true;
				anyCacheRebuild = true;
				pc.c_shadowCacheMisses++;
			}
			else if( !hasDynamic && !missingStatic )
			{
				pc.c_shadowCacheHits++;
			}
			entry->lastUsedFrame = shadowCacheFrame;
			request.cacheEntry = ( int )( entry - shadowCacheEntries );
			request.cacheDirect = !hasDynamic && !missingStatic;
		}
	}
#endif

	//-------------------------------------------------
	// fit the frame atlas: halve the tiles of the least important lights, then move lights to the next page
	//-------------------------------------------------
#if defined(ANDROID)
	const int maxPages = MAX_SHADOW_ATLAS_PAGES;
#else
	const int maxPages = 1;
#endif
	const int cellsPerRow = atlasSize / minTileSize;
	const int totalCells = cellsPerRow * cellsPerRow;
	auto sideCells = [minTileSize]( int size ) -> int
	{
		return ( size / minTileSize ) * ( size / minTileSize );
	};

	// by priority, the most important first
	int order[MAX_SHADOW_ATLAS_LIGHTS];
	for( int i = 0; i < numRequests; i++ )
	{
		order[i] = i;
	}
	for( int i = 1; i < numRequests; i++ )
	{
		const int current = order[i];
		int j = i - 1;
		for( ; j >= 0 && requests[order[j]].priority < requests[current].priority; j-- )
		{
			order[j + 1] = order[j];
		}
		order[j + 1] = current;
	}

	// a tile goes at most one step below the resolution of the light's LOD: further down thin
	// casters lose their shadows, the light rather goes to the next page at full size
	auto smallestSize = [minTileSize]( const atlasRequest_t& request, bool lastPage ) -> int
	{
		return lastPage ? minTileSize : Max( minTileSize, request.lodSize / 2 );
	};

	// the lights that want tiles in the frame atlas and have none yet. One whose sides don't fit a page even
	// alone at their smallest (the cascades of a sun in a small atlas) keeps its per light shadow maps from
	// the start: the fitting would otherwise move every less important light off the page before giving up on it
	bool pending[MAX_SHADOW_ATLAS_LIGHTS];
	int numPending = 0;
	int numNoRoom = 0;
	for( int i = 0; i < numRequests; i++ )
	{
		atlasRequest_t& request = requests[i];
		request.size = Min( request.lodSize, atlasSize );
		pending[i] = !request.cacheDirect && request.size > SHADOW_ATLAS_TILE_BORDER * 2;
		if( pending[i] && sideCells( Min( smallestSize( request, false ), request.size ) ) * request.numTiles > totalCells )
		{
			pending[i] = false;
			numNoRoom++;
		}
		if( pending[i] )
		{
			numPending++;
			pc.c_shadowMapSidesUnseen += request.numSides - request.numTiles;
		}
	}

	// a cached light with dynamic casters takes a copy of its cache under them, also into a tile
	// smaller than its full one (DrawShadowCacheCopy reads the entry scaled): without the copy it drew
	// all of its casters again every frame whenever the atlas had to shrink its tile. Its entry
	// stays as it is: one allocated this frame is still drawn below. Dropping the entry here left it
	// allocated and never drawn, and the next frames read it as valid: garbage depth, the light lost
	// its shadows (or all of its light) until the engine was restarted.
	for( int i = 0; i < numRequests; i++ )
	{
		atlasRequest_t& request = requests[i];
		request.cacheCopy = ( request.cacheEntry >= 0 && !request.cacheDirect );
	}

	//-------------------------------------------------
	// page by page: fit the lights still without tiles, then place the tiles largest first, so every tile
	// lands aligned to its own size and Morton order packs them without gaps
	//-------------------------------------------------
	int atlasLightOfRequest[MAX_SHADOW_ATLAS_LIGHTS];
	int pageOfRequest[MAX_SHADOW_ATLAS_LIGHTS];
	for( int i = 0; i < numRequests; i++ )
	{
		atlasLightOfRequest[i] = -1;
		pageOfRequest[i] = -1;
	}

	int numPages = 0;
	int numPlace = 0;
	int pageUsedWidth[MAX_SHADOW_ATLAS_PAGES] = {};
	int pageUsedHeight[MAX_SHADOW_ATLAS_PAGES] = {};
	int usedTexels = 0;
	for( int page = 0; page < maxPages && numPending > 0; page++ )
	{
		bool wanted[MAX_SHADOW_ATLAS_LIGHTS];
		int neededCells = 0;
		for( int i = 0; i < numRequests; i++ )
		{
			wanted[i] = pending[i];
			if( wanted[i] )
			{
				requests[i].size = Min( requests[i].lodSize, atlasSize );
				neededCells += sideCells( requests[i].size ) * requests[i].numTiles;
			}
		}

		while( neededCells > totalCells )
		{
			// the least important light whose tiles can still be halved
			int victim = -1;
			for( int k = numRequests - 1; k >= 0 && victim == -1; k-- )
			{
				const int i = order[k];
				if( wanted[i] && requests[i].size > smallestSize( requests[i], page == maxPages - 1 ) )
				{
					victim = i;
				}
			}
			if( victim != -1 )
			{
				atlasRequest_t& request = requests[victim];
				neededCells -= ( sideCells( request.size ) - sideCells( request.size / 2 ) ) * request.numTiles;
				request.size /= 2;
				continue;
			}

			// all at the smallest size: the least important light waits for the next page
			bool moved = false;
			for( int k = numRequests - 1; k >= 0 && !moved; k-- )
			{
				const int i = order[k];
				if( wanted[i] )
				{
					wanted[i] = false;
					neededCells -= sideCells( requests[i].size ) * requests[i].numTiles;
					moved = true;
				}
			}
			if( !moved )
			{
				break;
			}
		}

		// the lights that left made room: the most important halved tiles get their full size back
		for( int k = 0; k < numRequests; k++ )
		{
			atlasRequest_t& request = requests[order[k]];
			const int fullSize = Min( request.lodSize, atlasSize );
			while( wanted[order[k]] && request.size < fullSize )
			{
				const int extraCells = ( sideCells( request.size * 2 ) - sideCells( request.size ) ) * request.numTiles;
				if( neededCells + extraCells > totalCells )
				{
					break;
				}
				neededCells += extraCells;
				request.size *= 2;
			}
		}

		int placeOrder[MAX_SHADOW_ATLAS_LIGHTS];
		int numPagePlace = 0;
		for( int k = 0; k < numRequests; k++ )
		{
			if( wanted[order[k]] )
			{
				placeOrder[numPagePlace++] = order[k];
			}
		}
		for( int i = 1; i < numPagePlace; i++ )
		{
			const int current = placeOrder[i];
			int j = i - 1;
			for( ; j >= 0 && requests[placeOrder[j]].size < requests[current].size; j-- )
			{
				placeOrder[j + 1] = placeOrder[j];
			}
			placeOrder[j + 1] = current;
		}

		idImage* pageImage = R_ShadowAtlasPageImage( page );
		int nextCell = 0;
		int placedHere = 0;
		for( int k = 0; k < numPagePlace; k++ )
		{
			const int r = placeOrder[k];
			atlasRequest_t& request = requests[r];
			const int cellsPerSide = sideCells( request.size );
			const int firstCell = ( ( nextCell + cellsPerSide - 1 ) / cellsPerSide ) * cellsPerSide;
			if( firstCell + cellsPerSide * request.numTiles > totalCells )
			{
				// can't happen after the fitting above, the light waits for the next page
				continue;
			}
			nextCell = firstCell + cellsPerSide * request.numTiles;
			request.placed = true;
			pending[r] = false;
			numPending--;
			placedHere++;
			pageOfRequest[r] = page;
			if( request.size < Min( request.lodSize, atlasSize ) )
			{
				pc.c_shadowAtlasDowngrades += request.numTiles;
			}

			atlasLightOfRequest[r] = numShadowAtlasLights;
			shadowAtlasLight_t& atlasLight = shadowAtlasLights[numShadowAtlasLights++];
			atlasLight.vLight = request.vLight;
			atlasLight.numSides = request.numSides;
			atlasLight.sideMask = request.sideMask;
			atlasLight.tileSize = request.size;
			atlasLight.image = pageImage;
			atlasLight.atlasSize = atlasSize;
			// the sides without a tile point at one that has it (their matrices stay defined, nothing reads them)
			int tile = 0;
			for( int side = 0; side < request.numSides; side++ )
			{
				if( !( request.sideMask & ( 1 << side ) ) )
				{
					atlasLight.tileX[side] = R_MortonCompactBits( firstCell ) * minTileSize;
					atlasLight.tileY[side] = R_MortonCompactBits( firstCell >> 1 ) * minTileSize;
					continue;
				}
				const int cell = firstCell + tile * cellsPerSide;
				tile++;
				atlasLight.tileX[side] = R_MortonCompactBits( cell ) * minTileSize;
				atlasLight.tileY[side] = R_MortonCompactBits( cell >> 1 ) * minTileSize;
				pageUsedWidth[page] = Max( pageUsedWidth[page], atlasLight.tileX[side] + request.size );
				pageUsedHeight[page] = Max( pageUsedHeight[page], atlasLight.tileY[side] + request.size );
				usedTexels += request.size * request.size;
			}
		}
		if( placedHere == 0 )
		{
			// none of them has room even alone on a page
			break;
		}
		numPlace += placedHere;
		numPages = page + 1;
	}
	// the lights without tiles render their per light shadow maps in the middle of their view
	pc.c_shadowAtlasOverflow += numPending + numNoRoom;
	pc.c_shadowAtlasUsedTexels += usedTexels;
	pc.c_shadowAtlasTexels += atlasSize * atlasSize * Max( 1, numPages );

	// the lights read straight from the cache
#if defined(ANDROID)
	for( int i = 0; i < numRequests && numShadowAtlasLights < MAX_SHADOW_ATLAS_LIGHTS; i++ )
	{
		const atlasRequest_t& request = requests[i];
		if( !request.cacheDirect || request.cacheEntry < 0 )
		{
			continue;
		}
		const shadowCacheEntry_t& entry = shadowCacheEntries[request.cacheEntry];
		atlasLightOfRequest[i] = numShadowAtlasLights;
		shadowAtlasLight_t& atlasLight = shadowAtlasLights[numShadowAtlasLights++];
		atlasLight.vLight = request.vLight;
		atlasLight.numSides = request.numSides;
		atlasLight.sideMask = ( 1 << request.numSides ) - 1;
		atlasLight.tileSize = entry.tileSize;
		atlasLight.image = globalImages->shadowCacheImage;
		atlasLight.atlasSize = shadowCacheSize;
		for( int side = 0; side < request.numSides; side++ )
		{
			atlasLight.tileX[side] = entry.blockX[side];
			atlasLight.tileY[side] = entry.blockY[side];
		}
	}
#endif

#if defined(ANDROID)
	// the lights that read the cache this frame, straight or through a copy
	bool anyCacheUse = false;
	for( int i = 0; i < numRequests; i++ )
	{
		anyCacheUse = anyCacheUse || ( requests[i].cacheEntry >= 0 );
	}
	// the entries allocated this frame are drawn even when no light got tiles anywhere
	if( numShadowAtlasLights == 0 && !anyCacheRebuild )
#else
	if( numShadowAtlasLights == 0 )
#endif
	{
		renderLog.CloseBlock();
		return;
	}

	const viewDef_t* savedViewDef = viewDef;
	glBindVertexArray( glConfig.global_vao );
	drawCategory = DRAW_CATEGORY_SHADOW;

	//-------------------------------------------------
	// the cache entries that are drawn again: their static casters only
	//-------------------------------------------------
#if defined(ANDROID)
	// every frame the cache is read, not only when an entry is drawn: UpdateOptionalTargets frees a
	// target nothing marked for r_renderTargetIdleFrames frames, and the lights that only read the
	// cache draw nothing into it. Cheap when the storage and the attachment are there already.
	const bool cacheReady = anyCacheUse && Framebuffer::EnsureShadowCacheTarget( shadowCacheSize );
	if( cacheReady && anyCacheRebuild )
	{
		const uint64 cacheStart = Sys_Microseconds();
		renderLog.OpenBlock( "RB_ShadowCacheUpdate" );

		// The sides drawn again go into the scratch atlas, cleared whole, and are copied into the cache from it
		// (glCopyImageSubData, a transfer of their tiles alone): a render pass over the cache itself would load the
		// whole cache into the tiles (its other entries stay) and write all of it out again, for the few tiles drawn.
		// Rounds of what the scratch holds, the largest sides first on rows (power of two squares).
		struct rebuildSide_t
		{
			int		request;
			int		side;
			int		tileSize;
			int		x, y;
		};
		idStaticList<rebuildSide_t, MAX_SHADOW_ATLAS_LIGHTS * 6> rebuildSides;
		int largestTile = 0;
		int64 rebuildArea = 0;
		for( int i = 0; i < numRequests; i++ )
		{
			const atlasRequest_t& request = requests[i];
			if( !request.cacheRebuild || request.cacheEntry < 0 )
			{
				continue;
			}
			const shadowCacheEntry_t& entry = shadowCacheEntries[request.cacheEntry];
			for( int s = 0; s < entry.numSides; s++ )
			{
				rebuildSides.Append( { i, s, entry.tileSize, 0, 0 } );
				largestTile = Max( largestTile, entry.tileSize );
				rebuildArea += ( int64 )entry.tileSize * entry.tileSize;
			}
		}
		std::sort( rebuildSides.Ptr(), rebuildSides.Ptr() + rebuildSides.Num(),
				   []( const rebuildSide_t& a, const rebuildSide_t& b ) { return a.tileSize > b.tileSize; } );
		// what this frame's sides need, never below what the scratch has (no new storage for a smaller one)
		int scratchSize = largestTile;
		while( scratchSize < SHADOW_CACHE_SCRATCH_MAX && ( int64 )scratchSize * scratchSize < rebuildArea )
		{
			scratchSize *= 2;
		}
		scratchSize = Min( Max( scratchSize, globalImages->shadowCacheScratchImage->IsLoaded() ? globalImages->shadowCacheScratchImage->GetUploadWidth() : 0 ),
						   Max( SHADOW_CACHE_SCRATCH_MAX, largestTile ) );
		const bool scratch = r_shadowCacheScratch.GetBool() && rebuildSides.Num() > 0 && largestTile <= scratchSize
							 && Framebuffer::EnsureShadowCacheScratchTarget( scratchSize );
		if( scratch )
		{
			for( int first = 0; first < rebuildSides.Num(); )
			{
				// the sides of this round on rows
				int end = first;
				int x = 0, y = 0, rowHeight = 0;
				for( ; end < rebuildSides.Num(); end++ )
				{
					rebuildSide_t& side = rebuildSides[end];
					if( x + side.tileSize > scratchSize )
					{
						x = 0;
						y += rowHeight;
						rowHeight = 0;
					}
					if( y + side.tileSize > scratchSize )
					{
						break;
					}
					side.x = x;
					side.y = y;
					x += side.tileSize;
					rowHeight = Max( rowHeight, side.tileSize );
				}

				// nothing of it is loaded: cleared whole, the guard borders keep the cleared depth
				globalFramebuffers.shadowCacheScratchFBO->Bind();
				const GLenum depthAttachment[] = { GL_DEPTH_ATTACHMENT };
				globalFramebuffers.shadowCacheScratchFBO->InvalidateAttachments( depthAttachment, 1 );
				GL_State( GLS_DEFAULT );
				GL_ViewportAndScissor( 0, 0, scratchSize, scratchSize );
				glClear( GL_DEPTH_BUFFER_BIT );

				for( int i = first; i < end; i++ )
				{
					const rebuildSide_t& rebuild = rebuildSides[i];
					const atlasRequest_t& request = requests[rebuild.request];
					const viewLight_t* vLight = request.vLight;
					viewDef = request.view;
					const int innerSize = rebuild.tileSize - SHADOW_ATLAS_TILE_BORDER * 2;
					const int side = vLight->pointLight ? rebuild.side : -1;

					BeginShadowMapSide();
					idRenderMatrix lightViewRenderMatrix;
					idRenderMatrix lightProjectionRenderMatrix;
					SetupShadowMapMatrices( vLight, side, lightViewRenderMatrix, lightProjectionRenderMatrix );
					GL_ViewportAndScissor( rebuild.x + SHADOW_ATLAS_TILE_BORDER, rebuild.y + SHADOW_ATLAS_TILE_BORDER, innerSize, innerSize );
					const shadowTile_t tile = { rebuild.x + SHADOW_ATLAS_TILE_BORDER, rebuild.y + SHADOW_ATLAS_TILE_BORDER, innerSize, scratchSize };
					DrawShadowMapCasters( vLight->globalShadows, vLight, side, lightViewRenderMatrix, lightProjectionRenderMatrix, SHADOW_CASTERS_STATIC, NULL, &tile );
				}
				// the casters of the round, an instanced draw per geometry
				DrawTileCasters( scratchSize );

				// the tiles with their borders into their blocks of the cache
				for( int i = first; i < end; i++ )
				{
					const rebuildSide_t& rebuild = rebuildSides[i];
					const shadowCacheEntry_t& entry = shadowCacheEntries[requests[rebuild.request].cacheEntry];
					glCopyImageSubData( globalImages->shadowCacheScratchImage->texnum, GL_TEXTURE_2D_ARRAY, 0, rebuild.x, rebuild.y, 0,
										globalImages->shadowCacheImage->texnum, GL_TEXTURE_2D_ARRAY, 0, entry.blockX[rebuild.side], entry.blockY[rebuild.side], 0,
										rebuild.tileSize, rebuild.tileSize, 1 );
				}
				pc.c_shadowCacheScratchRounds++;
				first = end;
			}
			for( int i = 0; i < numRequests; i++ )
			{
				if( requests[i].cacheRebuild && requests[i].cacheEntry >= 0 )
				{
					shadowCacheEntries[requests[i].cacheEntry].drawn = true;
				}
			}
		}
		else
		{
			// the other entries stay, the render pass loads the cache
			globalFramebuffers.shadowCacheFBO->Bind();

			for( int i = 0; i < numRequests; i++ )
			{
				const atlasRequest_t& request = requests[i];
				if( !request.cacheRebuild || request.cacheEntry < 0 )
				{
					continue;
				}
				shadowCacheEntry_t& entry = shadowCacheEntries[request.cacheEntry];
				const viewLight_t* vLight = request.vLight;
				viewDef = request.view;

				const int innerSize = entry.tileSize - SHADOW_ATLAS_TILE_BORDER * 2;
				for( int s = 0; s < entry.numSides; s++ )
				{
					const int side = vLight->pointLight ? s : -1;

					// the whole tile with its guard border, depth writes on for the clear
					GL_State( GLS_DEFAULT );
					GL_ViewportAndScissor( entry.blockX[s], entry.blockY[s], entry.tileSize, entry.tileSize );
					glClear( GL_DEPTH_BUFFER_BIT );

					BeginShadowMapSide();
					idRenderMatrix lightViewRenderMatrix;
					idRenderMatrix lightProjectionRenderMatrix;
					SetupShadowMapMatrices( vLight, side, lightViewRenderMatrix, lightProjectionRenderMatrix );
					GL_ViewportAndScissor( entry.blockX[s] + SHADOW_ATLAS_TILE_BORDER, entry.blockY[s] + SHADOW_ATLAS_TILE_BORDER, innerSize, innerSize );
					const shadowTile_t tile = { entry.blockX[s] + SHADOW_ATLAS_TILE_BORDER, entry.blockY[s] + SHADOW_ATLAS_TILE_BORDER, innerSize, shadowCacheSize };
					DrawShadowMapCasters( vLight->globalShadows, vLight, side, lightViewRenderMatrix, lightProjectionRenderMatrix, SHADOW_CASTERS_STATIC, NULL, &tile );
				}
				entry.drawn = true;
			}
			// the casters of every entry drawn again, an instanced draw per geometry (every tile was cleared above)
			DrawTileCasters( shadowCacheSize );
		}

		renderLog.CloseBlock();
		pc.shadowStaticMicroSec += ( int )( Sys_Microseconds() - cacheStart );
	}
	else if( anyCacheUse && !cacheReady )
	{
		// no storage for the cache: nothing can come from it this frame
		ShadowCacheReset( 0 );
		int kept = 0;
		for( int i = 0; i < numShadowAtlasLights; i++ )
		{
			if( shadowAtlasLights[i].image != globalImages->shadowCacheImage )
			{
				shadowAtlasLights[kept++] = shadowAtlasLights[i];
			}
		}
		numShadowAtlasLights = kept;
		for( int i = 0; i < numRequests; i++ )
		{
			requests[i].cacheEntry = -1;
			requests[i].cacheCopy = false;
			if( requests[i].cacheDirect )
			{
				// it renders its per light shadow maps
				atlasLightOfRequest[i] = -1;
			}
		}
	}
#endif

	//-------------------------------------------------
	// the frame atlas: a render pass per page for every shadow map of the frame that isn't read from the cache
	//-------------------------------------------------
	shadowAtlasSize = atlasSize;
	bool pageFailed[MAX_SHADOW_ATLAS_PAGES] = {};
	bool anyPageFailed = false;
	for( int page = 0; page < numPages; page++ )
	{
#if defined(ANDROID)
		const bool atlasReady = Framebuffer::EnsureShadowAtlasTarget( atlasSize, page );
#else
		idImage* atlasImage = globalImages->shadowAtlasImage;
		if( !atlasImage->IsLoaded() || atlasImage->GetUploadWidth() != atlasSize )
		{
			atlasImage->GenerateShadowArray( atlasSize, atlasSize, TF_LINEAR, TR_CLAMP_TO_ZERO_ALPHA, TD_SHADOW_ATLAS );
		}
		const bool atlasReady = true;
		globalFramebuffers.shadowAtlasFBO->Bind();
		globalFramebuffers.shadowAtlasFBO->AttachImageDepthLayer( atlasImage, 0 );
		globalFramebuffers.shadowAtlasFBO->Check();
#endif
		if( !atlasReady )
		{
			// no storage for the page: its lights render their per light shadow maps
			pageFailed[page] = true;
			anyPageFailed = true;
			continue;
		}

		const uint64 frameStart = Sys_Microseconds();

		Framebuffer* atlasFBO = R_ShadowAtlasPageFBO( page );
		atlasFBO->Bind();

		// nothing of the previous frame is needed, so nothing gets loaded into the tiles
		const GLenum depthAttachment[] = { GL_DEPTH_ATTACHMENT };
		atlasFBO->InvalidateAttachments( depthAttachment, 1 );

		// depth writes must be on for the clear, the guard borders keep the cleared depth
		GL_State( GLS_DEFAULT );
		GL_ViewportAndScissor( 0, 0, pageUsedWidth[page], pageUsedHeight[page] );
		glClear( GL_DEPTH_BUFFER_BIT );

#if defined(ANDROID)
		// the cached static casters of the lights that copy their cache entry, before any caster of the pass
		static shadowCacheCopy_t copies[MAX_SHADOW_ATLAS_LIGHTS * 6];
		int numCopies = 0;
		for( int i = 0; i < numRequests; i++ )
		{
			const atlasRequest_t& request = requests[i];
			if( !request.placed || atlasLightOfRequest[i] < 0 || pageOfRequest[i] != page || !request.cacheCopy )
			{
				continue;
			}
			const shadowAtlasLight_t& atlasLight = shadowAtlasLights[atlasLightOfRequest[i]];
			const shadowCacheEntry_t& entry = shadowCacheEntries[request.cacheEntry];
			const int innerSize = atlasLight.tileSize - SHADOW_ATLAS_TILE_BORDER * 2;
			for( int s = 0; s < atlasLight.numSides && numCopies < MAX_SHADOW_ATLAS_LIGHTS * 6; s++ )
			{
				if( !( atlasLight.sideMask & ( 1 << s ) ) )
				{
					continue;
				}
				shadowCacheCopy_t& copy = copies[numCopies++];
				copy.cacheX = entry.blockX[s] + SHADOW_ATLAS_TILE_BORDER;
				copy.cacheY = entry.blockY[s] + SHADOW_ATLAS_TILE_BORDER;
				copy.cacheSize = entry.tileSize - SHADOW_ATLAS_TILE_BORDER * 2;
				copy.frameX = atlasLight.tileX[s] + SHADOW_ATLAS_TILE_BORDER;
				copy.frameY = atlasLight.tileY[s] + SHADOW_ATLAS_TILE_BORDER;
				copy.size = innerSize;
			}
		}
		DrawShadowCacheCopies( copies, numCopies, atlasSize );
#endif

		for( int i = 0; i < numRequests; i++ )
		{
			const atlasRequest_t& request = requests[i];
			if( !request.placed || atlasLightOfRequest[i] < 0 || pageOfRequest[i] != page )
			{
				continue;
			}
			const shadowAtlasLight_t& atlasLight = shadowAtlasLights[atlasLightOfRequest[i]];
			const viewLight_t* vLight = atlasLight.vLight;

			// parallel light cascades follow the camera of their view
			viewDef = request.view;

			renderLog.OpenBlock( vLight->lightShader->GetName() );

			const int innerSize = atlasLight.tileSize - SHADOW_ATLAS_TILE_BORDER * 2;
#if defined(ANDROID)
			const shadowCacheEntry_t* entry = request.cacheCopy ? &shadowCacheEntries[request.cacheEntry] : NULL;
#endif

			for( int s = 0; s < atlasLight.numSides; s++ )
			{
				if( !( atlasLight.sideMask & ( 1 << s ) ) )
				{
					continue;
				}
				// projected lights have a single side that ShadowMapPass calls -1
				const int side = ( vLight->parallel || vLight->pointLight ) ? s : -1;
				const int innerX = atlasLight.tileX[s] + SHADOW_ATLAS_TILE_BORDER;
				const int innerY = atlasLight.tileY[s] + SHADOW_ATLAS_TILE_BORDER;

				int casterFilter = SHADOW_CASTERS_ALL;
				const idList<uint32>* cachedCasters = NULL;
#if defined(ANDROID)
				if( entry != NULL )
				{
					// the cached static casters (copied above, DrawShadowCacheCopies), then the dynamic ones and the
					// static ones the entry misses on top
					casterFilter = SHADOW_CASTERS_DYNAMIC;
					cachedCasters = entry->casters;
				}
#endif

				BeginShadowMapSide();

				idRenderMatrix lightViewRenderMatrix;
				idRenderMatrix lightProjectionRenderMatrix;
				SetupShadowMapMatrices( vLight, side, lightViewRenderMatrix, lightProjectionRenderMatrix );

				GL_ViewportAndScissor( innerX, innerY, innerSize, innerSize );

				const shadowTile_t tile = { innerX, innerY, innerSize, atlasSize };
				DrawShadowMapCasters( vLight->globalShadows, vLight, side, lightViewRenderMatrix, lightProjectionRenderMatrix, casterFilter, cachedCasters, &tile );
			}

			renderLog.CloseBlock();
		}

		// the casters of every light and side of the page, an instanced draw per geometry
		DrawTileCasters( atlasSize );

		pc.shadowDynamicMicroSec += ( int )( Sys_Microseconds() - frameStart );
	}

	if( anyPageFailed )
	{
		// the lights of a page without storage render their per light shadow maps (after the drawing above:
		// the indices of atlasLightOfRequest stay valid until here)
		int kept = 0;
		for( int i = 0; i < numShadowAtlasLights; i++ )
		{
			bool failed = false;
			for( int page = 0; page < numPages; page++ )
			{
				failed = failed || ( pageFailed[page] && shadowAtlasLights[i].image == R_ShadowAtlasPageImage( page ) );
			}
			if( !failed )
			{
				shadowAtlasLights[kept++] = shadowAtlasLights[i];
			}
		}
		numShadowAtlasLights = kept;
		for( int i = 0; i < numRequests; i++ )
		{
			if( pageOfRequest[i] >= 0 && pageFailed[pageOfRequest[i]] )
			{
				atlasLightOfRequest[i] = -1;
			}
		}
	}

	//-------------------------------------------------
	// world space -> shadow map space of every side, in the atlas that holds it
	//-------------------------------------------------
	for( int a = 0; a < numShadowAtlasLights; a++ )
	{
		shadowAtlasLight_t& atlasLight = shadowAtlasLights[a];

		// the view of the light, for the cascades of a parallel light
		for( int i = 0; i < numRequests; i++ )
		{
			if( requests[i].vLight == atlasLight.vLight )
			{
				viewDef = requests[i].view;
				break;
			}
		}

		const int innerSize = atlasLight.tileSize - SHADOW_ATLAS_TILE_BORDER * 2;
		for( int s = 0; s < atlasLight.numSides; s++ )
		{
			const int side = ( atlasLight.vLight->parallel || atlasLight.vLight->pointLight ) ? s : -1;
			idRenderMatrix lightViewRenderMatrix;
			idRenderMatrix lightProjectionRenderMatrix;
			SetupShadowMapMatrices( atlasLight.vLight, side, lightViewRenderMatrix, lightProjectionRenderMatrix );
			R_AtlasTileMatrix( side, lightViewRenderMatrix, lightProjectionRenderMatrix,
							   atlasLight.tileX[s] + SHADOW_ATLAS_TILE_BORDER, atlasLight.tileY[s] + SHADOW_ATLAS_TILE_BORDER,
							   innerSize, atlasLight.atlasSize, atlasLight.worldToShadow[s] );
		}
	}
	pc.c_shadowAtlasLights += numShadowAtlasLights;

	viewDef = savedViewDef;
	drawCategory = DRAW_CATEGORY_SCENE;

	renderProgManager.Unbind();
	GL_State( GLS_DEFAULT );
	SetFragmentParm( RENDERPARM_ALPHA_TEST, vec4_zero.ToFloatPtr() );

	Framebuffer::Unbind();

#if defined(ANDROID)
	if( r_showShadowCache.GetBool() )
	{
		idLib::Printf( "shadow atlas: %d lights, %d in the frame atlas (%d page%s, %d%% of %d^2 each), %d from the cache, %d copies, %d cache misses (%d scratch passes), %d invalidations, %d smaller sides, %d overflow\n",
					   numRequests, numPlace, numPages, numPages == 1 ? "" : "s",
					   ( int )( 100.0 * usedTexels / ( ( double )atlasSize * atlasSize * Max( 1, numPages ) ) ), atlasSize,
					   pc.c_shadowCacheHits, pc.c_shadowCacheCopies, pc.c_shadowCacheMisses, pc.c_shadowCacheScratchRounds, pc.c_shadowCacheInvalidations,
					   pc.c_shadowAtlasDowngrades, pc.c_shadowAtlasOverflow );
	}
#endif

	renderLog.CloseBlock();
}

#endif // !defined( USE_VULKAN )

#if defined(ANDROID) && !defined(USE_VULKAN)
/*
==============================================================================================

FORWARD MULTI LIGHT INTERACTIONS

Every light draws the surfaces it lights again, one light at a time, as interactions. A light
whose shadows don't need the stencil buffer (no shadows, an ambient light, shadow maps in the
atlas or the shadow cache) can be added together with others: a surface is drawn once per
interaction for up to LIGHT_BATCH_SLOTS light stages, blended one one with depth equal into the
target of the view, where its interactions would add them one by one. Nothing is rendered or
allocated besides, the view stays one render pass.

- Every light stage is a slot of its own (LightBatchAddEntries): projection, falloff, color,
  texture matrix and the shadow maps of its sides, in view space, all slots of a view in one
  uniform buffer upload.
- The slots of a surface are the batched lights that have an interaction with it, by light,
  LIGHT_BATCH_SLOTS per draw. A pixel only gets the light of a slot inside the light's volume,
  and a triangle only the slots whose interactions draw it: the triangles go by the set of slots
  whose light tris hold them, a draw per set with those slots on (rpUser0). The triangles facing
  away from a light are exactly as dark as its interaction leaves them (R_ForwardPairTriangles,
  surfaceInteraction_t::lightTrisBits for model surfaces).
- World surfaces of one material with the same slots are one draw: the triangles their lights
  lit, without duplicates, go into a per view index buffer (UploadLightBatchIndexes).
  WorldMergePass leaves the lights that can be batched out of its per light merging for this
  (R_LightBatchCandidate).
- A model surface is drawn whole once per interaction and draw of slots, when more than one
  light stage reaches it; a single light stage keeps its interaction draw.

Not batched, one light at a time as before: fog and blend lights, lights of an invisible ink
spectrum, lights with stencil shadows (the stencil test is per light), lights whose shadow maps
didn't get an atlas tile or got one on a further page of the frame atlas, translucent surfaces, surfaces of more than MAX_FORWARD_INTERACTIONS
interactions, and the world surfaces WorldMergePass merged for a light with shadow maps (that is
decided before the atlas exists).

==============================================================================================
*/

idCVar r_lightBatching( "r_lightBatching", "1", CVAR_RENDERER | CVAR_ARCHIVE | CVAR_BOOL, "multi light interactions: the lights without stencil shadows light a surface several at once, one draw per interaction for up to four light stages instead of one per light" );
idCVar r_showLightBatches( "r_showLightBatches", "0", CVAR_RENDERER | CVAR_BOOL, "print for every view what the multi light interactions drew" );

struct lightBatchLight_t
{
	const viewLight_t*	vLight;
	int					firstEntry;
	int					numEntries;
};

// plain arrays: nothing here may run a destructor at exit()
static const int			MAX_LIGHT_BATCH_LIGHTS = 256;
static lightBatchLight_t	s_lightBatchLights[MAX_LIGHT_BATCH_LIGHTS];
static int					s_numLightBatchLights;
static idRenderMatrix		s_lightBatchWorldToView;
static idRenderMatrix		s_lightBatchViewToWorld;
static const int			MAX_FORWARD_INTERACTIONS = 8;	// bump / diffuse / specular sets of a surface a multi light draw takes

/*
==================
R_LightBatchCandidate

Whether DrawForwardLightBatches may take the light, as far as that is known before the shadow
atlas: WorldMergePass doesn't merge the light's world surfaces then. A light with shadow maps
is only known once the atlas has it, its world surfaces stay merged per light.
==================
*/
static bool R_LightBatchCandidate( const viewLight_t* vLight )
{
	if( !r_lightBatching.GetBool() || r_skipInteractions.GetBool() || !renderProgManager.ForwardLightsShadersReady( false ) )
	{
		return false;
	}
	// stencil shadows: a light with shadows of which no caster reaches the view (R_CullShadowBoundsToView) stays a
	// light with shadows, drawn per light whether its casters are in the view or not (shadow mapped lights are batched
	// with or without casters)
	if( vLight->shadowCastersCulled && !r_useShadowMapping.GetBool() )
	{
		return false;
	}
	const idMaterial* lightShader = vLight->lightShader;
	if( lightShader->IsFogLight() || lightShader->IsBlendLight() || lightShader->Spectrum() != 0 )
	{
		return false;
	}
	if( vLight->localInteractions == NULL && vLight->globalInteractions == NULL )
	{
		return false;
	}
	if( r_useShadowMapping.GetBool() )
	{
		// ambient lights are drawn without shadows
		return vLight->globalShadows == NULL || lightShader->IsAmbientLight();
	}
	return vLight->globalShadows == NULL && vLight->localShadows == NULL;
}

/*
==================
R_FinishSurfaceInteraction

What DrawSingleInteraction does to the interaction before it draws it, false when it wouldn't draw it
==================
*/
static bool R_FinishSurfaceInteraction( drawInteraction_t* din )
{
	if( din->bumpImage == NULL )
	{
		// stage wasn't actually an interaction
		return false;
	}

	if( din->diffuseImage == NULL || r_skipDiffuse.GetBool() )
	{
		din->diffuseImage = globalImages->blackImage;
	}
	if( din->specularImage == NULL || r_skipSpecular.GetBool() )
	{
		din->specularImage = globalImages->blackImage;
	}
	if( r_skipBump.GetBool() )
	{
		din->bumpImage = globalImages->flatNormalMap;
	}

	const bool diffuseIsBlack = ( din->diffuseImage == globalImages->blackImage )
								|| ( ( din->diffuseColor[0] <= 0 ) && ( din->diffuseColor[1] <= 0 ) && ( din->diffuseColor[2] <= 0 ) );
	const bool specularIsBlack = ( din->specularImage == globalImages->blackImage )
								 || ( ( din->specularColor[0] <= 0 ) && ( din->specularColor[1] <= 0 ) && ( din->specularColor[2] <= 0 ) );
	return !( diffuseIsBlack && specularIsBlack );
}

/*
==================
idRenderBackend::LightBatchViewParms
==================
*/
void idRenderBackend::LightBatchViewParms( idRenderMatrix& worldToView, idRenderMatrix& viewToWorld )
{
	idRenderMatrix::Transpose( *( const idRenderMatrix* )viewDef->worldSpace.modelViewMatrix, worldToView );
	if( !idRenderMatrix::Inverse( worldToView, viewToWorld ) )
	{
		viewToWorld.Identity();
	}
}

/*
==================
idRenderBackend::ShadowSideMatrices

World space -> shadow map space of the sides of an atlas light
==================
*/
int idRenderBackend::ShadowSideMatrices( const viewLight_t* vLight, const shadowAtlasLight_t* atlasLight, idRenderMatrix worldToShadow[6] )
{
	if( atlasLight == NULL )
	{
		return 0;
	}
	const int numSides = Min( atlasLight->numSides, 6 );
	for( int i = 0; i < numSides; i++ )
	{
		worldToShadow[i] = atlasLight->worldToShadow[i];
	}
	return numSides;
}

/*
==================
idRenderBackend::LightBatchable
==================
*/
bool idRenderBackend::LightBatchable( const viewLight_t* vLight ) const
{
	const idMaterial* lightShader = vLight->lightShader;
	if( lightShader->IsFogLight() || lightShader->IsBlendLight() || lightShader->Spectrum() != 0 )
	{
		return false;
	}
	if( vLight->localInteractions == NULL && vLight->globalInteractions == NULL )
	{
		return false;
	}

	// stencil shadows need the stencil test of the light
	if( !r_useShadowMapping.GetBool() && ( vLight->globalShadows != NULL || vLight->localShadows != NULL ) )
	{
		return false;
	}

	// stencil shadows of which no caster reaches the view (R_CullShadowBoundsToView): drawn per light, as R_LightBatchCandidate
	if( vLight->shadowCastersCulled && !r_useShadowMapping.GetBool() )
	{
		return false;
	}

	// shadow maps: only from an atlas, the per light arrays are rendered right before the light
	if( r_useShadowMapping.GetBool() && vLight->globalShadows != NULL && !lightShader->IsAmbientLight() )
	{
		const shadowAtlasLight_t* atlasLight = FindShadowAtlasLight( vLight );
		if( atlasLight == NULL || atlasLight->numSides > 6 || !renderProgManager.ForwardLightsShadersReady( true ) )
		{
			return false;
		}
		// a slot reads the first page of the frame atlas or the cache (LightBatchBindShadowImages): a light on a
		// further page is drawn alone, with its page bound
		if( atlasLight->image != globalImages->shadowAtlasImage && atlasLight->image != globalImages->shadowCacheImage )
		{
			return false;
		}
	}
	return true;
}

/*
==================
idRenderBackend::LightBatchAddEntries

A slot for every stage of the light that lights anything, in view space.
The number of slots, -1 when they don't fit and the light must be drawn alone.
==================
*/
int idRenderBackend::LightBatchAddEntries( const viewLight_t* vLight )
{
	const idRenderMatrix& viewToWorld = s_lightBatchViewToWorld;
	const idRenderMatrix& worldToView = s_lightBatchWorldToView;
	auto planeToView = [&viewToWorld]( const float* plane, float* out )
	{
		for( int j = 0; j < 4; j++ )
		{
			out[j] = plane[0] * viewToWorld[0][j] + plane[1] * viewToWorld[1][j] + plane[2] * viewToWorld[2][j] + plane[3] * viewToWorld[3][j];
		}
	};

	const idMaterial* lightShader = vLight->lightShader;
	const float* lightRegs = vLight->shaderRegisters;
	const bool ambientLight = lightShader->IsAmbientLight();
	const bool useShadowMaps = r_useShadowMapping.GetBool() && vLight->globalShadows != NULL && !ambientLight;
	const shadowAtlasLight_t* atlasLight = useShadowMaps ? FindShadowAtlasLight( vLight ) : NULL;
	if( useShadowMaps && atlasLight == NULL )
	{
		return -1;
	}
	// a slot reads the first page of the frame atlas or the cache: a light on a further page is drawn alone
	if( atlasLight != NULL && atlasLight->image != globalImages->shadowAtlasImage && atlasLight->image != globalImages->shadowCacheImage )
	{
		return -1;
	}

	float type = 0.0f;
	if( ambientLight )
	{
		type = 1.0f;
	}
	else if( useShadowMaps )
	{
		type = vLight->parallel ? 4.0f : ( vLight->pointLight ? 3.0f : 2.0f );
	}

	// the light origin in view space
	const idVec3& lightOrigin = vLight->globalLightOrigin;
	float viewLightOrigin[4];
	for( int i = 0; i < 4; i++ )
	{
		viewLightOrigin[i] = worldToView[i][0] * lightOrigin.x + worldToView[i][1] * lightOrigin.y + worldToView[i][2] * lightOrigin.z + worldToView[i][3];
	}

	// view space -> shadow maps of the sides
	idRenderMatrix worldToShadow[6];
	const int numShadowSides = ShadowSideMatrices( vLight, atlasLight, worldToShadow );

	const float lightScale = r_lightScale.GetFloat();
	const int firstEntry = numLightBatchEntries;

	for( int lightStageNum = 0; lightStageNum < lightShader->GetNumStages(); lightStageNum++ )
	{
		const shaderStage_t* lightStage = lightShader->GetStage( lightStageNum );
		if( !lightRegs[ lightStage->conditionRegister ] )
		{
			continue;
		}

		const idVec4 lightColor(
			lightScale * lightRegs[ lightStage->color.registers[0] ],
			lightScale * lightRegs[ lightStage->color.registers[1] ],
			lightScale * lightRegs[ lightStage->color.registers[2] ],
			lightRegs[ lightStage->color.registers[3] ] );
		if( lightColor[0] <= 0.0f && lightColor[1] <= 0.0f && lightColor[2] <= 0.0f )
		{
			// the interactions would draw nothing
			continue;
		}

		if( numLightBatchEntries == MAX_LIGHT_BATCH_ENTRIES )
		{
			numLightBatchEntries = firstEntry;
			return -1;
		}

		lightBatchEntry_t& entry = lightBatchEntries[numLightBatchEntries++];
		entry.vLight = vLight;
		entry.stage = lightStage;
		entry.falloffImage = vLight->falloffImage;
		entry.projectionImage = lightStage->texture.image;
		entry.rect = vLight->scissorRect;
		entry.shadowMapped = ( atlasLight != NULL );

		float* data = entry.data;
		memset( data, 0, sizeof( entry.data ) );

		// 0: origin, type
		data[0] = viewLightOrigin[0];
		data[1] = viewLightOrigin[1];
		data[2] = viewLightOrigin[2];
		data[3] = type;

		// 1..4: the volume
		for( int i = 0; i < 4; i++ )
		{
			planeToView( vLight->baseLightProject[i], &data[( 1 + i ) * 4] );
		}

		// 5..8: the projection with the texture matrix of the stage
		idPlane lightProjection[4];
		for( int i = 0; i < 4; i++ )
		{
			lightProjection[i] = vLight->lightProject[i];
		}
		if( lightStage->texture.hasMatrix )
		{
			float lightTextureMatrix[16];
			RB_GetShaderTextureMatrix( lightRegs, &lightStage->texture, lightTextureMatrix );
			RB_BakeTextureMatrixIntoTexgen( lightProjection, lightTextureMatrix );
		}
		for( int i = 0; i < 4; i++ )
		{
			planeToView( lightProjection[i].ToFloatPtr(), &data[( 5 + i ) * 4] );
		}

		// 9: the color
		data[9 * 4 + 0] = lightColor[0];
		data[9 * 4 + 1] = lightColor[1];
		data[9 * 4 + 2] = lightColor[2];
		data[9 * 4 + 3] = lightColor[3];

		if( atlasLight != NULL )
		{
			// 10: texel size, depth bias, which atlas; w is set per draw
			data[10 * 4 + 0] = 1.0f / Max( 1, atlasLight->atlasSize );
			data[10 * 4 + 1] = vLight->parallel ? r_shadowMapSunDepthBiasScale.GetFloat() : r_shadowMapRegularDepthBiasScale.GetFloat();
			data[10 * 4 + 2] = ( atlasLight->image == globalImages->shadowCacheImage ) ? 1.0f : 0.0f;

			// 11: cascades
			for( int i = 0; i < 4; i++ )
			{
				data[11 * 4 + i] = viewDef->frustumSplitDistances[i];
			}

			// 12..35: view space -> shadow maps
			for( int side = 0; side < numShadowSides; side++ )
			{
				idRenderMatrix viewToShadow;
				idRenderMatrix::Multiply( worldToShadow[side], viewToWorld, viewToShadow );
				for( int row = 0; row < 4; row++ )
				{
					for( int col = 0; col < 4; col++ )
					{
						data[( 12 + side * 4 + row ) * 4 + col] = viewToShadow[row][col];
					}
				}
			}
		}
	}

	return numLightBatchEntries - firstEntry;
}

/*
==================
idRenderBackend::LightBatchBeginView

The batchable lights of the view and their slots
==================
*/
void idRenderBackend::LightBatchBeginView( const viewDef_t* _viewDef )
{
	numLightBatchEntries = 0;
	s_numLightBatchLights = 0;

	if( !r_lightBatching.GetBool() || _viewDef->viewEntitys == NULL || !renderProgManager.ForwardLightsShadersReady( false ) )
	{
		return;
	}

	LightBatchViewParms( s_lightBatchWorldToView, s_lightBatchViewToWorld );

	for( const viewLight_t* vLight = _viewDef->viewLights; vLight != NULL && s_numLightBatchLights < MAX_LIGHT_BATCH_LIGHTS; vLight = vLight->next )
	{
		if( !LightBatchable( vLight ) )
		{
			continue;
		}
		const int firstEntry = numLightBatchEntries;
		const int numEntries = LightBatchAddEntries( vLight );
		if( numEntries <= 0 )
		{
			// nothing to add, or no room: the interactions do what there is
			continue;
		}
		lightBatchLight_t& light = s_lightBatchLights[s_numLightBatchLights++];
		light.vLight = vLight;
		light.firstEntry = firstEntry;
		light.numEntries = numEntries;
	}
}

/*
==================
idRenderBackend::LightBatchSetGlobals

What the slots of a draw share: the view and the soft shadow jitter
==================
*/
void idRenderBackend::LightBatchSetGlobals()
{
	// the side of a point light is the world axis closest to the direction to the light
	SetFragmentParm( RENDERPARM_MODELMATRIX_X, s_lightBatchViewToWorld[0] );
	SetFragmentParm( RENDERPARM_MODELMATRIX_Y, s_lightBatchViewToWorld[1] );
	SetFragmentParm( RENDERPARM_MODELMATRIX_Z, s_lightBatchViewToWorld[2] );

	const static int JITTER_SIZE = 128;
	const float shadowMapSamples = Max( 1, r_shadowMapSamples.GetInteger() );
	const float screenCorrectionParm[4] = { 1.0f / ( JITTER_SIZE * shadowMapSamples ), 1.0f / JITTER_SIZE, 0.0f, 0.0f };
	SetFragmentParm( RENDERPARM_SCREENCORRECTIONFACTOR, screenCorrectionParm );

	const float jitterTexScale[4] = { r_shadowMapJitterScale.GetFloat(), r_shadowMapJitterScale.GetFloat(), -r_shadowMapBiasScale.GetFloat(), r_shadowMapNormalOffset.GetFloat() };
	SetFragmentParm( RENDERPARM_JITTERTEXSCALE, jitterTexScale );

	float jitterTexOffset[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
	if( r_shadowMapRandomizeJitter.GetBool() )
	{
		jitterTexOffset[0] = ( rand() & 255 ) / 255.0f;
		jitterTexOffset[1] = ( rand() & 255 ) / 255.0f;
	}
	SetFragmentParm( RENDERPARM_JITTERTEXOFFSET, jitterTexOffset );
}

/*
==================
idRenderBackend::LightBatchBindShadowImages

The two atlases and the jitter, only images that have storage: the slots of a draw never read
an atlas they don't use
==================
*/
void idRenderBackend::LightBatchBindShadowImages( int frameAtlasUnit, int cacheAtlasUnit, int jitterUnit )
{
	if( globalImages->shadowAtlasImage->IsLoaded() )
	{
		GL_SelectTexture( frameAtlasUnit );
		globalImages->shadowAtlasImage->Bind();
	}
	if( globalImages->shadowCacheImage->IsLoaded() )
	{
		GL_SelectTexture( cacheAtlasUnit );
		globalImages->shadowCacheImage->Bind();
	}
	GL_SelectTexture( jitterUnit );
	if( r_shadowMapSamples.GetInteger() == 16 )
	{
		globalImages->jitterImage16->Bind();
	}
	else if( r_shadowMapSamples.GetInteger() == 4 )
	{
		globalImages->jitterImage4->Bind();
	}
	else
	{
		globalImages->jitterImage1->Bind();
	}
}

/*
==================
idRenderBackend::LightBatchBindSlot
==================
*/
void idRenderBackend::LightBatchBindSlot( int slot, int firstUnit, const lightBatchEntry_t& entry )
{
	GL_SelectTexture( firstUnit + slot * 2 );
	entry.falloffImage->Bind();
	GL_SelectTexture( firstUnit + slot * 2 + 1 );
	entry.projectionImage->Bind();
}

/*
==================
idRenderBackend::CollectSurfaceInteractions

What RenderInteractions draws for the surface, for a light of color 1: the bump, diffuse and
specular sets of its stages, the ones that would draw nothing left out
==================
*/
int idRenderBackend::CollectSurfaceInteractions( const drawSurf_t* surf, bool ambientLight, drawInteraction_t* out, int maxInteractions )
{
	const idMaterial* material = surf->material;
	if( material == NULL || surf->shaderRegisters == NULL || !material->ReceivesLighting() )
	{
		return 0;
	}

	const idVec4 sMatrix( 1, 0, 0, 0 );
	const idVec4 tMatrix( 0, 1, 0, 0 );

	drawInteraction_t din = {};
	din.surf = surf;
	din.vertexColor = SVC_IGNORE;
	din.ambientLight = ambientLight;
	din.bumpMatrix[0] = sMatrix;
	din.bumpMatrix[1] = tMatrix;
	din.diffuseMatrix[0] = sMatrix;
	din.diffuseMatrix[1] = tMatrix;
	din.specularMatrix[0] = sMatrix;
	din.specularMatrix[1] = tMatrix;

	// see RB_SetupForFastPathInteractions
	if( material->GetFastPathBumpImage() && !r_skipInteractionFastPath.GetBool() )
	{
		din.bumpImage = material->GetFastPathBumpImage();
		din.specularImage = material->GetFastPathSpecularImage();
		din.diffuseImage = material->GetFastPathDiffuseImage();
		din.diffuseColor = idVec4( 1.0f, 1.0f, 1.0f, 1.0f );
		din.specularColor = idVec4( 1.0f, 1.0f, 1.0f, 1.0f );
		if( maxInteractions > 0 )
		{
			out[0] = din;
		}
		return 1;
	}

	static const float lightColorOne[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
	const float* surfaceRegs = surf->shaderRegisters;
	int numInteractions = 0;

	// counts them all, out gets the first maxInteractions
	auto finish = [&]()
	{
		drawInteraction_t finished = din;
		if( R_FinishSurfaceInteraction( &finished ) )
		{
			if( numInteractions < maxInteractions )
			{
				out[numInteractions] = finished;
			}
			numInteractions++;
		}
	};

	for( int surfaceStageNum = 0; surfaceStageNum < material->GetNumStages(); surfaceStageNum++ )
	{
		const shaderStage_t* surfaceStage = material->GetStage( surfaceStageNum );
		if( surfaceStage->lighting != SL_BUMP && surfaceStage->lighting != SL_DIFFUSE && surfaceStage->lighting != SL_SPECULAR )
		{
			// coverage and ambient stages are no interactions
			continue;
		}
		if( !surfaceRegs[ surfaceStage->conditionRegister ] )
		{
			continue;
		}

		switch( surfaceStage->lighting )
		{
			case SL_BUMP:
				// draw any previous interaction
				if( din.bumpImage != NULL )
				{
					finish();
				}
				din.bumpImage = surfaceStage->texture.image;
				din.diffuseImage = NULL;
				din.specularImage = NULL;
				SetupInteractionStage( surfaceStage, surfaceRegs, NULL, din.bumpMatrix, NULL );
				break;
			case SL_DIFFUSE:
				if( din.diffuseImage != NULL )
				{
					finish();
				}
				din.diffuseImage = surfaceStage->texture.image;
				din.vertexColor = surfaceStage->vertexColor;
				SetupInteractionStage( surfaceStage, surfaceRegs, lightColorOne, din.diffuseMatrix, din.diffuseColor.ToFloatPtr() );
				break;
			case SL_SPECULAR:
				if( din.specularImage != NULL )
				{
					finish();
				}
				din.specularImage = surfaceStage->texture.image;
				din.vertexColor = surfaceStage->vertexColor;
				SetupInteractionStage( surfaceStage, surfaceRegs, lightColorOne, din.specularMatrix, din.specularColor.ToFloatPtr() );
				break;
			default:
				break;
		}
	}

	// the final interaction
	finish();
	return numInteractions;
}

// A triangle of a merged world draw. key: its indexes turned so the smallest is first, the same triangle of two
// lights' light tris compares equal. v: as the surface has it, what is drawn: the rasterizer interpolates the depth
// from the first vertex, a turned triangle gets other low bits of depth than the depth pass gave it and fails the
// depth equal test in stripes. mask: the slots that light it.
struct forwardTri_t
{
	uint32	key[3];
	uint32	v[3];
	uint32	mask;
};

// triangles of a draw that the same slots light: one draw with those slots on (rpUser0)
struct forwardRange_t
{
	uint32	mask;
	int		firstIndex;		// in the index upload
	int		numIndexes;
};

static int R_CompareForwardTris( const void* a, const void* b )
{
	const forwardTri_t* ta = ( const forwardTri_t* )a;
	const forwardTri_t* tb = ( const forwardTri_t* )b;
	for( int i = 0; i < 3; i++ )
	{
		if( ta->key[i] != tb->key[i] )
		{
			return ( ta->key[i] < tb->key[i] ) ? -1 : 1;
		}
	}
	return 0;
}

static void R_AppendForwardTris( idList<forwardTri_t>& tris, const drawSurf_t* surf, uint32 mask )
{
	const uint32 baseVertex = ( uint32 )( ( ( surf->ambientCache >> VERTCACHE_OFFSET_SHIFT ) & VERTCACHE_OFFSET_MASK ) / sizeof( idDrawVert ) );
	const triIndex_t* in = surf->staticIndexes;
	for( int j = 0; j + 2 < surf->numIndexes; j += 3 )
	{
		const uint32 a = baseVertex + in[j + 0];
		const uint32 b = baseVertex + in[j + 1];
		const uint32 c = baseVertex + in[j + 2];
		forwardTri_t& tri = tris.Alloc();
		tri.mask = mask;
		tri.v[0] = a;
		tri.v[1] = b;
		tri.v[2] = c;
		if( a <= b && a <= c )
		{
			tri.key[0] = a;
			tri.key[1] = b;
			tri.key[2] = c;
		}
		else if( b <= a && b <= c )
		{
			tri.key[0] = b;
			tri.key[1] = c;
			tri.key[2] = a;
		}
		else
		{
			tri.key[0] = c;
			tri.key[1] = a;
			tri.key[2] = b;
		}
	}
}

/*
==================
R_ForwardStaticGeo

The front end's triangles of a view surface when the back end may read them: a static model's (vertexes in the
static buffer, no joints), which nothing writes or frees while a frame is drawn. NULL for the rest.
==================
*/
static const srfTriangles_t* R_ForwardStaticGeo( const drawSurf_t* viewSurf )
{
	if( viewSurf->jointCache != 0 || !vertexCache.CacheIsStatic( viewSurf->ambientCache ) )
	{
		return NULL;
	}
	return viewSurf->frontEndGeo;
}

/*
==================
R_ForwardPairTriangles

The triangles of a model surface the interaction of a pair draws, as a bit per triangle of the surface (tri): NULL
for all of them (the interaction lights the back faces too, the triangles out of the light's volume get nothing,
or the light tris hold all of them). False when that can't be told: the interactions keep the surface.
==================
*/
static bool R_ForwardPairTriangles( const drawSurf_t* pairSurf, const srfTriangles_t* tri, idList<uint32>& scratch, const uint32*& bits )
{
	bits = NULL;
	if( pairSurf->lightBackFaces || pairSurf->numIndexes >= tri->numIndexes )
	{
		return true;
	}
	if( pairSurf->lightTrisBits != NULL )
	{
		bits = pairSurf->lightTrisBits;
		return true;
	}
	if( pairSurf->staticIndexes == NULL || tri->indexes == NULL )
	{
		return false;
	}
	// a world surface's light tris on the CPU: its triangles in order, R_LightTrisBits
	const int numTris = tri->numIndexes / 3;
	scratch.SetNum( ( numTris + 31 ) >> 5 );
	memset( scratch.Ptr(), 0, scratch.Num() * sizeof( uint32 ) );
	const triIndex_t* light = pairSurf->staticIndexes;
	int l = 0;
	for( int t = 0; t < numTris && l + 2 < pairSurf->numIndexes; t++ )
	{
		const triIndex_t* in = &tri->indexes[t * 3];
		if( in[0] == light[l] && in[1] == light[l + 1] && in[2] == light[l + 2] )
		{
			scratch[t >> 5] |= 1u << ( t & 31 );
			l += 3;
		}
	}
	bits = scratch.Ptr();
	return true;
}

/*
==================
idRenderBackend::DrawForwardLightBatches

The surfaces that batchable lights reach, see the top of this section. Runs before the lights
are drawn one by one, which skip what this lit (drawSurf_t::forwardBatched).
==================
*/
void idRenderBackend::DrawForwardLightBatches()
{
	if( !r_lightBatching.GetBool() || s_numLightBatchLights < 1 || numLightBatchEntries < 1 )
	{
		return;
	}

	struct forwardPair_t
	{
		int				light;		// s_lightBatchLights
		drawSurf_t*		surf;		// the light's interaction surface
		int				next;		// the next pair of the group, -1
	};
	struct forwardGroup_t
	{
		const viewEntity_t*		space;
		const void*				geo;
		const idMaterial*		material;
		const drawSurf_t*		viewSurf;
		int						firstPair;
		int						numPairs;
		int						numEntries;
		int						firstChunk;		// its draws of slots follow each other
		int						numChunks;
		bool					world;			// drawn with the world surfaces of its material and slots
	};
	// the slots of one draw of a group
	struct forwardChunk_t
	{
		int				group;
		int				numSlots;
		int				entries[LIGHT_BATCH_SLOTS];
		int				pairs[LIGHT_BATCH_SLOTS];		// the pair of the slot's light, for its surface
		bool			backFacesDark[LIGHT_BATCH_SLOTS];
		bool			shadows;
		idScreenRect	scissor;
		int				bucket;			// world: forwardBucket_t
		int				nextInBucket;
		int				dataBlock;		// in the uniform buffer upload, -1 none
		int				firstRange;		// model: its triangles by the slots that light them, when not all of them light
		int				numRanges;		// all triangles (0: the surface's own draw, instances allowed)
	};
	// world surfaces of one material with the same slots, one draw
	struct forwardBucket_t
	{
		int				firstChunk;
		int				lastChunk;
		int				numChunks;
		int				firstIndex;		// in the index upload
		int				numIndexes;
		int				firstRange;		// its triangles by the slots that light them
		int				numRanges;
	};

	// heap objects: nothing here may run a destructor at exit()
	static idList<forwardPair_t>* pairList = new idList<forwardPair_t>();
	static idList<forwardGroup_t>* groupList = new idList<forwardGroup_t>();
	static idList<forwardChunk_t>* chunkList = new idList<forwardChunk_t>();
	static idList<forwardBucket_t>* bucketList = new idList<forwardBucket_t>();
	static idList<int>* hashList = new idList<int>();
	static idList<const drawSurf_t*>* viewSurfHashList = new idList<const drawSurf_t*>();
	static idList<float>* dataList = new idList<float>();
	static idList<uint32>* indexList = new idList<uint32>();
	static idList<forwardTri_t>* triList = new idList<forwardTri_t>();
	static idList<forwardTri_t>* bucketTriList = new idList<forwardTri_t>();
	static idList<forwardRange_t>* rangeList = new idList<forwardRange_t>();
	static idList<uint32>* maskList = new idList<uint32>();
	static idList<uint32>* bitsList = new idList<uint32>();
	idList<forwardPair_t>& pairs = *pairList;
	idList<forwardGroup_t>& groups = *groupList;
	idList<forwardChunk_t>& chunks = *chunkList;
	idList<forwardBucket_t>& buckets = *bucketList;
	idList<int>& groupHash = *hashList;
	idList<const drawSurf_t*>& viewSurfHash = *viewSurfHashList;
	idList<float>& data = *dataList;
	idList<uint32>& indexes = *indexList;
	idList<forwardTri_t>& tris = *triList;
	idList<forwardTri_t>& bucketTris = *bucketTriList;
	idList<forwardRange_t>& ranges = *rangeList;
	idList<uint32>& triMasks = *maskList;
	idList<uint32>& bitsScratch = *bitsList;
	static bool listsSized = false;
	if( !listsSized )
	{
		pairs.SetGranularity( 1024 );
		groups.SetGranularity( 1024 );
		chunks.SetGranularity( 1024 );
		buckets.SetGranularity( 256 );
		data.SetGranularity( 16384 );
		indexes.SetGranularity( 65536 );
		tris.SetGranularity( 16384 );
		bucketTris.SetGranularity( 16384 );
		ranges.SetGranularity( 1024 );
		triMasks.SetGranularity( 16384 );
		listsSized = true;
	}
	pairs.SetNum( 0 );
	groups.SetNum( 0 );
	chunks.SetNum( 0 );
	buckets.SetNum( 0 );
	data.SetNum( 0 );
	indexes.SetNum( 0 );
	ranges.SetNum( 0 );

	auto hashOf = []( const viewEntity_t * space, const void* geo, const idMaterial * material ) -> uint32
	{
		const uint64 h = ( ( uint64 )( uintptr_t )space * 31u ) ^ ( ( uint64 )( uintptr_t )geo * 131u ) ^ ( ( uint64 )( uintptr_t )material * 7u );
		return ( uint32 )( h ^ ( h >> 15 ) ^ ( h >> 32 ) );
	};

	//-------------------------------------------------
	// the surfaces of the view by model surface, to draw all of their triangles once
	//-------------------------------------------------
	const int hashSize = idMath::CeilPowerOfTwo( Max( 64, viewDef->numDrawSurfs * 2 ) );
	viewSurfHash.SetNum( hashSize );
	memset( viewSurfHash.Ptr(), 0, hashSize * sizeof( const drawSurf_t* ) );
	for( int i = 0; i < viewDef->numDrawSurfs; i++ )
	{
		const drawSurf_t* surf = viewDef->drawSurfs[i];
		if( surf->frontEndGeo == NULL || surf->material == NULL )
		{
			continue;
		}
		uint32 slot = hashOf( surf->space, surf->frontEndGeo, surf->material ) & ( hashSize - 1 );
		while( viewSurfHash[slot] != NULL )
		{
			slot = ( slot + 1 ) & ( hashSize - 1 );
		}
		viewSurfHash[slot] = surf;
	}
	auto findViewSurf = [&]( const viewEntity_t * space, const void* geo, const idMaterial * material ) -> const drawSurf_t*
	{
		uint32 slot = hashOf( space, geo, material ) & ( hashSize - 1 );
		while( viewSurfHash[slot] != NULL )
		{
			const drawSurf_t* surf = viewSurfHash[slot];
			if( surf->space == space && surf->frontEndGeo == geo && surf->material == material )
			{
				return surf;
			}
			slot = ( slot + 1 ) & ( hashSize - 1 );
		}
		return NULL;
	};

	//-------------------------------------------------
	// the pairs of light and surface, grouped by model surface
	//-------------------------------------------------
	groupHash.SetNum( hashSize );
	memset( groupHash.Ptr(), -1, hashSize * sizeof( int ) );
	for( int li = 0; li < s_numLightBatchLights; li++ )
	{
		const lightBatchLight_t& light = s_lightBatchLights[li];
		drawSurf_t* chains[2] = { light.vLight->localInteractions, light.vLight->globalInteractions };
		for( int c = 0; c < 2; c++ )
		{
			for( drawSurf_t* surf = chains[c]; surf != NULL; surf = surf->nextOnLight )
			{
				// merged with the light's other world surfaces of the material: drawn with the group
				if( surf->mergedGroup != 0 || surf->frontEndGeo == NULL || surf->material == NULL || surf->material->Coverage() == MC_TRANSLUCENT )
				{
					continue;
				}

				uint32 slot = hashOf( surf->space, surf->frontEndGeo, surf->material ) & ( hashSize - 1 );
				int group = -1;
				while( groupHash[slot] != -1 )
				{
					const forwardGroup_t& g = groups[groupHash[slot]];
					if( g.space == surf->space && g.geo == surf->frontEndGeo && g.material == surf->material )
					{
						group = groupHash[slot];
						break;
					}
					slot = ( slot + 1 ) & ( hashSize - 1 );
				}
				if( group == -1 )
				{
					if( groups.Num() >= hashSize / 2 )
					{
						continue;
					}
					forwardGroup_t g;
					g.space = surf->space;
					g.geo = surf->frontEndGeo;
					g.material = surf->material;
					g.viewSurf = NULL;
					g.firstPair = -1;
					g.numPairs = 0;
					g.numEntries = 0;
					g.firstChunk = 0;
					g.numChunks = 0;
					g.world = false;
					group = groups.Append( g );
					groupHash[slot] = group;
				}

				forwardPair_t pair;
				pair.light = li;
				pair.surf = surf;
				pair.next = groups[group].firstPair;
				groups[group].firstPair = pairs.Append( pair );
				groups[group].numPairs++;
				groups[group].numEntries += light.numEntries;
			}
		}
	}

	//-------------------------------------------------
	// the draws of the groups: their lights by light, cut into LIGHT_BATCH_SLOTS slots
	//-------------------------------------------------
	bool lightUsed[MAX_LIGHT_BATCH_LIGHTS];
	memset( lightUsed, 0, sizeof( lightUsed ) );
	for( int gi = 0; gi < groups.Num(); gi++ )
	{
		forwardGroup_t& group = groups[gi];
		group.viewSurf = findViewSurf( group.space, group.geo, group.material );
		if( group.viewSurf == NULL || group.viewSurf->numIndexes <= 0 || group.numPairs > MAX_LIGHT_BATCH_LIGHTS )
		{
			continue;
		}

		// the world surfaces with the triangles every light lit, the others whole
		bool world = R_WorldMergeable( group.viewSurf );
		for( int p = group.firstPair; p != -1 && world; p = pairs[p].next )
		{
			world = R_WorldMergeable( pairs[p].surf );
		}

		// one light stage on a model surface: its interaction draw is as good. A world surface is
		// drawn with the others of its material and light anyway, WorldMergePass didn't merge them
		if( group.numEntries < 2 && !world )
		{
			continue;
		}

		// more interactions than a draw loop takes: the light by light draws
		const int numInteractions = CollectSurfaceInteractions( group.viewSurf, false, NULL, 0 );
		if( numInteractions > MAX_FORWARD_INTERACTIONS )
		{
			continue;
		}

		// a skinned model needs the skinned programs, the driver may not have them
		if( group.viewSurf->jointCache != 0 )
		{
			bool shadowMapped = false;
			for( int p = group.firstPair; p != -1 && !shadowMapped; p = pairs[p].next )
			{
				const lightBatchLight_t& light = s_lightBatchLights[pairs[p].light];
				shadowMapped = lightBatchEntries[light.firstEntry].shadowMapped;
			}
			if( !renderProgManager.ForwardLightsShadersReady( false, true ) || ( shadowMapped && !renderProgManager.ForwardLightsShadersReady( true, true ) ) )
			{
				continue;
			}
		}

		if( numInteractions == 0 )
		{
			// nothing to light, the interactions would find the same
			for( int p = group.firstPair; p != -1; p = pairs[p].next )
			{
				pairs[p].surf->forwardBatched = true;
			}
			continue;
		}

		// a model surface whose interactions left the triangles facing away from their light out: each slot lights
		// exactly the triangles of its interaction, the surface is drawn by the slots that light its triangles (needs
		// them on the CPU and its vertexes in the static buffer). What can't be told stays with the interactions.
		if( !world )
		{
			// The front end's triangles are read for a static model alone. An animated one's belong to the front
			// end, which is already at the next frame while this one is drawn: it writes them again there, and
			// frees them when the entity or its model goes (ThreadSanitizer: idMD5Mesh::UpdateSurface in a job
			// against this function). The draw surface carries its own count of indexes.
			const srfTriangles_t* tri = R_ForwardStaticGeo( group.viewSurf );
			const int fullIndexes = tri != NULL ? tri->numIndexes : group.viewSurf->numIndexes;
			bool exact = true;
			for( int p = group.firstPair; p != -1 && exact; p = pairs[p].next )
			{
				const drawSurf_t* pairSurf = pairs[p].surf;
				if( pairSurf->lightBackFaces || pairSurf->numIndexes >= fullIndexes )
				{
					continue;
				}
				const uint32* bits = NULL;
				exact = ( tri != NULL && tri->indexes != NULL && group.viewSurf->numIndexes == tri->numIndexes
						  && R_ForwardPairTriangles( pairSurf, tri, bitsScratch, bits ) );
			}
			if( !exact )
			{
				continue;
			}
		}

		// by light, the same lights make the same slots on every surface
		int sorted[MAX_LIGHT_BATCH_LIGHTS];
		int numSorted = 0;
		for( int p = group.firstPair; p != -1; p = pairs[p].next )
		{
			int j = numSorted++;
			for( ; j > 0 && pairs[sorted[j - 1]].light > pairs[p].light; j-- )
			{
				sorted[j] = sorted[j - 1];
			}
			sorted[j] = p;
		}

		group.world = world;
		group.firstChunk = chunks.Num();
		forwardChunk_t chunk;
		memset( &chunk, 0, sizeof( chunk ) );
		chunk.group = gi;
		chunk.scissor.Clear();
		chunk.bucket = -1;
		chunk.nextInBucket = -1;
		chunk.dataBlock = -1;
		for( int s = 0; s < numSorted; s++ )
		{
			const int p = sorted[s];
			const lightBatchLight_t& light = s_lightBatchLights[pairs[p].light];
			for( int e = 0; e < light.numEntries; e++ )
			{
				if( chunk.numSlots == LIGHT_BATCH_SLOTS )
				{
					chunks.Append( chunk );
					chunk.numSlots = 0;
					chunk.shadows = false;
					chunk.scissor.Clear();
				}
				const int entryIndex = light.firstEntry + e;
				chunk.entries[chunk.numSlots] = entryIndex;
				chunk.pairs[chunk.numSlots] = p;
				chunk.backFacesDark[chunk.numSlots] = !pairs[p].surf->lightBackFaces;
				chunk.shadows = chunk.shadows || lightBatchEntries[entryIndex].shadowMapped;
				chunk.scissor.Union( lightBatchEntries[entryIndex].rect );
				chunk.numSlots++;
			}
			// the multi light draws light the pair, its interactions are skipped
			pairs[p].surf->forwardBatched = true;
			lightUsed[pairs[p].light] = true;
		}
		if( chunk.numSlots > 0 )
		{
			chunks.Append( chunk );
		}
		group.numChunks = chunks.Num() - group.firstChunk;
	}

	//-------------------------------------------------
	// world surfaces of a material with the same slots: one draw
	//-------------------------------------------------
	auto sameSlots = []( const forwardChunk_t & a, const forwardChunk_t & b ) -> bool
	{
		if( a.numSlots != b.numSlots )
		{
			return false;
		}
		for( int s = 0; s < a.numSlots; s++ )
		{
			if( a.entries[s] != b.entries[s] || a.backFacesDark[s] != b.backFacesDark[s] )
			{
				return false;
			}
		}
		return true;
	};
	const int bucketHashSize = idMath::CeilPowerOfTwo( Max( 64, chunks.Num() * 2 ) );
	groupHash.SetNum( bucketHashSize );
	memset( groupHash.Ptr(), -1, bucketHashSize * sizeof( int ) );
	for( int ci = 0; ci < chunks.Num(); ci++ )
	{
		forwardChunk_t& chunk = chunks[ci];
		const forwardGroup_t& group = groups[chunk.group];
		if( !group.world )
		{
			continue;
		}

		uint32 h = ( uint32 )( ( uintptr_t )group.material >> 4 ) * 2654435761u;
		for( int s = 0; s < chunk.numSlots; s++ )
		{
			h = ( h ^ ( uint32 )( chunk.entries[s] * 2 + ( chunk.backFacesDark[s] ? 1 : 0 ) ) ) * 16777619u;
		}
		uint32 slot = ( h ^ ( h >> 16 ) ) & ( bucketHashSize - 1 );
		int bucket = -1;
		while( groupHash[slot] != -1 )
		{
			const forwardBucket_t& b = buckets[groupHash[slot]];
			const forwardChunk_t& first = chunks[b.firstChunk];
			if( sameSlots( first, chunk ) && R_WorldMergeSameMaterial( groups[first.group].viewSurf, group.viewSurf ) )
			{
				bucket = groupHash[slot];
				break;
			}
			slot = ( slot + 1 ) & ( bucketHashSize - 1 );
		}
		if( bucket == -1 )
		{
			forwardBucket_t b;
			b.firstChunk = ci;
			b.lastChunk = ci;
			b.numChunks = 1;
			b.firstIndex = 0;
			b.numIndexes = 0;
			bucket = buckets.Append( b );
			groupHash[slot] = bucket;
		}
		else
		{
			chunks[buckets[bucket].lastChunk].nextInBucket = ci;
			buckets[bucket].lastChunk = ci;
			buckets[bucket].numChunks++;
		}
		chunk.bucket = bucket;
	}

	// The triangles of a bucket: what the lights of each surface lit, once, each with the slots whose light tris hold it
	// (a light of several stages has several slots). Drawn by those slots, a draw per set of slots: a slot lights exactly
	// the triangles its interaction would, the ones facing away from it included or not, as the light tris have them.
	for( int bi = 0; bi < buckets.Num(); bi++ )
	{
		forwardBucket_t& bucket = buckets[bi];
		bucket.firstIndex = indexes.Num();
		bucketTris.SetNum( 0 );
		for( int ci = bucket.firstChunk; ci != -1; ci = chunks[ci].nextInBucket )
		{
			const forwardChunk_t& chunk = chunks[ci];

			int lightPairs[LIGHT_BATCH_SLOTS];
			uint32 lightSlots[LIGHT_BATCH_SLOTS];
			int numLightPairs = 0;
			for( int s = 0; s < chunk.numSlots; s++ )
			{
				int k = 0;
				while( k < numLightPairs && lightPairs[k] != chunk.pairs[s] )
				{
					k++;
				}
				if( k == numLightPairs )
				{
					lightPairs[numLightPairs] = chunk.pairs[s];
					lightSlots[numLightPairs] = 0;
					numLightPairs++;
				}
				lightSlots[k] |= 1u << s;
			}

			tris.SetNum( 0 );
			for( int k = 0; k < numLightPairs; k++ )
			{
				R_AppendForwardTris( tris, pairs[lightPairs[k]].surf, lightSlots[k] );
			}
			if( numLightPairs > 1 && tris.Num() > 1 )
			{
				qsort( tris.Ptr(), tris.Num(), sizeof( forwardTri_t ), R_CompareForwardTris );
			}
			for( int t = 0; t < tris.Num(); t++ )
			{
				if( t > 0 && numLightPairs > 1 && R_CompareForwardTris( &tris[t], &tris[t - 1] ) == 0 )
				{
					bucketTris[bucketTris.Num() - 1].mask |= tris[t].mask;
					continue;
				}
				bucketTris.Append( tris[t] );
			}
		}

		// by slots: stable, the order of the triangles of a set stays
		std::stable_sort( bucketTris.Ptr(), bucketTris.Ptr() + bucketTris.Num(), []( const forwardTri_t & a, const forwardTri_t & b )
		{
			return a.mask < b.mask;
		} );
		bucket.firstRange = ranges.Num();
		for( int t = 0; t < bucketTris.Num(); t++ )
		{
			if( t == 0 || bucketTris[t].mask != bucketTris[t - 1].mask )
			{
				forwardRange_t& range = ranges.Alloc();
				range.mask = bucketTris[t].mask;
				range.firstIndex = indexes.Num();
				range.numIndexes = 0;
			}
			indexes.Append( bucketTris[t].v[0] );
			indexes.Append( bucketTris[t].v[1] );
			indexes.Append( bucketTris[t].v[2] );
			ranges[ranges.Num() - 1].numIndexes += 3;
		}
		bucket.numRanges = ranges.Num() - bucket.firstRange;
		bucket.numIndexes = indexes.Num() - bucket.firstIndex;
	}

	// The model surfaces of which a slot doesn't light every triangle (R_ForwardPairTriangles): their triangles by the
	// slots that light them, in the same upload. The others are drawn whole, instanced across entities.
	for( int ci = 0; ci < chunks.Num(); ci++ )
	{
		forwardChunk_t& chunk = chunks[ci];
		const forwardGroup_t& group = groups[chunk.group];
		if( group.world )
		{
			continue;
		}
		// (a static model's triangles alone, as where the groups were taken)
		const srfTriangles_t* tri = R_ForwardStaticGeo( group.viewSurf );
		const int fullIndexes = tri != NULL ? tri->numIndexes : group.viewSurf->numIndexes;
		const int numTris = fullIndexes / 3;
		const uint32 allSlots = ( 1u << chunk.numSlots ) - 1;
		bool split = false;
		for( int s = 0; s < chunk.numSlots && !split; s++ )
		{
			const drawSurf_t* pairSurf = pairs[chunk.pairs[s]].surf;
			split = !( pairSurf->lightBackFaces || pairSurf->numIndexes >= fullIndexes );
		}
		if( !split || tri == NULL )
		{
			continue;
		}
		triMasks.SetNum( numTris );
		for( int t = 0; t < numTris; t++ )
		{
			triMasks[t] = allSlots;
		}
		for( int s = 0; s < chunk.numSlots; s++ )
		{
			const uint32* bits = NULL;
			if( !R_ForwardPairTriangles( pairs[chunk.pairs[s]].surf, tri, bitsScratch, bits ) || bits == NULL )
			{
				continue;	// (the group was only taken when it can be told: NULL is all of them)
			}
			for( int t = 0; t < numTris; t++ )
			{
				if( !( bits[t >> 5] & ( 1u << ( t & 31 ) ) ) )
				{
					triMasks[t] &= ~( 1u << s );
				}
			}
		}
		// absolute indexes into the static vertex buffer (DrawStaticIndexRange), by slots, a slotless triangle isn't lit
		const uint32 baseVertex = ( uint32 )( ( ( group.viewSurf->ambientCache >> VERTCACHE_OFFSET_SHIFT ) & VERTCACHE_OFFSET_MASK ) / sizeof( idDrawVert ) );
		chunk.firstRange = ranges.Num();
		for( uint32 mask = 1; mask <= allSlots; mask++ )
		{
			int first = -1;
			for( int t = 0; t < numTris; t++ )
			{
				if( triMasks[t] != mask )
				{
					continue;
				}
				if( first < 0 )
				{
					first = indexes.Num();
				}
				indexes.Append( baseVertex + tri->indexes[t * 3 + 0] );
				indexes.Append( baseVertex + tri->indexes[t * 3 + 1] );
				indexes.Append( baseVertex + tri->indexes[t * 3 + 2] );
			}
			if( first >= 0 )
			{
				forwardRange_t& range = ranges.Alloc();
				range.mask = mask;
				range.firstIndex = first;
				range.numIndexes = indexes.Num() - first;
			}
		}
		chunk.numRanges = ranges.Num() - chunk.firstRange;
		if( chunk.numRanges == 0 )
		{
			// no slot lights any of its triangles: drawn as nothing, still lit (its interactions would draw nothing)
			chunk.numRanges = -1;
		}
	}

	//-------------------------------------------------
	// the uploads: a block of slots per draw, the world indexes
	//-------------------------------------------------
	const int slotsVec4s = LIGHT_BATCH_SLOTS * LIGHT_BATCH_VEC4S;
	const int alignment = Max( 16, glConfig.uniformBufferOffsetAlignment );
	const int blockBytes = ( ( slotsVec4s * 16 + alignment - 1 ) / alignment ) * alignment;
	const int blockFloats = blockBytes / ( int )sizeof( float );
	int numBlocks = 0;
	for( int ci = 0; ci < chunks.Num(); ci++ )
	{
		forwardChunk_t& chunk = chunks[ci];
		// a world chunk is drawn by the first chunk of its bucket
		if( chunk.bucket < 0 || buckets[chunk.bucket].firstChunk == ci )
		{
			chunk.dataBlock = numBlocks++;
		}
	}
	if( numBlocks == 0 )
	{
		return;
	}
	data.SetNum( numBlocks * blockFloats );
	memset( data.Ptr(), 0, numBlocks * blockBytes );
	for( int ci = 0; ci < chunks.Num(); ci++ )
	{
		const forwardChunk_t& chunk = chunks[ci];
		if( chunk.dataBlock < 0 )
		{
			continue;
		}
		for( int s = 0; s < chunk.numSlots; s++ )
		{
			float* slotData = &data[chunk.dataBlock * blockFloats + s * LIGHT_BATCH_VEC4S * 4];
			memcpy( slotData, lightBatchEntries[chunk.entries[s]].data, sizeof( lightBatchEntries[0].data ) );
		}
	}

	unsigned int dataBuffer = 0;
	int dataOffset = 0;
	unsigned int indexBuffer = 0;
	int indexOffset = 0;
	const bool dataUploaded = UploadLightBatchData( data.Ptr(), data.Num() / 4, dataBuffer, dataOffset );
	const bool indexesUploaded = ( indexes.Num() == 0 ) || UploadLightBatchIndexes( indexes.Ptr(), indexes.Num(), indexBuffer, indexOffset );
	if( !dataUploaded || !indexesUploaded )
	{
		// what can't be drawn here the interactions light
		for( int ci = 0; ci < chunks.Num(); ci++ )
		{
			if( !dataUploaded || chunks[ci].bucket >= 0 || chunks[ci].numRanges != 0 )
			{
				for( int s = 0; s < chunks[ci].numSlots; s++ )
				{
					pairs[chunks[ci].pairs[s]].surf->forwardBatched = false;
				}
				chunks[ci].dataBlock = -1;
			}
		}
		if( !dataUploaded )
		{
			return;
		}
	}

	renderLog.OpenBlock( "RB_ForwardLightBatches" );

	// blended one one with depth equal, like RenderInteractions without the stencil test
	GL_State( GLS_SRCBLEND_ONE | GLS_DSTBLEND_ONE | GLS_DEPTHMASK | GLS_DEPTHFUNC_EQUAL | GLS_STENCIL_FUNC_ALWAYS );
	currentSpace = NULL;
	worldMergeSurf = NULL;
	bool globalsSet = false;
	int boundProgram = -1;
	int worldDraws = 0;
	int modelDraws = 0;

	auto bindProgram = [&]( bool skinned, bool shadows )
	{
		const int program = ( skinned ? 1 : 0 ) | ( shadows ? 2 : 0 );
		if( program != boundProgram )
		{
			renderProgManager.BindShader_ForwardLights( skinned, shadows );
			boundProgram = program;
		}
		if( !globalsSet )
		{
			LightBatchSetGlobals();
			LightBatchBindShadowImages( 3, 4, 5 );
			globalsSet = true;
		}
	};
	auto setSpace = [&]( const viewEntity_t* space )
	{
		if( space == currentSpace )
		{
			return;
		}
		currentSpace = space;
		RB_SetMVP( space->mvp );

		// view space, the slots are in view space
		float modelViewMatrixTranspose[16];
		R_MatrixTranspose( space->modelViewMatrix, modelViewMatrixTranspose );
		SetVertexParms( RENDERPARM_MODELVIEWMATRIX_X, modelViewMatrixTranspose, 4 );
	};
	auto setInteraction = [&]( const drawInteraction_t& inter )
	{
		SetVertexParm( RENDERPARM_BUMPMATRIX_S, inter.bumpMatrix[0].ToFloatPtr() );
		SetVertexParm( RENDERPARM_BUMPMATRIX_T, inter.bumpMatrix[1].ToFloatPtr() );
		SetVertexParm( RENDERPARM_DIFFUSEMATRIX_S, inter.diffuseMatrix[0].ToFloatPtr() );
		SetVertexParm( RENDERPARM_DIFFUSEMATRIX_T, inter.diffuseMatrix[1].ToFloatPtr() );
		SetVertexParm( RENDERPARM_SPECULARMATRIX_S, inter.specularMatrix[0].ToFloatPtr() );
		SetVertexParm( RENDERPARM_SPECULARMATRIX_T, inter.specularMatrix[1].ToFloatPtr() );
		RB_SetVertexColorParms( inter.vertexColor );
		SetFragmentParm( RENDERPARM_DIFFUSEMODIFIER, inter.diffuseColor.ToFloatPtr() );
		SetFragmentParm( RENDERPARM_SPECULARMODIFIER, inter.specularColor.ToFloatPtr() );

		GL_SelectTexture( INTERACTION_TEXUNIT_BUMP );
		inter.bumpImage->Bind();
		GL_SelectTexture( INTERACTION_TEXUNIT_SPECULARMIX );
		inter.specularImage->Bind();
		GL_SelectTexture( INTERACTION_TEXUNIT_BASECOLOR );
		inter.diffuseImage->Bind();
	};
	auto setSlots = [&]( const forwardChunk_t & chunk )
	{
		GL_Scissor( viewDef->viewport.x1 + chunk.scissor.x1, viewDef->viewport.y1 + chunk.scissor.y1,
					chunk.scissor.x2 + 1 - chunk.scissor.x1, chunk.scissor.y2 + 1 - chunk.scissor.y1 );
		currentScissor = chunk.scissor;

		glBindBufferRange( GL_UNIFORM_BUFFER, 1, dataBuffer, dataOffset + chunk.dataBlock * blockBytes, slotsVec4s * 16 );
		for( int slot = 0; slot < chunk.numSlots; slot++ )
		{
			LightBatchBindSlot( slot, 6, lightBatchEntries[chunk.entries[slot]] );
		}
	};

	// the slots a draw lights (rpUser0, 1 = on): a range of triangles is lit by the slots whose light tris hold them
	auto setSlotMask = [&]( uint32 mask )
	{
		const float enabled[4] = { ( mask & 1 ) ? 1.0f : 0.0f, ( mask & 2 ) ? 1.0f : 0.0f, ( mask & 4 ) ? 1.0f : 0.0f, ( mask & 8 ) ? 1.0f : 0.0f };
		SetFragmentParm( RENDERPARM_USER0, enabled );
	};

	drawInteraction_t interactions[MAX_FORWARD_INTERACTIONS];

	// the world: a draw per bucket, interaction of its material and set of slots
	for( int bi = 0; bi < buckets.Num(); bi++ )
	{
		const forwardBucket_t& bucket = buckets[bi];
		const forwardChunk_t& chunk = chunks[bucket.firstChunk];
		if( chunk.dataBlock < 0 || bucket.numIndexes <= 0 || chunk.scissor.IsEmpty() )
		{
			continue;
		}
		const drawSurf_t* viewSurf = groups[chunk.group].viewSurf;
		const int numInteractions = Min( CollectSurfaceInteractions( viewSurf, false, interactions, MAX_FORWARD_INTERACTIONS ), MAX_FORWARD_INTERACTIONS );

		bindProgram( false, chunk.shadows );
		setSpace( viewSurf->space );
		setSlots( chunk );
		for( int ii = 0; ii < numInteractions; ii++ )
		{
			setInteraction( interactions[ii] );
			for( int ri = bucket.firstRange; ri < bucket.firstRange + bucket.numRanges; ri++ )
			{
				setSlotMask( ranges[ri].mask );
				DrawStaticIndexRange( indexBuffer, indexOffset + ranges[ri].firstIndex, ranges[ri].numIndexes );
				worldDraws++;
			}
		}
		pc.c_forwardBatchPairs += chunk.numSlots * bucket.numChunks;
	}

	// the model surfaces: the whole surface of the view, a draw per interaction and chunk. The chunks of one model
	// surface's triangles, material state and slots on several entities (the same lights reach them) are instances
	// of one draw: each instance's MVP and model view, as setSpace gives a single draw (the _instanced programs)
	struct forwardModelDraw_t
	{
		int		group;
		int		chunk;
	};
	static idList<forwardModelDraw_t>* modelDrawList = new idList<forwardModelDraw_t>();	// no destructor at exit()
	idList<forwardModelDraw_t>& modelDrawItems = *modelDrawList;
	modelDrawItems.SetNum( 0 );
	for( int gi = 0; gi < groups.Num(); gi++ )
	{
		const forwardGroup_t& group = groups[gi];
		if( group.world || group.numChunks == 0 )
		{
			continue;
		}
		for( int ci = group.firstChunk; ci < group.firstChunk + group.numChunks; ci++ )
		{
			if( chunks[ci].dataBlock >= 0 && !chunks[ci].scissor.IsEmpty() )
			{
				forwardModelDraw_t item;
				item.group = gi;
				item.chunk = ci;
				modelDrawItems.Append( item );
			}
		}
	}
	// the same triangles lit alike: geometry, material state, slots
	auto modelDrawKey = [&]( const forwardModelDraw_t & a, const forwardModelDraw_t & b ) -> int
	{
		const drawSurf_t* sa = groups[a.group].viewSurf;
		const drawSurf_t* sb = groups[b.group].viewSurf;
		if( sa->ambientCache != sb->ambientCache )
		{
			return sa->ambientCache < sb->ambientCache ? -1 : 1;
		}
		if( sa->indexCache != sb->indexCache )
		{
			return sa->indexCache < sb->indexCache ? -1 : 1;
		}
		if( sa->numIndexes != sb->numIndexes )
		{
			return sa->numIndexes < sb->numIndexes ? -1 : 1;
		}
		if( sa->material != sb->material )
		{
			return ( uintptr_t )sa->material < ( uintptr_t )sb->material ? -1 : 1;
		}
		if( sa->shaderRegisters != sb->shaderRegisters )
		{
			const int c = memcmp( sa->shaderRegisters, sb->shaderRegisters, sa->material->GetNumRegisters() * sizeof( float ) );
			if( c != 0 )
			{
				return c;
			}
		}
		const forwardChunk_t& ca = chunks[a.chunk];
		const forwardChunk_t& cb = chunks[b.chunk];
		// drawn by the slots of its triangles: its own draws, no instances
		if( ca.numRanges != 0 || cb.numRanges != 0 )
		{
			if( a.chunk != b.chunk )
			{
				return a.chunk < b.chunk ? -1 : 1;
			}
			return 0;
		}
		if( ca.numSlots != cb.numSlots )
		{
			return ca.numSlots < cb.numSlots ? -1 : 1;
		}
		for( int s = 0; s < ca.numSlots; s++ )
		{
			if( ca.entries[s] != cb.entries[s] )
			{
				return ca.entries[s] < cb.entries[s] ? -1 : 1;
			}
			if( ca.backFacesDark[s] != cb.backFacesDark[s] )
			{
				return ca.backFacesDark[s] ? 1 : -1;
			}
		}
		return 0;
	};
	// the instances of a draw: one model surface, its own vertexes and indexes, no skinning and no depth hack
	auto modelDrawInstanceable = [&]( const forwardModelDraw_t & item ) -> bool
	{
		const drawSurf_t* viewSurf = groups[item.group].viewSurf;
		return chunks[item.chunk].numRanges == 0 && viewSurf->jointCache == 0 && viewSurf->ambientCache != 0 && viewSurf->indexCache != 0
			   && !viewSurf->space->weaponDepthHack && viewSurf->space->modelDepthHack == 0.0f && !viewSurf->space->isGuiSurface
			   && renderProgManager.GPUInstancingShadersReady() && renderProgManager.ForwardLightsInstancedShadersReady( chunks[item.chunk].shadows );
	};
	if( modelDrawItems.Num() > 1 )
	{
		std::sort( modelDrawItems.Ptr(), modelDrawItems.Ptr() + modelDrawItems.Num(),
				   [&]( const forwardModelDraw_t & a, const forwardModelDraw_t & b )
		{
			const int c = modelDrawKey( a, b );
			return c != 0 ? c < 0 : ( a.group != b.group ? a.group < b.group : a.chunk < b.chunk );
		} );
	}

	static gpuInstanceData_t forwardInstances[MAX_GPU_INSTANCES_PER_DRAW];
	for( int first = 0; first < modelDrawItems.Num(); )
	{
		int last = first + 1;
		while( last < modelDrawItems.Num() && last - first < MAX_GPU_INSTANCES_PER_DRAW && modelDrawKey( modelDrawItems[first], modelDrawItems[last] ) == 0 )
		{
			last++;
		}
		const int numItems = last - first;
		const bool instanced = ( numItems > 1 ) && modelDrawInstanceable( modelDrawItems[first] );
		for( int k = first; k < last; k++ )
		{
			const forwardModelDraw_t& item = modelDrawItems[k];
			const forwardGroup_t& group = groups[item.group];
			const forwardChunk_t& chunk = chunks[item.chunk];

			// its own triangles, not a merged world group
			drawSurf_t surf = *group.viewSurf;
			surf.mergedGroup = 0;
			surf.staticIndexes = NULL;
			const bool skinned = ( surf.jointCache != 0 );
			const int numInteractions = Min( CollectSurfaceInteractions( &surf, false, interactions, MAX_FORWARD_INTERACTIONS ), MAX_FORWARD_INTERACTIONS );

			int numInstances = 1;
			if( instanced )
			{
				for( int n = 0; n < numItems; n++ )
				{
					R_FillGPUInstanceData( forwardInstances[n], groups[modelDrawItems[first + n].group].viewSurf, viewDef->renderView.vieworg );
				}
				numInstances = numItems;
				renderProgManager.BindShader_ForwardLightsInstanced( chunk.shadows );
				boundProgram = -1;
				if( !globalsSet )
				{
					LightBatchSetGlobals();
					LightBatchBindShadowImages( 3, 4, 5 );
					globalsSet = true;
				}
			}
			else
			{
				bindProgram( skinned, chunk.shadows );
				setSpace( surf.space );
			}
			setSlots( chunk );
			for( int ii = 0; ii < numInteractions; ii++ )
			{
				setInteraction( interactions[ii] );
				if( chunk.numRanges != 0 )
				{
					// by the slots that light its triangles
					for( int ri = chunk.firstRange; ri < chunk.firstRange + chunk.numRanges; ri++ )
					{
						setSlotMask( ranges[ri].mask );
						DrawStaticIndexRange( indexBuffer, indexOffset + ranges[ri].firstIndex, ranges[ri].numIndexes );
						modelDraws++;
					}
					continue;
				}
				setSlotMask( 15 );
				if( instanced )
				{
					DrawElementsWithCounters( &surf, forwardInstances, numInstances );
				}
				else
				{
					DrawElementsWithCounters( &surf );
				}
				modelDraws++;
			}
			pc.c_forwardBatchPairs += chunk.numSlots * numInstances;
			if( instanced )
			{
				// the uniforms hold no space now
				currentSpace = NULL;
				break;
			}
		}
		first = last;
	}

	pc.c_forwardWorldDraws += worldDraws;
	pc.c_forwardBatchDraws += modelDraws;
	for( int li = 0; li < s_numLightBatchLights; li++ )
	{
		pc.c_batchedLights += lightUsed[li] ? 1 : 0;
	}

	if( r_showLightBatches.GetBool() )
	{
		idLib::Printf( "multi light interactions: %d lights, %d light stages, %d surfaces; %d world draws for %d materials, %d model draws\n",
					   s_numLightBatchLights, numLightBatchEntries, groups.Num(), worldDraws, buckets.Num(), modelDraws );
	}

	GL_SelectTexture( 0 );
	renderProgManager.Unbind();
	currentSpace = NULL;
	renderLog.CloseBlock();
}

#endif // defined(ANDROID) && !defined(USE_VULKAN)

/*
==============================================================================================

DRAW INTERACTIONS

==============================================================================================
*/
/*
==================
idRenderBackend::DrawInteractions
==================
*/
void idRenderBackend::DrawInteractions( const viewDef_t* _viewDef )
{
	if( r_skipInteractions.GetBool() )
	{
		return;
	}
	
	renderLog.OpenMainBlock( MRB_DRAW_INTERACTIONS );
	renderLog.OpenBlock( "RB_DrawInteractions" );
	
	GL_SelectTexture( 0 );
	
	
	const bool useLightDepthBounds = r_useLightDepthBounds.GetBool() && !r_useShadowMapping.GetBool();

#if !defined(USE_VULKAN)
	drawCategory = DRAW_CATEGORY_LIGHTING;
#endif
#if defined(ANDROID) && !defined(USE_VULKAN)
	// multi light interactions: the lights that don't need the stencil buffer light a surface
	// several at once, what they lit is skipped below
	LightBatchBeginView( _viewDef );
	DrawForwardLightBatches();
#endif
	
	//
	// for each light, perform shadowing and adding
	//
	for( const viewLight_t* vLight = viewDef->viewLights; vLight != NULL; vLight = vLight->next )
	{
		// do fogging later
		if( vLight->lightShader->IsFogLight() )
		{
			continue;
		}
		if( vLight->lightShader->IsBlendLight() )
		{
			continue;
		}
		
		if( vLight->localInteractions == NULL && vLight->globalInteractions == NULL && vLight->translucentInteractions == NULL )
		{
			continue;
		}
		
		const idMaterial* lightShader = vLight->lightShader;
		renderLog.OpenBlock( lightShader->GetName() );

#if defined(ANDROID) && !defined(USE_VULKAN)
		pc.c_visibleLights++;
#endif

		// set the depth bounds for the whole light
		if( useLightDepthBounds )
		{
			GL_DepthBoundsTest( vLight->scissorRect.zmin, vLight->scissorRect.zmax );
		}
		
		// RB: shadow mapping
		if( r_useShadowMapping.GetBool() )
		{
#if !defined(USE_VULKAN)
			// lights in the shadow atlas had their shadow maps rendered before the frame
			const bool shadowMapsInAtlas = ( FindShadowAtlasLight( vLight ) != NULL );
#else
			const bool shadowMapsInAtlas = false;
#endif
			// ambient lights are drawn without shadows, their shadow maps were never read
			if( !shadowMapsInAtlas && vLight->globalShadows != NULL && !lightShader->IsAmbientLight() )
			{
				int	side, sideStop;

				if( vLight->parallel )
				{
					side = 0;
					sideStop = r_shadowMapSplits.GetInteger() + 1;
				}
				else if( vLight->pointLight )
				{
					if( r_shadowMapSingleSide.GetInteger() != -1 )
					{
						side = r_shadowMapSingleSide.GetInteger();
						sideStop = side + 1;
					}
					else
					{
						side = 0;
						sideStop = 6;
					}
				}
				else
				{
					side = -1;
					sideStop = 0;
				}

				for( ; side < sideStop ; side++ )
				{
					// a point light's side no visible lit surface is in: nothing reads it
					if( vLight->pointLight && !vLight->parallel && side >= 0 && vLight->shadowReceiverSides != 0 && r_shadowMapReceiverSides.GetBool()
							&& r_shadowMapSingleSide.GetInteger() == -1 && !( vLight->shadowReceiverSides & ( 1 << side ) ) )
					{
						pc.c_shadowMapSidesUnseen++;
						continue;
					}
					// Keep the shadow framebuffer bound while rendering all faces/splits for
					// this light. Switching back to the main target after every face can
					// force tile GPUs to flush and reload the main framebuffer repeatedly.
					ShadowMapPass( vLight->globalShadows, vLight, side, false );
				}

#if !defined(USE_VULKAN)
				// Restore the main render target once, after the complete shadow set.
				if( UseSceneFramebuffer() )
				{
					globalFramebuffers.hdrFBO->Bind();
				}
				else
				{
					Framebuffer::Unbind();
				}
#endif

				// go back from light view to default camera view
				ResetViewportAndScissorToDefaultCamera( _viewDef );
			}

			if( vLight->localInteractions != NULL )
			{
				renderLog.OpenBlock( "Local Light Interactions" );
				RenderInteractions( vLight->localInteractions, vLight, GLS_DEPTHFUNC_EQUAL, false, useLightDepthBounds );
				renderLog.CloseBlock();
			}

			if( vLight->globalInteractions != NULL )
			{
				renderLog.OpenBlock( "Global Light Interactions" );
				RenderInteractions( vLight->globalInteractions, vLight, GLS_DEPTHFUNC_EQUAL, false, useLightDepthBounds );
				renderLog.CloseBlock();
			}
		}
		else
		{
			// only need to clear the stencil buffer and perform stencil testing if there are shadows
			const bool performStencilTest = ( vLight->globalShadows != NULL || vLight->localShadows != NULL ) && !r_useShadowMapping.GetBool();
			
			// mirror flips the sense of the stencil select, and I don't want to risk accidentally breaking it
			// in the normal case, so simply disable the stencil select in the mirror case
			const bool useLightStencilSelect = ( r_useLightStencilSelect.GetBool() && viewDef->isMirror == false );
			
			if( performStencilTest )
			{
				if( useLightStencilSelect )
				{
					// write a stencil mask for the visible light bounds to hi-stencil
					StencilSelectLight( vLight );
				}
				else
				{
					// always clear whole S-Cull tiles
					idScreenRect rect = vLight->scissorRect;
					rect.x1 = ( vLight->scissorRect.x1 +  0 ) & ~15;
					rect.y1 = ( vLight->scissorRect.y1 +  0 ) & ~15;
					rect.x2 = ( vLight->scissorRect.x2 + 15 ) & ~15;
					rect.y2 = ( vLight->scissorRect.y2 + 15 ) & ~15;
					
					if( !currentScissor.Equals( rect ) && r_useScissor.GetBool() )
					{
						GL_Scissor( viewDef->viewport.x1 + rect.x1,
									viewDef->viewport.y1 + rect.y1,
									rect.x2 + 1 - rect.x1,
									rect.y2 + 1 - rect.y1 );
									
						currentScissor = rect;
					}
#if defined(ANDROID) && !defined(USE_VULKAN)
					StencilClearLight( vLight );
#else
					GL_State( GLS_DEFAULT );	// make sure stencil mask passes for the clear
					GL_Clear( false, false, true, STENCIL_SHADOW_TEST_VALUE, 0.0f, 0.0f, 0.0f, 0.0f, false );
#endif
				}
			}
			
			if( vLight->globalShadows != NULL )
			{
				renderLog.OpenBlock( "Global Light Shadows" );
				StencilShadowPass( vLight->globalShadows, vLight );
				renderLog.CloseBlock();
			}

			if( vLight->localInteractions != NULL )
			{
				renderLog.OpenBlock( "Local Light Interactions" );
				RenderInteractions( vLight->localInteractions, vLight, GLS_DEPTHFUNC_EQUAL, performStencilTest, useLightDepthBounds );
				renderLog.CloseBlock();
			}

			if( vLight->localShadows != NULL )
			{
				renderLog.OpenBlock( "Local Light Shadows" );
				StencilShadowPass( vLight->localShadows, vLight );
				renderLog.CloseBlock();
			}

			if( vLight->globalInteractions != NULL )
			{
				renderLog.OpenBlock( "Global Light Interactions" );
				RenderInteractions( vLight->globalInteractions, vLight, GLS_DEPTHFUNC_EQUAL, performStencilTest, useLightDepthBounds );
				renderLog.CloseBlock();
			}
		}
		// RB end
		
		if( vLight->translucentInteractions != NULL && !r_skipTranslucent.GetBool() )
		{
			renderLog.OpenBlock( "Translucent Interactions" );
			
			// Disable the depth bounds test because translucent surfaces don't work with
			// the depth bounds tests since they did not write depth during the depth pass.
			if( useLightDepthBounds )
			{
				GL_DepthBoundsTest( 0.0f, 0.0f );
			}
			
			// The depth buffer wasn't filled in for translucent surfaces, so they
			// can never be constrained to perforated surfaces with the depthfunc equal.
			
			// Translucent surfaces do not receive shadows. This is a case where a
			// shadow buffer solution would work but stencil shadows do not because
			// stencil shadows only affect surfaces that contribute to the view depth
			// buffer and translucent surfaces do not contribute to the view depth buffer.
			
			RenderInteractions( vLight->translucentInteractions, vLight, GLS_DEPTHFUNC_LESS, false, false );
			
			renderLog.CloseBlock();
		}
		
		renderLog.CloseBlock();
	}
	
	// disable stencil shadow test
	GL_State( GLS_DEFAULT );
	
	// unbind texture units
	GL_SelectTexture( 0 );
	
	// reset depth bounds
	if( useLightDepthBounds )
	{
		GL_DepthBoundsTest( 0.0f, 0.0f );
	}

#if !defined(USE_VULKAN)
	drawCategory = DRAW_CATEGORY_SCENE;
#endif

	renderLog.CloseBlock();
	renderLog.CloseMainBlock();
}

/*
=============================================================================================

NON-INTERACTION SHADER PASSES

=============================================================================================
*/

/*
=====================
idRenderBackend::DrawShaderPasses

Draw non-light dependent passes

If we are rendering Guis, the drawSurf_t::sort value is a depth offset that can
be multiplied by guiEye for polarity and screenSeparation for scale.
=====================
*/
int idRenderBackend::DrawShaderPasses( const drawSurf_t* const* const drawSurfs, const int numDrawSurfs,
									   const float guiStereoScreenOffset, const int stereoEye )
{
	// only obey skipAmbient if we are rendering a view
	if( viewDef->viewEntitys && r_skipAmbient.GetBool() )
	{
		return numDrawSurfs;
	}
	
	renderLog.OpenBlock( "RB_DrawShaderPasses" );
	
	GL_SelectTexture( 0 );
	
	currentSpace = ( const viewEntity_t* )1;	// using NULL makes /analyze think surf->space needs to be checked...
	float currentGuiStereoOffset = 0.0f;

#if defined(ANDROID) && !defined(USE_VULKAN)
	bool* gpuShaderPassConsumed = (bool*)_alloca( numDrawSurfs * sizeof( bool ) );
	memset( gpuShaderPassConsumed, 0, numDrawSurfs * sizeof( bool ) );
	int* gpuShaderPassChains = (int*)_alloca( ( numDrawSurfs > 0 ? numDrawSurfs : 1 ) * sizeof( int ) );
	// (with multi draws of base instances a chain holds a material's surfaces of the same buffers, whatever their geometry)
	const bool gpuShaderPassMixedGeometry = R_MixedGeometryInstancing();
	R_BuildGPUInstanceChains( drawSurfs, numDrawSurfs, gpuShaderPassChains, false, false, gpuShaderPassMixedGeometry );
	int gpuShaderPassBatchCount = 0;
	int gpuShaderPassDrawCallsSaved = 0;
#endif
	
	int i = 0;
	for( ; i < numDrawSurfs; i++ )
	{
#if defined(ANDROID) && !defined(USE_VULKAN)
		if( gpuShaderPassConsumed[i] )
		{
			continue;
		}
		gpuInstanceData_t gpuShaderPassInstances[MAX_GPU_INSTANCES_PER_DRAW];
		const drawSurf_t* gpuShaderPassInstanceSurfs[MAX_GPU_INSTANCES_PER_DRAW];
		const gpuInstanceData_t* gpuShaderPassInstanceData = NULL;
		int gpuShaderPassInstanceCount = 1;
		batchInstanceSurfs = NULL;
#endif
		const drawSurf_t* surf = drawSurfs[i];
		const idMaterial* shader = surf->material;
		
		if( !shader->HasAmbient() )
		{
			continue;
		}
		
		if( shader->IsPortalSky() )
		{
			continue;
		}
		
		// some deforms may disable themselves by setting numIndexes = 0
		if( surf->numIndexes == 0 )
		{
			continue;
		}
		
		if( shader->SuppressInSubview() )
		{
			continue;
		}
		
		if( viewDef->isXraySubview && surf->space->entityDef )
		{
			if( surf->space->entityDef->parms.xrayIndex != 2 )
			{
				continue;
			}
		}
		
		// we need to draw the post process shaders after we have drawn the fog lights
		if( shader->GetSort() >= SS_POST_PROCESS && !currentRenderCopied )
		{
			break;
		}
		
		// if we are rendering a 3D view and the surface's eye index doesn't match
		// the current view's eye index then we skip the surface
		// if the stereoEye value of a surface is 0 then we need to draw it for both eyes.
		const int shaderStereoEye = shader->GetStereoEye();
		const bool isEyeValid = game->GetCVarBool("stereoRender_swapEyes") ? ( shaderStereoEye == stereoEye ) : ( shaderStereoEye != stereoEye );
		if( ( stereoEye != 0 ) && ( shaderStereoEye != 0 ) && ( isEyeValid ) )
		{
			continue;
		}

#if defined(ANDROID) && !defined(USE_VULKAN)
		if( !viewDef->isXraySubview
			&& ( surf->extraGLState & ( GLS_SRCBLEND_BITS | GLS_DSTBLEND_BITS ) ) == 0
			&& R_GPUShaderPassMaterialInstanceable( shader ) )
		{
			gpuShaderPassInstanceCount = R_BuildGPUInstanceBatch( drawSurfs, numDrawSurfs, i,
					viewDef->renderView.vieworg, gpuShaderPassConsumed, gpuShaderPassChains, gpuShaderPassInstances,
					shader->Coverage() == MC_PERFORATED, gpuShaderPassInstanceSurfs, false, false, gpuShaderPassMixedGeometry );
			if( gpuShaderPassInstanceCount > 1 )
			{
				gpuShaderPassInstanceData = gpuShaderPassInstances;
				++gpuShaderPassBatchCount;
				gpuShaderPassDrawCallsSaved += gpuShaderPassInstanceCount - 1;
				// several geometries: the stages of this surface are multi draws, a command an instance
				if( gpuShaderPassMixedGeometry && !R_InstancesShareGeometry( gpuShaderPassInstanceSurfs, gpuShaderPassInstanceCount ) )
				{
					batchInstanceSurfs = gpuShaderPassInstanceSurfs;
				}
			}
		}
#endif
		
		renderLog.OpenBlock( shader->GetName() );
		
		// determine the stereoDepth offset
		// guiStereoScreenOffset will always be zero for 3D views, so the !=
		// check will never force an update due to the current sort value.
		const float thisGuiStereoOffset = guiStereoScreenOffset * surf->sort;
		
		// change the matrix and other space related vars if needed
		if( surf->space != currentSpace || thisGuiStereoOffset != currentGuiStereoOffset )
		{
			currentSpace = surf->space;
			currentGuiStereoOffset = thisGuiStereoOffset;
			
			const viewEntity_t* space = currentSpace;
			
			if( guiStereoScreenOffset != 0.0f )
			{
				RB_SetMVPWithStereoOffset( space->mvp, currentGuiStereoOffset );
			}
			else
			{
				RB_SetMVP( space->mvp );
			}
			
			// set eye position in local space
			idVec4 localViewOrigin( 1.0f );
			R_GlobalPointToLocal( space->modelMatrix, viewDef->renderView.vieworg, localViewOrigin.ToVec3() );
			SetVertexParm( RENDERPARM_LOCALVIEWORIGIN, localViewOrigin.ToFloatPtr() );
			
			// set model Matrix
			float modelMatrixTranspose[16];
			R_MatrixTranspose( space->modelMatrix, modelMatrixTranspose );
			SetVertexParms( RENDERPARM_MODELMATRIX_X, modelMatrixTranspose, 4 );
			
			// Set ModelView Matrix
			float modelViewMatrixTranspose[16];
			R_MatrixTranspose( space->modelViewMatrix, modelViewMatrixTranspose );
			SetVertexParms( RENDERPARM_MODELVIEWMATRIX_X, modelViewMatrixTranspose, 4 );
		}
		
		// change the scissor if needed
		if( !currentScissor.Equals( surf->scissorRect ) && r_useScissor.GetBool() )
		{
			GL_Scissor( viewDef->viewport.x1 + surf->scissorRect.x1,
						viewDef->viewport.y1 + surf->scissorRect.y1,
						surf->scissorRect.x2 + 1 - surf->scissorRect.x1,
						surf->scissorRect.y2 + 1 - surf->scissorRect.y1 );
						
			currentScissor = surf->scissorRect;
		}
		
		// get the expressions for conditionals / color / texcoords
		const float*	regs = surf->shaderRegisters;
		
		// set face culling appropriately
		uint64 cullMode;
		if( surf->space->isGuiSurface )
		{
			cullMode = GLS_CULL_TWOSIDED;
		}
		else
		{
			switch( shader->GetCullType() )
			{
				case CT_TWO_SIDED:
					cullMode = GLS_CULL_TWOSIDED;
					break;
					
				case CT_BACK_SIDED:
					cullMode = GLS_CULL_BACKSIDED;
					break;
					
				case CT_FRONT_SIDED:
				default:
					cullMode = GLS_CULL_FRONTSIDED;
					break;
			}
		}
		
		uint64 surfGLState = surf->extraGLState | cullMode;
		
		// set polygon offset if necessary
		
		if( shader->TestMaterialFlag( MF_POLYGONOFFSET ) )
		{
			surfGLState = GLS_POLYGON_OFFSET;
			
			// RB: make sure the pipeline of the current shader has dynamic polygon offset enabled
			//renderProgManager.CommitUniforms( surfGLState );
			
#if !defined( USE_VULKAN )
			GL_PolygonOffset( r_offsetFactor.GetFloat(), r_offsetUnits.GetFloat() * shader->GetPolygonOffset() );
#endif
		}
		
		for( int stage = 0; stage < shader->GetNumStages(); stage++ )
		{
			const shaderStage_t* pStage = shader->GetStage( stage );
			
			// check the enable condition
			if( regs[ pStage->conditionRegister ] == 0 )
			{
				continue;
			}
			
			// skip the stages involved in lighting
			if( pStage->lighting != SL_AMBIENT )
			{
				continue;
			}
			
			uint64 stageGLState = surfGLState;
			if( ( surfGLState & GLS_OVERRIDE ) == 0 )
			{
				stageGLState |= pStage->drawStateBits;
			}
			
			// skip if the stage is ( GL_ZERO, GL_ONE ), which is used for some alpha masks
			if( ( stageGLState & ( GLS_SRCBLEND_BITS | GLS_DSTBLEND_BITS ) ) == ( GLS_SRCBLEND_ZERO | GLS_DSTBLEND_ONE ) )
			{
				continue;
			}
			
			
			// see if we are a new-style stage
			newShaderStage_t* newStage = pStage->newStage;
			if( newStage != NULL )
			{
				//--------------------------
				//
				// new style stages
				//
				//--------------------------
				if( r_skipNewAmbient.GetBool() )
				{
					continue;
				}
				renderLog.OpenBlock( "New Shader Stage" );
				
				GL_State( stageGLState );
				
				renderProgManager.BindProgram( newStage->glslProgram );
				
				for( int j = 0; j < newStage->numVertexParms; j++ )
				{
					float parm[4];
					parm[0] = regs[ newStage->vertexParms[j][0] ];
					parm[1] = regs[ newStage->vertexParms[j][1] ];
					parm[2] = regs[ newStage->vertexParms[j][2] ];
					parm[3] = regs[ newStage->vertexParms[j][3] ];
					SetVertexParm( ( renderParm_t )( RENDERPARM_USER0 + j ), parm );
				}
				
				// set rpEnableSkinning if the shader has optional support for skinning
				if( surf->jointCache && renderProgManager.ShaderHasOptionalSkinning() )
				{
					const idVec4 skinningParm( 1.0f );
					SetVertexParm( RENDERPARM_ENABLE_SKINNING, skinningParm.ToFloatPtr() );
				}
				
				// bind texture units
				for( int j = 0; j < newStage->numFragmentProgramImages; j++ )
				{
					idImage* image = newStage->fragmentProgramImages[j];
					if( image != NULL )
					{
						GL_SelectTexture( j );
						image->Bind();
					}
				}
				
				// draw it
				DrawElementsWithCounters( surf );
				
				// clear rpEnableSkinning if it was set
				if( surf->jointCache && renderProgManager.ShaderHasOptionalSkinning() )
				{
					const idVec4 skinningParm( 0.0f );
					SetVertexParm( RENDERPARM_ENABLE_SKINNING, skinningParm.ToFloatPtr() );
				}
				
				GL_SelectTexture( 0 );
				renderProgManager.Unbind();
				
				renderLog.CloseBlock();
				continue;
			}
			
			//--------------------------
			//
			// old style stages
			//
			//--------------------------
			
			// set the color
			idVec4 color;
			color[0] = regs[ pStage->color.registers[0] ];
			color[1] = regs[ pStage->color.registers[1] ];
			color[2] = regs[ pStage->color.registers[2] ];
			color[3] = regs[ pStage->color.registers[3] ];
			
			// skip the entire stage if an add would be black
			if( ( stageGLState & ( GLS_SRCBLEND_BITS | GLS_DSTBLEND_BITS ) ) == ( GLS_SRCBLEND_ONE | GLS_DSTBLEND_ONE )
					&& color[0] <= 0 && color[1] <= 0 && color[2] <= 0 )
			{
				continue;
			}
			
			// skip the entire stage if a blend would be completely transparent
			if( ( stageGLState & ( GLS_SRCBLEND_BITS | GLS_DSTBLEND_BITS ) ) == ( GLS_SRCBLEND_SRC_ALPHA | GLS_DSTBLEND_ONE_MINUS_SRC_ALPHA )
					&& color[3] <= 0 )
			{
				continue;
			}
			
			stageVertexColor_t svc = pStage->vertexColor;
			
			renderLog.OpenBlock( "Old Shader Stage" );
			GL_Color( color );
			//GK: On Classic DOOM apply it's own builtin shader if the user want to, otherwise apply the shader that was applied in the first place (vertex_color)
			if (pStage->texture.image && r_useClShader.GetBool() && !idStr::Cmp(pStage->texture.image->GetName(), "_doomClassic")) {
				renderProgManager.BindShader_Classic();
			} else
			if( surf->space->isGuiSurface )
			{
				// Force gui surfaces to always be SVC_MODULATE
				svc = SVC_MODULATE;
				
				// use special shaders for bink cinematics
				if( pStage->texture.cinematic )
				{
					if( ( stageGLState & GLS_OVERRIDE ) != 0 )
					{
						// This is a hack... Only SWF Guis set GLS_OVERRIDE
						// Old style guis do not, and we don't want them to use the new GUI renederProg
						renderProgManager.BindShader_TextureVertexColor_sRGB();
					}
					else
					{
						renderProgManager.BindShader_TextureVertexColor();
					}
				}
				else
				{
					if( ( stageGLState & GLS_OVERRIDE ) != 0 )
					{
						// This is a hack... Only SWF Guis set GLS_OVERRIDE
						// Old style guis do not, and we don't want them to use the new GUI renderProg
						renderProgManager.BindShader_GUI();
					}
					else
					{
						if( surf->jointCache )
						{
							renderProgManager.BindShader_TextureVertexColorSkinned();
						}
						else
						{
							if( viewDef->is2Dgui && r_useHDR.GetBool())
							{
								// RB: 2D fullscreen drawing like warp or damage blend effects
								renderProgManager.BindShader_TextureVertexColor_sRGB();
							}
							else
							{
								renderProgManager.BindShader_TextureVertexColor();
							}
						}
					}
				}
			}
			else if( ( pStage->texture.texgen == TG_SCREEN ) || ( pStage->texture.texgen == TG_SCREEN2 ) )
			{
				renderProgManager.BindShader_TextureTexGenVertexColor();
			}
			else if( pStage->texture.cinematic )
			{
				renderProgManager.BindShader_Bink();
			}
			else
			{
				if( surf->jointCache )
				{
					renderProgManager.BindShader_TextureVertexColorSkinned();
				}
				else
				{
					renderProgManager.BindShader_TextureVertexColor();
				}
			}
			
			RB_SetVertexColorParms( svc );
			
			// bind the texture
			BindVariableStageImage( &pStage->texture, regs );
			
			if( pStage->privatePolygonOffset )
			{
				stageGLState |= GLS_POLYGON_OFFSET;
			}
			
			// set the state
			GL_State( stageGLState );
			
			// set privatePolygonOffset if necessary
#if defined( USE_VULKAN )
			if( shader->TestMaterialFlag( MF_POLYGONOFFSET ) || pStage->privatePolygonOffset )
			{
				// RB: make sure the pipeline of the current shader has dynamic polygon offset enabled
				renderProgManager.CommitUniforms( stageGLState );
				
				if( shader->TestMaterialFlag( MF_POLYGONOFFSET ) )
				{
					GL_PolygonOffset( r_offsetFactor.GetFloat(), r_offsetUnits.GetFloat() * shader->GetPolygonOffset() );
				}
				else
				{
					GL_PolygonOffset( r_offsetFactor.GetFloat(), r_offsetUnits.GetFloat() * pStage->privatePolygonOffset );
				}
			}
#else
			if( pStage->privatePolygonOffset )
			{
				GL_PolygonOffset( r_offsetFactor.GetFloat(), r_offsetUnits.GetFloat() * pStage->privatePolygonOffset );
			}
#endif
			
			PrepareStageTexturing( pStage, surf );
			
			// Draw standard UV stages with the per-instance MVP when possible.
#if defined(ANDROID) && !defined(USE_VULKAN)
			if( gpuShaderPassInstanceCount > 1 )
			{
				renderProgManager.BindShader_TextureVertexColorInstanced();
				DrawElementsWithCounters( surf, gpuShaderPassInstanceData, gpuShaderPassInstanceCount );
			}
			else
#endif
			{
				DrawElementsWithCounters( surf );
			}
			
			FinishStageTexturing( pStage, surf );
			
			// unset privatePolygonOffset if necessary
			if( pStage->privatePolygonOffset )
			{
				GL_PolygonOffset( r_offsetFactor.GetFloat(), r_offsetUnits.GetFloat() * shader->GetPolygonOffset() );
			}
			
			renderLog.CloseBlock();
		}
		
		renderLog.CloseBlock();
	}
#if defined(ANDROID) && !defined(USE_VULKAN)
	batchInstanceSurfs = NULL;
#endif
	
	GL_Color( 1.0f, 1.0f, 1.0f );
	
	// disable stencil shadow test
	GL_State( GLS_DEFAULT );
	
	GL_SelectTexture( 0 );

#if defined(ANDROID) && !defined(USE_VULKAN)
	if( r_gpuInstancingDebug.GetBool() && gpuShaderPassBatchCount > 0 )
	{
		idLib::Printf( "GPU instancing shader pass: %d batches, %d draw calls saved\n",
				gpuShaderPassBatchCount, gpuShaderPassDrawCallsSaved );
	}
#endif
	
	renderLog.CloseBlock();
	return i;
}

/*
=============================================================================================

BLEND LIGHT PROJECTION

=============================================================================================
*/

/*
=====================
idRenderBackend::T_BlendLight
=====================
*/
void idRenderBackend::T_BlendLight( const drawSurf_t* drawSurfs, const viewLight_t* vLight )
{
	currentSpace = NULL;

#if defined(ANDROID) && !defined(USE_VULKAN)
	int numBlendSurfs = 0;
	for( const drawSurf_t* scan = drawSurfs; scan != NULL; scan = scan->nextOnLight )
	{
		++numBlendSurfs;
	}
	const int blendAllocCount = numBlendSurfs > 0 ? numBlendSurfs : 1;
	const drawSurf_t** blendBatchSurfs = (const drawSurf_t**)_alloca( blendAllocCount * sizeof( const drawSurf_t* ) );
	bool* blendConsumed = (bool*)_alloca( blendAllocCount * sizeof( bool ) );
	int blendArrayIndex = 0;
	for( const drawSurf_t* scan = drawSurfs; scan != NULL; scan = scan->nextOnLight )
	{
		blendBatchSurfs[blendArrayIndex++] = scan;
	}
	memset( blendConsumed, 0, blendAllocCount * sizeof( bool ) );
	int* blendChains = (int*)_alloca( blendAllocCount * sizeof( int ) );
	R_BuildGPUInstanceChains( blendBatchSurfs, numBlendSurfs, blendChains, false );
	int blendBatchCount = 0;
	int blendDrawCallsSaved = 0;
	for( int blendIndex = 0; blendIndex < numBlendSurfs; ++blendIndex )
	{
		if( blendConsumed[blendIndex] )
		{
			continue;
		}
		const drawSurf_t* drawSurf = blendBatchSurfs[blendIndex];
		gpuInstanceData_t blendInstances[MAX_GPU_INSTANCES_PER_DRAW];
		const drawSurf_t* blendInstanceSurfs[MAX_GPU_INSTANCES_PER_DRAW];
		const gpuInstanceData_t* blendInstanceData = NULL;
		int blendInstanceCount = 1;
#else
	for( const drawSurf_t* drawSurf = drawSurfs; drawSurf != NULL; drawSurf = drawSurf->nextOnLight )
	{
#endif
		if( drawSurf->scissorRect.IsEmpty() )
		{
			continue;	// !@# FIXME: find out why this is sometimes being hit!
			// temporarily jump over the scissor and draw so the gl error callback doesn't get hit
		}
		
#if defined(ANDROID) && !defined(USE_VULKAN)
		// a merged world surface draws all world surfaces of the light, whatever their material
		worldMergeSurf = NULL;
		if( R_WorldMergeSkip( drawSurf ) )
		{
			continue;
		}
		if( R_IsWorldMergeGroupMember( drawSurf ) )
		{
			BeginWorldMergeGroup( drawSurf );
		}
#endif
		
#if defined(ANDROID) && !defined(USE_VULKAN)
		if( !drawSurf->jointCache )
		{
			blendInstanceCount = R_BuildGPUInstanceBatch( blendBatchSurfs, numBlendSurfs, blendIndex,
					viewDef->renderView.vieworg, blendConsumed, blendChains, blendInstances, true, blendInstanceSurfs );
			if( blendInstanceCount > 1 )
			{
				for( int instanceIndex = 0; instanceIndex < blendInstanceCount; ++instanceIndex )
				{
					R_FillTexGenGPUInstanceData( blendInstances[instanceIndex], blendInstanceSurfs[instanceIndex],
							viewDef->renderView.vieworg, vLight->lightProject );
				}
				blendInstanceData = blendInstances;
				++blendBatchCount;
				blendDrawCallsSaved += blendInstanceCount - 1;
			}
		}
#endif
		if( !currentScissor.Equals( drawSurf->scissorRect ) && r_useScissor.GetBool() )
		{
			// change the scissor
			GL_Scissor( viewDef->viewport.x1 + drawSurf->scissorRect.x1,
						viewDef->viewport.y1 + drawSurf->scissorRect.y1,
						drawSurf->scissorRect.x2 + 1 - drawSurf->scissorRect.x1,
						drawSurf->scissorRect.y2 + 1 - drawSurf->scissorRect.y1 );
						
			currentScissor = drawSurf->scissorRect;
		}
		
		if( drawSurf->space != currentSpace )
		{
			// change the matrix
			RB_SetMVP( drawSurf->space->mvp );
			
			// change the light projection matrix
			idPlane	lightProjectInCurrentSpace[4];
			for( int i = 0; i < 4; i++ )
			{
				R_GlobalPlaneToLocal( drawSurf->space->modelMatrix, vLight->lightProject[i], lightProjectInCurrentSpace[i] );
			}
			
			SetVertexParm( RENDERPARM_TEXGEN_0_S, lightProjectInCurrentSpace[0].ToFloatPtr() );
			SetVertexParm( RENDERPARM_TEXGEN_0_T, lightProjectInCurrentSpace[1].ToFloatPtr() );
			SetVertexParm( RENDERPARM_TEXGEN_0_Q, lightProjectInCurrentSpace[2].ToFloatPtr() );
			SetVertexParm( RENDERPARM_TEXGEN_1_S, lightProjectInCurrentSpace[3].ToFloatPtr() );	// falloff
			
			currentSpace = drawSurf->space;
		}
		
#if defined(ANDROID) && !defined(USE_VULKAN)
		if( blendInstanceCount > 1 )
		{
			renderProgManager.BindShader_BlendLightInstanced();
			DrawElementsWithCounters( drawSurf, blendInstanceData, blendInstanceCount );
		}
		else
		{
			renderProgManager.BindShader_BlendLight();
			DrawElementsWithCounters( drawSurf );
		}
#else
		DrawElementsWithCounters( drawSurf );
#endif
	}

#if defined(ANDROID) && !defined(USE_VULKAN)
	if( r_gpuInstancingDebug.GetBool() && blendBatchCount > 0 )
	{
		idLib::Printf( "GPU instancing blend-light pass: %d batches, %d draw calls saved\n",
				blendBatchCount, blendDrawCallsSaved );
	}
#endif
}

/*
=====================
idRenderBackend::BlendLight

Dual texture together the falloff and projection texture with a blend
mode to the framebuffer, instead of interacting with the surface texture
=====================
*/
void idRenderBackend::BlendLight( const drawSurf_t* drawSurfs, const drawSurf_t* drawSurfs2, const viewLight_t* vLight )
{
	if( drawSurfs == NULL )
	{
		return;
	}
	if( r_skipBlendLights.GetBool() )
	{
		return;
	}
	renderLog.OpenBlock( vLight->lightShader->GetName() );
	
	const idMaterial* lightShader = vLight->lightShader;
	const float*	 regs = vLight->shaderRegisters;
	
	// texture 1 will get the falloff texture
	GL_SelectTexture( 1 );
	vLight->falloffImage->Bind();
	
	// texture 0 will get the projected texture
	GL_SelectTexture( 0 );
	
	renderProgManager.BindShader_BlendLight();
	
	for( int i = 0; i < lightShader->GetNumStages(); i++ )
	{
		const shaderStage_t*	stage = lightShader->GetStage( i );
		
		if( !regs[ stage->conditionRegister ] )
		{
			continue;
		}
		
		GL_State( GLS_DEPTHMASK | stage->drawStateBits | GLS_DEPTHFUNC_EQUAL );
		
		GL_SelectTexture( 0 );
		stage->texture.image->Bind();
		
		if( stage->texture.hasMatrix )
		{
			RB_LoadShaderTextureMatrix( regs, &stage->texture );
		}
		
		// get the modulate values from the light, including alpha, unlike normal lights
		idVec4 lightColor;
		lightColor[0] = regs[ stage->color.registers[0] ];
		lightColor[1] = regs[ stage->color.registers[1] ];
		lightColor[2] = regs[ stage->color.registers[2] ];
		lightColor[3] = regs[ stage->color.registers[3] ];
		GL_Color( lightColor );
		
#if defined(ANDROID) && !defined(USE_VULKAN)
		// a merged group spans both chains, it is drawn once per stage
		++s_worldMergeStamp;
#endif
		T_BlendLight( drawSurfs, vLight );
		T_BlendLight( drawSurfs2, vLight );
	}
	
#if defined(ANDROID) && !defined(USE_VULKAN)
	worldMergeSurf = NULL;
#endif
	GL_SelectTexture( 0 );
	
	renderProgManager.Unbind();
	renderLog.CloseBlock();
}

/*
=========================================================================================================

FOG LIGHTS

=========================================================================================================
*/

/*
=====================
idRenderBackend::T_BasicFog
=====================
*/
void idRenderBackend::T_BasicFog( const drawSurf_t* drawSurfs, const idPlane fogPlanes[4], const idRenderMatrix* inverseBaseLightProject )
{
	currentSpace = NULL;

#if defined(ANDROID) && !defined(USE_VULKAN)
	int numFogSurfs = 0;
	for( const drawSurf_t* scan = drawSurfs; scan != NULL; scan = scan->nextOnLight )
	{
		++numFogSurfs;
	}
	const int fogAllocCount = numFogSurfs > 0 ? numFogSurfs : 1;
	const drawSurf_t** fogBatchSurfs = (const drawSurf_t**)_alloca( fogAllocCount * sizeof( const drawSurf_t* ) );
	bool* fogConsumed = (bool*)_alloca( fogAllocCount * sizeof( bool ) );
	int fogArrayIndex = 0;
	for( const drawSurf_t* scan = drawSurfs; scan != NULL; scan = scan->nextOnLight )
	{
		fogBatchSurfs[fogArrayIndex++] = scan;
	}
	memset( fogConsumed, 0, fogAllocCount * sizeof( bool ) );
	int* fogChains = (int*)_alloca( fogAllocCount * sizeof( int ) );
	R_BuildGPUInstanceChains( fogBatchSurfs, numFogSurfs, fogChains, false );
	int fogBatchCount = 0;
	int fogDrawCallsSaved = 0;
	for( int fogIndex = 0; fogIndex < numFogSurfs; ++fogIndex )
	{
		if( fogConsumed[fogIndex] )
		{
			continue;
		}
		const drawSurf_t* drawSurf = fogBatchSurfs[fogIndex];
		gpuInstanceData_t fogInstances[MAX_GPU_INSTANCES_PER_DRAW];
		const drawSurf_t* fogInstanceSurfs[MAX_GPU_INSTANCES_PER_DRAW];
		const gpuInstanceData_t* fogInstanceData = NULL;
		int fogInstanceCount = 1;
#else
	for( const drawSurf_t* drawSurf = drawSurfs; drawSurf != NULL; drawSurf = drawSurf->nextOnLight )
	{
#endif
		if( drawSurf->scissorRect.IsEmpty() )
		{
			continue;	// !@# FIXME: find out why this is sometimes being hit!
			// temporarily jump over the scissor and draw so the gl error callback doesn't get hit
		}
		
#if defined(ANDROID) && !defined(USE_VULKAN)
		// a merged world surface draws all world surfaces of the light, whatever their material
		worldMergeSurf = NULL;
		if( R_WorldMergeSkip( drawSurf ) )
		{
			continue;
		}
		if( R_IsWorldMergeGroupMember( drawSurf ) )
		{
			BeginWorldMergeGroup( drawSurf );
		}
#endif
		
#if defined(ANDROID) && !defined(USE_VULKAN)
		if( inverseBaseLightProject == NULL && !drawSurf->jointCache )
		{
			fogInstanceCount = R_BuildGPUInstanceBatch( fogBatchSurfs, numFogSurfs, fogIndex,
					viewDef->renderView.vieworg, fogConsumed, fogChains, fogInstances, true, fogInstanceSurfs );
			if( fogInstanceCount > 1 )
			{
				for( int instanceIndex = 0; instanceIndex < fogInstanceCount; ++instanceIndex )
				{
					R_FillTexGenGPUInstanceData( fogInstances[instanceIndex], fogInstanceSurfs[instanceIndex],
							viewDef->renderView.vieworg, fogPlanes );
				}
				fogInstanceData = fogInstances;
				++fogBatchCount;
				fogDrawCallsSaved += fogInstanceCount - 1;
			}
		}
#endif
		if( !currentScissor.Equals( drawSurf->scissorRect ) && r_useScissor.GetBool() )
		{
			// change the scissor
			GL_Scissor( viewDef->viewport.x1 + drawSurf->scissorRect.x1,
						viewDef->viewport.y1 + drawSurf->scissorRect.y1,
						drawSurf->scissorRect.x2 + 1 - drawSurf->scissorRect.x1,
						drawSurf->scissorRect.y2 + 1 - drawSurf->scissorRect.y1 );
						
			currentScissor = drawSurf->scissorRect;
		}
		
		if( drawSurf->space != currentSpace )
		{
			idPlane localFogPlanes[4];
			if( inverseBaseLightProject == NULL )
			{
				RB_SetMVP( drawSurf->space->mvp );
				for( int i = 0; i < 4; i++ )
				{
					R_GlobalPlaneToLocal( drawSurf->space->modelMatrix, fogPlanes[i], localFogPlanes[i] );
				}
			}
			else
			{
				idRenderMatrix invProjectMVPMatrix;
				idRenderMatrix::Multiply( viewDef->worldSpace.mvp, *inverseBaseLightProject, invProjectMVPMatrix );
				RB_SetMVP( invProjectMVPMatrix );
				for( int i = 0; i < 4; i++ )
				{
					inverseBaseLightProject->InverseTransformPlane( fogPlanes[i], localFogPlanes[i], false );
				}
			}
			
			SetVertexParm( RENDERPARM_TEXGEN_0_S, localFogPlanes[0].ToFloatPtr() );
			SetVertexParm( RENDERPARM_TEXGEN_0_T, localFogPlanes[1].ToFloatPtr() );
			SetVertexParm( RENDERPARM_TEXGEN_1_T, localFogPlanes[2].ToFloatPtr() );
			SetVertexParm( RENDERPARM_TEXGEN_1_S, localFogPlanes[3].ToFloatPtr() );
			
			currentSpace = ( inverseBaseLightProject == NULL ) ? drawSurf->space : NULL;
		}
		
		if( drawSurf->jointCache )
		{
			renderProgManager.BindShader_FogSkinned();
		}
		else
		{
#if defined(ANDROID) && !defined(USE_VULKAN)
			if( fogInstanceCount > 1 )
			{
				renderProgManager.BindShader_FogInstanced();
			}
			else
#endif
			{
				renderProgManager.BindShader_Fog();
			}
		}
		
#if defined(ANDROID) && !defined(USE_VULKAN)
		DrawElementsWithCounters( drawSurf, fogInstanceData, fogInstanceCount );
#else
		DrawElementsWithCounters( drawSurf );
#endif
	}

#if defined(ANDROID) && !defined(USE_VULKAN)
	if( r_gpuInstancingDebug.GetBool() && fogBatchCount > 0 )
	{
		idLib::Printf( "GPU instancing fog pass: %d batches, %d draw calls saved\n",
				fogBatchCount, fogDrawCallsSaved );
	}
#endif
}

/*
==================
idRenderBackend::FogPass
==================
*/
void idRenderBackend::FogPass( const drawSurf_t* drawSurfs,  const drawSurf_t* drawSurfs2, const viewLight_t* vLight )
{
	renderLog.OpenBlock( vLight->lightShader->GetName() );
	
	// find the current color and density of the fog
	const idMaterial* lightShader = vLight->lightShader;
	const float* regs = vLight->shaderRegisters;
	// assume fog shaders have only a single stage
	const shaderStage_t* stage = lightShader->GetStage( 0 );
	
	idVec4 lightColor;
	lightColor[0] = regs[ stage->color.registers[0] ];
	lightColor[1] = regs[ stage->color.registers[1] ];
	lightColor[2] = regs[ stage->color.registers[2] ];
	lightColor[3] = regs[ stage->color.registers[3] ];
	
	GL_Color( lightColor );
	
	// calculate the falloff planes
	float a;
	
	// if they left the default value on, set a fog distance of 500
	if( lightColor[3] <= 1.0f )
	{
		a = -0.5f / DEFAULT_FOG_DISTANCE;
	}
	else
	{
		// otherwise, distance = alpha color
		a = -0.5f / lightColor[3];
	}
	
	// texture 0 is the falloff image
	GL_SelectTexture( 0 );
	globalImages->fogImage->Bind();
	
	// texture 1 is the entering plane fade correction
	GL_SelectTexture( 1 );
	globalImages->fogEnterImage->Bind();
	
	// S is based on the view origin
	const float s = vLight->fogPlane.Distance( viewDef->renderView.vieworg );
	
	const float FOG_SCALE = 0.001f;
	
	idPlane fogPlanes[4];
	
	// S-0
	fogPlanes[0][0] = a * viewDef->worldSpace.modelViewMatrix[0 * 4 + 2];
	fogPlanes[0][1] = a * viewDef->worldSpace.modelViewMatrix[1 * 4 + 2];
	fogPlanes[0][2] = a * viewDef->worldSpace.modelViewMatrix[2 * 4 + 2];
	fogPlanes[0][3] = a * viewDef->worldSpace.modelViewMatrix[3 * 4 + 2] + 0.5f;
	
	// T-0
	fogPlanes[1][0] = 0.0f;//a * backEnd.viewDef->worldSpace.modelViewMatrix[0*4+0];
	fogPlanes[1][1] = 0.0f;//a * backEnd.viewDef->worldSpace.modelViewMatrix[1*4+0];
	fogPlanes[1][2] = 0.0f;//a * backEnd.viewDef->worldSpace.modelViewMatrix[2*4+0];
	fogPlanes[1][3] = 0.5f;//a * backEnd.viewDef->worldSpace.modelViewMatrix[3*4+0] + 0.5f;
	
	// T-1 will get a texgen for the fade plane, which is always the "top" plane on unrotated lights
	fogPlanes[2][0] = FOG_SCALE * vLight->fogPlane[0];
	fogPlanes[2][1] = FOG_SCALE * vLight->fogPlane[1];
	fogPlanes[2][2] = FOG_SCALE * vLight->fogPlane[2];
	fogPlanes[2][3] = FOG_SCALE * vLight->fogPlane[3] + FOG_ENTER;
	
	// S-1
	fogPlanes[3][0] = 0.0f;
	fogPlanes[3][1] = 0.0f;
	fogPlanes[3][2] = 0.0f;
	fogPlanes[3][3] = FOG_SCALE * s + FOG_ENTER;
	
	// draw it
	GL_State( GLS_DEPTHMASK | GLS_SRCBLEND_SRC_ALPHA | GLS_DSTBLEND_ONE_MINUS_SRC_ALPHA | GLS_DEPTHFUNC_EQUAL );
#if defined(ANDROID) && !defined(USE_VULKAN)
	// a merged group spans both chains, it is drawn once
	++s_worldMergeStamp;
#endif
	T_BasicFog( drawSurfs, fogPlanes, NULL );
	T_BasicFog( drawSurfs2, fogPlanes, NULL );
#if defined(ANDROID) && !defined(USE_VULKAN)
	worldMergeSurf = NULL;
#endif
	
	// the light frustum bounding planes aren't in the depth buffer, so use depthfunc_less instead
	// of depthfunc_equal
	GL_State( GLS_DEPTHMASK | GLS_SRCBLEND_SRC_ALPHA | GLS_DSTBLEND_ONE_MINUS_SRC_ALPHA | GLS_DEPTHFUNC_LESS | GLS_CULL_BACKSIDED );
	
	zeroOneCubeSurface.space = &viewDef->worldSpace;
	zeroOneCubeSurface.scissorRect = viewDef->scissor;
	T_BasicFog( &zeroOneCubeSurface, fogPlanes, &vLight->inverseBaseLightProject );
	
	GL_State( glStateBits & ~( GLS_CULL_MASK ) | GLS_CULL_FRONTSIDED );
	
	GL_SelectTexture( 0 );
	
	renderProgManager.Unbind();
	
	renderLog.CloseBlock();
}

/*
==================
idRenderBackend::FogAllLights
==================
*/
void idRenderBackend::FogAllLights()
{
	if( r_skipFogLights.GetBool() || r_showOverDraw.GetInteger() != 0
			|| viewDef->isXraySubview /* don't fog in xray mode*/ )
	{
		return;
	}
	renderLog.OpenMainBlock( MRB_FOG_ALL_LIGHTS );
	renderLog.OpenBlock( "RB_FogAllLights" );
	
	// force fog plane to recalculate
	currentSpace = NULL;
	
	for( viewLight_t* vLight = viewDef->viewLights; vLight != NULL; vLight = vLight->next )
	{
		if( vLight->lightShader->IsFogLight() )
		{
			FogPass( vLight->globalInteractions, vLight->localInteractions, vLight );
		}
		else if( vLight->lightShader->IsBlendLight() )
		{
			BlendLight( vLight->globalInteractions, vLight->localInteractions, vLight );
		}
	}
	
	renderLog.CloseBlock();
	renderLog.CloseMainBlock();
}

// RB begin
void idRenderBackend::CalculateAutomaticExposure()
{
	int				i;
	static float	image[64 * 64 * 4];
	float           curTime;
	float			deltaTime;
	float           luminance;
	float			avgLuminance;
	float			maxLuminance;
	double			sum;
	const idVec3    LUMINANCE_SRGB( 0.2125f, 0.7154f, 0.0721f ); // be careful wether this should be linear RGB or sRGB
	idVec4			color;
	float			newAdaptation;
	float			newMaximum;
	
	if( !r_hdrAutoExposure.GetBool() )
	{
		// no dynamic exposure
		
		hdrKey = r_hdrKey.GetFloat();
		hdrAverageLuminance = r_hdrMinLuminance.GetFloat();
		hdrMaxLuminance = 1;
	}
	else
	{
		curTime = Sys_Milliseconds() / 1000.0f;
		
		// calculate the average scene luminance
		globalFramebuffers.hdr64FBO->Bind();
		
		bool hasLuminanceSample = true;
#if !defined(USE_VULKAN)
		// Android reads into a three-buffer PBO ring and only maps a buffer after
		// its fence signals. Desktop retains the original direct readback path.
#if defined(ANDROID)
		hasLuminanceSample = RB_ReadExposurePixelsAsync( image );
#else
		glReadPixels( 0, 0, 64, 64, GL_RGBA, GL_FLOAT, image );
#endif
		// Do not invalidate hdr64FBO here: on Android the PBO readback is
		// asynchronous, and the GPU may still be reading this attachment.
		// Discarding it before the readback fence signals can produce unstable
		// luminance samples on tile-based GPUs.
#endif
		
		if ( hasLuminanceSample )
		{
			sum = 0.0f;
			maxLuminance = 0.0f;
			for( i = 0; i < ( 64 * 64 ); i += 4 )
			{
				color[0] = image[i * 4 + 0];
				color[1] = image[i * 4 + 1];
				color[2] = image[i * 4 + 2];
				color[3] = image[i * 4 + 3];

				luminance = ( color.x * LUMINANCE_SRGB.x + color.y * LUMINANCE_SRGB.y + color.z * LUMINANCE_SRGB.z ) + 0.0001f;
				if( luminance > maxLuminance )
				{
					maxLuminance = luminance;
				}

				//float logLuminance = log( luminance + 1 );
				//if( logLuminance > 0 )
				{
					sum += luminance;
				}
			}
#if 0
			sum /= ( 64.0f * 64.0f );
			avgLuminance = exp( sum );
#else
			avgLuminance = sum / ( 64.0f * 64.0f );
#endif

			// The user's adapted luminance level is simulated by closing the gap between
			// adapted luminance and current luminance by 2% every frame, based on a
			// 30 fps rate. Only update adaptation time when a GPU sample is available.
			if( hdrTime > curTime )
			{
				hdrTime = curTime;
			}

			deltaTime = curTime - hdrTime;

			//if(r_hdrMaxLuminance->value)
			{
				hdrAverageLuminance = idMath::ClampFloat( r_hdrMinLuminance.GetFloat(), r_hdrMaxLuminance.GetFloat(), hdrAverageLuminance );
				avgLuminance = idMath::ClampFloat( r_hdrMinLuminance.GetFloat(), r_hdrMaxLuminance.GetFloat(), avgLuminance );

				hdrMaxLuminance = idMath::ClampFloat( r_hdrMinLuminance.GetFloat(), r_hdrMaxLuminance.GetFloat(), hdrMaxLuminance );
				maxLuminance = idMath::ClampFloat( r_hdrMinLuminance.GetFloat(), r_hdrMaxLuminance.GetFloat(), maxLuminance );
			}

			newAdaptation = hdrAverageLuminance + ( avgLuminance - hdrAverageLuminance ) * ( 1.0f - powf( 0.98f, 30.0f * deltaTime ) );
			newMaximum = hdrMaxLuminance + ( maxLuminance - hdrMaxLuminance ) * ( 1.0f - powf( 0.98f, 30.0f * deltaTime ) );

			if( !IsNAN( newAdaptation ) && !IsNAN( newMaximum ) )
			{
#if 1
				hdrAverageLuminance = newAdaptation;
				hdrMaxLuminance = newMaximum;
#else
				hdrAverageLuminance = avgLuminance;
				hdrMaxLuminance = maxLuminance;
#endif
			}

			hdrTime = curTime;
		}

		// calculate HDR image key
#if 0
		// RB: this never worked :/
		if( r_hdrAutoExposure.GetBool() )
		{
			// calculation from: Perceptual Effects in Real-time Tone Mapping - Krawczyk et al.
			hdrKey = 1.03 - ( 2.0 / ( 2.0 + ( hdrAverageLuminance + 1.0f ) ) );
		}
		else
#endif
		{
			hdrKey = r_hdrKey.GetFloat();
		}
	}
	
	if( r_hdrDebug.GetBool() )
	{
		idLib::Printf( "HDR luminance avg = %f, max = %f, key = %f\n", hdrAverageLuminance, hdrMaxLuminance, hdrKey );
	}
	
	//GL_CheckErrors();
}


void idRenderBackend::Tonemap( const viewDef_t* _viewDef )
{
	RENDERLOG_PRINTF( "---------- RB_Tonemap( avg = %f, max = %f, key = %f, is2Dgui = %i ) ----------\n", hdrAverageLuminance, hdrMaxLuminance, hdrKey, ( int )viewDef->is2Dgui );
	
	//postProcessCommand_t* cmd = ( postProcessCommand_t* )data;
	//const idScreenRect& viewport = cmd->viewDef->viewport;
	//globalImages->currentRenderImage->CopyFramebuffer( viewport.x1, viewport.y1, viewport.GetWidth(), viewport.GetHeight() );

#if defined(ANDROID) && !defined(USE_VULKAN)
	bool filmicHere = false;
	subviewCaptureInPost = false;	// only for the view tonemapped here, see below
	if( postChain.view == _viewDef )
	{
		// The glare is added after the tonemap and before the filmic effects: with it, the filmic effects have their own
		// pass after it when the tonemap was to do them
		const bool glare = bloomResultImage != NULL;
		if( postChain.filmicHost == POST_FILMIC_TONEMAP && glare )
		{
			postChain.filmicHost = POST_FILMIC_OWN;
			postChain.remaining++;
		}
		filmicHere = postChain.filmic && postChain.filmicHost == POST_FILMIC_TONEMAP;
		if( postChain.remaining > 0 )
		{
			// the first image of the effects after it: the full screen quad below replaces every pixel
			BeginPostTarget( false );
			postChain.source = postChain.target;
		}
		else
		{
			// the frame's last image: the back buffer (a post target for a captured frame, FinishPostChain)
			BeginPostTarget( true );
			if( postChain.target >= 0 )
			{
				postChain.source = postChain.target;
			}
			else
			{
				postChain.view = NULL;
			}
		}
	}
	else if( _viewDef->isSubview && !subviewInPlace && Framebuffer::EnsurePostTargets( false ) )
	{
		// A subview captured into an image (x-ray, remote camera): its image into _post0, which the copy reads
		// (RC_COPY_RENDER) and the main view's effects overwrite later in the frame. Into the back buffer it was a
		// screen wide pass of the window for a 512x512 view, and the copy read the window: ANGLE copies from its
		// pre-rotated swapchain image with a draw of its own, which loaded its target.
		const GLenum colorAttachment[] = { GL_COLOR_ATTACHMENT0 };
		globalFramebuffers.postFBO[0]->Bind();
		globalFramebuffers.postFBO[0]->InvalidateAttachments( colorAttachment, 1 );
		subviewCaptureInPost = true;
	}
	else
#endif
	{
		// the full screen quad below replaces every pixel of the back buffer
		Framebuffer::InvalidateDefaultFramebufferForOverwrite();
	}

	GL_State( GLS_SRCBLEND_ONE | GLS_DSTBLEND_ZERO | GLS_DEPTHMASK | GLS_DEPTHFUNC_ALWAYS | GLS_CULL_TWOSIDED );
	
	int screenWidth = renderSystem->GetWidth();
	int screenHeight = renderSystem->GetHeight();
	
	// set the window clipping
	GL_Viewport( 0, 0, screenWidth, screenHeight );
	GL_Scissor( 0, 0, screenWidth, screenHeight );
#if defined(ANDROID) && !defined(USE_VULKAN)
	if( subviewCaptureInPost && postChain.view != _viewDef )
	{
		// the full screen quad maps the scene target texel for texel; only the subview's rectangle is copied
		GL_Scissor( _viewDef->viewport.x1, _viewDef->viewport.y1, _viewDef->viewport.GetWidth(), _viewDef->viewport.GetHeight() );
	}
#endif
	
	GL_SelectTexture( 0 );
	
#if defined(USE_HDR_MSAA)
	if( glConfig.multisamples > 0 )
	{
		globalImages->currentRenderHDRImageNoMSAA->Bind();
	}
	else
#endif
	{
		globalImages->currentRenderHDRImage->Bind();
	}
	
	GL_SelectTexture( 1 );
	globalImages->heatmap7Image->Bind();
	
	if( r_hdrDebug.GetBool() )
	{
		renderProgManager.BindShader_HDRDebug();
	}
#if defined(ANDROID) && !defined(USE_VULKAN)
	else if( filmicHere )
	{
		BindFilmicGrain( 2 );
		renderProgManager.BindShader_TonemapFilmic();
	}
#endif
	else
	{
		renderProgManager.BindShader_Tonemap();
	}
	
	float screenCorrectionParm[4];
	if( _viewDef->is2Dgui )
	{
		screenCorrectionParm[0] = 2.0f;
		screenCorrectionParm[1] = 1.0f;
		screenCorrectionParm[2] = 1.0f;
	}
	else
	{
		if( r_hdrAutoExposure.GetBool() )
		{
			float exposureOffset = Lerp( -0.01f, 0.02f, idMath::ClampFloat( 0.0, 1.0, r_exposure.GetFloat() ) );
			
			screenCorrectionParm[0] = hdrKey + exposureOffset;
			screenCorrectionParm[1] = hdrAverageLuminance;
			screenCorrectionParm[2] = hdrMaxLuminance;
			screenCorrectionParm[3] = exposureOffset;
			//screenCorrectionParm[3] = Lerp( -1, 5, idMath::ClampFloat( 0.0, 1.0, r_exposure.GetFloat() ) );
		}
		else
		{
			//float exposureOffset = ( idMath::ClampFloat( 0.0, 1.0, r_exposure.GetFloat() ) * 2.0f - 1.0f ) * 0.01f;
			
			float exposureOffset = Lerp( -0.01f, 0.01f, idMath::ClampFloat( 0.0, 1.0, r_exposure.GetFloat() ) );
			
			screenCorrectionParm[0] = 0.015f + exposureOffset;
			screenCorrectionParm[1] = 0.005f;
			screenCorrectionParm[2] = 1;
			
			// RB: this gives a nice exposure curve in Scilab when using
			// log2( max( 3 + 0..10, 0.001 ) ) as input for exp2
			//float exposureOffset = r_exposure.GetFloat() * 10.0f;
			//screenCorrectionParm[3] = exposureOffset;
		}
	}
	
	SetFragmentParm( RENDERPARM_SCREENCORRECTIONFACTOR, screenCorrectionParm ); // rpScreenCorrectionFactor
	
	// Draw
	DrawElementsWithCounters( &unitSquareSurface );
	
	GL_SelectTexture( 0 );
	renderProgManager.Unbind();
	
	GL_State( GLS_DEFAULT );
}


void idRenderBackend::Bloom( const viewDef_t* _viewDef )
{
	bloomResultImage = NULL;

	if( _viewDef->is2Dgui || !r_useHDR.GetBool() )
	{
		return;
	}
	
	const GLenum tileColorAttachment[] = { GL_COLOR_ATTACHMENT0 };
	RENDERLOG_PRINTF( "---------- RB_Bloom( avg = %f, max = %f, key = %f ) ----------\n", hdrAverageLuminance, hdrMaxLuminance, hdrKey );

#if defined(ANDROID) && !defined(USE_VULKAN)
	// The scene is RGBA8 here: nothing in it is brighter than 1, and with the exposure of the stock cvars that is far
	// below the threshold. The bright pass gives a black image then, no pass of the glare is worth drawing
	{
		const float threshold = r_hdrAutoExposure.GetBool() ? r_hdrContrastDynamicThreshold.GetFloat() : r_hdrContrastStaticThreshold.GetFloat();
		if( hdrAverageLuminance > 0.0f && hdrKey / hdrAverageLuminance <= threshold )
		{
			return;
		}
	}
#endif

#if !defined(USE_VULKAN)
	// the ping pong targets get their storage when HDR bloom runs
	if( !Framebuffer::EnsureBloomTargets() )
	{
		return;
	}
#endif
	
	// BRIGHTPASS
	
	//GL_CheckErrors();
	
	//Framebuffer::Unbind();
	//globalFramebuffers.hdrQuarterFBO->Bind();
	
	// FIXME
#if !defined(USE_VULKAN)
	glClearColor( 0, 0, 0, 1 );
//	glClear( GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT );
#endif

	GL_State( /*GLS_SRCBLEND_ONE | GLS_DSTBLEND_ZERO |*/ GLS_DEPTHMASK | GLS_DEPTHFUNC_ALWAYS | GLS_CULL_TWOSIDED );
	
	
	// set the window clipping
	GL_Viewport( 0, 0, globalFramebuffers.bloomRenderFBO[0]->GetWidth(), globalFramebuffers.bloomRenderFBO[0]->GetHeight() );
	GL_Scissor( 0, 0, globalFramebuffers.bloomRenderFBO[0]->GetWidth(), globalFramebuffers.bloomRenderFBO[0]->GetHeight() );
	
	globalFramebuffers.bloomRenderFBO[ 0 ]->Bind();
	globalFramebuffers.bloomRenderFBO[ 0 ]->InvalidateAttachments(tileColorAttachment, 1);
	
	GL_SelectTexture( 0 );
	
	if( r_useHDR.GetBool() )
	{
		globalImages->currentRenderHDRImage->Bind();
		
		renderProgManager.BindShader_Brightpass();
	}
	else
	{
		int x = viewDef->viewport.x1;
		int y = viewDef->viewport.y1;
		int	w = viewDef->viewport.x2 - viewDef->viewport.x1 + 1;
		int	h = viewDef->viewport.y2 - viewDef->viewport.y1 + 1;
		
		RENDERLOG_PRINTF( "Resolve to %i x %i buffer\n", w, h );
		
		// resolve the screen
		globalImages->currentRenderImage->CopyFramebuffer( x, y, w, h );
		
		renderProgManager.BindShader_Brightpass();
	}
	
	float screenCorrectionParm[4];
	screenCorrectionParm[0] = hdrKey;
	screenCorrectionParm[1] = hdrAverageLuminance;
	screenCorrectionParm[2] = hdrMaxLuminance;
	screenCorrectionParm[3] = 1.0f;
	SetFragmentParm( RENDERPARM_SCREENCORRECTIONFACTOR, screenCorrectionParm ); // rpScreenCorrectionFactor
	
	float overbright[4];
	if( r_useHDR.GetBool() )
	{
		if( r_hdrAutoExposure.GetBool() )
		{
			overbright[0] = r_hdrContrastDynamicThreshold.GetFloat();
		}
		else
		{
			overbright[0] = r_hdrContrastStaticThreshold.GetFloat();
		}
		overbright[1] = r_hdrContrastOffset.GetFloat();
		overbright[2] = 0;
		overbright[3] = 0;
	}
	else
	{
		overbright[0] = r_ldrContrastThreshold.GetFloat();
		overbright[1] = r_ldrContrastOffset.GetFloat();
		overbright[2] = 0;
		overbright[3] = 0;
	}
	SetFragmentParm( RENDERPARM_OVERBRIGHT, overbright ); // rpOverbright
	
	// Draw
	DrawElementsWithCounters( &unitSquareSurface );
	
	
	// BLOOM PING PONG rendering
	renderProgManager.BindShader_HDRGlareChromatic();

	// hdr_glare_chromatic steps its taps by rpWindowCoord.xy, a screen pixel: the post process passes set it so, but a
	// view without post process surfaces left the classic screen shaders' 1 / 320 there and the glare smeared over
	// half the screen
	{
		const int viewWidth = Max( 1, _viewDef->viewport.x2 - _viewDef->viewport.x1 + 1 );
		const int viewHeight = Max( 1, _viewDef->viewport.y2 - _viewDef->viewport.y1 + 1 );
		float windowCoordParm[4];
		windowCoordParm[0] = 1.0f / viewWidth;
		windowCoordParm[1] = 1.0f / viewHeight;
		windowCoordParm[2] = 0.0f;
		windowCoordParm[3] = 1.0f;
		SetFragmentParm( RENDERPARM_WINDOWCOORD, windowCoordParm ); // rpWindowCoord
	}
	
	// The old loop rendered one extra blur pass whose destination was immediately
	// invalidated and never sampled by the composite. Skip that wasted full-screen
	// draw, and composite the last pass that actually contributes to the image.
	int bloomPassCount = r_hdrGlarePasses.GetInteger();
	if ( bloomPassCount > 0 )
	{
		--bloomPassCount;
	}
	else
	{
		bloomPassCount = 0;
	}

	int j;
	for( j = 0; j < bloomPassCount; j++ )
	{
		Framebuffer* bloomTarget = globalFramebuffers.bloomRenderFBO[( j + 1 ) % 2 ];
		bloomTarget->Bind();
		GL_Viewport( 0, 0, bloomTarget->GetWidth(), bloomTarget->GetHeight() );
		GL_Scissor( 0, 0, bloomTarget->GetWidth(), bloomTarget->GetHeight() );
		if ( !bloomTarget->InvalidateAttachments( tileColorAttachment, 1 ) )
		{
#if !defined(USE_VULKAN)
			glClear( GL_COLOR_BUFFER_BIT );
#endif
		}

		globalImages->bloomRenderImage[j % 2]->Bind();

		DrawElementsWithCounters( &unitSquareSurface );
	}

	// BloomComposite adds it to the back buffer after the tonemap
	bloomResultImage = globalImages->bloomRenderImage[j % 2];

	renderProgManager.Unbind();

	GL_State( GLS_DEFAULT );
}

/*
==================
idRenderBackend::BloomComposite

Adds the glare Bloom blurred to the back buffer
==================
*/
void idRenderBackend::BloomComposite( const viewDef_t* _viewDef )
{
	if( bloomResultImage == NULL )
	{
		return;
	}

	// add filtered glare back to main context
#if defined(ANDROID) && !defined(USE_VULKAN)
	if( postChain.view == _viewDef )
	{
		globalFramebuffers.postFBO[postChain.source]->Bind();	// where Tonemap drew, its pass goes on
	}
	else if( subviewCaptureInPost )
	{
		globalFramebuffers.postFBO[0]->Bind();	// a captured subview's image, see Tonemap
	}
	else
#endif
	{
		Framebuffer::Unbind();
	}

	ResetViewportAndScissorToDefaultCamera( _viewDef );

	// the alpha is the motion blur's mask
	GL_State( GLS_SRCBLEND_ONE | GLS_DSTBLEND_ONE | GLS_ALPHAMASK | GLS_DEPTHMASK | GLS_DEPTHFUNC_ALWAYS );

	renderProgManager.BindShader_Screen();

	GL_SelectTexture( 0 );
	bloomResultImage->Bind();
	bloomResultImage = NULL;

	DrawElementsWithCounters( &unitSquareSurface );

	renderProgManager.Unbind();

	GL_State( GLS_DEFAULT );
}


void idRenderBackend::DrawScreenSpaceAmbientOcclusion( const viewDef_t* _viewDef )
{
#if !defined(USE_VULKAN)
	if( !_viewDef->viewEntitys || _viewDef->is2Dgui )
	{
		// 3D views only
		return;
	}
	
	if( r_useSSAO.GetInteger() <= 0 )
	{
		return;
	}
	
	// FIXME very expensive to enable this in subviews
	if( _viewDef->isSubview )
	{
		return;
	}
	
	RENDERLOG_PRINTF( "---------- RB_SSAO() ----------\n" );

	// the targets of the pass get their storage now; the normals came from the ambient pass
	if( ( r_ssaoFiltering.GetBool() && !Framebuffer::EnsureAmbientOcclusionTargets() )
			|| ( r_useHierarchicalDepthBuffer.GetBool() && !Framebuffer::EnsureHierarchicalDepthTargets() )
			|| !globalImages->currentNormalsImage->IsLoaded() )
	{
		return;
	}
	drawCategory = DRAW_CATEGORY_POST;

#if 0
	//GL_CheckErrors();

	// clear the alpha buffer and draw only the hands + weapon into it so
	// we can avoid blurring them
	glClearColor( 0, 0, 0, 1 );
	GL_State( GLS_COLORMASK | GLS_DEPTHMASK );
	glClear( GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT );
	GL_Color( 0, 0, 0, 0 );


	GL_SelectTexture( 0 );
	globalImages->blackImage->Bind();
	backEnd.currentSpace = NULL;
	
	drawSurf_t** drawSurfs = ( drawSurf_t** )&backEnd.viewDef->drawSurfs[0];
	for( int surfNum = 0; surfNum < backEnd.viewDef->numDrawSurfs; surfNum++ )
	{
		const drawSurf_t* surf = drawSurfs[ surfNum ];
		
		if( !surf->space->weaponDepthHack && !surf->space->skipMotionBlur && !surf->material->HasSubview() )
		{
			// Apply motion blur to this object
			continue;
		}
		
		const idMaterial* shader = surf->material;
		if( shader->Coverage() == MC_TRANSLUCENT )
		{
			// muzzle flash, etc
			continue;
		}
		
		// set mvp matrix
		if( surf->space != backEnd.currentSpace )
		{
			RB_SetMVP( surf->space->mvp );
			backEnd.currentSpace = surf->space;
		}
		
		// this could just be a color, but we don't have a skinned color-only prog
		if( surf->jointCache )
		{
			renderProgManager.BindShader_TextureVertexColorSkinned();
		}
		else
		{
			renderProgManager.BindShader_TextureVertexColor();
		}
		
		// draw it solid
		RB_DrawElementsWithCounters( surf );
	}
	GL_State( GLS_DEPTHFUNC_ALWAYS );
	
	// copy off the color buffer and the depth buffer for the motion blur prog
	// we use the viewport dimensions for copying the buffers in case resolution scaling is enabled.
	const idScreenRect& viewport = backEnd.viewDef->viewport;
	globalImages->currentRenderImage->CopyFramebuffer( viewport.x1, viewport.y1, viewport.GetWidth(), viewport.GetHeight() );
	
	// in stereo rendering, each eye needs to get a separate previous frame mvp
	int mvpIndex = ( backEnd.viewDef->renderView.viewEyeBuffer == 1 ) ? 1 : 0;
	
	// derive the matrix to go from current pixels to previous frame pixels
	idRenderMatrix	inverseMVP;
	idRenderMatrix::Inverse( backEnd.viewDef->worldSpace.mvp, inverseMVP );
	
	idRenderMatrix	motionMatrix;
	idRenderMatrix::Multiply( backEnd.prevMVP[mvpIndex], inverseMVP, motionMatrix );
	
	backEnd.prevMVP[mvpIndex] = backEnd.viewDef->worldSpace.mvp;
	
	RB_SetMVP( motionMatrix );
#endif
	
	currentSpace = &viewDef->worldSpace;
	RB_SetMVP( viewDef->worldSpace.mvp );
	
	const bool hdrIsActive = ( globalFramebuffers.hdrFBO != NULL && globalFramebuffers.hdrFBO->IsBound() );
	
	int screenWidth = renderSystem->GetWidth();
	int screenHeight = renderSystem->GetHeight();
	const GLenum tileColorAttachment[] = { GL_COLOR_ATTACHMENT0 };
	
	// build hierarchical depth buffer
	if( r_useHierarchicalDepthBuffer.GetBool() )
	{
		renderProgManager.BindShader_AmbientOcclusionMinify();
		
		glClearColor( 0, 0, 0, 1 );
		
		GL_SelectTexture( 0 );
		//globalImages->currentDepthImage->Bind();
		
		for( int i = 0; i < MAX_HIERARCHICAL_ZBUFFERS; i++ )
		{
			int width = globalFramebuffers.csDepthFBO[i]->GetWidth();
			int height = globalFramebuffers.csDepthFBO[i]->GetHeight();
			
			GL_Viewport( 0, 0, width, height );
			GL_Scissor( 0, 0, width, height );
			
			globalFramebuffers.csDepthFBO[i]->Bind();
			if (!globalFramebuffers.csDepthFBO[i]->InvalidateAttachments(tileColorAttachment, 1))
			{
				glClear( GL_COLOR_BUFFER_BIT );
			}
			
			if( i == 0 )
			{
				renderProgManager.BindShader_AmbientOcclusionReconstructCSZ();
				
				globalImages->currentDepthImage->Bind();
			}
			else
			{
				renderProgManager.BindShader_AmbientOcclusionMinify();
				
				GL_SelectTexture( 0 );
				globalImages->hierarchicalZbufferImage->Bind();
			}
			
			float jitterTexScale[4];
			jitterTexScale[0] = i - 1;
			jitterTexScale[1] = 0;
			jitterTexScale[2] = 0;
			jitterTexScale[3] = 0;
			SetFragmentParm( RENDERPARM_JITTERTEXSCALE, jitterTexScale ); // rpJitterTexScale
#if 1
			float screenCorrectionParm[4];
			screenCorrectionParm[0] = 1.0f / width;
			screenCorrectionParm[1] = 1.0f / height;
			screenCorrectionParm[2] = width;
			screenCorrectionParm[3] = height;
			SetFragmentParm( RENDERPARM_SCREENCORRECTIONFACTOR, screenCorrectionParm ); // rpScreenCorrectionFactor
#endif
			
			DrawElementsWithCounters( &unitSquareSurface );
		}
	}
	
	// set the window clipping
	GL_Viewport( 0, 0, screenWidth, screenHeight );
	GL_Scissor( 0, 0, screenWidth, screenHeight );
	
	GL_State( GLS_SRCBLEND_ONE | GLS_DSTBLEND_ZERO | GLS_DEPTHMASK | GLS_DEPTHFUNC_ALWAYS | GLS_CULL_TWOSIDED );
	
	if( r_ssaoFiltering.GetBool() )
	{
		globalFramebuffers.ambientOcclusionFBO[0]->Bind();
		GL_Viewport( 0, 0, globalFramebuffers.ambientOcclusionFBO[0]->GetWidth(), globalFramebuffers.ambientOcclusionFBO[0]->GetHeight() );
		GL_Scissor( 0, 0, globalFramebuffers.ambientOcclusionFBO[0]->GetWidth(), globalFramebuffers.ambientOcclusionFBO[0]->GetHeight() );
		if (!globalFramebuffers.ambientOcclusionFBO[0]->InvalidateAttachments(tileColorAttachment, 1))
		{
			glClearColor( 0, 0, 0, 0 );
			glClear( GL_COLOR_BUFFER_BIT );
		}
		
		renderProgManager.BindShader_AmbientOcclusion();
	}
	else
	{
		if( r_ssaoDebug.GetInteger() <= 0 )
		{
			GL_State( GLS_SRCBLEND_DST_COLOR | GLS_DSTBLEND_ZERO | GLS_ALPHAMASK | GLS_DEPTHMASK | GLS_DEPTHFUNC_ALWAYS );
		}
		
		if( hdrIsActive )
		{
			globalFramebuffers.hdrFBO->Bind();
		}
		else
		{
			Framebuffer::Unbind();
		}
		
		renderProgManager.BindShader_AmbientOcclusionAndOutput();
	}
	
	// RBDOOM-3-BFG 1.4.0's parameters of AmbientOcclusion_AO / _blur: the AO target's size in rpWindowCoord (the
	// programs place their pixels and reconstruct the camera space positions with it), the screen to AO target
	// ratio in rpScreenCorrectionFactor
	const int aoScreenWidth = r_ssaoFiltering.GetBool() ? globalFramebuffers.ambientOcclusionFBO[0]->GetWidth() : screenWidth;
	const int aoScreenHeight = r_ssaoFiltering.GetBool() ? globalFramebuffers.ambientOcclusionFBO[0]->GetHeight() : screenHeight;

	float screenCorrectionParm[4];
	screenCorrectionParm[0] = float( screenWidth ) / aoScreenWidth;
	screenCorrectionParm[1] = float( screenHeight ) / aoScreenHeight;
	screenCorrectionParm[2] = 0.0f;
	screenCorrectionParm[3] = 1.0f;
	SetFragmentParm( RENDERPARM_SCREENCORRECTIONFACTOR, screenCorrectionParm ); // rpScreenCorrectionFactor

	// window coord to 0.0 to 1.0 conversion
	float windowCoordParm[4];
	windowCoordParm[0] = 1.0f / aoScreenWidth;
	windowCoordParm[1] = 1.0f / aoScreenHeight;
	windowCoordParm[2] = aoScreenWidth;
	windowCoordParm[3] = aoScreenHeight;
	SetFragmentParm( RENDERPARM_WINDOWCOORD, windowCoordParm ); // rpWindowCoord
	
#if 0
	// RB: set unprojection matrices so we can convert zbuffer values back to camera and world spaces
	idRenderMatrix modelViewMatrix;
	idRenderMatrix::Transpose( *( idRenderMatrix* )backEnd.viewDef->worldSpace.modelViewMatrix, modelViewMatrix );
	idRenderMatrix cameraToWorldMatrix;
	if( !idRenderMatrix::Inverse( modelViewMatrix, cameraToWorldMatrix ) )
	{
		idLib::Warning( "cameraToWorldMatrix invert failed" );
	}
	
	SetVertexParms( RENDERPARM_MODELMATRIX_X, cameraToWorldMatrix[0], 4 );
	//SetVertexParms( RENDERPARM_MODELMATRIX_X, viewDef->unprojectionToWorldRenderMatrix[0], 4 );
#endif
	SetVertexParms( RENDERPARM_MODELMATRIX_X, viewDef->unprojectionToCameraRenderMatrix[0], 4 );
	
	
	const float jitterSampleScale = 1.0f;

	float jitterTexScale[4];
	jitterTexScale[0] = r_shadowMapJitterScale.GetFloat() * jitterSampleScale;
	jitterTexScale[1] = r_shadowMapJitterScale.GetFloat() * jitterSampleScale;
	jitterTexScale[2] = -r_shadowMapBiasScale.GetFloat();
	jitterTexScale[3] = 0.0f;
	SetFragmentParm( RENDERPARM_JITTERTEXSCALE, jitterTexScale ); // rpJitterTexScale

	// the blue noise the taps are turned with (AmbientOcclusion_AO, BlueNoise): one texel a pixel
	float jitterTexOffset[4];
	jitterTexOffset[0] = 1.0f / globalImages->blueNoiseImage256->GetUploadWidth();
	jitterTexOffset[1] = 1.0f / globalImages->blueNoiseImage256->GetUploadHeight();
	if( r_shadowMapRandomizeJitter.GetBool() )
	{
		jitterTexOffset[2] = Sys_Milliseconds() / 1000.0f;
		jitterTexOffset[3] = tr.frameCount % 256;
	}
	else
	{
		jitterTexOffset[2] = 0.0f;
		jitterTexOffset[3] = 0.0f;
	}
	SetFragmentParm( RENDERPARM_JITTERTEXOFFSET, jitterTexOffset ); // rpJitterTexOffset
	
	GL_SelectTexture( 0 );
	globalImages->currentNormalsImage->Bind();
	
	GL_SelectTexture( 1 );
	if( r_useHierarchicalDepthBuffer.GetBool() )
	{
		globalImages->hierarchicalZbufferImage->Bind();
	}
	else
	{
		globalImages->currentDepthImage->Bind();
	}

	GL_SelectTexture( 2 );
	globalImages->blueNoiseImage256->Bind();
	
	DrawElementsWithCounters( &unitSquareSurface );
	
	if( r_ssaoFiltering.GetBool() )
	{
		float jitterTexScale[4];
		
		// AO blur X
#if 1
		globalFramebuffers.ambientOcclusionFBO[1]->Bind();
		GL_Viewport( 0, 0, globalFramebuffers.ambientOcclusionFBO[1]->GetWidth(), globalFramebuffers.ambientOcclusionFBO[1]->GetHeight() );
		GL_Scissor( 0, 0, globalFramebuffers.ambientOcclusionFBO[1]->GetWidth(), globalFramebuffers.ambientOcclusionFBO[1]->GetHeight() );
		globalFramebuffers.ambientOcclusionFBO[1]->InvalidateAttachments(tileColorAttachment, 1);
		
		renderProgManager.BindShader_AmbientOcclusionBlur();
		
		// set axis parameter
		jitterTexScale[0] = 1;
		jitterTexScale[1] = 0;
		jitterTexScale[2] = 0;
		jitterTexScale[3] = 0;
		SetFragmentParm( RENDERPARM_JITTERTEXSCALE, jitterTexScale ); // rpJitterTexScale
		
		GL_SelectTexture( 2 );
		globalImages->ambientOcclusionImage[0]->Bind();
		
		DrawElementsWithCounters( &unitSquareSurface );
#endif
		
		// AO blur Y
		GL_Viewport( 0, 0, screenWidth, screenHeight );
		GL_Scissor( 0, 0, screenWidth, screenHeight );
		if( hdrIsActive )
		{
			globalFramebuffers.hdrFBO->Bind();
		}
		else
		{
			Framebuffer::Unbind();
		}
		
		if( r_ssaoDebug.GetInteger() <= 0 )
		{
			GL_State( GLS_SRCBLEND_DST_COLOR | GLS_DSTBLEND_ZERO | GLS_DEPTHMASK | GLS_DEPTHFUNC_ALWAYS );
		}
		
		renderProgManager.BindShader_AmbientOcclusionBlurAndOutput();
		
		// set axis parameter
		jitterTexScale[0] = 0;
		jitterTexScale[1] = 1;
		jitterTexScale[2] = 0;
		jitterTexScale[3] = 0;
		SetFragmentParm( RENDERPARM_JITTERTEXSCALE, jitterTexScale ); // rpJitterTexScale
		
		GL_SelectTexture( 2 );
		globalImages->ambientOcclusionImage[1]->Bind();
		
		DrawElementsWithCounters( &unitSquareSurface );
	}

	renderProgManager.Unbind();

	GL_State( GLS_DEFAULT );
	drawCategory = DRAW_CATEGORY_SCENE;

	//GL_CheckErrors();
#endif
}

void idRenderBackend::DrawScreenSpaceGlobalIllumination( const viewDef_t* _viewDef )
{
#if !defined(USE_VULKAN)
	if( !_viewDef->viewEntitys || _viewDef->is2Dgui )
	{
		// 3D views only
		return;
	}
	
	if( r_useSSGI.GetInteger() <= 0 )
	{
		return;
	}
	
	// FIXME very expensive to enable this in subviews
	if( _viewDef->isSubview )
	{
		return;
	}
	
	RENDERLOG_PRINTF( "---------- RB_SSGI() ----------\n" );
	
	currentSpace = &viewDef->worldSpace;
	RB_SetMVP( viewDef->worldSpace.mvp );
	
	const bool hdrIsActive = ( globalFramebuffers.hdrFBO != NULL && globalFramebuffers.hdrFBO->IsBound() );
	
	int screenWidth = renderSystem->GetWidth();
	int screenHeight = renderSystem->GetHeight();
	const GLenum tileColorAttachment[] = { GL_COLOR_ATTACHMENT0 };
	
	// set the window clipping
	GL_Viewport( 0, 0, screenWidth, screenHeight );
	GL_Scissor( 0, 0, screenWidth, screenHeight );
	
	if( !hdrIsActive )
	{
		const idScreenRect& viewport = viewDef->viewport;
		globalImages->currentRenderImage->CopyFramebuffer( viewport.x1, viewport.y1, viewport.GetWidth(), viewport.GetHeight() );
	}
	
	// build hierarchical depth buffer
	if( r_useHierarchicalDepthBuffer.GetBool() )
	{
		renderProgManager.BindShader_AmbientOcclusionMinify();
		
		glClearColor( 0, 0, 0, 1 );
		
		GL_SelectTexture( 0 );
		//globalImages->currentDepthImage->Bind();
		
		for( int i = 0; i < MAX_HIERARCHICAL_ZBUFFERS; i++ )
		{
			int width = globalFramebuffers.csDepthFBO[i]->GetWidth();
			int height = globalFramebuffers.csDepthFBO[i]->GetHeight();
			
			GL_Viewport( 0, 0, width, height );
			GL_Scissor( 0, 0, width, height );
			
			globalFramebuffers.csDepthFBO[i]->Bind();
			if (!globalFramebuffers.csDepthFBO[i]->InvalidateAttachments(tileColorAttachment, 1))
			{
				glClear( GL_COLOR_BUFFER_BIT );
			}
			
			if( i == 0 )
			{
				renderProgManager.BindShader_AmbientOcclusionReconstructCSZ();
				
				globalImages->currentDepthImage->Bind();
			}
			else
			{
				renderProgManager.BindShader_AmbientOcclusionMinify();
				
				GL_SelectTexture( 0 );
				globalImages->hierarchicalZbufferImage->Bind();
			}
			
			float jitterTexScale[4];
			jitterTexScale[0] = i - 1;
			jitterTexScale[1] = 0;
			jitterTexScale[2] = 0;
			jitterTexScale[3] = 0;
			SetFragmentParm( RENDERPARM_JITTERTEXSCALE, jitterTexScale ); // rpJitterTexScale
#if 1
			float screenCorrectionParm[4];
			screenCorrectionParm[0] = 1.0f / width;
			screenCorrectionParm[1] = 1.0f / height;
			screenCorrectionParm[2] = width;
			screenCorrectionParm[3] = height;
			SetFragmentParm( RENDERPARM_SCREENCORRECTIONFACTOR, screenCorrectionParm ); // rpScreenCorrectionFactor
#endif
			
			DrawElementsWithCounters( &unitSquareSurface );
		}
	}
	
	// set the window clipping
	GL_Viewport( 0, 0, screenWidth, screenHeight );
	GL_Scissor( 0, 0, screenWidth, screenHeight );
	
	GL_State( GLS_SRCBLEND_ONE | GLS_DSTBLEND_ZERO | GLS_DEPTHMASK | GLS_DEPTHFUNC_ALWAYS | GLS_CULL_TWOSIDED );
	
	if( r_ssgiFiltering.GetBool() )
	{
		globalFramebuffers.ambientOcclusionFBO[0]->Bind();
		GL_Viewport( 0, 0, globalFramebuffers.ambientOcclusionFBO[0]->GetWidth(), globalFramebuffers.ambientOcclusionFBO[0]->GetHeight() );
		GL_Scissor( 0, 0, globalFramebuffers.ambientOcclusionFBO[0]->GetWidth(), globalFramebuffers.ambientOcclusionFBO[0]->GetHeight() );
		if (!globalFramebuffers.ambientOcclusionFBO[0]->InvalidateAttachments(tileColorAttachment, 1))
		{
			// FIXME remove and mix with color from previous frame
			glClearColor( 0, 0, 0, 0 );
			glClear( GL_COLOR_BUFFER_BIT );
		}
		
		renderProgManager.BindShader_DeepGBufferRadiosity();
	}
	else
	{
		if( r_ssgiDebug.GetInteger() > 0 )
		{
			// replace current
			GL_State( GLS_SRCBLEND_ONE | GLS_DSTBLEND_ZERO | GLS_DEPTHMASK | GLS_DEPTHFUNC_ALWAYS );
		}
		else
		{
			// add result to main color
			GL_State( GLS_SRCBLEND_ONE | GLS_DSTBLEND_ONE | GLS_DEPTHMASK | GLS_DEPTHFUNC_ALWAYS );
		}
		
		if( hdrIsActive )
		{
			globalFramebuffers.hdrFBO->Bind();
		}
		else
		{
			Framebuffer::Unbind();
		}
		
		renderProgManager.BindShader_DeepGBufferRadiosity();
	}
	
	float screenCorrectionParm[4];
	screenCorrectionParm[0] = 1.0f / screenWidth;
	screenCorrectionParm[1] = 1.0f / screenHeight;
	screenCorrectionParm[2] = screenWidth;
	screenCorrectionParm[3] = screenHeight;
	SetFragmentParm( RENDERPARM_SCREENCORRECTIONFACTOR, screenCorrectionParm ); // rpScreenCorrectionFactor
	
#if 0
	// RB: set unprojection matrices so we can convert zbuffer values back to camera and world spaces
	idRenderMatrix modelViewMatrix;
	idRenderMatrix::Transpose( *( idRenderMatrix* )backEnd.viewDef->worldSpace.modelViewMatrix, modelViewMatrix );
	idRenderMatrix cameraToWorldMatrix;
	if( !idRenderMatrix::Inverse( modelViewMatrix, cameraToWorldMatrix ) )
	{
		idLib::Warning( "cameraToWorldMatrix invert failed" );
	}
	
	SetVertexParms( RENDERPARM_MODELMATRIX_X, cameraToWorldMatrix[0], 4 );
	//SetVertexParms( RENDERPARM_MODELMATRIX_X, viewDef->unprojectionToWorldRenderMatrix[0], 4 );
#endif
	SetVertexParms( RENDERPARM_MODELMATRIX_X, viewDef->unprojectionToCameraRenderMatrix[0], 4 );
	
	
	float jitterTexOffset[4];
	if( r_shadowMapRandomizeJitter.GetBool() )
	{
		jitterTexOffset[0] = ( rand() & 255 ) / 255.0;
		jitterTexOffset[1] = ( rand() & 255 ) / 255.0;
	}
	else
	{
		jitterTexOffset[0] = 0;
		jitterTexOffset[1] = 0;
	}
	jitterTexOffset[2] = viewDef->renderView.time[0] * 0.001f;
	jitterTexOffset[3] = 0.0f;
	SetFragmentParm( RENDERPARM_JITTERTEXOFFSET, jitterTexOffset ); // rpJitterTexOffset
	
	GL_SelectTexture( 0 );
	globalImages->currentNormalsImage->Bind();
	
	GL_SelectTexture( 1 );
	if( r_useHierarchicalDepthBuffer.GetBool() )
	{
		globalImages->hierarchicalZbufferImage->Bind();
	}
	else
	{
		globalImages->currentDepthImage->Bind();
	}
	
	GL_SelectTexture( 2 );
	if( hdrIsActive )
	{
		globalImages->currentRenderHDRImage->Bind();
	}
	else
	{
		globalImages->currentRenderImage->Bind();
	}
	
	DrawElementsWithCounters( &unitSquareSurface );
	
	if( r_ssgiFiltering.GetBool() )
	{
		float jitterTexScale[4];
		
		// AO blur X
#if 1
		globalFramebuffers.ambientOcclusionFBO[1]->Bind();
		GL_Viewport( 0, 0, globalFramebuffers.ambientOcclusionFBO[1]->GetWidth(), globalFramebuffers.ambientOcclusionFBO[1]->GetHeight() );
		GL_Scissor( 0, 0, globalFramebuffers.ambientOcclusionFBO[1]->GetWidth(), globalFramebuffers.ambientOcclusionFBO[1]->GetHeight() );
		globalFramebuffers.ambientOcclusionFBO[1]->InvalidateAttachments(tileColorAttachment, 1);
		
		renderProgManager.BindShader_DeepGBufferRadiosityBlur();
		
		// set axis parameter
		jitterTexScale[0] = 1;
		jitterTexScale[1] = 0;
		jitterTexScale[2] = 0;
		jitterTexScale[3] = 0;
		SetFragmentParm( RENDERPARM_JITTERTEXSCALE, jitterTexScale ); // rpJitterTexScale
		
		GL_SelectTexture( 2 );
		globalImages->ambientOcclusionImage[0]->Bind();
		
		DrawElementsWithCounters( &unitSquareSurface );
#endif
		
		// AO blur Y
		GL_Viewport( 0, 0, screenWidth, screenHeight );
		GL_Scissor( 0, 0, screenWidth, screenHeight );
		if( hdrIsActive )
		{
			globalFramebuffers.hdrFBO->Bind();
		}
		else
		{
			Framebuffer::Unbind();
		}
		
		if( r_ssgiDebug.GetInteger() > 0 )
		{
			// replace current
			GL_State( GLS_SRCBLEND_ONE | GLS_DSTBLEND_ZERO | GLS_DEPTHMASK | GLS_DEPTHFUNC_ALWAYS );
		}
		else
		{
			// add result to main color
			GL_State( GLS_SRCBLEND_ONE | GLS_DSTBLEND_ONE | GLS_DEPTHMASK | GLS_DEPTHFUNC_ALWAYS );
		}
		
		renderProgManager.BindShader_DeepGBufferRadiosityBlurAndOutput();
		
		// set axis parameter
		jitterTexScale[0] = 0;
		jitterTexScale[1] = 1;
		jitterTexScale[2] = 0;
		jitterTexScale[3] = 0;
		SetFragmentParm( RENDERPARM_JITTERTEXSCALE, jitterTexScale ); // rpJitterTexScale
		
		GL_SelectTexture( 2 );
		globalImages->ambientOcclusionImage[1]->Bind();
		
		DrawElementsWithCounters( &unitSquareSurface );
	}
	
	renderProgManager.Unbind();
	
	GL_State( GLS_DEFAULT );
	
	//GL_CheckErrors();
#endif
}
// RB end

/*
=========================================================================================================

BACKEND COMMANDS

=========================================================================================================
*/


/*
==================
R_ParseViewMaterials

Loads the materials of a view that were purged. Before anything of the view is drawn, the second time does nothing
==================
*/
static void R_ParseViewMaterials( const viewDef_t* _viewDef )
{
	drawSurf_t** drawSurfs = ( drawSurf_t** )&_viewDef->drawSurfs[0];
	const int numDrawSurfs = _viewDef->numDrawSurfs;

	// A material purged at a level load stays its default until it is parsed again, here. The front end built the
	// surfaces of such a material on that default: its constant registers, which the parse below frees (a use after
	// free in DrawShaderPasses - the console, any gui first shown after a level load), or registers evaluated for the
	// default's count and stages. Those surfaces are not drawn this frame (numIndexes 0, which every pass skips, as
	// for the deforms that disable themselves); from the next frame on they are built on the parsed material.
	// Marked before any is parsed: two surfaces of one material, or its light interactions, all come too early.
	for( int i = 0; i < numDrawSurfs; i++ )
	{
		drawSurf_t* ds = drawSurfs[ i ];
		if( ds->material != NULL && ds->material->GetState() == DS_UNPARSED )
		{
			ds->numIndexes = 0;
		}
	}
	for( const viewLight_t* vLight = _viewDef->viewLights; vLight != NULL; vLight = vLight->next )
	{
		drawSurf_t* const lists[] = { vLight->localInteractions, vLight->globalInteractions, vLight->translucentInteractions };
		for( drawSurf_t* list : lists )
		{
			for( drawSurf_t* ds = list; ds != NULL; ds = ds->nextOnLight )
			{
				if( ds->material != NULL && ds->material->GetState() == DS_UNPARSED )
				{
					ds->numIndexes = 0;
				}
			}
		}
	}

	for( int i = 0; i < numDrawSurfs; i++ )
	{
		const drawSurf_t* ds = _viewDef->drawSurfs[ i ];
		if( ds->material != NULL )
		{
			const_cast<idMaterial*>( ds->material )->EnsureNotPurged();
		}
	}
}

/*
====================
RB_ExecuteBackEndCommands

This function will be called syncronously if running without
smp extensions, or asyncronously by another thread.
====================
*/
void idRenderBackend::ExecuteBackEndCommands( const emptyCommand_t* cmds )
{
	// r_debugRenderToTexture
	int c_draw3d = 0;
	int c_draw2d = 0;
	int c_setBuffers = 0;
	int c_copyRenders = 0;
	
	resolutionScale.SetCurrentGPUFrameTime( commonLocal.GetRendererGPUMicroseconds() );
	
	ResizeImages();
	
	renderLog.StartFrame();
	GL_StartFrame();
	g_frameFences.BeginFrame();
	Framebuffer::BeginFrame();

#if defined(ANDROID) && !defined( USE_VULKAN )
	// the scene color and depth of HDR get their storage when it is on, before anything binds hdrFBO
	// (the stereo path too)
	memset( &postChain, 0, sizeof( postChain ) );
	tileSSAOView = NULL;
	R_ClearImageBindAliases();
	frameStandIn = NULL;
	windowPending = false;
	cropCaptureImage = NULL;
	targetOffsetX = targetOffsetY = 0;
	R_ClearFrameImageStandIn();
	if( renderSystem->GetStereo3DMode() == STEREO3D_OFF )
	{
		SetupPostChain( cmds );
	}
	if( r_useHDR.GetBool() )
	{
		Framebuffer::EnsureSceneTargets();
	}
#endif

#if !defined( USE_VULKAN )
	// viewLight_t memory is reused from frame to frame, never match last frame's atlas
	numShadowAtlasLights = 0;
	hdrTargetClearedThisFrame = false;
	sceneHoldsInPlaceSubview = false;
	subviewCaptureInPost = false;
	skipBackBufferClear = false;
#endif
	
#if defined(ANDROID) && !defined( USE_VULKAN )
	R_ResetWorldMerge();
	worldMergeSurf = NULL;
	worldMergeIndexBuffer = 0;
#endif

	if( cmds->commandId == RC_NOP && !cmds->next )
	{
		Framebuffer::EndFrame();
		g_frameFences.EndFrame();
		return;
	}
	
	if( renderSystem->GetStereo3DMode() != STEREO3D_OFF )
	{
		StereoRenderExecuteBackEndCommands( cmds );
#if !defined( USE_VULKAN )
		windowDrawn = true;
#endif
		Framebuffer::InvalidateDefaultFramebufferAttachments();
		Framebuffer::EndFrame();
		g_frameFences.EndFrame();
		renderLog.EndFrame();
		return;
	}
	
	uint64 backEndStartTime = Sys_Microseconds();
	
	// needed for editor rendering
	// (the last view was in the memory of a frame the game thread fills again: GL_State asks it for the mirror)
	viewDef = NULL;
	GL_SetDefaultState();

#if !defined( USE_VULKAN )
	drawCategory = DRAW_CATEGORY_SCENE;
#endif

#if defined(ANDROID) && !defined( USE_VULKAN )
	// the merged world surfaces of all views, the shadow atlas draws merged casters already
	WorldMergePass( cmds );
#endif

#if !defined( USE_VULKAN )
	// all shadow maps of the frame, before anything is drawn into the views' targets
	ShadowAtlasPass( cmds );

	// the tonemap of a HDR view draws every pixel of the back buffer, see SetBuffer
	if( r_useHDR.GetBool() )
	{
		for( const emptyCommand_t* cmd = cmds; cmd != NULL; cmd = ( const emptyCommand_t* )cmd->next )
		{
			if( cmd->commandId != RC_DRAW_VIEW_3D )
			{
				continue;
			}

			// the views DrawView renders and DrawViewInternal tonemaps
			const viewDef_t* view = ( ( const drawSurfsCommand_t* )cmd )->viewDef;
			if( view != NULL && view->numDrawSurfs > 0 && !view->is2Dgui && !( r_skipRender.GetBool() && view->viewEntitys != NULL ) )
			{
				skipBackBufferClear = true;
				break;
			}
		}
	}
#if defined(ANDROID)
	// so does the last effect after a frame without HDR
	if( postChain.sceneLDR )
	{
		skipBackBufferClear = true;
	}

	// The SSAO's passes of the main view, before the back buffer is cleared: between that and the view they ended its
	// render pass, the cleared back buffer was written out and read back in
	for( const emptyCommand_t* cmd = cmds; r_useSSAO.GetBool() && !r_skipRender.GetBool() && cmd != NULL; cmd = ( const emptyCommand_t* )cmd->next )
	{
		if( cmd->commandId != RC_DRAW_VIEW_3D )
		{
			continue;
		}
		const viewDef_t* view = ( ( const drawSurfsCommand_t* )cmd )->viewDef;
		if( view != NULL && view->numDrawSurfs > 0 && view->viewEntitys != NULL && !view->is2Dgui && !view->isSubview )
		{
			viewDef = view;
			R_ParseViewMaterials( view );
			TileSSAOPrepass( view, ( drawSurf_t** )&view->drawSurfs[0], view->numDrawSurfs );
			Framebuffer::Unbind();		// SetBuffer clears what is bound
			break;
		}
	}
#endif
#endif

	for( ; cmds != NULL; cmds = ( const emptyCommand_t* )cmds->next )
	{
		switch( cmds->commandId )
		{
			case RC_NOP:
				break;
				
			case RC_DRAW_VIEW_3D:
			case RC_DRAW_VIEW_GUI:
				DrawView( cmds, 0 );
#if !defined( USE_VULKAN )
				windowDrawn |= ( ( ( const drawSurfsCommand_t* )cmds )->viewDef->numDrawSurfs > 0 );
#endif
				if( ( ( const drawSurfsCommand_t* )cmds )->viewDef->viewEntitys )
				{
					c_draw3d++;
				}
				else
				{
					c_draw2d++;
				}
				break;
				
			case RC_SET_BUFFER:
				SetBuffer( cmds );
				c_setBuffers++;
				break;
				
			case RC_COPY_RENDER:
				CopyRender( cmds );
				c_copyRenders++;
				break;
				
			case RC_POST_PROCESS:
				PostProcess( cmds );
				break;
				
			default:
				common->Error( "RB_ExecuteBackEndCommands: bad commandId" );
				break;
		}
	}
	
#if defined(ANDROID) && !defined(USE_VULKAN)
	FinishPostChain();
	FillPendingWindow();
#endif
	DrawFlickerBox();
	Framebuffer::InvalidateDefaultFramebufferAttachments();
	Framebuffer::EndFrame();
	g_frameFences.EndFrame();
	GL_EndFrame();
	
	// stop rendering on this thread
	uint64 backEndFinishTime = Sys_Microseconds();
	pc.totalMicroSec = backEndFinishTime - backEndStartTime;
	
	if( r_debugRenderToTexture.GetInteger() == 1 )
	{
		common->Printf( "3d: %i, 2d: %i, SetBuf: %i, CpyRenders: %i, CpyFrameBuf: %i\n", c_draw3d, c_draw2d, c_setBuffers, c_copyRenders, pc.c_copyFrameBuffer );
		pc.c_copyFrameBuffer = 0;
	}
	
	renderLog.EndFrame();
}


/*
==================
idRenderBackend::DrawViewInternal
==================
*/
#if defined(ANDROID) && !defined(USE_VULKAN)
/*
================================================================================================

TILE SSAO

DrawScreenSpaceAmbientOcclusion's SSAO cost a phone most of its frame: a second depth pass and a normals pass of
the whole scene at full size, six passes of hierarchical depth, the occlusion and two blurs at full size, and the
composite into the scene after the lights, which ended the scene's render pass and made the tile GPU write the
scene out and read it back in. This one is made for tiles:

- before anything of the frame is in a tile, the cleared back buffer included (ExecuteBackEndCommands): a depth pass at half the
  screen's size a side (TILE_SSAO_DIVISOR) into a depth texture of its own (FillDepthBufferFast, the alpha tested holes of the perforated surfaces
  included), then the occlusion (EngineShaders_GL.h: SAO with eight taps on a spiral, the normal from the depth),
  a horizontal and a vertical blur that stops at depth edges, all at that size;
- in the view's render pass, after the lights: one full screen draw multiplies the scene by the occlusion, read
  filtered. It reads a texture made before the pass, it ends nothing.

No normals pass, no hierarchical depth, no target of the scene read; the scene keeps its MSAA. A quarter of the
pixels for the depth pass, the occlusion and the blurs.

================================================================================================
*/

// the view at its size over TILE_SSAO_DIVISOR in the tile SSAO's targets
static void R_TileSSAORegion( const idScreenRect& viewport, int& x, int& y, int& w, int& h )
{
	x = viewport.x1 / TILE_SSAO_DIVISOR;
	y = viewport.y1 / TILE_SSAO_DIVISOR;
	w = Max( 1, viewport.GetWidth() / TILE_SSAO_DIVISOR );
	h = Max( 1, viewport.GetHeight() / TILE_SSAO_DIVISOR );
}

/*
==================
idRenderBackend::TileSSAOPrepass
==================
*/
void idRenderBackend::TileSSAOPrepass( const viewDef_t* _viewDef, drawSurf_t** drawSurfs, int numDrawSurfs )
{
	if( r_useSSAO.GetInteger() <= 0 || _viewDef->viewEntitys == NULL || _viewDef->is2Dgui || _viewDef->isSubview
			|| numDrawSurfs == 0 || !renderProgManager.TileSSAOShadersReady() || !Framebuffer::EnsureTileSSAOTargets() )
	{
		return;
	}

	renderLog.OpenBlock( "TileSSAO" );

	int x, y, w, h;
	R_TileSSAORegion( _viewDef->viewport, x, y, w, h );
	const GLenum colorAttachment[] = { GL_COLOR_ATTACHMENT0 };

	// the draws of the depth pass need the vertex array DrawViewInternal binds after this
	glBindVertexArray( glConfig.global_vao );

	// the depth of the view at half its size; the clear begins the pass from nothing
	drawCategory = DRAW_CATEGORY_SCENE;
	globalFramebuffers.ssaoDepthFBO->Bind();
	GL_Viewport( x, y, w, h );
	GL_Scissor( x, y, w, h );
	GL_State( GLS_DEFAULT, true );
	GL_Clear( false, true, true, 0, 0.0f, 0.0f, 0.0f, 0.0f, false );
	FillDepthBufferFast( drawSurfs, numDrawSurfs );

	drawCategory = DRAW_CATEGORY_POST;
	currentSpace = NULL;
	GL_State( GLS_SRCBLEND_ONE | GLS_DSTBLEND_ZERO | GLS_DEPTHMASK | GLS_DEPTHFUNC_ALWAYS | GLS_CULL_TWOSIDED );

	// the region of the view in the targets, for the programs' texel addresses and NDC
	float region[4];
	region[0] = ( float )x;
	region[1] = ( float )y;
	region[2] = 1.0f / w;
	region[3] = 1.0f / h;

	// the occlusion into _ssao0: rpUser0 the pixels a unit long object a unit away covers at this size, the radius
	// (a metre) and the bias (a centimetre) in units, the intensity (AmbientOcclusion_AO's)
	const float metersToDoom = 1.0f / 0.0254f;
	float aoParms[4];
	aoParms[0] = 0.5f * h * _viewDef->projectionMatrix[1 * 4 + 1];
	aoParms[1] = 1.0f * metersToDoom;
	aoParms[2] = 0.01f * metersToDoom;
	aoParms[3] = 0.6f;
	globalFramebuffers.ssaoFBO[0]->Bind();
	globalFramebuffers.ssaoFBO[0]->InvalidateAttachments( colorAttachment, 1 );
	renderProgManager.BindShader_TileSSAO();
	SetFragmentParm( RENDERPARM_USER0, aoParms );
	SetFragmentParm( RENDERPARM_USER1, region );
	SetVertexParms( RENDERPARM_MODELMATRIX_X, _viewDef->unprojectionToCameraRenderMatrix[0], 4 );
	GL_SelectTexture( 0 );
	globalImages->ssaoDepthImage->Bind();
	DrawElementsWithCounters( &unitSquareSurface );

	// the blur, across into _ssao1, down into _ssao0
	renderProgManager.BindShader_TileSSAOBlur();
	SetFragmentParm( RENDERPARM_USER1, region );
	for( int pass = 0; pass < 2; pass++ )
	{
		const float direction[4] = { pass == 0 ? 1.0f : 0.0f, pass == 0 ? 0.0f : 1.0f, 0.0f, 0.0f };
		Framebuffer* target = globalFramebuffers.ssaoFBO[pass == 0 ? 1 : 0];
		target->Bind();
		target->InvalidateAttachments( colorAttachment, 1 );
		SetFragmentParm( RENDERPARM_USER0, direction );
		GL_SelectTexture( 0 );
		globalImages->ssaoImage[pass == 0 ? 0 : 1]->Bind();
		GL_SelectTexture( 1 );
		globalImages->ssaoDepthImage->Bind();
		DrawElementsWithCounters( &unitSquareSurface );
	}

	GL_SelectTexture( 0 );
	renderProgManager.Unbind();
	drawCategory = DRAW_CATEGORY_SCENE;
	renderLog.CloseBlock();
	tileSSAOView = _viewDef;
}

/*
==================
idRenderBackend::TileSSAOApply

In the view's render pass, after the lights: the scene multiplied by the occlusion TileSSAOPrepass made
(r_ssaoDebug: the occlusion instead of the scene).
==================
*/
void idRenderBackend::TileSSAOApply( const viewDef_t* _viewDef )
{
	if( tileSSAOView != _viewDef )
	{
		return;
	}
	tileSSAOView = NULL;

	int x, y, w, h;
	R_TileSSAORegion( _viewDef->viewport, x, y, w, h );
	const idImage* occlusion = globalImages->ssaoImage[0];
	const float textureWidth = ( float )Max( 1, occlusion->GetUploadWidth() );
	const float textureHeight = ( float )Max( 1, occlusion->GetUploadHeight() );
	const idScreenRect& viewport = _viewDef->viewport;
	const float scaleX = ( float )w / Max( 1, ( int )viewport.GetWidth() );
	const float scaleY = ( float )h / Max( 1, ( int )viewport.GetHeight() );

	// a pixel of the scene to the occlusion's texture coordinate, clamped half a texel inside the view's region
	float mapping[4];
	mapping[0] = scaleX / textureWidth;
	mapping[1] = scaleY / textureHeight;
	mapping[2] = ( x - viewport.x1 * scaleX ) / textureWidth;
	mapping[3] = ( y - viewport.y1 * scaleY ) / textureHeight;
	float bounds[4];
	bounds[0] = ( x + 0.5f ) / textureWidth;
	bounds[1] = ( y + 0.5f ) / textureHeight;
	bounds[2] = ( x + w - 0.5f ) / textureWidth;
	bounds[3] = ( y + h - 0.5f ) / textureHeight;

	renderLog.OpenBlock( "TileSSAOApply" );
	drawCategory = DRAW_CATEGORY_POST;
	GL_Viewport( viewport.x1, viewport.y1, viewport.GetWidth(), viewport.GetHeight() );
	GL_Scissor( viewport.x1, viewport.y1, viewport.GetWidth(), viewport.GetHeight() );
	if( r_ssaoDebug.GetInteger() > 0 )
	{
		GL_State( GLS_SRCBLEND_ONE | GLS_DSTBLEND_ZERO | GLS_DEPTHMASK | GLS_DEPTHFUNC_ALWAYS | GLS_CULL_TWOSIDED );
	}
	else
	{
		GL_State( GLS_SRCBLEND_DST_COLOR | GLS_DSTBLEND_ZERO | GLS_DEPTHMASK | GLS_DEPTHFUNC_ALWAYS | GLS_CULL_TWOSIDED );
	}
	renderProgManager.BindShader_TileSSAOApply();
	SetFragmentParm( RENDERPARM_USER0, mapping );
	SetFragmentParm( RENDERPARM_USER1, bounds );
	GL_SelectTexture( 0 );
	globalImages->ssaoImage[0]->Bind();
	DrawElementsWithCounters( &unitSquareSurface );

	renderProgManager.Unbind();
	GL_State( GLS_DEFAULT );
	drawCategory = DRAW_CATEGORY_SCENE;
	renderLog.CloseBlock();
}
#endif

void idRenderBackend::DrawViewInternal( const viewDef_t* _viewDef, const int stereoEye )
{
	renderLog.OpenBlock( "RB_DrawViewInternal" );
	
	//-------------------------------------------------
	// guis can wind up referencing purged images that need to be loaded.
	// this used to be in the gui emit code, but now that it can be running
	// in a separate thread, it must not try to load images, so do it here.
	//-------------------------------------------------
	drawSurf_t** drawSurfs = ( drawSurf_t** )&_viewDef->drawSurfs[0];
	const int numDrawSurfs = _viewDef->numDrawSurfs;
	R_ParseViewMaterials( _viewDef );

#if defined(ANDROID) && !defined(USE_VULKAN)
	// the SSAO's passes come before the view's render pass begins, see TILE SSAO: those of the main view are made
	if( tileSSAOView != _viewDef )
	{
		TileSSAOPrepass( _viewDef, drawSurfs, numDrawSurfs );
	}
#endif

	//-------------------------------------------------
	// RB_BeginDrawingView
	//
	// Any mirrored or portaled views have already been drawn, so prepare
	// to actually render the visible surfaces for this view
	//
	// clear the z buffer, set the projection matrix, etc
	//-------------------------------------------------
#if defined(ANDROID) && !defined(USE_VULKAN)
	// a view drawn into the window gets the frame's image there first (captureFrame), a cropped view captured into an
	// image is drawn into its crop target (BeginCropCapture)
	if( !( UseSceneFramebuffer() && !_viewDef->is2Dgui ) && cropCaptureImage == NULL )
	{
		FillPendingWindow();
	}
#endif
	ResetViewportAndScissorToDefaultCamera( _viewDef );
	
	// ensures that depth writes are enabled for the depth clear
	GL_State( GLS_DEFAULT | GLS_CULL_FRONTSIDED, true );
	
	//GL_CheckErrors();
	
	// RB begin
	bool useHDR = r_useHDR.GetBool() && !_viewDef->is2Dgui;

#if !defined(USE_VULKAN)
	// the HDR target, without HDR the back buffer
	const bool useSceneFBO = UseSceneFramebuffer() && !_viewDef->is2Dgui;

	// Bind the target first and clear the whole of it in one go: a tile based GPU starts
	// the render pass from the clear values then, instead of reading the target back in.
	if( useSceneFBO )
	{
		globalFramebuffers.hdrFBO->Bind();
	}
#if defined(ANDROID)
	else if( cropCaptureImage != NULL )
	{
		// cropFBO stays bound (BeginCropCapture)
	}
#endif
	else
	{
		Framebuffer::Unbind();
	}

	// the motion blur reads the depth of the view from _currentDepth: a single sampled scene of hdrFBO renders into it,
	// the back buffer's depth is copied into it (CopyBackBufferDepth)
	// (a multisampled scene's depth texture holds the resolved depth when the render pass ends, AttachImagesMultisample)
	viewDepthReady = useSceneFBO && globalFramebuffers.hdrFBO->GetDepthAttachment() == globalImages->currentDepthImage->texnum;

	// SetBuffer only clears the back buffer, the first HDR view of the frame clears the HDR color.
	// Later views keep it, a mirror's subview leaves its image there.
	const bool clearColor = useSceneFBO && !hdrTargetClearedThisFrame;
	if( useSceneFBO )
	{
		hdrTargetClearedThisFrame = true;
	}

	// Clear the depth buffer and clear the stencil to 128 for stencil shadows as well as gui masking.
	// No view uses the depth or stencil of another view, so the whole target can be cleared.
	GL_Scissor( 0, 0, renderSystem->GetWidth(), renderSystem->GetHeight() );
	GL_Clear( clearColor, true, true, STENCIL_SHADOW_TEST_VALUE, 0.0f, 0.0f, 0.0f, 1.0f, false );
	ResetViewportAndScissorToDefaultCamera( _viewDef );
#else
	// Clear the depth buffer and clear the stencil to 128 for stencil shadows as well as gui masking
	GL_Clear( false, true, true, STENCIL_SHADOW_TEST_VALUE, 0.0f, 0.0f, 0.0f, 0.0f, useHDR );

	if( useHDR )
	{
		globalFramebuffers.hdrFBO->Bind();
	}
	else
	{
		Framebuffer::Unbind();
	}
#endif
	// RB end
	
	//GL_CheckErrors();
	
#if !defined(USE_VULKAN)
	// bind one global Vertex Array Object (VAO)
	glBindVertexArray( glConfig.global_vao );
#endif
	
	//------------------------------------
	// sets variables that can be used by all programs
	//------------------------------------
	{
		//
		// set eye position in global space
		//
		float parm[4];
		parm[0] = viewDef->renderView.vieworg[0];
		parm[1] = viewDef->renderView.vieworg[1];
		parm[2] = viewDef->renderView.vieworg[2];
		parm[3] = 1.0f;
		
		SetVertexParm( RENDERPARM_GLOBALEYEPOS, parm ); // rpGlobalEyePos
		
		// sets overbright to make world brighter
		// This value is baked into the specularScale and diffuseScale values so
		// the interaction programs don't need to perform the extra multiply,
		// but any other renderprogs that want to obey the brightness value
		// can reference this.
		float overbright = r_lightScale.GetFloat() * 0.5f;
		parm[0] = overbright;
		parm[1] = overbright;
		parm[2] = overbright;
		parm[3] = overbright;
		SetFragmentParm( RENDERPARM_OVERBRIGHT, parm );
		
		// Set Projection Matrix
		float projMatrixTranspose[16];
		R_MatrixTranspose( viewDef->projectionMatrix, projMatrixTranspose );
		SetVertexParms( RENDERPARM_PROJMATRIX_X, projMatrixTranspose, 4 );
	}
	
	//-------------------------------------------------
	// fill the depth buffer and clear color buffer to black except on subviews
	//-------------------------------------------------
	FillDepthBufferFast( drawSurfs, numDrawSurfs );
	
	//-------------------------------------------------
	// FIXME, OPTIMIZE: merge this with FillDepthBufferFast like in a light prepass deferred renderer
	//
	// fill the geometric buffer with normals and roughness
	//-------------------------------------------------
#if defined(ANDROID) && !defined(USE_VULKAN)
	// Nothing reads it: the tile SSAO has no normals pass and the SSGI it was for is computed nowhere (the calls of
	// DrawScreenSpaceGlobalIllumination went with the linear lighting of RBDOOM-3-BFG). r_useSSGI drew a depth pass and
	// the normals of the whole scene for nothing, in the middle of the view's render pass.
#else
	AmbientPass( drawSurfs, numDrawSurfs, true );
#endif

	//-------------------------------------------------
	// fill the depth buffer and the color buffer with precomputed Q3A style lighting
	//-------------------------------------------------
	AmbientPass( drawSurfs, numDrawSurfs, false );

	//-------------------------------------------------
	// main light renderer
	//-------------------------------------------------
	DrawInteractions( _viewDef );

	//-------------------------------------------------
	// capture the depth for the motion blur before rendering any post process surfaces that may contribute to the depth
	// (Android: the depth of the finished view, see MotionBlur - a copy here splits the view's render pass)
	//-------------------------------------------------
#if !defined(ANDROID) || defined(USE_VULKAN)
	if( ( r_motionBlur.GetInteger() > 0 ||  r_useSSAO.GetBool() || r_useSSGI.GetBool() ) && !r_useHDR.GetBool() )
	{
		const idScreenRect& viewport = viewDef->viewport;
		globalImages->currentDepthImage->CopyDepthbuffer( viewport.x1, viewport.y1, viewport.GetWidth(), viewport.GetHeight() );
	}
#endif
	
	//-------------------------------------------------
	// darken the scene using the screen space ambient occlusion
	//-------------------------------------------------
#if defined(ANDROID) && !defined(USE_VULKAN)
	// the occlusion TileSSAOPrepass made before the view's render pass, multiplied in it
	TileSSAOApply( _viewDef );
#else
	DrawScreenSpaceAmbientOcclusion( _viewDef );
#endif
	//RB_SSGI( _viewDef );
	
	//-------------------------------------------------
	// now draw any non-light dependent shading passes
	//-------------------------------------------------
	int processed = 0;
	if( !r_skipShaderPasses.GetBool() )
	{
		renderLog.OpenMainBlock( MRB_DRAW_SHADER_PASSES );
		float guiScreenOffset;
		if( _viewDef->viewEntitys != NULL )
		{
			// guiScreenOffset will be 0 in non-gui views
			guiScreenOffset = 0.0f;
		}
		else
		{
			guiScreenOffset = stereoEye * _viewDef->renderView.stereoScreenSeparation;
		}
		//GK: Set rpWindowCoord to the Virtual resolution for Classic DOOM Screen Shaders
		float windowCoordParm[4];
		float clSWidth = 320.0f * r_clShaderScaler.GetFloat();
		float clSHeight = 240.0f * r_clShaderScaler.GetFloat();
		windowCoordParm[0] = 1.0f / clSWidth;
		windowCoordParm[1] = 1.0f / clSHeight;
		windowCoordParm[2] = clSWidth;
		windowCoordParm[3] = clSHeight;
		SetFragmentParm( RENDERPARM_WINDOWCOORD, windowCoordParm ); // rpWindowCoord
		processed = DrawShaderPasses( drawSurfs, numDrawSurfs, guiScreenOffset, stereoEye );
		renderLog.CloseMainBlock();
	}
	
	//-------------------------------------------------
	// use direct light and emissive light contributions to add indirect screen space light
	//-------------------------------------------------
	//RB_SSGI( viewDef );
	
	//-------------------------------------------------
	// fog and blend lights, drawn after emissive surfaces
	// so they are properly dimmed down
	//-------------------------------------------------
	FogAllLights();
	
	//-------------------------------------------------
	// now draw any screen warping post-process effects using _currentRender
	//-------------------------------------------------
	if( processed < numDrawSurfs && !r_skipPostProcess.GetBool() )
	{
		int x = viewDef->viewport.x1;
		int y = viewDef->viewport.y1;
		int	w = viewDef->viewport.x2 - viewDef->viewport.x1 + 1;
		int	h = viewDef->viewport.y2 - viewDef->viewport.y1 + 1;
		
		RENDERLOG_PRINTF( "Resolve to %i x %i buffer\n", w, h );
		
		GL_SelectTexture( 0 );
		
		// resolve the screen
#if defined(ANDROID) && !defined(USE_VULKAN)
		// (Android: the scene's render pass ends and goes on in fresh targets, _currentRender is what it stored)
		if( !RestartSceneForCapture( _viewDef, x, y, w, h ) )
#endif
		{
			globalImages->currentRenderImage->CopyFramebuffer( x, y, w, h );
		}
		currentRenderCopied = true;
		
		// RENDERPARM_SCREENCORRECTIONFACTOR amd RENDERPARM_WINDOWCOORD overlap
		// diffuseScale and specularScale
		
		// screen power of two correction factor (no longer relevant now)
		float screenCorrectionParm[4];
		screenCorrectionParm[0] = 1.0f;
		screenCorrectionParm[1] = 1.0f;
		screenCorrectionParm[2] = 0.0f;
		screenCorrectionParm[3] = 1.0f;
		SetFragmentParm( RENDERPARM_SCREENCORRECTIONFACTOR, screenCorrectionParm ); // rpScreenCorrectionFactor
		
		// window coord to 0.0 to 1.0 conversion
		float windowCoordParm[4];
		windowCoordParm[0] = 1.0f / w;
		windowCoordParm[1] = 1.0f / h;
		windowCoordParm[2] = 0.0f;
		windowCoordParm[3] = 1.0f;
		SetFragmentParm( RENDERPARM_WINDOWCOORD, windowCoordParm ); // rpWindowCoord
		
		// render the remaining surfaces
		renderLog.OpenMainBlock( MRB_DRAW_SHADER_PASSES_POST );
		DrawShaderPasses( drawSurfs + processed, numDrawSurfs - processed, 0.0f /* definitely not a gui */, stereoEye );
		renderLog.CloseMainBlock();
	}
#if defined(ANDROID) && !defined(USE_VULKAN)
	// _currentRender and _currentDepth are their own images again (the motion blur after the view reads the scene's depth)
	R_ClearImageBindAliases();
#endif
	
	//-------------------------------------------------
	// render debug tools
	//-------------------------------------------------
#ifndef ANDROID
    DBG_RenderDebugTools( drawSurfs, numDrawSurfs );
#endif
#if defined(ANDROID) && !defined(USE_VULKAN)
	// what the motion blur leaves alone, in the view's render pass: its depth is there
	bool viewDepthTaken = false;
	if( MotionBlurWanted() )
	{
		MotionBlurMask();

		// a multisampled scene with its depth in a renderbuffer (R_SceneDepthInRenderbuffer): nothing draws into the samples
		// any more, blitted into _currentDepth now, with HDR before the tonemap ends their render pass
		if( useSceneFBO && !viewDepthReady && globalFramebuffers.hdrFBO->GetSamples() > 0 )
		{
			const idScreenRect& viewport = viewDef->viewport;
			viewDepthReady = Framebuffer::CopySceneDepth( viewport.x1, viewport.y1, viewport.GetWidth(), viewport.GetHeight() );
			viewDepthTaken = viewDepthReady;
		}
	}

	// a view of a frame without HDR that effects read: only the motion blur reads its depth
	if( useSceneFBO && !useHDR )
	{
		globalFramebuffers.hdrFBO->Bind();
		if( !MotionBlurWanted() || viewDepthTaken )
		{
			const GLenum depthStencilAttachment[] = { GL_DEPTH_STENCIL_ATTACHMENT };
			globalFramebuffers.hdrFBO->InvalidateAttachments( depthStencilAttachment, 1 );
		}
	}
#endif
#if !defined(USE_VULKAN)
	// RB: convert back from HDR to LDR range (not for a subview drawn into the scene for its parent, see DrawView)
	if( useHDR && !( _viewDef->isSubview && subviewInPlace ) && Framebuffer::EnsureExposureTargets() )
	{
		// Nothing reads the depth and stencil of the view once it is drawn, but the motion blur after it
		// (_currentDepth): don't let the end of the render pass write them out to memory.
		globalFramebuffers.hdrFBO->Bind();
#if defined(ANDROID)
		if( r_motionBlur.GetInteger() <= 0 || _viewDef->isSubview || viewDepthTaken )
#else
		if( r_motionBlur.GetInteger() <= 0 || _viewDef->isSubview )
#endif
		{
			const GLenum hdrDepthStencilAttachment[] = { GL_DEPTH_STENCIL_ATTACHMENT };
			globalFramebuffers.hdrFBO->InvalidateAttachments( hdrDepthStencilAttachment, 1 );
		}

		/*
		int x = backEnd.viewDef->viewport.x1;
		int y = backEnd.viewDef->viewport.y1;
		int	w = backEnd.viewDef->viewport.x2 - backEnd.viewDef->viewport.x1 + 1;
		int	h = backEnd.viewDef->viewport.y2 - backEnd.viewDef->viewport.y1 + 1;
		
		GL_Viewport( viewDef->viewport.x1,
				viewDef->viewport.y1,
				viewDef->viewport.x2 + 1 - viewDef->viewport.x1,
				viewDef->viewport.y2 + 1 - viewDef->viewport.y1 );
		*/
		
		/*
		glBindFramebuffer( GL_READ_FRAMEBUFFER, globalFramebuffers.hdrFBO->GetFramebuffer() );
		glBindFramebuffer( GL_DRAW_FRAMEBUFFER, globalFramebuffers.hdrQuarterFBO->GetFramebuffer() );
		glBlitFramebuffer( 0, 0, renderSystem->GetWidth(), renderSystem->GetHeight(),
						   0, 0, renderSystem->GetWidth() * 0.25f, renderSystem->GetHeight() * 0.25f,
						   GL_COLOR_BUFFER_BIT,
						   GL_LINEAR );
		*/
		
#if defined(USE_HDR_MSAA)
		if( glConfig.multisamples > 0 )
		{
			glBindFramebuffer( GL_READ_FRAMEBUFFER, globalFramebuffers.hdrFBO->GetFramebuffer() );
			glBindFramebuffer( GL_DRAW_FRAMEBUFFER, globalFramebuffers.hdrNonMSAAFBO->GetFramebuffer() );
			const GLenum hdrColorAttachment[] = { GL_COLOR_ATTACHMENT0 };
			Framebuffer::InvalidateDrawFramebufferAttachments( hdrColorAttachment, 1 );
			glBlitFramebuffer( 0, 0, renderSystem->GetWidth(), renderSystem->GetHeight(),
							   0, 0, renderSystem->GetWidth(), renderSystem->GetHeight(),
							   GL_COLOR_BUFFER_BIT,
							   GL_LINEAR );
							   
			// TODO resolve to 1x1
			glBindFramebuffer( GL_READ_FRAMEBUFFER_EXT, globalFramebuffers.hdrNonMSAAFBO->GetFramebuffer() );
			glBindFramebuffer( GL_DRAW_FRAMEBUFFER_EXT, globalFramebuffers.hdr64FBO->GetFramebuffer() );
			const GLenum hdr64ColorAttachment[] = { GL_COLOR_ATTACHMENT0 };
			Framebuffer::InvalidateDrawFramebufferAttachments( hdr64ColorAttachment, 1 );
			glBlitFramebuffer( 0, 0, renderSystem->GetWidth(), renderSystem->GetHeight(),
							   0, 0, 64, 64,
							   GL_COLOR_BUFFER_BIT,
							   GL_LINEAR );
		}
		else
#endif
		{
#ifndef ANDROID
			if (glConfig.directStateAccess) {
				glBlitNamedFramebuffer(globalFramebuffers.hdrFBO->GetFramebuffer(), globalFramebuffers.hdr64FBO->GetFramebuffer(),
					0, 0, renderSystem->GetWidth(), renderSystem->GetHeight(),
					0, 0, 64, 64,
					GL_COLOR_BUFFER_BIT,
					GL_LINEAR);
			}
			else
#endif
			// only the automatic exposure reads it back (CalculateAutomaticExposure): without it the blit was work for
			// nothing (under ANGLE HDR counted one render pass a frame more than the GL calls, with one more colour store)
			if( r_hdrAutoExposure.GetBool() )
			{
				// the scene color single sampled when hdrFBO is multisampled: a scaled blit can't read a multisampled framebuffer
				glBindFramebuffer(GL_READ_FRAMEBUFFER_EXT, Framebuffer::GetSceneReadFramebuffer());
				glBindFramebuffer(GL_DRAW_FRAMEBUFFER_EXT, globalFramebuffers.hdr64FBO->GetFramebuffer());
				const GLenum hdr64ColorAttachment[] = { GL_COLOR_ATTACHMENT0 };
				Framebuffer::InvalidateDrawFramebufferAttachments( hdr64ColorAttachment, 1 );
				glBlitFramebuffer(0, 0, renderSystem->GetWidth(), renderSystem->GetHeight(),
					0, 0, 64, 64,
					GL_COLOR_BUFFER_BIT,
					GL_LINEAR);
			}
		}
		
		CalculateAutomaticExposure();
		drawCategory = DRAW_CATEGORY_POST;

		// The glare is blurred in its own small targets before the tonemap, so the
		// tonemap and adding the glare share one render pass on the back buffer.
		// Adding it after the tonemap the old way wrote the back buffer out and read it back.
		Bloom( _viewDef );

		Tonemap( _viewDef );

		BloomComposite( _viewDef );
		drawCategory = DRAW_CATEGORY_SCENE;
	}
#endif

	renderLog.CloseBlock();
}

#if defined(ANDROID) && !defined(USE_VULKAN)
/*
==================
idRenderBackend::MotionBlurWanted
==================
*/
bool idRenderBackend::MotionBlurWanted() const
{
	return r_motionBlur.GetInteger() > 0 && viewDef->viewEntitys != NULL && !viewDef->isSubview;
}
#endif

/*
==================
RB_MotionBlur

Experimental feature
==================
*/
#if defined(ANDROID) && !defined(USE_VULKAN)
/*
==================
idRenderBackend::ViewCapturesRender

The view has post process surfaces (sorted last): DrawViewInternal captures _currentRender for them
==================
*/
bool idRenderBackend::ViewCapturesRender( const viewDef_t* view ) const
{
	return view != NULL && view->numDrawSurfs > 0 && !r_skipPostProcess.GetBool()
		   && view->drawSurfs[view->numDrawSurfs - 1]->material->GetSort() >= SS_POST_PROCESS;
}

/*
==================
idRenderBackend::RestartSceneForCapture

A view's post process surfaces read _currentRender (and _currentDepth): the view's region of the scene was copied out,
which ended the scene's render pass, and the pass resumed after the copy, its colour and depth loaded back into the
tiles (with MSAA into every sample): a break of the view's render pass, under ANGLE too.

Here the pass ends for good: the scene's images take the storage of their twins (Framebuffer::SwapSceneTargets), the
next pass begins with one draw that writes the old colour and depth into it texel for texel, its stencil cleared (no
stencil test after the capture), and _currentRender and _currentDepth are the old textures for the rest of the view
(idImage::Bind, R_SetImageBindAlias). Nothing loaded, nothing copied: a copy of the scene less than before. A view short
of the whole target, the back buffer (a frame without HDR gets _post0 for such a view, SetupPostChain), r_sceneRestart 0:
the copy. A depth in a renderbuffer (R_SceneDepthInRenderbuffer) is blitted into a texture for the next pass to begin from.
==================
*/
bool idRenderBackend::RestartSceneForCapture( const viewDef_t* _viewDef, int x, int y, int w, int h )
{
	Framebuffer* scene = globalFramebuffers.hdrFBO;
	if( !r_sceneRestart.GetBool() || !renderProgManager.SceneRestoreShaderReady() || _viewDef->is2Dgui || scene == NULL || !scene->IsBound()
			|| x != 0 || y != 0 || w != scene->GetWidth() || h != scene->GetHeight() )
	{
		return false;
	}
	const idImage* hdrColor = globalImages->currentRenderHDRImage;
	const idImage* ldrColor = globalImages->postImage[0];
	const bool hdrScene = hdrColor->IsLoaded() && scene->GetColorAttachment( 0 ) == hdrColor->texnum;
	const bool ldrScene = ldrColor != NULL && ldrColor->IsLoaded() && scene->GetColorAttachment( 0 ) == ldrColor->texnum;
	idImage* oldColor = NULL;
	idImage* oldDepth = NULL;
	if( ( !hdrScene && !ldrScene ) || !Framebuffer::SwapSceneTargets( ldrScene, oldColor, oldDepth ) )
	{
		return false;
	}

	// the next pass from nothing: invalidated, its stencil cleared, the old colour and depth drawn into it
	renderLog.OpenBlock( "RestartSceneForCapture" );
	const GLenum attachments[] = { GL_COLOR_ATTACHMENT0, GL_DEPTH_STENCIL_ATTACHMENT };
	scene->InvalidateAttachments( attachments, 2 );
	GL_Viewport( 0, 0, w, h );
	GL_Scissor( 0, 0, w, h );
	GL_State( GLS_DEFAULT );
	GL_Clear( false, false, true, STENCIL_SHADOW_TEST_VALUE, 0.0f, 0.0f, 0.0f, 0.0f, false );
	GL_State( GLS_SRCBLEND_ONE | GLS_DSTBLEND_ZERO | GLS_DEPTHFUNC_ALWAYS | GLS_CULL_TWOSIDED );
	renderProgManager.BindShader_SceneRestore();
	GL_SelectTexture( 1 );
	oldDepth->Bind();
	GL_SelectTexture( 0 );
	oldColor->Bind();
	DrawElementsWithCounters( &unitSquareSurface );
	renderProgManager.Unbind();
	GL_State( GLS_DEFAULT );

	// the post process surfaces of the view read what the ended pass stored (the HDR scene is sampled nearest, the copy
	// linearly: so is its texture while it stands for _currentRender)
	R_SetImageBindAlias( 0, globalImages->currentRenderImage, oldColor->texnum, hdrScene );
	R_SetImageBindAlias( 1, globalImages->currentDepthImage, oldDepth->texnum, false );
	renderLog.CloseBlock();

	static bool logged = false;
	if( !logged )
	{
		logged = true;
		common->Printf( "a view's capture of _currentRender goes on in fresh scene targets: no copy, nothing loaded (r_sceneRestart)\n" );
	}
	return true;
}

void idRenderBackend::MotionBlurMask()
{
	ResetViewportAndScissorToDefaultCamera( viewDef );
#else
void idRenderBackend::MotionBlur()
{
	if( !viewDef->viewEntitys )
	{
		// 3D views only
		return;
	}
	if( r_motionBlur.GetInteger() <= 0 )
	{
		return;
	}
	if( viewDef->isSubview )
	{
		return;
	}
#endif
	
	//GL_CheckErrors();
	
	
	// clear the alpha buffer and draw only the hands + weapon into it so
	// we can avoid blurring them
	GL_State( GLS_COLORMASK | GLS_DEPTHMASK );
	
// FIXME
#if defined(ANDROID) && !defined(USE_VULKAN)
	// the alpha of the view alone: the mask tests the view's depth and the motion blur reads it
	glClearColor( 0, 0, 0, 1 );
	glClear( GL_COLOR_BUFFER_BIT );
#elif !defined(USE_VULKAN)
	glClearColor( 0, 0, 0, 1 );
	glClear( GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT );
	
#endif
	
	GL_Color( 0, 0, 0, 0 );
	GL_SelectTexture( 0 );
	globalImages->blackImage->Bind();
	currentSpace = NULL;
	
	drawSurf_t** drawSurfs = ( drawSurf_t** )&viewDef->drawSurfs[0];
#if defined(ANDROID) && !defined(USE_VULKAN)
	const int numMotionBlurSurfs = viewDef->numDrawSurfs;
	const drawSurf_t** motionBlurBatchSurfs = (const drawSurf_t**)_alloca(
			numMotionBlurSurfs * sizeof( const drawSurf_t* ) );
	bool* motionBlurConsumed = (bool*)_alloca( numMotionBlurSurfs * sizeof( bool ) );
	memset( motionBlurConsumed, 0, numMotionBlurSurfs * sizeof( bool ) );
	int motionBlurBatchCount = 0;
	int motionBlurDrawCallsSaved = 0;
	for( int i = 0; i < numMotionBlurSurfs; ++i )
	{
		const drawSurf_t* candidate = drawSurfs[i];
		const bool selected = candidate->space->weaponDepthHack
			|| candidate->space->skipMotionBlur || candidate->material->HasSubview();
		motionBlurBatchSurfs[i] = selected && candidate->material->Coverage() != MC_TRANSLUCENT
			? candidate : NULL;
	}
	int* motionBlurChains = (int*)_alloca( ( numMotionBlurSurfs > 0 ? numMotionBlurSurfs : 1 ) * sizeof( int ) );
	R_BuildGPUInstanceChains( motionBlurBatchSurfs, numMotionBlurSurfs, motionBlurChains, false );
#endif
	for( int surfNum = 0; surfNum < viewDef->numDrawSurfs; surfNum++ )
	{
#if defined(ANDROID) && !defined(USE_VULKAN)
		if( motionBlurConsumed[surfNum] )
		{
			continue;
		}
		gpuInstanceData_t motionBlurInstances[MAX_GPU_INSTANCES_PER_DRAW];
		const gpuInstanceData_t* motionBlurInstanceData = NULL;
		int motionBlurInstanceCount = 1;
#endif
		const drawSurf_t* surf = drawSurfs[ surfNum ];
		
		if( !surf->space->weaponDepthHack && !surf->space->skipMotionBlur && !surf->material->HasSubview() )
		{
			// Apply motion blur to this object
			continue;
		}
		
		const idMaterial* shader = surf->material;
		if( shader->Coverage() == MC_TRANSLUCENT )
		{
			// muzzle flash, etc
			continue;
		}

#if defined(ANDROID) && !defined(USE_VULKAN)
		{
			// the mask sets no scissor of a surface: the entities of other portal areas batch too
			const int instanceCount = R_BuildGPUInstanceBatch( motionBlurBatchSurfs, numMotionBlurSurfs,
					surfNum, viewDef->renderView.vieworg, motionBlurConsumed, motionBlurChains, motionBlurInstances, false, NULL, false, true );
			if( instanceCount > 1 )
			{
				motionBlurInstanceCount = instanceCount;
				motionBlurInstanceData = motionBlurInstances;
				++motionBlurBatchCount;
				motionBlurDrawCallsSaved += instanceCount - 1;
			}
		}
#endif
		
		// set mvp matrix
		if( surf->space != currentSpace )
		{
			RB_SetMVP( surf->space->mvp );
			currentSpace = surf->space;
		}
		
		// this could just be a color, but we don't have a skinned color-only prog
		if( surf->jointCache )
		{
			renderProgManager.BindShader_TextureVertexColorSkinned();
		}
		else
		{
#if defined(ANDROID) && !defined(USE_VULKAN)
			if( motionBlurInstanceCount > 1 )
			{
				renderProgManager.BindShader_TextureVertexColorInstanced();
			}
			else
#endif
			{
				renderProgManager.BindShader_TextureVertexColor();
			}
		}
		
		// draw it solid
#if defined(ANDROID) && !defined(USE_VULKAN)
		DrawElementsWithCounters( surf, motionBlurInstanceData, motionBlurInstanceCount );
#else
		DrawElementsWithCounters( surf );
#endif
	}

#if defined(ANDROID) && !defined(USE_VULKAN)
	if( r_gpuInstancingDebug.GetBool() && motionBlurBatchCount > 0 )
	{
		idLib::Printf( "GPU instancing motion-blur mask: %d batches, %d draw calls saved\n",
				motionBlurBatchCount, motionBlurDrawCallsSaved );
	}
#endif
	
#if defined(ANDROID) && !defined(USE_VULKAN)
	currentSpace = NULL;
	GL_State( GLS_DEFAULT );
}

/*
==================
idRenderBackend::MotionBlur

After the view, whose last draws were the mask
==================
*/
void idRenderBackend::MotionBlur()
{
	if( !MotionBlurWanted() )
	{
		return;
	}
	const bool chained = ( postChain.view == viewDef && postChain.motionBlur && postChain.source >= 0 );
	idImage* color = globalImages->currentRenderImage;
	if( chained )
	{
		color = globalImages->postImage[postChain.source];
		// a multisampled scene target: its depth is a renderbuffer, blitted into _currentDepth now the view is drawn
		if( !viewDepthReady )
		{
			const idScreenRect& viewport = viewDef->viewport;
			viewDepthReady = Framebuffer::CopySceneDepth( viewport.x1, viewport.y1, viewport.GetWidth(), viewport.GetHeight() );
			if( !viewDepthReady )
			{
				return;
			}
		}
	}
	else
	{
		// Both copies together, when the render pass of the view is over anyway
		const idScreenRect& viewport = viewDef->viewport;
		if( !viewDepthReady )
		{
			viewDepthReady = Framebuffer::CopyBackBufferDepth( viewport.x1, viewport.y1, viewport.GetWidth(), viewport.GetHeight() );
			if( !viewDepthReady )
			{
				return;
			}
		}
		Framebuffer::InvalidateDefaultFramebufferDepth();
		color->CopyFramebuffer( viewport.x1, viewport.y1, viewport.GetWidth(), viewport.GetHeight() );
	}
#else
	GL_State( GLS_DEPTHFUNC_ALWAYS );
	
	// copy off the color buffer and the depth buffer for the motion blur prog
	// we use the viewport dimensions for copying the buffers in case resolution scaling is enabled.
	const idScreenRect& viewport = viewDef->viewport;
	globalImages->currentRenderImage->CopyFramebuffer( viewport.x1, viewport.y1, viewport.GetWidth(), viewport.GetHeight() );
#endif
	
	// in stereo rendering, each eye needs to get a separate previous frame mvp
	int mvpIndex = ( viewDef->renderView.viewEyeBuffer == 1 ) ? 1 : 0;
	
	// derive the matrix to go from current pixels to previous frame pixels
	idRenderMatrix	inverseMVP;
	idRenderMatrix::Inverse( viewDef->worldSpace.mvp, inverseMVP );
	
	idRenderMatrix	motionMatrix;
	idRenderMatrix::Multiply( prevMVP[mvpIndex], inverseMVP, motionMatrix );
	
	prevMVP[mvpIndex] = viewDef->worldSpace.mvp;
	
#if defined(ANDROID) && !defined(USE_VULKAN)
	if( chained )
	{
		BeginPostEffect();
	}
	else
	{
		const idScreenRect& viewport = viewDef->viewport;
		if( viewport.x1 == 0 && viewport.y1 == 0 && viewport.GetWidth() >= renderSystem->GetWidth() && viewport.GetHeight() >= renderSystem->GetHeight() )
		{
			Framebuffer::InvalidateDefaultFramebufferForOverwrite();	// the quad below draws every pixel
		}
		ResetViewportAndScissorToDefaultCamera( viewDef );
	}
#endif
	RB_SetMVP( motionMatrix );
	
	GL_State( GLS_DEPTHFUNC_ALWAYS | GLS_DEPTHMASK | GLS_CULL_TWOSIDED );
	
#if defined(ANDROID) && !defined(USE_VULKAN)
	if( chained && postChain.filmic && postChain.filmicHost == POST_FILMIC_BLUR )
	{
		// the frame's last image: with the filmic effects
		BindFilmicGrain( 2 );
		renderProgManager.BindShader_MotionBlurFilmic();
	}
	else
#endif
	{
		renderProgManager.BindShader_MotionBlur();
	}
	
	// let the fragment program know how many samples we are going to use
	idVec4 samples( ( float )( 1 << r_motionBlur.GetInteger() ) );
	SetFragmentParm( RENDERPARM_OVERBRIGHT, samples.ToFloatPtr() );
	
	GL_SelectTexture( 0 );
#if defined(ANDROID) && !defined(USE_VULKAN)
	color->Bind();
#else
	globalImages->currentRenderImage->Bind();
#endif
	GL_SelectTexture( 1 );
	globalImages->currentDepthImage->Bind();
	
	DrawElementsWithCounters( &unitSquareSurface );
	//GL_CheckErrors();
#if defined(ANDROID) && !defined(USE_VULKAN)
	GL_SelectTexture( 0 );
	currentSpace = NULL;
	if( chained )
	{
		EndPostEffect();
	}
#endif
}

/*
==================
idRenderBackend::DrawView

StereoEye will always be 0 in mono modes, or -1 / 1 in stereo modes.
If the view is a GUI view that is repeated for both eyes, the viewDef.stereoEye value
is 0, so the stereoEye parameter is not always the same as that.
==================
*/
void idRenderBackend::DrawView( const void* data, const int stereoEye )
{
	const drawSurfsCommand_t* cmd = ( const drawSurfsCommand_t* )data;
	
	viewDef = cmd->viewDef;
	
	// we will need to do a new copyTexSubImage of the screen
	// when a SS_POST_PROCESS material is used
	currentRenderCopied = false;
	
	// if there aren't any drawsurfs, do nothing
	if( !viewDef->numDrawSurfs )
	{
		return;
	}
	
	// skip render bypasses everything that has models, assuming
	// them to be 3D views, but leaves 2D rendering visible
	if( r_skipRender.GetBool() && viewDef->viewEntitys )
	{
		return;
	}
	
	// skip render context sets the wgl context to NULL,
	// which should factor out the API cost, under the assumption
	// that all gl calls just return if the context isn't valid
	
	// RB: not really needed
	//if( r_skipRenderContext.GetBool() && backEnd.viewDef->viewEntitys )
	//{
	//	GLimp_DeactivateContext();
	//}
	// RB end
	
	pc.c_surfaces += viewDef->numDrawSurfs;
#ifndef ANDROID
	DBG_ShowOverdraw();
#endif
	// A mirror's or a portal's subview draws its image into the scene target where its parent goes on over it (the
	// parent keeps the colour: DrawViewInternal). It had an HDR end of its own all the same: the exposure blit, the
	// glare, the tonemap into the back buffer, whose result the parent's tonemap overwrote - and which ended the
	// scene's render pass, so the parent loaded the scene's colour back (the phone, ANGLE: one colour load a frame with
	// HDR in front of a mirror). A subview captured into an image (RC_COPY_RENDER after it and its post process: remote
	// cameras, mirror render maps, x-ray) keeps its end: the copy reads what its tonemap drew
	subviewInPlace = false;
	if( viewDef->isSubview )
	{
		const emptyCommand_t* next = ( const emptyCommand_t* )cmd->next;
		while( next != NULL && ( next->commandId == RC_NOP
								 || ( next->commandId == RC_POST_PROCESS && ( ( const postProcessCommand_t* )next )->viewDef == viewDef ) ) )
		{
			next = ( const emptyCommand_t* )next->next;
		}
		subviewInPlace = ( next == NULL || next->commandId != RC_COPY_RENDER );
	}
#if defined(ANDROID) && !defined(USE_VULKAN)
	// a cropped gui view captured into an image right after it (the accumulation pass of the fullscreen effects)
	if( viewDef->is2Dgui && windowPending && !r_skipCopyTexture.GetBool() )
	{
		const emptyCommand_t* next = ( const emptyCommand_t* )cmd->next;
		while( next != NULL && next->commandId == RC_NOP )
		{
			next = ( const emptyCommand_t* )next->next;
		}
		if( next != NULL && next->commandId == RC_COPY_RENDER )
		{
			BeginCropCapture( viewDef, ( const copyRenderCommand_t* )next );
		}
	}
#endif
	// render the scene
	DrawViewInternal( cmd->viewDef, stereoEye );
#if defined(ANDROID) && !defined(USE_VULKAN)
	targetOffsetX = targetOffsetY = 0;
#endif
	if( viewDef->isSubview && subviewInPlace )
	{
		sceneHoldsInPlaceSubview = true;
	}
	
	MotionBlur();
	
	// restore the context for 2D drawing if we were stubbing it out
	// RB: not really needed
	//if( r_skipRenderContext.GetBool() && backEnd.viewDef->viewEntitys )
	//{
	//	GLimp_ActivateContext();
	//	GL_SetDefaultState();
	//}
	// RB end
	
	// optionally draw a box colored based on the eye number
	if( r_drawEyeColor.GetBool() )
	{
		const idScreenRect& r = viewDef->viewport;
		GL_Scissor( ( r.x1 + r.x2 ) / 2, ( r.y1 + r.y2 ) / 2, 32, 32 );
		switch( stereoEye )
		{
			case -1:
				GL_Clear( true, false, false, 0, 1.0f, 0.0f, 0.0f, 1.0f );
				break;
			case 1:
				GL_Clear( true, false, false, 0, 0.0f, 1.0f, 0.0f, 1.0f );
				break;
			default:
				GL_Clear( true, false, false, 0, 0.5f, 0.5f, 0.5f, 1.0f );
				break;
		}
	}
}

/*
==================
idRenderBackend::CopyRender

Copy part of the current framebuffer to an image
==================
*/
void idRenderBackend::CopyRender( const void* data )
{
	const copyRenderCommand_t* cmd = ( const copyRenderCommand_t* )data;
	
	if( r_skipCopyTexture.GetBool() )
	{
		return;
	}
	
	RENDERLOG_PRINTF( "***************** RB_CopyRender *****************\n" );
	
#if defined(ANDROID) && !defined(USE_VULKAN)
	if( cmd->image != NULL && cropCaptureImage == cmd->image )
	{
		// the cropped view was drawn into a crop target: the image stands for it (BeginCropCapture)
		cropCaptureImage = NULL;
		R_SetImageBindStandIn( 1, cmd->image, globalImages->cropImage[cropStandInIndex] );
		cropStandInImage = cmd->image;
		subviewCaptureInPost = false;
		return;
	}
	cropCaptureImage = NULL;
	if( windowPending && cmd->image != NULL && !cmd->clearColorAfterCopy && cmd->x == 0 && cmd->y == 0
			&& cmd->imageWidth == renderSystem->GetWidth() && cmd->imageHeight == renderSystem->GetHeight() )
	{
		// the whole frame right after the main view: the image stands for the frame's image for the rest of the frame
		// (captureFrame, FinishPostChain)
		R_SetImageBindStandIn( 0, cmd->image, frameStandIn );
		subviewCaptureInPost = false;
		return;
	}
	if( !subviewCaptureInPost )
	{
		FillPendingWindow();	// the copy reads the window
	}
#endif
	if( cmd->image )
	{
#if defined(ANDROID) && !defined(USE_VULKAN)
		if( subviewCaptureInPost )
		{
			globalFramebuffers.postFBO[0]->Bind();	// the subview's tonemapped image (Tonemap), not the back buffer
		}
#endif
		cmd->image->CopyFramebuffer( cmd->x, cmd->y, cmd->imageWidth, cmd->imageHeight );
	}
#if defined(ANDROID) && !defined(USE_VULKAN)
	subviewCaptureInPost = false;
#endif
	
	if( cmd->clearColorAfterCopy )
	{
#if defined(ANDROID) && !defined(USE_VULKAN)
		// The captured subview's image is in the image now. When no mirror's subview drawn in place waits in the scene
		// target for its parent, the next view clears the whole target as the first view of the frame did: a tile based
		// GPU starts its render pass cleared. The clear of the subview's rectangle here started a pass that loaded the
		// rest (scissored), and the parent then kept the colour and loaded the whole scene (the x-ray of Resurrection of
		// Evil: a colour load of the screen every frame, with HDR one more of the back buffer's depth).
		if( !sceneHoldsInPlaceSubview )
		{
			hdrTargetClearedThisFrame = false;
			return;
		}
#endif
		GL_Clear( true, false, false, STENCIL_SHADOW_TEST_VALUE, 0, 0, 0, 0 );
	}
}

/*
==================
idRenderBackend::PostSMAA

SMAA 1x of 'input' into the next target of the chain, or over the back buffer
==================
*/
void idRenderBackend::PostSMAA( idImage* input, bool chained )
{
#if defined(ANDROID) && !defined(USE_VULKAN)
	/*
	 * The shader has three passes, chained together as follows:
	 *
	 *                           |input|------------------+
	 *                              v                     |
	 *                    [ SMAA*EdgeDetection ]          |
	 *                              v                     |
	 *                          |edgesTex|                |
	 *                              v                     |
	 *              [ SMAABlendingWeightCalculation ]     |
	 *                              v                     |
	 *                          |blendTex|                |
	 *                              v                     |
	 *                [ SMAANeighborhoodBlending ] <------+
	 *                              v
	 *                           |output|
	*/
	const int screenWidth = renderSystem->GetWidth();
	const int screenHeight = renderSystem->GetHeight();
	const GLenum tileColorAttachment[] = { GL_COLOR_ATTACHMENT0 };

	GL_State( GLS_SRCBLEND_ONE | GLS_DSTBLEND_ZERO | GLS_DEPTHMASK | GLS_DEPTHFUNC_ALWAYS | GLS_CULL_TWOSIDED );

	// set SMAA_RT_METRICS = rpScreenCorrectionFactor
	float screenCorrectionParm[4];
	screenCorrectionParm[0] = 1.0f / screenWidth;
	screenCorrectionParm[1] = 1.0f / screenHeight;
	screenCorrectionParm[2] = screenWidth;
	screenCorrectionParm[3] = screenHeight;
	SetFragmentParm( RENDERPARM_SCREENCORRECTIONFACTOR, screenCorrectionParm ); // rpScreenCorrectionFactor

	// The edge detection discards the pixels without an edge: the target has to be black there. Invalidating it left
	// whatever the tile memory held - edges of another tile or pass. A clear costs a tile based GPU no more
	globalFramebuffers.smaaEdgesFBO->Bind();
	GL_Viewport( 0, 0, screenWidth, screenHeight );
	GL_Scissor( 0, 0, screenWidth, screenHeight );
	glClearColor( 0, 0, 0, 0 );
	glClear( GL_COLOR_BUFFER_BIT );

	GL_SelectTexture( 0 );
	input->Bind();
	renderProgManager.BindShader_SMAA_EdgeDetection();
	DrawElementsWithCounters( &unitSquareSurface );

	// every pixel is written
	globalFramebuffers.smaaBlendFBO->Bind();
	globalFramebuffers.smaaBlendFBO->InvalidateAttachments( tileColorAttachment, 1 );

	GL_SelectTexture( 0 );
	globalImages->smaaEdgesImage->Bind();
	GL_SelectTexture( 1 );
	globalImages->smaaAreaImage->Bind();
	GL_SelectTexture( 2 );
	globalImages->smaaSearchImage->Bind();
	renderProgManager.BindShader_SMAA_BlendingWeightCalculation();
	DrawElementsWithCounters( &unitSquareSurface );

	// the neighborhood blending replaces every pixel of what it writes
	if( chained )
	{
		BeginPostEffect();
	}
	else
	{
		Framebuffer::InvalidateDefaultFramebufferForOverwrite();
	}
	GL_SelectTexture( 0 );
	input->Bind();
	GL_SelectTexture( 1 );
	globalImages->smaaBlendImage->Bind();
	if( chained && postChain.filmic && postChain.filmicHost == POST_FILMIC_SMAA )
	{
		// the frame's last image: with the filmic effects
		BindFilmicGrain( 2 );
		renderProgManager.BindShader_SMAA_NeighborhoodBlendingFilmic();
	}
	else
	{
		renderProgManager.BindShader_SMAA_NeighborhoodBlending();
	}
	DrawElementsWithCounters( &unitSquareSurface );
	GL_SelectTexture( 0 );
	if( chained )
	{
		EndPostEffect();
	}
#endif
}

#if defined(ANDROID) && !defined(USE_VULKAN)
/*
==================
idRenderBackend::BindFilmicGrain

The film grain of the filmic effects at a texture unit, its offset (rpJitterTexOffset): PostFilmic's, for the effects
that do them in their own pass (postfold.inc.hlsl, the grain's scale is a constant there)
==================
*/
void idRenderBackend::BindFilmicGrain( int unit )
{
	GL_SelectTexture( unit );
	globalImages->grainImage1->Bind();
	float jitterTexOffset[4];
	if( r_shadowMapRandomizeJitter.GetBool() )
	{
		jitterTexOffset[0] = ( rand() & 255 ) / 255.0;
		jitterTexOffset[1] = ( rand() & 255 ) / 255.0;
	}
	else
	{
		jitterTexOffset[0] = 0;
		jitterTexOffset[1] = 0;
	}
	jitterTexOffset[2] = 0.0f;
	jitterTexOffset[3] = 0.0f;
	SetFragmentParm( RENDERPARM_JITTERTEXOFFSET, jitterTexOffset ); // rpJitterTexOffset
	GL_SelectTexture( 0 );
	postChain.filmicDone = true;
}
#endif

/*
==================
idRenderBackend::PostFilmic

Technicolor, vibrance and film grain of 'input' over what is bound
==================
*/
void idRenderBackend::PostFilmic( idImage* input )
{
#if !defined(USE_VULKAN)
	GL_State( GLS_SRCBLEND_ONE | GLS_DSTBLEND_ZERO | GLS_DEPTHMASK | GLS_DEPTHFUNC_ALWAYS | GLS_CULL_TWOSIDED );

	GL_SelectTexture( 0 );
	input->Bind();
	
	GL_SelectTexture( 1 );
	globalImages->grainImage1->Bind();
	
	renderProgManager.BindShader_PostProcess();
	
	const static int GRAIN_SIZE = 128;
	
	// screen power of two correction factor
	float screenCorrectionParm[4];
	screenCorrectionParm[0] = 1.0f / GRAIN_SIZE;
	screenCorrectionParm[1] = 1.0f / GRAIN_SIZE;
	screenCorrectionParm[2] = 1.0f;
	screenCorrectionParm[3] = 1.0f;
	SetFragmentParm( RENDERPARM_SCREENCORRECTIONFACTOR, screenCorrectionParm ); // rpScreenCorrectionFactor
	
	float jitterTexOffset[4];
	if( r_shadowMapRandomizeJitter.GetBool() )
	{
		jitterTexOffset[0] = ( rand() & 255 ) / 255.0;
		jitterTexOffset[1] = ( rand() & 255 ) / 255.0;
	}
	else
	{
		jitterTexOffset[0] = 0;
		jitterTexOffset[1] = 0;
	}
	jitterTexOffset[2] = 0.0f;
	jitterTexOffset[3] = 0.0f;
	SetFragmentParm( RENDERPARM_JITTERTEXOFFSET, jitterTexOffset ); // rpJitterTexOffset
	
	// Draw
	DrawElementsWithCounters( &unitSquareSurface );
#endif
}

#if defined(ANDROID) && !defined(USE_VULKAN)
/*
================================================================================================

THE FINISHED FRAME AND ITS EFFECTS

Motion blur, SMAA and the filmic effects read the finished frame. Each copied the back buffer into a texture first:
the render pass ended, the frame was written out of the tiles, read and written once more by the copy, and the effect
drew over the back buffer. Three effects were three copies.

Now every effect reads the texture the one before it was drawn into (_post0, _post1 in turn) and only the last one
draws into the back buffer, which begins from nothing. The first image is the scene itself without HDR: the 3D views
of such a frame draw into _post0, with _currentDepth for the motion blur (hdrFBO, as with HDR, see
UseSceneFramebuffer); with HDR it is what the tonemap draws.

MSAA without HDR is the chain's too: the window has no samples on Android (sdl_glimp), the scene target has them
(_post0 with EXT_multisampled_render_to_texture, Framebuffer::EnsureSceneTargets), and a frame without an effect goes
into the window in one draw (FinishPostChain): resolved on the tile, written out and read once, where a multisampled
window under ANGLE with Swappy's EGL fence stored every sample of colour and depth each frame.

A frame that doesn't fit - guis under the 3D view, a second 3D view, a viewport smaller than the screen - takes the
copies (and draws its 3D view into the window without samples).

================================================================================================
*/

/*
==================
idRenderBackend::SetupPostChain
==================
*/
void idRenderBackend::SetupPostChain( const emptyCommand_t* cmds )
{
	memset( &postChain, 0, sizeof( postChain ) );
	postChain.source = postChain.target = -1;

	const bool motionBlur = r_motionBlur.GetInteger() > 0;
	const bool smaa = r_antiAliasing.GetInteger() == ANTI_ALIASING_SMAA_1X;
	const bool filmic = r_useFilmicPostProcessEffects.GetBool();
	// MSAA without HDR, not the window's own: the samples are the scene target's, the chain takes the frame into the
	// window with no effect too (Framebuffer::LDRSceneWantsTarget)
	const bool msaaScene = Framebuffer::LDRSceneWantsTarget();
	// without HDR a view that captures _currentRender draws into _post0 too: the capture goes on in fresh targets there
	// (RestartSceneForCapture), the back buffer would have its render pass broken by the copy
	const bool restartWanted = !r_useHDR.GetBool() && r_sceneRestart.GetBool() && renderProgManager.SceneRestoreShaderReady();
	// a copy of the whole frame after the main view (the fullscreen effects of Resurrection of Evil): see captureFrame
	bool copiesFrame = false;
	if( r_captureTargets.GetInteger() >= 1 && !r_skipCopyTexture.GetBool() )
	{
		for( const emptyCommand_t* cmd = cmds; cmd != NULL && !copiesFrame; cmd = ( const emptyCommand_t* )cmd->next )
		{
			copiesFrame = ( cmd->commandId == RC_COPY_RENDER );
		}
	}
	if( !r_postEffectTargets.GetBool() || ( !motionBlur && !smaa && !filmic && !msaaScene && !restartWanted && !copiesFrame ) || rs_enable.GetInteger() != 0
			|| r_skipRender.GetBool() || r_ssaoDebug.GetInteger() > 0 || r_ssgiDebug.GetInteger() > 0 )
	{
		return;
	}

	// the main view, its post process command right after it, nothing in the back buffer before it
	const viewDef_t* mainView = NULL;
	for( const emptyCommand_t* cmd = cmds; cmd != NULL; cmd = ( const emptyCommand_t* )cmd->next )
	{
		if( cmd->commandId != RC_DRAW_VIEW_3D && cmd->commandId != RC_DRAW_VIEW_GUI )
		{
			continue;
		}
		const viewDef_t* view = ( ( const drawSurfsCommand_t* )cmd )->viewDef;
		if( view->numDrawSurfs == 0 )
		{
			continue;
		}
		if( cmd->commandId == RC_DRAW_VIEW_GUI || view->is2Dgui )
		{
			if( mainView == NULL )
			{
				return;
			}
			continue;
		}
		if( mainView != NULL )
		{
			return;
		}
		if( view->isSubview )
		{
			continue;
		}
		const emptyCommand_t* next = ( const emptyCommand_t* )cmd->next;
		if( next == NULL || next->commandId != RC_POST_PROCESS || ( ( const postProcessCommand_t* )next )->viewDef != view )
		{
			return;
		}
		mainView = view;
		if( copiesFrame )
		{
			// the whole frame copied right after the view's post process, before anything else draws into the window
			const emptyCommand_t* after = ( const emptyCommand_t* )next->next;
			while( after != NULL && after->commandId == RC_NOP )
			{
				after = ( const emptyCommand_t* )after->next;
			}
			const copyRenderCommand_t* copy = ( const copyRenderCommand_t* )after;
			postChain.captureFrame = ( after != NULL && after->commandId == RC_COPY_RENDER && copy->image != NULL && !copy->clearColorAfterCopy
									   && copy->x == 0 && copy->y == 0 && copy->imageWidth == renderSystem->GetWidth() && copy->imageHeight == renderSystem->GetHeight() );
		}
	}
	if( mainView == NULL || mainView->viewport.x1 != 0 || mainView->viewport.y1 != 0
			|| mainView->viewport.GetWidth() != renderSystem->GetWidth() || mainView->viewport.GetHeight() != renderSystem->GetHeight() )
	{
		return;
	}
	const bool captureScene = restartWanted && ViewCapturesRender( mainView );
	const bool captureFrame = postChain.captureFrame;
	if( !motionBlur && !smaa && !filmic && !msaaScene && !captureScene && !captureFrame )
	{
		postChain.captureFrame = false;
		return;
	}

	postChain.motionBlur = motionBlur && mainView->viewEntitys != NULL;
	postChain.smaa = smaa && Framebuffer::EnsureSMAATargets();
	postChain.filmic = filmic;

	// The filmic effects take a pixel and its grain: the last pass of the frame (SMAA's blending, the motion blur, the
	// tonemap) gives them to what it writes, a pass less, the image the same but the 8 bit rounding of the image the pass
	// wrote (within 2 / 255). A frame with HDR bloom keeps their pass after the tonemap: the glare is added between them
	// (see Tonemap). The tonemap stays a pass of its own: the effects after it read between pixels (the motion blur's
	// samples along the motion, SMAA's blending), the tonemap of a blend of the HDR scene is another colour at high
	// contrast (the scene's image is nearest filtered too): exact only with four tonemapped texels a sample
	const bool hdr = r_useHDR.GetBool();
	const bool fold = r_postEffectFolding.GetBool() && renderProgManager.PostFoldShadersReady();
	int filmicHost = POST_FILMIC_OWN;
	if( fold && filmic )
	{
		filmicHost = postChain.smaa ? POST_FILMIC_SMAA : postChain.motionBlur ? POST_FILMIC_BLUR : hdr ? POST_FILMIC_TONEMAP : POST_FILMIC_OWN;
	}
	postChain.remaining = ( postChain.motionBlur ? 1 : 0 ) + ( postChain.smaa ? 1 : 0 ) + ( ( filmic && filmicHost == POST_FILMIC_OWN ) ? 1 : 0 );
	const bool sceneLDR = !hdr;
	// (HDR with the filmic effects alone: no effect has a pass, the tonemap draws the back buffer; _post0 for the
	// filmic effects' own pass after a tonemap that has to keep its glare)
	// (a captured frame: its last image goes into a post target of its own, the other one after an effect's pass)
	if( ( postChain.remaining == 0 && filmicHost != POST_FILMIC_TONEMAP && !( sceneLDR && ( msaaScene || captureScene ) ) && !captureFrame )
			|| !Framebuffer::EnsurePostTargets( postChain.remaining > 1 || ( captureFrame && postChain.remaining > 0 ) )
			|| ( sceneLDR && !Framebuffer::EnsureSceneTargets( true ) ) )
	{
		postChain.captureFrame = false;
		return;
	}
	postChain.filmicHost = filmicHost;
	postChain.sceneLDR = sceneLDR;
	postChain.source = sceneLDR ? 0 : -1;
	postChain.view = mainView;
}

/*
==================
idRenderBackend::BeginPostTarget

The target of the next image, all of which is drawn: the back buffer for the last one
==================
*/
void idRenderBackend::BeginPostTarget( bool lastOne )
{
	// the frame's last image of a captured frame stays in a post target (FinishPostChain)
	if( lastOne && postChain.captureFrame )
	{
		lastOne = false;
	}
	if( lastOne )
	{
		postChain.target = -1;
		Framebuffer::InvalidateDefaultFramebufferForOverwrite();
	}
	else
	{
		const GLenum colorAttachment[] = { GL_COLOR_ATTACHMENT0 };
		postChain.target = ( postChain.source == 0 ) ? 1 : 0;
		globalFramebuffers.postFBO[postChain.target]->Bind();
		globalFramebuffers.postFBO[postChain.target]->InvalidateAttachments( colorAttachment, 1 );
	}
	GL_Viewport( 0, 0, renderSystem->GetWidth(), renderSystem->GetHeight() );
	GL_Scissor( 0, 0, renderSystem->GetWidth(), renderSystem->GetHeight() );
}

void idRenderBackend::BeginPostEffect()
{
	postChain.remaining--;
	BeginPostTarget( postChain.remaining <= 0 );
}

void idRenderBackend::EndPostEffect()
{
	postChain.source = postChain.target;
	if( postChain.source < 0 )
	{
		postChain.view = NULL;		// the back buffer has it
	}
}

/*
==================
idRenderBackend::FinishPostChain

The frame into the back buffer if no effect took it there
==================
*/
void idRenderBackend::FinishPostChain()
{
	if( postChain.view == NULL )
	{
		return;
	}
	postChain.view = NULL;
	if( postChain.source < 0 )
	{
		return;
	}
	if( postChain.captureFrame )
	{
		// the whole frame is captured right after: the capture takes the image as it is (CopyRender), the window gets it
		// before its first draw
		frameStandIn = globalImages->postImage[postChain.source];
		windowPending = true;
		return;
	}
	Framebuffer::InvalidateDefaultFramebufferForOverwrite();
	const int width = renderSystem->GetWidth();
	const int height = renderSystem->GetHeight();
	GL_Viewport( 0, 0, width, height );
	GL_Scissor( 0, 0, width, height );
	GL_State( GLS_SRCBLEND_ONE | GLS_DSTBLEND_ZERO | GLS_DEPTHMASK | GLS_DEPTHFUNC_ALWAYS | GLS_CULL_TWOSIDED );
	renderProgManager.BindShader_Screen();
	GL_SelectTexture( 0 );
	globalImages->postImage[postChain.source]->Bind();
	DrawElementsWithCounters( &unitSquareSurface );
	renderProgManager.Unbind();
	GL_State( GLS_DEFAULT );
}
#endif

#if defined(ANDROID) && !defined(USE_VULKAN)
/*
==================
idRenderBackend::FillPendingWindow

The frame's image a capture took as it was (captureFrame) into the window, before anything else draws there or reads it
==================
*/
void idRenderBackend::FillPendingWindow()
{
	if( !windowPending )
	{
		return;
	}
	const int width = renderSystem->GetWidth();
	const int height = renderSystem->GetHeight();
	const int offsetX = targetOffsetX;
	const int offsetY = targetOffsetY;
	targetOffsetX = targetOffsetY = 0;
	Framebuffer::InvalidateDefaultFramebufferForOverwrite();	// (windowPending = false)
	GL_Viewport( 0, 0, width, height );
	GL_Scissor( 0, 0, width, height );
	GL_State( GLS_SRCBLEND_ONE | GLS_DSTBLEND_ZERO | GLS_DEPTHMASK | GLS_DEPTHFUNC_ALWAYS | GLS_CULL_TWOSIDED );
	renderProgManager.BindShader_Screen();
	GL_SelectTexture( 0 );
	frameStandIn->Bind();
	DrawElementsWithCounters( &unitSquareSurface );
	renderProgManager.Unbind();
	GL_State( GLS_DEFAULT );
	targetOffsetX = offsetX;
	targetOffsetY = offsetY;
}

/*
==================
idRenderBackend::BeginCropCapture

A cropped gui view (CropRenderSize) captured into an image right after it, while the window holds the frame's image
untouched (windowPending): the view is drawn into a crop target of its size, which starts as the frame's image in that
corner of the window, and the image stands for the target from the copy on (CopyRender) until a copy into it. The
targets take turns: the pass reads the image's last one (the accumulation of the fullscreen effects reads _accum).
==================
*/
bool idRenderBackend::BeginCropCapture( const viewDef_t* view, const copyRenderCommand_t* copy )
{
	if( !windowPending || frameStandIn == NULL || copy->image == NULL || copy->clearColorAfterCopy || r_captureTargets.GetInteger() < 2 )
	{
		return false;
	}
	const idScreenRect& viewport = view->viewport;
	const int width = renderSystem->GetWidth();
	const int height = renderSystem->GetHeight();
	const int w = viewport.GetWidth();
	const int h = viewport.GetHeight();
	if( w <= 0 || h <= 0 || ( w >= width && h >= height ) || copy->x != viewport.x1 || copy->y != viewport.y1
			|| copy->imageWidth != w || copy->imageHeight != h )
	{
		return false;
	}
	// one image at a time stands for a crop target
	if( cropStandInImage != NULL && cropStandInImage != copy->image )
	{
		return false;
	}
	// the target has no depth or stencil: a view that tests or writes stencil (gui masks) goes into the window
	for( int i = 0; i < view->numDrawSurfs; i++ )
	{
		const drawSurf_t* surf = view->drawSurfs[i];
		const idMaterial* material = surf->material;
		if( surf->extraGLState & ( GLS_STENCIL_FUNC_BITS | GLS_STENCIL_OP_BITS ) )
		{
			return false;
		}
		for( int stage = 0; material != NULL && stage < material->GetNumStages(); stage++ )
		{
			if( material->GetStage( stage )->drawStateBits & ( GLS_STENCIL_FUNC_BITS | GLS_STENCIL_OP_BITS ) )
			{
				return false;
			}
		}
	}
	const int index = ( cropStandInImage == copy->image ) ? 1 - cropStandInIndex : 0;
	if( !Framebuffer::EnsureCropTarget( index, w, h ) )
	{
		return false;
	}

	// the target from the frame's image in that corner of the window: what the view draws over
	const GLenum colorAttachment[] = { GL_COLOR_ATTACHMENT0 };
	globalFramebuffers.cropFBO[index]->Bind();
	globalFramebuffers.cropFBO[index]->InvalidateAttachments( colorAttachment, 1 );
	targetOffsetX = viewport.x1;
	targetOffsetY = viewport.y1;
	GL_Viewport( 0, 0, width, height );
	GL_Scissor( viewport.x1, viewport.y1, w, h );
	GL_State( GLS_SRCBLEND_ONE | GLS_DSTBLEND_ZERO | GLS_DEPTHMASK | GLS_DEPTHFUNC_ALWAYS | GLS_CULL_TWOSIDED );
	renderProgManager.BindShader_Screen();
	GL_SelectTexture( 0 );
	frameStandIn->Bind();
	DrawElementsWithCounters( &unitSquareSurface );
	renderProgManager.Unbind();
	GL_State( GLS_DEFAULT );

	cropCaptureImage = copy->image;
	cropStandInIndex = index;
	return true;
}
#endif

/*
==================
idRenderBackend::PostProcess

==================
*/
void idRenderBackend::PostProcess( const void* data )
{
	// only do the post process step if resolution scaling is enabled. Prevents the unnecessary copying of the framebuffer and
	// corresponding full screen quad pass.
#if defined(ANDROID) && !defined(USE_VULKAN)
	// the chain of this view (a scene of _post0 for its capture alone) is drawn into the window here, before the guis
	const bool chainOfView = ( postChain.view == ( ( const postProcessCommand_t* )data )->viewDef && postChain.source >= 0 );
#else
	const bool chainOfView = false;
#endif
	if( rs_enable.GetInteger() == 0 && !r_useFilmicPostProcessEffects.GetBool() && r_antiAliasing.GetInteger() == 0 && !chainOfView )
	{
		return;
	}
	
	if( ( r_ssaoDebug.GetInteger() > 0 ) || ( r_ssgiDebug.GetInteger() > 0 ) )
	{
		return;
	}
	
	RENDERLOG_PRINTF( "---------- RB_PostProcess() ----------\n" );
	
// FIXME
#if !defined(USE_VULKAN)

	// resolve the scaled rendering to a temporary texture
	postProcessCommand_t* cmd = ( postProcessCommand_t* )data;
	const idScreenRect& viewport = cmd->viewDef->viewport;
	
	GL_State( GLS_SRCBLEND_ONE | GLS_DSTBLEND_ZERO | GLS_DEPTHMASK | GLS_DEPTHFUNC_ALWAYS |  GLS_CULL_TWOSIDED );
	
	int screenWidth = renderSystem->GetWidth();
	int screenHeight = renderSystem->GetHeight();
	
	// set the window clipping
	GL_Viewport( 0, 0, screenWidth, screenHeight );
	GL_Scissor( 0, 0, screenWidth, screenHeight );
	
	int aaMode = r_antiAliasing.GetInteger();
#if defined(ANDROID)
	if( postChain.view == cmd->viewDef && postChain.source >= 0 )
	{
		if( postChain.smaa )
		{
			PostSMAA( globalImages->postImage[postChain.source], true );
		}
		if( postChain.filmic && !postChain.filmicDone )
		{
			idImage* input = globalImages->postImage[postChain.source];
			BeginPostEffect();
			PostFilmic( input );
			EndPostEffect();
		}
		FinishPostChain();
	}
	else
#endif
	{
#if defined(ANDROID) && !defined(USE_VULKAN)
		FillPendingWindow();	// the copies below read the window
#endif
		// Nothing reads the depth of the view any more, the copy does not make the tiles write it out
#if defined(ANDROID)
		Framebuffer::InvalidateDefaultFramebufferDepth();
#endif
		if( aaMode == ANTI_ALIASING_SMAA_1X && Framebuffer::EnsureSMAATargets() )
		{
			globalImages->smaaInputImage->CopyFramebuffer( 0, 0, screenWidth, screenHeight );
			PostSMAA( globalImages->smaaInputImage, false );
		}
		if( r_useFilmicPostProcessEffects.GetBool() && !postChain.filmicDone )
		{
			globalImages->currentRenderImage->CopyFramebuffer( viewport.x1, viewport.y1, viewport.GetWidth(), viewport.GetHeight() );
			// the quad below replaces every pixel of the window (ONE, ZERO over the whole screen): what the copy made it
			// write out is not loaded back
			Framebuffer::InvalidateDefaultFramebufferForOverwrite();
			PostFilmic( globalImages->currentRenderImage );
		}
	}
	
	GL_SelectTexture( 0 );
	renderProgManager.Unbind();
	
#endif
	
	renderLog.CloseBlock();
}

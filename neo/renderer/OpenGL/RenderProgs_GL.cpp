/*
===========================================================================

Doom 3 BFG Edition GPL Source Code
Copyright (C) 1993-2012 id Software LLC, a ZeniMax Media company.
Copyright (C) 2013-2018 Robert Beckebans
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

#pragma hdrstop
#include "precompiled.h"

#include "../RenderCommon.h"

#if defined(ANDROID)
#include "EngineShaders_GL.h"
#endif

idCVar r_displayGLSLCompilerMessages( "r_displayGLSLCompilerMessages", "1", CVAR_BOOL | CVAR_ARCHIVE, "Show info messages the GPU driver outputs when compiling the shaders" );
idCVar r_alwaysExportGLSL( "r_alwaysExportGLSL", "0", CVAR_BOOL, "" );
idCVar r_oldGLSLVersion("r_oldGLSLVersion", "0.0", CVAR_FLOAT | CVAR_ARCHIVE | CVAR_RENDERER | CVAR_ROM, "Internal use ONLY: Stores and checks if the version of GLSL is changed");
/*
========================
idRenderProgManager::StartFrame
========================
*/
void idRenderProgManager::StartFrame()
{

}

/*
================================================================================================
idRenderProgManager::BindProgram
================================================================================================
*/
void idRenderProgManager::BindProgram( int index )
{
	if( current == index )
	{
		return;
	}

	#if defined(ANDROID) && !defined(USE_VULKAN)
	tr.backend.pc.c_programBinds++;
	#endif
	current = index;

	RENDERLOG_PRINTF( "Binding GLSL Program %s\n", renderProgs[ index ].name.c_str() );
	glUseProgram( renderProgs[ index ].progId );
}

/*
================================================================================================
idRenderProgManager::Unbind
================================================================================================
*/
void idRenderProgManager::Unbind()
{
	current = -1;

	glUseProgram( 0 );
}

/*
================================================================================================
idRenderProgManager::LoadShader
================================================================================================
*/
void idRenderProgManager::LoadShader( int index, rpStage_t stage )
{
	if( shaders[index].progId != INVALID_PROGID )
	{
		return; // Already loaded
	}

	LoadShader( shaders[index] );
}

/*
================================================================================================
idRenderProgManager::LoadGLSLShader
================================================================================================
*/
void idRenderProgManager::LoadShader( shader_t& shader )
{
	idStr inFile;
	idStr outFileHLSL;
	idStr outFileGLSL;
	idStr outFileUniforms;
	idStr programGLSL;
	idStr programUniforms;
	const GLenum glTarget = ( shader.stage == SHADER_STAGE_FRAGMENT ) ? GL_FRAGMENT_SHADER : GL_VERTEX_SHADER;

#if defined(ANDROID)
	if( R_IsEngineShader( shader.name.c_str() ) )
	{
		// the multi light interactions and the shadow cache copy are GLSL ES 3.20 of the engine
		inFile = shader.name + shader.nameOutSuffix;
		outFileGLSL = inFile;
		if( !R_EngineShaderSource( shader.name.c_str(), shader.nameOutSuffix.c_str(), shader.stage, programGLSL, programUniforms ) )
		{
			return;
		}
	}
	else
#endif
	{
	// RB: replaced backslashes
	inFile.Format( "renderprogs/%s", shader.name.c_str() );
	inFile.StripFileExtension();
	outFileHLSL.Format( "renderprogs/hlsl/%s%s", shader.name.c_str(), shader.nameOutSuffix.c_str() );
	outFileHLSL.StripFileExtension();

	switch( glConfig.driverType )
	{
		case GLDRV_OPENGL_MESA:
		{
			// GLSL ES 3.20, a directory of its own: what the GLSL ES 3.00 renderer wrote is never read
			outFileGLSL.Format( "renderprogs/glsles-3_20/%s%s", shader.name.c_str(), shader.nameOutSuffix.c_str() );
			outFileUniforms.Format( "renderprogs/glsles-3_20/%s%s", shader.name.c_str(), shader.nameOutSuffix.c_str() );
			break;
		}

		case GLDRV_VULKAN:
		{
			outFileGLSL.Format( "renderprogs/vkglsl/%s%s", shader.name.c_str(), shader.nameOutSuffix.c_str() );
			outFileUniforms.Format( "renderprogs/vkglsl/%s%s", shader.name.c_str(), shader.nameOutSuffix.c_str() );
			break;
		}

		default:
		{
			outFileGLSL.Format( "renderprogs/glsl/%s%s", shader.name.c_str(), shader.nameOutSuffix.c_str() );
			outFileUniforms.Format( "renderprogs/glsl/%s%s", shader.name.c_str(), shader.nameOutSuffix.c_str() );
		}
	}

	outFileGLSL.StripFileExtension();
	outFileUniforms.StripFileExtension();

	if( shader.stage == SHADER_STAGE_FRAGMENT )
	{
		inFile += ".ps.hlsl";
		outFileHLSL += ".ps.hlsl";
		outFileGLSL += ".frag";
		outFileUniforms += ".frag.layout";
	}
	else
	{
		inFile += ".vs.hlsl";
		outFileHLSL += ".vs.hlsl";
		outFileGLSL += ".vert";
		outFileUniforms += ".vert.layout";
	}

	// first check whether we already have a valid GLSL file and compare it to the hlsl timestamp;
	ID_TIME_T hlslTimeStamp;
	int hlslFileLength = fileSystem->ReadFile( inFile.c_str(), NULL, &hlslTimeStamp );

	ID_TIME_T glslTimeStamp;
	int glslFileLength = fileSystem->ReadFile( outFileGLSL.c_str(), NULL, &glslTimeStamp );

	// Regenerate cached GLES shaders when the TBR mobile specialization is first introduced.
	bool missingTbrMobileShaderPath = false;
	if( glConfig.driverType == GLDRV_OPENGL_MESA && glslFileLength > 0 )
	{
		void* cachedGLSL = NULL;
		if( fileSystem->ReadFile( outFileGLSL.c_str(), &cachedGLSL ) > 0 && cachedGLSL != NULL )
		{
			// fragment programs: also those converted before texture_color's alpha test variants (no discard otherwise),
			// vertex programs: also those converted before the invariant position (GLSL_ES_VERTEX_MARKER)
			missingTbrMobileShaderPath = strstr( ( const char* )cachedGLSL,
				shader.stage == SHADER_STAGE_FRAGMENT ? "TBDR_ALPHA_TEST_VARIANTS" : "INVARIANT_POSITION" ) == NULL;
		}
		if( cachedGLSL != NULL )
		{
			Mem_Free( cachedGLSL );
		}
	}

	// glsl cached before r_lodBias became a shader bias on gles must be regenerated, or the setting does nothing
	bool missingTextureLodBias = false;
	if( glslFileLength > 0 && R_GLSLUsesTextureLodBias( inFile.c_str(), shader.stage ) )
	{
		void* cachedGLSL = NULL;
		if( fileSystem->ReadFile( outFileGLSL.c_str(), &cachedGLSL ) > 0 && cachedGLSL != NULL )
		{
			missingTextureLodBias = strstr( ( const char* )cachedGLSL, TEXTURE_LOD_BIAS_UNIFORM_NAME ) == NULL;
		}
		if( cachedGLSL != NULL )
		{
			Mem_Free( cachedGLSL );
		}
	}

	// glsl cached with mediump samplers in the programs that read the depth: SSAO's rings, see R_GLSLReadsDepth
	bool missingHighpDepth = false;
	if( glslFileLength > 0 && R_GLSLReadsDepth( inFile.c_str(), shader.stage ) )
	{
		void* cachedGLSL = NULL;
		if( fileSystem->ReadFile( outFileGLSL.c_str(), &cachedGLSL ) > 0 && cachedGLSL != NULL )
		{
			missingHighpDepth = strstr( ( const char* )cachedGLSL, "precision highp sampler2D" ) == NULL;
		}
		if( cachedGLSL != NULL )
		{
			Mem_Free( cachedGLSL );
		}
	}

	// if the glsl file doesn't exist or we have a newer HLSL file we need to recreate the glsl file.
	if( ( glslFileLength <= 0 ) || ( hlslTimeStamp != FILE_NOT_FOUND_TIMESTAMP && hlslTimeStamp > glslTimeStamp ) || r_alwaysExportGLSL.GetBool() || glConfig.forceGLSLGeneration || missingTextureLodBias || missingTbrMobileShaderPath || missingHighpDepth )
	{
		const char* hlslFileBuffer = NULL;
		int len = 0;

		if (hlslFileLength <= 0)
		{
			// hlsl file doesn't even exist bail out
#if 0
			hlslFileBuffer = FindEmbeddedSourceShader(inFile.c_str());
			if (hlslFileBuffer == NULL)
			{
#endif
				inFile.Format("renderprogs/%s", shader.name.c_str());
				inFile.StripFileExtension();
				if (shader.stage == SHADER_STAGE_FRAGMENT)
				{
					inFile += ".ps.hlsl";
				}
				else
				{
					inFile += ".vs.hlsl";
				}
				hlslFileLength = fileSystem->ReadFile(inFile.c_str(), NULL, &hlslTimeStamp);
				if (hlslFileLength <= 0) {
					return;
				}
#if 0
			}
			len = strlen( hlslFileBuffer );
#endif
		}
		len = fileSystem->ReadFile( inFile.c_str(), ( void** ) &hlslFileBuffer );

		if( len <= 0 )
		{
			return;
		}

		idStrList compileMacros;
		if( glConfig.driverType == GLDRV_OPENGL_MESA )
		{
			compileMacros.Append( idStr( "TBR_MOBILE" ) );
		}
		for( int j = 0; j < MAX_SHADER_MACRO_NAMES; j++ )
		{
			if( IDBIT( j ) & shader.shaderFeatures )
			{
				const char* macroName = GetGLSLMacroName( ( shaderFeature_t ) j );
				compileMacros.Append( idStr( macroName ) );
			}
		}

		// FIXME: we should really scan the program source code for using rpEnableSkinning but at this
		// point we directly load a binary and the program source code is not available on the consoles
		bool hasGPUSkinning = false;

		if(	idStr::Icmp( shader.name.c_str(), "heatHaze" ) == 0 ||
				idStr::Icmp( shader.name.c_str(), "heatHazeWithMask" ) == 0 ||
				idStr::Icmp( shader.name.c_str(), "heatHazeWithMaskAndVertex" ) == 0 ||
				( IDBIT( USE_GPU_SKINNING ) & shader.shaderFeatures ) )
		{
			hasGPUSkinning = true;
		}

		idStr hlslCode( hlslFileBuffer );
		idStr programHLSL = StripDeadCode( hlslCode, inFile, compileMacros, shader.builtin );
		programGLSL = ConvertCG2GLSL( programHLSL, inFile.c_str(), shader.stage, programUniforms, false, hasGPUSkinning, shader.shaderFeatures );
		// the converted shaders are a cache (fs_cachepath: the app's cache on Android), searched first when read back
		fileSystem->WriteFile( outFileHLSL, programHLSL.c_str(), programHLSL.Length(), "fs_cachepath" );
		fileSystem->WriteFile( outFileGLSL, programGLSL.c_str(), programGLSL.Length(), "fs_cachepath" );
		fileSystem->WriteFile( outFileUniforms, programUniforms.c_str(), programUniforms.Length(), "fs_cachepath" );
	}
	else
	{
		// read in the glsl file
		void* fileBufferGLSL = NULL;
		int lengthGLSL = fileSystem->ReadFile( outFileGLSL.c_str(), &fileBufferGLSL );
		if( lengthGLSL <= 0 )
		{
			idLib::Error( "GLSL file %s could not be loaded and may be corrupt", outFileGLSL.c_str() );
		}
		programGLSL = ( const char* ) fileBufferGLSL;
		Mem_Free( fileBufferGLSL );


		{
			// read in the uniform file
			void* fileBufferUniforms = NULL;
			int lengthUniforms = fileSystem->ReadFile( outFileUniforms.c_str(), &fileBufferUniforms );
			if( lengthUniforms <= 0 )
			{
				idLib::Error( "uniform file %s could not be loaded and may be corrupt", outFileUniforms.c_str() );
			}
			programUniforms = ( const char* ) fileBufferUniforms;
			Mem_Free( fileBufferUniforms );
		}
	}
	}

	// RB: find the uniforms locations in either the vertex or fragment uniform array
	// this uses the new layout structure
	{
		shader.uniforms.Clear();

		idLexer src( programUniforms, programUniforms.Length(), "uniforms" );
		idToken token;
		if( src.ExpectTokenString( "uniforms" ) )
		{
			src.ExpectTokenString( "[" );

			while( !src.CheckTokenString( "]" ) )
			{
				src.ReadToken( &token );

				int index = -1;
				for( int i = 0; i < RENDERPARM_TOTAL && index == -1; i++ )
				{
					const char* parmName = GetGLSLParmName( i );
					if( token == parmName )
					{
						index = i;
					}
				}

				if( index == -1 )
				{
					idLib::Error( "couldn't find uniform %s for %s", token.c_str(), outFileGLSL.c_str() );
				}
				shader.uniforms.Append( index );
			}
		}
	}
	shader.glslSource = programGLSL;
	// create and compile the shader
	shader.progId = glCreateShader( glTarget );
	if( shader.progId )
	{
		const char* source[1] = { programGLSL.c_str() };

		glShaderSource( shader.progId, 1, source, NULL );
		glCompileShader( shader.progId );

		int infologLength = 0;
		glGetShaderiv( shader.progId, GL_INFO_LOG_LENGTH, &infologLength );
		if( infologLength > 1 )
		{
			idTempArray<char> infoLog( infologLength );
			int charsWritten = 0;
			glGetShaderInfoLog( shader.progId, infologLength, &charsWritten, infoLog.Ptr() );

			// catch the strings the ATI and Intel drivers output on success
			if( strstr( infoLog.Ptr(), "successfully compiled to run on hardware" ) != NULL ||
					strstr( infoLog.Ptr(), "No errors." ) != NULL )
			{
				//idLib::Printf( "%s program %s from %s compiled to run on hardware\n", typeName, GetName(), GetFileName() );
			}
			else if( r_displayGLSLCompilerMessages.GetBool() ) // DG:  check for the CVar I added above
			{
				idLib::Printf( "While compiling %s program %s\n", ( shader.stage == SHADER_STAGE_FRAGMENT ) ? "fragment" : "vertex" , inFile.c_str() );

				const char separator = '\n';
				idList<idStr> lines;
				lines.Clear();
				idStr source_( programGLSL );
				lines.Append( source_ );
				for( int index = 0, ofs = lines[index].Find( separator ); ofs != -1; index++, ofs = lines[index].Find( separator ) )
				{
					lines.Append( lines[index].c_str() + ofs + 1 );
					lines[index].CapLength( ofs );
				}

				idLib::Printf( "-----------------\n" );
				for( int i = 0; i < lines.Num(); i++ )
				{
					idLib::Printf( "%3d: %s\n", i + 1, lines[i].c_str() );
				}
				idLib::Printf( "-----------------\n" );

				idLib::Printf( "%s\n", infoLog.Ptr() );
			}
		}

		GLint compiled = GL_FALSE;
		glGetShaderiv( shader.progId, GL_COMPILE_STATUS, &compiled );
		if( compiled == GL_FALSE )
		{
			glDeleteShader( shader.progId );
			// not a shader any more, a program must not attach it
			shader.progId = INVALID_PROGID;
			return;
		}
	}
}

/*
================================================================================================
idRenderProgManager::LoadGLSLProgram
================================================================================================
*/

void idRenderProgManager::LoadGLSLProgram( const int programIndex, const int vertexShaderIndex, const int fragmentShaderIndex )
{
    if (!shaderCacheWasInit)
    {
        binaryCache.Init();
#if defined( ID_LOW_MEMORY )
		// The binaries on disk make the next start fast, the RAM copies a shader reload (r_useHDR from the menu):
		// what does not fit is read from the disk then. 4 MB held a few dozen programs of the hundreds.
		binaryCache.SetMaxRAMCacheSize(16 * 1024 * 1024);
#else
		binaryCache.SetMaxRAMCacheSize(64 * 1024 * 1024);
#endif
        shaderCacheWasInit = true;
    }

    renderProg_t& prog = renderProgs[programIndex];

    if( prog.progId != INVALID_PROGID )
    {
        return; // Already loaded
    }

    shader_t& vShader = shaders[vertexShaderIndex];
    shader_t& fShader = shaders[fragmentShaderIndex];

#if defined(ANDROID)
    // the engine programs may fail on a driver, the views are lit light by light then
    const bool optionalProgram = R_IsEngineShader( prog.name.c_str() );
    if( optionalProgram && ( vShader.progId == INVALID_PROGID || fShader.progId == INVALID_PROGID ) )
    {
        return;
    }
#else
    const bool optionalProgram = false;
#endif

    idStr combinedSource;
    if ( vertexShaderIndex != -1 )
        combinedSource += vShader.glslSource;
    if ( fragmentShaderIndex != -1 )
        combinedSource += "\n" + fShader.glslSource;

    idStr additional = "";

    GLuint program = glCreateProgram();
    if ( !program ) {
        idLib::Error( "Failed to create GL program" );
        return;
    }

    bool loaded = binaryCache.LoadBinary( program, combinedSource.c_str(), prog.name.c_str(), additional.c_str() );

    if ( loaded ) {
        prog.progId = program;
        prog.committedUniformSerial = 0;
        prog.vertexShaderIndex = vertexShaderIndex;
        prog.fragmentShaderIndex = fragmentShaderIndex;

        if( vertexShaderIndex > -1 && vShader.uniforms.Num() > 0 )
        {
            vShader.uniformArray = glGetUniformLocation( program, VERTEX_UNIFORM_ARRAY_NAME );
        }
        if( fragmentShaderIndex > -1 && fShader.uniforms.Num() > 0 )
        {
            fShader.uniformArray = glGetUniformLocation( program, FRAGMENT_UNIFORM_ARRAY_NAME );
        }
        assert( vShader.uniformArray != -1 || vertexShaderIndex > -1 || vShader.uniforms.Num() == 0 );
        assert( fShader.uniformArray != -1 || fragmentShaderIndex > -1 || fShader.uniforms.Num() == 0 );
        prog.textureLodBiasLocation = glGetUniformLocation( program, TEXTURE_LOD_BIAS_UNIFORM_NAME );
        prog.textureLodBias = 0.0f;

        if( glConfig.gpuSkinningAvailable )
        {
            GLint blockIndex = glGetUniformBlockIndex( program, "matrices_ubo" );
            if( blockIndex != -1 )
            {
                glUniformBlockBinding( program, blockIndex, 0 );
            }
        }
#if defined(ANDROID)
        // the light data of the multi light programs, see idRenderBackend::UploadLightBatchData
        {
            GLint lightBatchBlock = glGetUniformBlockIndex( program, "lightbatch_ubo" );
            if( lightBatchBlock != -1 )
            {
                glUniformBlockBinding( program, lightBatchBlock, 1 );
            }
        }
#endif

        glUseProgram( program );
        for( int i = 0; i < MAX_PROG_TEXTURE_PARMS; ++i )
        {
            GLint loc = glGetUniformLocation( program, va( "samp%d", i ) );
            if( loc != -1 )
            {
                glUniform1i( loc, i );
            }
        }

        idStr programName = vShader.name;
        programName.StripFileExtension();
        prog.name = programName;
        prog.fragmentShaderIndex = fragmentShaderIndex;
        prog.vertexShaderIndex = vertexShaderIndex;

        for( int i = 0; i < vShader.uniforms.Num(); i++ )
        {
            if( vShader.uniforms[i] == RENDERPARM_ENABLE_SKINNING )
            {
                prog.usesJoints = true;
                prog.optionalSkinning = true;
            }
        }
        return;
    }

    glDeleteProgram( program );
    program = glCreateProgram();
    if ( !program ) {
        idLib::Error( "Failed to create GL program" );
        return;
    }

    GLuint vertexProgID = ( vertexShaderIndex != -1 ) ? vShader.progId : INVALID_PROGID;
    GLuint fragmentProgID = ( fragmentShaderIndex != -1 ) ? fShader.progId : INVALID_PROGID;

    if( vertexProgID != INVALID_PROGID )
    {
        glAttachShader( program, vertexProgID );
    }
    if( fragmentProgID != INVALID_PROGID )
    {
        glAttachShader( program, fragmentProgID );
    }

    // bind vertex attribute locations
    for( int i = 0; attribsPC[i].glsl != NULL; i++ )
    {
        if( ( attribsPC[i].flags & AT_VS_IN ) != 0 )
        {
            glBindAttribLocation( program, attribsPC[i].bind, attribsPC[i].glsl );
        }
    }

#if defined(ANDROID)
    // core program binaries, see idShaderBinaryCache: some drivers only keep one with the hint
    glProgramParameteri( program, GL_PROGRAM_BINARY_RETRIEVABLE_HINT, GL_TRUE );
#endif

    glLinkProgram( program );

    int infologLength = 0;
    glGetProgramiv( program, GL_INFO_LOG_LENGTH, &infologLength );
    if( infologLength > 1 )
    {
        char* infoLog = ( char* )malloc( infologLength );
        int charsWritten = 0;
        glGetProgramInfoLog( program, infologLength, &charsWritten, infoLog );

        if( strstr( infoLog, "Vertex shader(s) linked, fragment shader(s) linked." ) != NULL || strstr( infoLog, "No errors." ) != NULL )
        {
            // success
        }
        else
        {
            idLib::Printf( "While linking GLSL program %d with vertexShader %s and fragmentShader %s\n",
                           programIndex,
                           ( vertexShaderIndex >= 0 ) ? vShader.name.c_str() : "<Invalid>",
                           ( fragmentShaderIndex >= 0 ) ? fShader.name.c_str() : "<Invalid>" );
            idLib::Printf( "%s\n", infoLog );
        }
        free( infoLog );
    }

    int linked = GL_FALSE;
    glGetProgramiv( program, GL_LINK_STATUS, &linked );
    if( linked == GL_FALSE )
    {
        glDeleteProgram( program );
        if( optionalProgram )
        {
            idLib::Printf( "GLSL program %s didn't link, not used\n", prog.name.c_str() );
            return;
        }
        idLib::Error( "While linking GLSL program %d with vertexShader %s and fragmentShader %s\n",
                      programIndex,
                      ( vertexShaderIndex >= 0 ) ? vShader.name.c_str() : "<Invalid>",
                      ( fragmentShaderIndex >= 0 ) ? fShader.name.c_str() : "<Invalid>" );
        return;
    }

    binaryCache.SaveBinary( program, combinedSource.c_str(), prog.name.c_str(), additional.c_str() );

    if( vertexShaderIndex > -1 && vShader.uniforms.Num() > 0 )
    {
        vShader.uniformArray = glGetUniformLocation( program, VERTEX_UNIFORM_ARRAY_NAME );
    }
    if( fragmentShaderIndex > -1 && fShader.uniforms.Num() > 0 )
    {
        fShader.uniformArray = glGetUniformLocation( program, FRAGMENT_UNIFORM_ARRAY_NAME );
    }
    assert( vShader.uniformArray != -1 || vertexShaderIndex > -1 || vShader.uniforms.Num() == 0 );
    assert( fShader.uniformArray != -1 || fragmentShaderIndex > -1 || fShader.uniforms.Num() == 0 );
    prog.textureLodBiasLocation = glGetUniformLocation( program, TEXTURE_LOD_BIAS_UNIFORM_NAME );
    prog.textureLodBias = 0.0f;

    if( glConfig.gpuSkinningAvailable )
    {
        GLint blockIndex = glGetUniformBlockIndex( program, "matrices_ubo" );
        if( blockIndex != -1 )
        {
            glUniformBlockBinding( program, blockIndex, 0 );
        }
    }
#if defined(ANDROID)
    // the light data of the multi light programs, see idRenderBackend::UploadLightBatchData
    {
        GLint lightBatchBlock = glGetUniformBlockIndex( program, "lightbatch_ubo" );
        if( lightBatchBlock != -1 )
        {
            glUniformBlockBinding( program, lightBatchBlock, 1 );
        }
    }
#endif

    glUseProgram( program );
    for( int i = 0; i < MAX_PROG_TEXTURE_PARMS; ++i )
    {
        GLint loc = glGetUniformLocation( program, va( "samp%d", i ) );
        if( loc != -1 )
        {
            glUniform1i( loc, i );
        }
    }

    idStr programName = vShader.name;
    programName.StripFileExtension();
    prog.name = programName;
    prog.progId = program;
    prog.committedUniformSerial = 0;
    prog.fragmentShaderIndex = fragmentShaderIndex;
    prog.vertexShaderIndex = vertexShaderIndex;

    for( int i = 0; i < vShader.uniforms.Num(); i++ )
    {
        if( vShader.uniforms[i] == RENDERPARM_ENABLE_SKINNING )
        {
            prog.usesJoints = true;
            prog.optionalSkinning = true;
        }
    }
}

/*
================================================================================================
idRenderProgManager::CommitUnforms
================================================================================================
*/
void idRenderProgManager::CommitUniforms( uint64 stateBits )
{
	const int progID = current;
	renderProg_t& prog = renderProgs[progID];

	//GL_CheckErrors();

	// The program still holds what it got last time: skip it when no parm it reads changed since.
	// Most draws only change a few parms, or none at all, after the previous draw.
	const uint64 committedSerial = prog.committedUniformSerial;
	if( committedSerial != 0 && committedSerial == uniformSerial )
	{
		if( prog.textureLodBiasLocation != -1 && prog.textureLodBias != r_lodBias.GetFloat() )
		{
			prog.textureLodBias = r_lodBias.GetFloat();
			glUniform1f( prog.textureLodBiasLocation, prog.textureLodBias );
		}
		return;
	}
	prog.committedUniformSerial = uniformSerial;

	ALIGNTYPE16 idVec4 localVectors[RENDERPARM_TOTAL];

	auto commitarray = [&]( idVec4( &vectors )[ RENDERPARM_TOTAL ] , shader_t& shader )
	{
		const int numUniforms = shader.uniforms.Num();
		if( shader.uniformArray != -1 && numUniforms > 0 )
		{
			bool changed = ( committedSerial == 0 );
			for( int i = 0; i < numUniforms && !changed; ++i )
			{
				// RB: HACK rpShadowMatrices[6 * 4]
				const int parm = shader.uniforms[i];
				const int numParms = ( parm == RENDERPARM_SHADOW_MATRIX_0_X ) ? ( 6 * 4 ) : 1;
				for( int j = 0; j < numParms; j++ )
				{
					if( uniformChangeSerial[parm + j] > committedSerial )
					{
						changed = true;
						break;
					}
				}
			}
			if( !changed )
			{
				return;
			}

			int totalUniforms = 0;
			for( int i = 0; i < numUniforms; ++i )
			{
				// RB: HACK rpShadowMatrices[6 * 4]
				if( shader.uniforms[i] == RENDERPARM_SHADOW_MATRIX_0_X )
				{
					for( int j = 0; j < ( 6 * 4 ); j++ )
					{
						vectors[i + j] = uniforms[ shader.uniforms[i] + j];
						totalUniforms++;
					}

				}
				else
				{
					vectors[i] = uniforms[ shader.uniforms[i] ];
					totalUniforms++;
				}
			}
			glUniform4fv( shader.uniformArray, totalUniforms, localVectors->ToFloatPtr() );
		}
	};

	if( prog.vertexShaderIndex >= 0 )
	{
		commitarray( localVectors, shaders[ prog.vertexShaderIndex ] );
	}

	if( prog.fragmentShaderIndex >= 0 )
	{
		commitarray( localVectors, shaders[ prog.fragmentShaderIndex ] );
	}

	if( prog.textureLodBiasLocation != -1 && prog.textureLodBias != r_lodBias.GetFloat() )
	{
		prog.textureLodBias = r_lodBias.GetFloat();
		glUniform1f( prog.textureLodBiasLocation, prog.textureLodBias );
	}

	//GL_CheckErrors();
}

#if defined(ANDROID)
/*
================================================================================================
idRenderProgManager::EngineProgramReady
================================================================================================
*/
bool idRenderProgManager::EngineProgramReady( int builtin ) const
{
	// BindShader_Builtin binds the program at the index of the builtin
	return builtin >= 0 && builtin < MAX_BUILTINS && builtinShaders[builtin] == builtin && builtin < renderProgs.Num()
		   && renderProgs[builtin].progId != INVALID_PROGID;
}

#if defined(ANDROID) && !defined(USE_VULKAN)
idCVar r_useGPUInstancing( "r_useGPUInstancing", "1", CVAR_RENDERER | CVAR_BOOL, "every draw of many things in one call: the surfaces of a same geometry, the multi light instances, the shadow tile casters, the shadow cache copies, the stencil volume batches (0: each alone, for comparisons)" );
#endif

/*
================================================================================================
idRenderProgManager::CheckGPUInstancingShaders

The renderprogs come from the game data on the device, not from the engine build. When they are
older than USE_GPU_INSTANCING the "_instanced" programs read no per instance data, and a batch
would draw all of its instances where the first one is.
================================================================================================
*/
void idRenderProgManager::CheckGPUInstancingShaders()
{
	static const int instancedBuiltins[] =
	{
		BUILTIN_AMBIENT_LIGHTING_INSTANCED,
		BUILTIN_SMALL_GEOMETRY_BUFFER_INSTANCED,
		BUILTIN_TEXTURE_VERTEXCOLOR_INSTANCED,
		BUILTIN_INTERACTION_INSTANCED,
		BUILTIN_INTERACTION_AMBIENT_INSTANCED,
		BUILTIN_INTERACTION_SHADOW_MAPPING_SPOT_INSTANCED,
		BUILTIN_INTERACTION_SHADOW_MAPPING_POINT_INSTANCED,
		BUILTIN_INTERACTION_SHADOW_MAPPING_PARALLEL_INSTANCED,
		BUILTIN_DEPTH_INSTANCED,
		BUILTIN_SHADOW_INSTANCED,
		BUILTIN_BLENDLIGHT_INSTANCED,
		BUILTIN_FOG_INSTANCED,
	};

	gpuInstancingShadersReady = true;
	for( int i = 0; i < ( int )( sizeof( instancedBuiltins ) / sizeof( instancedBuiltins[0] ) ); i++ )
	{
		const int progIndex = builtinShaders[ instancedBuiltins[i] ];
		const renderProg_t* prog = ( progIndex >= 0 && progIndex < renderProgs.Num() ) ? &renderProgs[ progIndex ] : NULL;

		// every instanced vertex shader places the instance with in_InstanceMVPX
		if( prog == NULL || prog->progId == INVALID_PROGID || glGetAttribLocation( prog->progId, "in_InstanceMVPX" ) == -1 )
		{
			gpuInstancingShadersReady = false;
			idLib::Printf( "GPU instancing disabled: the renderprog %s has no per instance input, the renderprogs predate the engine\n",
						   prog != NULL ? prog->name.c_str() : "?" );
			return;
		}
	}
}
#endif

/*
================================================================================================
idRenderProgManager::KillAllShaders()
================================================================================================
*/
void idRenderProgManager::KillAllShaders()
{
	Unbind();

	for( int i = 0; i < shaders.Num(); i++ )
	{
		if( shaders[i].progId != INVALID_PROGID )
		{
			glDeleteShader( shaders[i].progId );
			shaders[i].progId = INVALID_PROGID;
		}
	}

	for( int i = 0; i < renderProgs.Num(); ++i )
	{
		if( renderProgs[i].progId != INVALID_PROGID )
		{
			glDeleteProgram( renderProgs[i].progId );
			renderProgs[i].progId = INVALID_PROGID;
		}
	}
}

/*
====================
idRenderBackend::ResizeImages
====================
*/
void idRenderBackend::ResizeImages()
{
	// TODO resize framebuffers here
}

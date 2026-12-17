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

#include "RenderCommon.h"
#if 0
#include "RenderProgs_embedded.h"
#endif

idCVar r_skipStripDeadCode( "r_skipStripDeadCode", "0", CVAR_BOOL, "Skip stripping dead code" );

struct idCGBlock
{
    idStr prefix;
    idStr name;
    idStr postfix;
    bool used;
};

/*
================================================
attribInfo_t
================================================
*/
attribInfo_t attribsPC[] =
        {

                { "float4",		"position",		"POSITION",		"in_Position",			PC_ATTRIB_INDEX_VERTEX,			AT_VS_IN,		VERTEX_MASK_XYZ },
                { "float2",		"texcoord",		"TEXCOORD0",	"in_TexCoord",			PC_ATTRIB_INDEX_ST,				AT_VS_IN,		VERTEX_MASK_ST },
                { "float4",		"normal",		"NORMAL",		"in_Normal",			PC_ATTRIB_INDEX_NORMAL,			AT_VS_IN,		VERTEX_MASK_NORMAL },
                { "float4",		"tangent",		"TANGENT",		"in_Tangent",			PC_ATTRIB_INDEX_TANGENT,		AT_VS_IN,		VERTEX_MASK_TANGENT },
                { "float4",		"color",		"COLOR0",		"in_Color",				PC_ATTRIB_INDEX_COLOR,			AT_VS_IN,		VERTEX_MASK_COLOR },
                { "float4",		"color2",		"COLOR1",		"in_Color2",			PC_ATTRIB_INDEX_COLOR2,			AT_VS_IN,		VERTEX_MASK_COLOR2 },


                { "float4", "instanceMVPX", "INSTANCE_MVP_X", "in_InstanceMVPX", 1, AT_VS_IN, 0 },
                { "float4", "instanceMVPY", "INSTANCE_MVP_Y", "in_InstanceMVPY", 5, AT_VS_IN, 0 },
                { "float4", "instanceMVPZ", "INSTANCE_MVP_Z", "in_InstanceMVPZ", 6, AT_VS_IN, 0 },
                { "float4", "instanceMVPW", "INSTANCE_MVP_W", "in_InstanceMVPW", 7, AT_VS_IN, 0 },
                { "float4", "instanceModelViewX", "INSTANCE_MODELVIEW_X", "in_InstanceModelViewX", 10, AT_VS_IN, 0 },
                { "float4", "instanceModelViewY", "INSTANCE_MODELVIEW_Y", "in_InstanceModelViewY", 11, AT_VS_IN, 0 },
                { "float4", "instanceModelViewZ", "INSTANCE_MODELVIEW_Z", "in_InstanceModelViewZ", 12, AT_VS_IN, 0 },
                { "float4", "instanceModelViewW", "INSTANCE_MODELVIEW_W", "in_InstanceModelViewW", 13, AT_VS_IN, 0 },
                { "float4", "instanceLocalViewOrigin", "INSTANCE_LOCAL_VIEW_ORIGIN", "in_InstanceLocalViewOrigin", 14, AT_VS_IN, 0 },
                { "float4", "instanceLocalLightOrigin", "INSTANCE_LOCAL_LIGHT_ORIGIN", "in_InstanceLocalLightOrigin", 15, AT_VS_IN, 0 },
                { "float4",		"position",		"POSITION",		"gl_Position",			0,	AT_VS_OUT | AT_VS_OUT_RESERVED,		0 },
                { "float",		"clip0",		"CLP0",			"gl_ClipDistance[0]",	0,	AT_VS_OUT,		0 },
                { "float",		"clip1",		"CLP1",			"gl_ClipDistance[1]",	0,	AT_VS_OUT,		0 },
                { "float",		"clip2",		"CLP2",			"gl_ClipDistance[2]",	0,	AT_VS_OUT,		0 },
                { "float",		"clip3",		"CLP3",			"gl_ClipDistance[3]",	0,	AT_VS_OUT,		0 },
                { "float",		"clip4",		"CLP4",			"gl_ClipDistance[4]",	0,	AT_VS_OUT,		0 },
                { "float",		"clip5",		"CLP5",			"gl_ClipDistance[5]",	0,	AT_VS_OUT,		0 },


                { "float4",		"position",		"WPOS",			"gl_FragCoord",			0,	AT_PS_IN | AT_PS_IN_RESERVED,		0 },
                { "half4",		"hposition",	"WPOS",			"gl_FragCoord",			0,	AT_PS_IN | AT_PS_IN_RESERVED,		0 },
                { "float",		"facing",		"FACE",			"gl_FrontFacing",		0,	AT_PS_IN | AT_PS_IN_RESERVED,		0 },


                { "float4",		"color",		"COLOR",		"fo_FragColor",		0,	AT_PS_OUT /*| AT_PS_OUT_RESERVED*/,		0 },
                { "half4",		"hcolor",		"COLOR",		"fo_FragColor",		0,	AT_PS_OUT /*| AT_PS_OUT_RESERVED*/,		0 },
                { "float4",		"color0",		"COLOR0",		"fo_FragColor",		0,	AT_PS_OUT /*| AT_PS_OUT_RESERVED*/,		0 },
                { "float4",		"color1",		"COLOR1",		"fo_FragColor",		1,	AT_PS_OUT /*| AT_PS_OUT_RESERVED*/,		0 },
                { "float4",		"color2",		"COLOR2",		"fo_FragColor",		2,	AT_PS_OUT /*| AT_PS_OUT_RESERVED*/,		0 },
                { "float4",		"color3",		"COLOR3",		"fo_FragColor",		3,	AT_PS_OUT /*| AT_PS_OUT_RESERVED*/,		0 },
                { "float",		"depth",		"DEPTH",		"gl_FragDepth",		4,	AT_PS_OUT | AT_PS_OUT_RESERVED,		0 },


                { "float4",		"color",		"COLOR",		"vofi_Color",				0,	AT_VS_OUT,	0 },
                { "float4",		"color0",		"COLOR0",		"vofi_Color",				0,	AT_VS_OUT,	0 },
                { "float4",		"color1",		"COLOR1",		"vofi_SecondaryColor",		0,	AT_VS_OUT,	0 },


                { "float4",		"color",		"COLOR",		"vofi_Color",				0,	AT_PS_IN,	0 },
                { "float4",		"color0",		"COLOR0",		"vofi_Color",				0,	AT_PS_IN,	0 },
                { "float4",		"color1",		"COLOR1",		"vofi_SecondaryColor",		0,	AT_PS_IN,	0 },

                { "half4",		"hcolor",		"COLOR",		"vofi_Color",				0,	AT_PS_IN,		0 },
                { "half4",		"hcolor0",		"COLOR0",		"vofi_Color",				0,	AT_PS_IN,		0 },
                { "half4",		"hcolor1",		"COLOR1",		"vofi_SecondaryColor",		0,	AT_PS_IN,		0 },

                { "float4",		"texcoord0",	"TEXCOORD0_centroid",	"vofi_TexCoord0",	0,	AT_PS_IN,	0 },
                { "float4",		"texcoord1",	"TEXCOORD1_centroid",	"vofi_TexCoord1",	0,	AT_PS_IN,	0 },
                { "float4",		"texcoord2",	"TEXCOORD2_centroid",	"vofi_TexCoord2",	0,	AT_PS_IN,	0 },
                { "float4",		"texcoord3",	"TEXCOORD3_centroid",	"vofi_TexCoord3",	0,	AT_PS_IN,	0 },
                { "float4",		"texcoord4",	"TEXCOORD4_centroid",	"vofi_TexCoord4",	0,	AT_PS_IN,	0 },
                { "float4",		"texcoord5",	"TEXCOORD5_centroid",	"vofi_TexCoord5",	0,	AT_PS_IN,	0 },
                { "float4",		"texcoord6",	"TEXCOORD6_centroid",	"vofi_TexCoord6",	0,	AT_PS_IN,	0 },
                { "float4",		"texcoord7",	"TEXCOORD7_centroid",	"vofi_TexCoord7",	0,	AT_PS_IN,	0 },
                { "float4",		"texcoord8",	"TEXCOORD8_centroid",	"vofi_TexCoord8",	0,	AT_PS_IN,	0 },
                { "float4",		"texcoord9",	"TEXCOORD9_centroid",	"vofi_TexCoord9",	0,	AT_PS_IN,	0 },

                { "float4",		"texcoord0",	"TEXCOORD0",	"vofi_TexCoord0",		0,	AT_VS_OUT | AT_PS_IN,	0 },
                { "float4",		"texcoord1",	"TEXCOORD1",	"vofi_TexCoord1",		0,	AT_VS_OUT | AT_PS_IN,	0 },
                { "float4",		"texcoord2",	"TEXCOORD2",	"vofi_TexCoord2",		0,	AT_VS_OUT | AT_PS_IN,	0 },
                { "float4",		"texcoord3",	"TEXCOORD3",	"vofi_TexCoord3",		0,	AT_VS_OUT | AT_PS_IN,	0 },
                { "float4",		"texcoord4",	"TEXCOORD4",	"vofi_TexCoord4",		0,	AT_VS_OUT | AT_PS_IN,	0 },
                { "float4",		"texcoord5",	"TEXCOORD5",	"vofi_TexCoord5",		0,	AT_VS_OUT | AT_PS_IN,	0 },
                { "float4",		"texcoord6",	"TEXCOORD6",	"vofi_TexCoord6",		0,	AT_VS_OUT | AT_PS_IN,	0 },
                { "float4",		"texcoord7",	"TEXCOORD7",	"vofi_TexCoord7",		0,	AT_VS_OUT | AT_PS_IN,	0 },
                { "float4",		"texcoord8",	"TEXCOORD8",	"vofi_TexCoord8",		0,	AT_VS_OUT | AT_PS_IN,	0 },
                { "float4",		"texcoord9",	"TEXCOORD9",	"vofi_TexCoord9",		0,	AT_VS_OUT | AT_PS_IN,	0 },

                { "half4",		"htexcoord0",	"TEXCOORD0",	"vofi_TexCoord0",		0,	AT_PS_IN,		0 },
                { "half4",		"htexcoord1",	"TEXCOORD1",	"vofi_TexCoord1",		0,	AT_PS_IN,		0 },
                { "half4",		"htexcoord2",	"TEXCOORD2",	"vofi_TexCoord2",		0,	AT_PS_IN,		0 },
                { "half4",		"htexcoord3",	"TEXCOORD3",	"vofi_TexCoord3",		0,	AT_PS_IN,		0 },
                { "half4",		"htexcoord4",	"TEXCOORD4",	"vofi_TexCoord4",		0,	AT_PS_IN,		0 },
                { "half4",		"htexcoord5",	"TEXCOORD5",	"vofi_TexCoord5",		0,	AT_PS_IN,		0 },
                { "half4",		"htexcoord6",	"TEXCOORD6",	"vofi_TexCoord6",		0,	AT_PS_IN,		0 },
                { "half4",		"htexcoord7",	"TEXCOORD7",	"vofi_TexCoord7",		0,	AT_PS_IN,		0 },
                { "half4",		"htexcoord8",	"TEXCOORD8",	"vofi_TexCoord8",		0,	AT_PS_IN,		0 },
                { "half4",		"htexcoord9",	"TEXCOORD9",	"vofi_TexCoord9",		0,	AT_PS_IN,		0 },
                { "float",		"fog",			"FOG",			"gl_FogFragCoord",		0,	AT_VS_OUT,		0 },
                { "float4",		"fog",			"FOG",			"gl_FogFragCoord",		0,	AT_PS_IN,		0 },
                { NULL,			NULL,			NULL,			NULL,					0,	0,				0 }
        };

static const char* types[] =
        {
                "int",
                "float",
                "half",
                "fixed",
                "bool",
                "cint",
                "cfloat",
                "void"
        };
static const int numTypes = sizeof( types ) / sizeof( types[0] );

const char* typePosts[] =
        {
                "1", "2", "3", "4",
                "1x1", "1x2", "1x3", "1x4",
                "2x1", "2x2", "2x3", "2x4",
                "3x1", "3x2", "3x3", "3x4",
                "4x1", "4x2", "4x3", "4x4"
        };
static const int numTypePosts = sizeof( typePosts ) / sizeof( typePosts[0] );

const char* prefixes[] =
        {
                "static",
                "const",
                "uniform",
                "struct",

                "sampler",

                "sampler1D",
                "sampler2D",
                "sampler3D",
                "samplerCUBE",

                "sampler1DShadow",
                "sampler2DShadow",
                "sampler2DArrayShadow",
                "sampler3DShadow",
                "samplerCubeShadow",

                "sampler2DArray",

                "sampler2DMS",
        };
static const int numPrefixes = sizeof( prefixes ) / sizeof( prefixes[0] );


static const char* GLSLParmNames[RENDERPARM_TOTAL] =
        {
                "rpScreenCorrectionFactor",
                "rpWindowCoord",
                "rpDiffuseModifier",
                "rpSpecularModifier",

                "rpLocalLightOrigin",
                "rpLocalViewOrigin",

                "rpLightProjectionS",
                "rpLightProjectionT",
                "rpLightProjectionQ",
                "rpLightFalloffS",

                "rpBumpMatrixS",
                "rpBumpMatrixT",

                "rpDiffuseMatrixS",
                "rpDiffuseMatrixT",

                "rpSpecularMatrixS",
                "rpSpecularMatrixT",

                "rpVertexColorModulate",
                "rpVertexColorAdd",

                "rpColor",
                "rpViewOrigin",
                "rpGlobalEyePos",

                "rpMVPmatrixX",
                "rpMVPmatrixY",
                "rpMVPmatrixZ",
                "rpMVPmatrixW",

                "rpModelMatrixX",
                "rpModelMatrixY",
                "rpModelMatrixZ",
                "rpModelMatrixW",

                "rpProjectionMatrixX",
                "rpProjectionMatrixY",
                "rpProjectionMatrixZ",
                "rpProjectionMatrixW",

                "rpModelViewMatrixX",
                "rpModelViewMatrixY",
                "rpModelViewMatrixZ",
                "rpModelViewMatrixW",

                "rpTextureMatrixS",
                "rpTextureMatrixT",

                "rpTexGen0S",
                "rpTexGen0T",
                "rpTexGen0Q",
                "rpTexGen0Enabled",

                "rpTexGen1S",
                "rpTexGen1T",
                "rpTexGen1Q",
                "rpTexGen1Enabled",

                "rpWobbleSkyX",
                "rpWobbleSkyY",
                "rpWobbleSkyZ",

                "rpOverbright",
                "rpEnableSkinning",
                "rpAlphaTest",


                "rpAmbientColor",

                "rpGlobalLightOrigin",
                "rpJitterTexScale",
                "rpJitterTexOffset",
                "rpCascadeDistances",

                "rpShadowMatrices",
                "rpShadowMatrix0Y",
                "rpShadowMatrix0Z",
                "rpShadowMatrix0W",

                "rpShadowMatrix1X",
                "rpShadowMatrix1Y",
                "rpShadowMatrix1Z",
                "rpShadowMatrix1W",

                "rpShadowMatrix2X",
                "rpShadowMatrix2Y",
                "rpShadowMatrix2Z",
                "rpShadowMatrix2W",

                "rpShadowMatrix3X",
                "rpShadowMatrix3Y",
                "rpShadowMatrix3Z",
                "rpShadowMatrix3W",

                "rpShadowMatrix4X",
                "rpShadowMatrix4Y",
                "rpShadowMatrix4Z",
                "rpShadowMatrix4W",

                "rpShadowMatrix5X",
                "rpShadowMatrix5Y",
                "rpShadowMatrix5Z",
                "rpShadowMatrix5W",

                "rpUser0",
                "rpUser1",
                "rpUser2",
                "rpUser3",
                "rpUser4",
                "rpUser5",
                "rpUser6",
                "rpUser7"

        };


const char* idRenderProgManager::GLSLMacroNames[MAX_SHADER_MACRO_NAMES] =
        {
                "USE_GPU_SKINNING",
                "LIGHT_POINT",
                "LIGHT_PARALLEL",
                "BRIGHTPASS",
                "HDR_DEBUG",
                "USE_SRGB",
                "USE_GPU_INSTANCING",
                "USE_ALPHA_TEST",
                "FILMIC_OUTPUT"
        };



#if 0
const char* idRenderProgManager::FindEmbeddedSourceShader( const char* name )
{
	const char* embeddedSource = NULL;
	for( int i = 0 ; cg_renderprogs[i].name ; i++ )
	{
		if( !idStr::Icmp( cg_renderprogs[i].name, name ) )
		{
			embeddedSource = cg_renderprogs[i].shaderText;
			break;
		}
	}

	return embeddedSource;
}
#endif

class idParser_EmbeddedGLSL : public idParser
{
public:
    idParser_EmbeddedGLSL( int flags ) : idParser( flags )
    {
    }

private:
    int		Directive_include( idToken* token, bool supressWarning )
    {
        if( idParser::Directive_include( token, true ) )
        {

            return true;
        }

        idLexer* script = NULL;

        idStr path;

        /*
        token was already parsed
        if( !idParser::ReadSourceToken( &token ) )
        {
            idParser::Error( "#include without file name" );
            return false;
        }
        */

        if( token->linesCrossed > 0 )
        {
            idParser::Error( "#include without file name" );
            return false;
        }

        if( token->type == TT_STRING )
        {
            script = new idLexer;


            path = scriptstack->GetFileName();
            path.StripFilename();
            path += "/";
            path += *token;


#if 0
            const char* embeddedSource = idRenderProgManager::FindEmbeddedSourceShader( path );
			if( embeddedSource == NULL )
			{

				path = *token;
				embeddedSource = idRenderProgManager::FindEmbeddedSourceShader( path );
				if( embeddedSource == NULL )
				{

					path = includepath + *token;
					embeddedSource = idRenderProgManager::FindEmbeddedSourceShader( path );
				}
			}

			if( embeddedSource == NULL || !script->LoadMemory( embeddedSource, strlen( embeddedSource ), path ) )
			{
				delete script;
				script = NULL;
			}
#endif
        }
        else if( token->type == TT_PUNCTUATION && *token == "<" )
        {
            path = idParser::includepath;
            while( idParser::ReadSourceToken( token ) )
            {
                if( token->linesCrossed > 0 )
                {
                    idParser::UnreadSourceToken( token );
                    break;
                }
                if( token->type == TT_PUNCTUATION && *token == ">" )
                {
                    break;
                }
                path += *token;
            }
            if( *token != ">" )
            {
                idParser::Warning( "#include missing trailing >" );
            }
            if( !path.Length() )
            {
                idParser::Error( "#include without file name between < >" );
                return false;
            }
            if( idParser::flags & LEXFL_NOBASEINCLUDES )
            {
                return true;
            }
#if 0
            script = new idLexer;

			const char* embeddedSource = idRenderProgManager::FindEmbeddedSourceShader( includepath + path );

			if( embeddedSource == NULL || !script->LoadMemory( embeddedSource, strlen( embeddedSource ), path ) )
			{
				delete script;
				script = NULL;
			}
#endif
        }
        else
        {
            idParser::Error( "#include without file name" );
            return false;
        }

        if( !script )
        {
            idParser::Error( "file '%s' not found", path.c_str() );
            return false;
        }
        script->SetFlags( idParser::flags );
        script->SetPunctuations( idParser::punctuations );
        idParser::PushScript( script );
        return true;
    }
};


/*
========================
StripDeadCode
========================
*/
idStr idRenderProgManager::StripDeadCode( const idStr& in, const char* name, const idStrList& compileMacros, bool builtin )
{
    if( r_skipStripDeadCode.GetBool() )
    {
        return in;
    }


    idParser_EmbeddedGLSL src( LEXFL_NOFATALERRORS );
    src.LoadMemory( in.c_str(), in.Length(), name );

    idStrStatic<256> sourceName = "filename ";
    sourceName += name;
    src.AddDefine( sourceName );
    src.AddDefine( "PC" );

    for( int i = 0; i < compileMacros.Num(); i++ )
    {
        src.AddDefine( compileMacros[i] );
    }

    switch( glConfig.driverType )
    {
        case GLDRV_OPENGL_ES2:
        case GLDRV_OPENGL_ES3:

            break;
    }

    if( !builtin && glConfig.gpuSkinningAvailable )
    {
        src.AddDefine( "USE_GPU_SKINNING" );
    }

    if (!r_useShadowMapping.GetBool() && r_selfShadow.GetBool() && r_selfShadowAdjust.GetBool())
    {
        src.AddDefine("USE_SELF_SHADOW_ADJUST");
    }

    src.AddDefine( "USE_UNIFORM_ARRAYS" );

    if( r_useHalfLambertLighting.GetBool() )
    {
        src.AddDefine( "USE_HALF_LAMBERT" );
    }

    if( r_useHDR.GetBool() )
    {
        src.AddDefine( "USE_LINEAR_RGB" );
    }


    src.AddDefine( "SMAA_GLSL_3" );
    src.AddDefine( "SMAA_RT_METRICS rpScreenCorrectionFactor " );
    src.AddDefine( "SMAA_PRESET_HIGH" );

    idList< idCGBlock > blocks;

    blocks.SetNum( 100 );

    idToken token;
    while( !src.EndOfFile() )
    {
        idCGBlock& block = blocks.Alloc();

        while( src.ReadToken( &token ) )
        {
            bool found = false;
            for( int i = 0; i < numPrefixes; i++ )
            {
                if( token == prefixes[i] )
                {
                    found = true;
                    break;
                }
            }
            if( !found )
            {
                for( int i = 0; i < numTypes; i++ )
                {
                    if( token == types[i] )
                    {
                        found = true;
                        break;
                    }
                    int typeLen = idStr::Length( types[i] );
                    if( token.Cmpn( types[i], typeLen ) == 0 )
                    {
                        for( int j = 0; j < numTypePosts; j++ )
                        {
                            if( idStr::Cmp( token.c_str() + typeLen, typePosts[j] ) == 0 )
                            {
                                found = true;
                                break;
                            }
                        }
                        if( found )
                        {
                            break;
                        }
                    }
                }
            }
            if( found )
            {
                if( block.prefix.Length() > 0 && token.WhiteSpaceBeforeToken() )
                {
                    block.prefix += ' ';
                }
                block.prefix += token;
            }
            else
            {
                src.UnreadToken( &token );
                break;
            }
        }
        if( !src.ReadToken( &token ) )
        {
            blocks.SetNum( blocks.Num() - 1 );
            break;
        }
        block.name = token;

        if( src.PeekTokenString( "=" ) || src.PeekTokenString( ":" ) || src.PeekTokenString( "[" ) )
        {
            src.ReadToken( &token );
            block.postfix = token;
            while( src.ReadToken( &token ) )
            {
                if( token == ";" )
                {
                    block.postfix += ';';
                    break;
                }
                else
                {
                    if( token.WhiteSpaceBeforeToken() )
                    {
                        block.postfix += ' ';
                    }
                    block.postfix += token;
                }
            }
        }
        else if( src.PeekTokenString( "(" ) )
        {
            idStr parms, body;
            src.ParseBracedSection( parms, -1, true, '(', ')' );
            if( src.CheckTokenString( ";" ) )
            {
                block.postfix = parms + ";";
            }
            else
            {
                src.ParseBracedSection( body, -1, true, '{', '}' );
                block.postfix = parms + " " + body;
            }
        }
        else if( src.PeekTokenString( "{" ) )
        {
            src.ParseBracedSection( block.postfix, -1, true, '{', '}' );
            if( src.CheckTokenString( ";" ) )
            {
                block.postfix += ';';
            }
        }
        else if( src.CheckTokenString( ";" ) )
        {
            block.postfix = idStr( ';' );
        }
        else
        {
            src.Warning( "Could not strip dead code -- unknown token %s\n", token.c_str() );
            return in;
        }
    }

    idList<int, TAG_RENDERPROG> stack;
    for( int i = 0; i < blocks.Num(); i++ )
    {
        blocks[i].used = ( ( blocks[i].name == "main" )
                           || blocks[i].name.Right( 4 ) == "_ubo"
        );

        if( blocks[i].name == "include" )
        {
            blocks[i].used = true;
            blocks[i].name = "";
        }

        if( blocks[i].used )
        {
            stack.Append( i );
        }
    }

    while( stack.Num() > 0 )
    {
        int i = stack[stack.Num() - 1];
        stack.SetNum( stack.Num() - 1 );

        idLexer src_( LEXFL_NOFATALERRORS );
        src_.LoadMemory( blocks[i].postfix.c_str(), blocks[i].postfix.Length(), name );
        while( src_.ReadToken( &token ) )
        {
            for( int j = 0; j < blocks.Num(); j++ )
            {
                if( !blocks[j].used )
                {
                    if( token == blocks[j].name )
                    {
                        blocks[j].used = true;
                        stack.Append( j );
                    }
                }
            }
        }
    }

    idStr out;

    for( int i = 0; i < blocks.Num(); i++ )
    {
        if( blocks[i].used )
        {
            out += blocks[i].prefix;
            out += ' ';
            out += blocks[i].name;
            out += ' ';
            out += blocks[i].postfix;
            out += '\n';
        }
    }

    return out;
}

struct typeConversion_t
{
    const char* typeCG;
    const char* typeGLSL;
} typeConversion[] =
        {
                { "void",				"void" },

                { "fixed",				"float" },

                { "float",				"float" },
                { "float2",				"vec2" },
                { "float3",				"vec3" },
                { "float4",				"vec4" },

                { "half",				"float" },
                { "half2",				"vec2" },
                { "half3",				"vec3" },
                { "half4",				"vec4" },

                { "int",				"int" },
                { "int2",				"ivec2" },
                { "int3",				"ivec3" },
                { "int4",				"ivec4" },

                { "bool",				"bool" },
                { "bool2",				"bvec2" },
                { "bool3",				"bvec3" },
                { "bool4",				"bvec4" },

                { "float2x2",			"mat2x2" },
                { "float2x3",			"mat2x3" },
                { "float2x4",			"mat2x4" },

                { "float3x2",			"mat3x2" },
                { "float3x3",			"mat3x3" },
                { "float3x4",			"mat3x4" },

                { "float4x2",			"mat4x2" },
                { "float4x3",			"mat4x3" },
                { "float4x4",			"mat4x4" },

                { "sampler1D",			"sampler1D" },
                { "sampler2D",			"sampler2D" },
                { "sampler3D",			"sampler3D" },
                { "samplerCUBE",		"samplerCube" },

                { "sampler1DShadow",	"sampler1DShadow" },
                { "sampler2DShadow",	"sampler2DShadow" },
                { "sampler3DShadow",	"sampler3DShadow" },
                { "samplerCubeShadow",	"samplerCubeShadow" },

                { "sampler2DMS",		"sampler2DMS" },


                { "texCUBE",			"texture" },
                { "tex2Dproj",			"textureProj" },
                { "tex2D",				"texture" },

                { NULL, NULL }
        };

const char* vertexInsert =
{
	"#version %d\n"
	"#pragma shader_stage( vertex )\n"
	"#extension GL_ARB_separate_shader_objects : enable\n"
	"#define PC\n"
	"\n"
	"float saturate( float v ) { return clamp( v, 0.0, 1.0 ); }\n"
	"vec2 saturate( vec2 v ) { return clamp( v, 0.0, 1.0 ); }\n"
	"vec3 saturate( vec3 v ) { return clamp( v, 0.0, 1.0 ); }\n"
	"vec4 saturate( vec4 v ) { return clamp( v, 0.0, 1.0 ); }\n"
	"vec4 tex2Dlod( sampler2D sampler, vec4 texcoord ) { return textureLod( sampler, texcoord.xy, texcoord.w ); }\n"
	"\n"
};

const char* fragmentInsert =
{
	"#version %d\n"
	"#pragma shader_stage( fragment )\n"
	"#extension GL_ARB_separate_shader_objects : enable\n"
	"#define PC\n"
	"\n"
	"void clip( float v ) { if ( v < 0.0 ) { discard; } }\n"
	"void clip( vec2 v ) { if ( any( lessThan( v, vec2( 0.0 ) ) ) ) { discard; } }\n"
	"void clip( vec3 v ) { if ( any( lessThan( v, vec3( 0.0 ) ) ) ) { discard; } }\n"
	"void clip( vec4 v ) { if ( any( lessThan( v, vec4( 0.0 ) ) ) ) { discard; } }\n"
	"\n"
	"float saturate( float v ) { return clamp( v, 0.0, 1.0 ); }\n"
	"vec2 saturate( vec2 v ) { return clamp( v, 0.0, 1.0 ); }\n"
	"vec3 saturate( vec3 v ) { return clamp( v, 0.0, 1.0 ); }\n"
	"vec4 saturate( vec4 v ) { return clamp( v, 0.0, 1.0 ); }\n"
	"\n"
	"vec4 tex2D( sampler2D sampler, vec2 texcoord ) { return texture( sampler, texcoord.xy ); }\n"
	"vec4 tex2D( sampler2DShadow sampler, vec3 texcoord ) { return vec4( texture( sampler, texcoord.xyz ) ); }\n"
	"\n"
	"vec4 tex2D( sampler2D sampler, vec2 texcoord, vec2 dx, vec2 dy ) { return textureGrad( sampler, texcoord.xy, dx, dy ); }\n"
	"vec4 tex2D( sampler2DShadow sampler, vec3 texcoord, vec2 dx, vec2 dy ) { return vec4( textureGrad( sampler, texcoord.xyz, dx, dy ) ); }\n"
	"\n"
	"vec4 texCUBE( samplerCube sampler, vec3 texcoord ) { return texture( sampler, texcoord.xyz ); }\n"
	"vec4 texCUBE( samplerCubeShadow sampler, vec4 texcoord ) { return vec4( texture( sampler, texcoord.xyzw ) ); }\n"
	"\n"
	"vec4 tex1Dproj( sampler1D sampler, vec2 texcoord ) { return textureProj( sampler, texcoord ); }\n"
	"vec4 tex2Dproj( sampler2D sampler, vec3 texcoord ) { return textureProj( sampler, texcoord ); }\n"
	"vec4 tex3Dproj( sampler3D sampler, vec4 texcoord ) { return textureProj( sampler, texcoord ); }\n"
	"\n"
	"vec4 tex1Dbias( sampler1D sampler, vec4 texcoord ) { return texture( sampler, texcoord.x, texcoord.w ); }\n"
	"vec4 tex2Dbias( sampler2D sampler, vec4 texcoord ) { return texture( sampler, texcoord.xy, texcoord.w ); }\n"
	"vec4 tex3Dbias( sampler3D sampler, vec4 texcoord ) { return texture( sampler, texcoord.xyz, texcoord.w ); }\n"
	"vec4 texCUBEbias( samplerCube sampler, vec4 texcoord ) { return texture( sampler, texcoord.xyz, texcoord.w ); }\n"
	"\n"
	"vec4 tex1Dlod( sampler1D sampler, vec4 texcoord ) {\n\tfloat mipmap = texcoord.w;\n#ifdef GL_ARB_texture_query_lod\n\tmipmap = textureQueryLod(sampler, texcoord.x).x;\n#endif\n\treturn textureLod( sampler, texcoord.x, mipmap );\n }\n"
	"vec4 tex2Dlod( sampler2D sampler, vec4 texcoord ) {\n\tfloat mipmap = texcoord.w;\n#ifdef GL_ARB_texture_query_lod\n\tmipmap = textureQueryLod(sampler, texcoord.xy).x;\n#endif\n\treturn textureLod( sampler, texcoord.xy, mipmap );\n }\n"
	"vec4 tex3Dlod( sampler3D sampler, vec4 texcoord ) {\n\tfloat mipmap = texcoord.w;\n#ifdef GL_ARB_texture_query_lod\n\tmipmap = textureQueryLod(sampler, texcoord.xyz).x;\n#endif\n\treturn textureLod( sampler, texcoord.xyz, mipmap );\n }\n"
	"vec4 texCUBElod( samplerCube sampler, vec4 texcoord ) {\n\tfloat mipmap = texcoord.w;\n#ifdef GL_ARB_texture_query_lod\n\tmipmap = textureQueryLod(sampler, texcoord.xyz).x;\n#endif\n\treturn textureLod( sampler, texcoord.xyz, mipmap );\n }\n"
	"\n"
};

// GLSL ES 3.20: the renderer draws with an ES 3.2 context and nothing below it, see idRenderBackend::Init
// vertex programs converted before the invariant position are regenerated: RenderProgs_GL.cpp looks for this. The markers
// are #define lines, the conversion drops the comments: comment markers were never in the cache, every start
// converted all the renderprogs again
#define GLSL_ES_VERTEX_MARKER "INVARIANT_POSITION"
// invariant gl_Position: the passes of a surface (depth, interactions, multi light draws, instanced or not) test each
// other's depth for equality; without it a compiler may fuse the position's dot products differently per program
const char* vertexInsert_GLSL_ES_3_00 =
        {
                "#version 320 es\n"
                "#define PC\n"
                "#define " GLSL_ES_VERTEX_MARKER "\n"
                "precision highp float;\n"
                "invariant gl_Position;\n"
                "\n"
                "float saturate( float v ) { return clamp( v, 0.0, 1.0 ); }\n"
                "vec2 saturate( vec2 v ) { return clamp( v, 0.0, 1.0 ); }\n"
                "vec3 saturate( vec3 v ) { return clamp( v, 0.0, 1.0 ); }\n"
                "vec4 saturate( vec4 v ) { return clamp( v, 0.0, 1.0 ); }\n"
                "\n"
        };

// HLSL clip() on GLES. A program with discard keeps a tile-based GPU from resolving depth/stencil early and
// from removing hidden surfaces (Mali forward pixel kill, Adreno LRZ, PowerVR HSR) for the whole draw, whether
// the discard ever runs or not. texture_color's clip() is its alpha test and rpAlphaTest is 0 for all but the
// alpha-tested depth and shadow draws: its programs get GLSL_ES_CLIP_NONE unless built with USE_ALPHA_TEST.
#define GLSL_ES_CLIP \
	"void clip( float v ) { if ( v < 0.0 ) { discard; } }\n" \
	"void clip( vec2 v ) { if ( any( lessThan( v, vec2( 0.0 ) ) ) ) { discard; } }\n" \
	"void clip( vec3 v ) { if ( any( lessThan( v, vec3( 0.0 ) ) ) ) { discard; } }\n" \
	"void clip( vec4 v ) { if ( any( lessThan( v, vec4( 0.0 ) ) ) ) { discard; } }\n"
#define GLSL_ES_CLIP_NONE \
	"void clip( float v ) {}\n" \
	"void clip( vec2 v ) {}\n" \
	"void clip( vec3 v ) {}\n" \
	"void clip( vec4 v ) {}\n"
// fragment programs converted before the alpha test variants are regenerated: RenderProgs_GL.cpp looks for this
#define GLSL_ES_FRAGMENT_MARKER "TBDR_ALPHA_TEST_VARIANTS"

// lit surface programs get the second tex2D(), see R_GLSLUsesTextureLodBias()
#define GLSL_ES_TEX2D				"vec4 tex2D( sampler2D sampler, vec2 texcoord ) { return texture( sampler, texcoord.xy ); }\n"
#define GLSL_ES_TEX2D_LOD_BIAS		"uniform float " TEXTURE_LOD_BIAS_UNIFORM_NAME ";\n" \
									"vec4 tex2D( sampler2D sampler, vec2 texcoord ) { return texture( sampler, texcoord.xy, " TEXTURE_LOD_BIAS_UNIFORM_NAME " ); }\n"

const char* fragmentInsert_GLSL_ES_3_00 =
        {
                "#version 320 es\n"
                "#define PC\n"
                "#define " GLSL_ES_FRAGMENT_MARKER "\n"
                "precision highp float;\n"
                "precision mediump sampler2D;\n"
                "precision mediump sampler2DShadow;\n"
                "precision mediump sampler2DArray;\n"
                "precision mediump sampler2DArrayShadow;\n"
                "precision mediump samplerCube;\n"
                "precision mediump samplerCubeShadow;\n"
                "precision mediump sampler3D;\n"
                "\n"
                GLSL_ES_CLIP
                "\n"
                "float saturate( float v ) { return clamp( v, 0.0, 1.0 ); }\n"
                "vec2 saturate( vec2 v ) { return clamp( v, 0.0, 1.0 ); }\n"
                "vec3 saturate( vec3 v ) { return clamp( v, 0.0, 1.0 ); }\n"
                "vec4 saturate( vec4 v ) { return clamp( v, 0.0, 1.0 ); }\n"
                "\n"
                GLSL_ES_TEX2D
                "vec4 tex2D( sampler2DShadow sampler, vec3 texcoord ) { return vec4( texture( sampler, texcoord.xyz ) ); }\n"
                "\n"
                "vec4 tex2D( sampler2D sampler, vec2 texcoord, vec2 dx, vec2 dy ) { return textureGrad( sampler, texcoord.xy, dx, dy ); }\n"
                "vec4 tex2D( sampler2DShadow sampler, vec3 texcoord, vec2 dx, vec2 dy ) { return vec4( textureGrad( sampler, texcoord.xyz, dx, dy ) ); }\n"
                "\n"
                "vec4 texCUBE( samplerCube sampler, vec3 texcoord ) { return texture( sampler, texcoord.xyz ); }\n"
                "vec4 texCUBE( samplerCubeShadow sampler, vec4 texcoord ) { return vec4( texture( sampler, texcoord.xyzw ) ); }\n"
                "\n"
                //"vec4 tex1Dproj( sampler1D sampler, vec2 texcoord ) { return textureProj( sampler, texcoord ); }\n"
                "vec4 tex2Dproj( sampler2D sampler, vec3 texcoord ) { return textureProj( sampler, texcoord ); }\n"
                "vec4 tex3Dproj( sampler3D sampler, vec4 texcoord ) { return textureProj( sampler, texcoord ); }\n"
                "\n"
                //"vec4 tex1Dbias( sampler1D sampler, vec4 texcoord ) { return texture( sampler, texcoord.x, texcoord.w ); }\n"
                "vec4 tex2Dbias( sampler2D sampler, vec4 texcoord ) { return texture( sampler, texcoord.xy, texcoord.w ); }\n"
                "vec4 tex3Dbias( sampler3D sampler, vec4 texcoord ) { return texture( sampler, texcoord.xyz, texcoord.w ); }\n"
                "vec4 texCUBEbias( samplerCube sampler, vec4 texcoord ) { return texture( sampler, texcoord.xyz, texcoord.w ); }\n"
                "\n"
                //"vec4 tex1Dlod( sampler1D sampler, vec4 texcoord ) { return textureLod( sampler, texcoord.x, texcoord.w ); }\n"
                "vec4 tex2Dlod( sampler2D sampler, vec4 texcoord ) { return textureLod( sampler, texcoord.xy, texcoord.w ); }\n"
                "vec4 tex3Dlod( sampler3D sampler, vec4 texcoord ) { return textureLod( sampler, texcoord.xyz, texcoord.w ); }\n"
                "vec4 texCUBElod( samplerCube sampler, vec4 texcoord ) { return textureLod( sampler, texcoord.xyz, texcoord.w ); }\n"
                "\n"
        };

/*
========================
R_GLSLUsesTextureLodBias

GLES has no GL_TEXTURE_LOD_BIAS, so r_lodBias (Texture Distance LOD) is applied as a shader bias on the
material textures (tex2D) of the lit surface programs. Particles, gui, post processing etc. keep the
plain lookup: biased particle sprites come out as dark blobs.
========================
*/
bool R_GLSLClipIsAlphaTest( const char* hlslFileName, rpStage_t stage )
{
    if( stage != SHADER_STAGE_FRAGMENT )
    {
        return false;
    }
    idStr name( hlslFileName );
    name.StripPath();
    return name.Icmpn( "texture_color", 13 ) == 0;
}

/*
========================
R_GLSLReadsDepth

The fragment header makes every sampler2D mediump, and a texture read returns the precision of its sampler: fp16
on the tile GPUs. The window depth near 1.0 in 11 bits of mantissa is a step of about 0.0005, which SSAO turned
into camera space Z of rings (-3 / ( 1 - d ): AmbientOcclusion_minify writes the raw depth into _cszBuffer,
mediump on its way out too, AmbientOcclusion_AO makes Z of it). These programs read _currentDepth / _cszBuffer:
their samplers and their color output are highp. Fullscreen passes of their own, the cost is nothing.
========================
*/
bool R_GLSLReadsDepth( const char* hlslFileName, rpStage_t stage )
{
    if( glConfig.driverType != GLDRV_OPENGL_MESA || stage != SHADER_STAGE_FRAGMENT )
    {
        return false;
    }
    idStr name( hlslFileName );
    name.StripPath();
    return name.Icmpn( "AmbientOcclusion", 16 ) == 0 || name.Icmpn( "DeepGBufferRadiosity", 20 ) == 0 || name.Icmpn( "motionBlur", 10 ) == 0;
}

bool R_GLSLUsesTextureLodBias( const char* hlslFileName, rpStage_t stage )
{
    if( glConfig.driverType != GLDRV_OPENGL_MESA || stage != SHADER_STAGE_FRAGMENT )
    {
        return false;
    }
    idStr name( hlslFileName );
    name.StripPath();
    return name.Icmpn( "interaction", 11 ) == 0 || name.Icmpn( "ambient_lighting", 16 ) == 0;
}

struct builtinConversion_t
{
    const char* nameCG;
    const char* nameGLSL;
} builtinConversion[] =
        {
                { "frac",		"fract" },
                { "lerp",		"mix" },
                { "rsqrt",		"inversesqrt" },
                { "ddx",		"dFdx" },
                { "ddy",		"dFdy" },

                { NULL, NULL }
        };

struct inOutVariable_t
{
    idStr	type;
    idStr	nameCg;
    idStr	nameGLSL;
    bool	halfPrecision;
    bool	declareInOut;
};

/*
========================
ParseInOutStruct
========================
*/
void ParseInOutStruct( idLexer& src, int attribType, int attribIgnoreType, idList< inOutVariable_t >& inOutVars )
{
    src.ExpectTokenString( "{" );

    while( !src.CheckTokenString( "}" ) )
    {
        inOutVariable_t var;

        idToken token;
        src.ReadToken( &token );
        var.type = token;
        var.halfPrecision = ( var.type == "half" || var.type == "half2" || var.type == "half3" || var.type == "half4" );
        src.ReadToken( &token );
        var.nameCg = token;

        if( !src.CheckTokenString( ":" ) )
        {
            src.SkipUntilString( ";" );
            continue;
        }

        src.ReadToken( &token );
        var.nameGLSL = token;
        src.ExpectTokenString( ";" );


        for( int i = 0; typeConversion[i].typeCG != NULL; i++ )
        {
            if( var.type.Cmp( typeConversion[i].typeCG ) == 0 )
            {
                var.type = typeConversion[i].typeGLSL;
                break;
            }
        }


        for( int i = 0; attribsPC[i].semantic != NULL; i++ )
        {
            if( ( attribsPC[i].flags & attribType ) != 0 )
            {
                if( var.nameGLSL.Cmp( attribsPC[i].semantic ) == 0 )
                {
                    var.nameGLSL = attribsPC[i].glsl;
                    break;
                }
            }
        }


        var.declareInOut = true;
        for( int i = 0; i < inOutVars.Num(); i++ )
        {
            if( var.nameGLSL == inOutVars[i].nameGLSL )
            {
                var.declareInOut = false;
                break;
            }
        }


        //switch( glConfig.driverType )
        {
            //case GLDRV_OPENGL32_CORE_PROFILE:
            //case GLDRV_OPENGL_ES2:
            //case GLDRV_OPENGL_ES3:
            //case GLDRV_OPENGL_MESA:
            //default:
            {
                for( int i = 0; attribsPC[i].semantic != NULL; i++ )
                {
                    if( var.nameGLSL.Cmp( attribsPC[i].glsl ) == 0 )
                    {
                        if( ( attribsPC[i].flags & attribIgnoreType ) != 0 )
                        {
                            var.declareInOut = false;
                            break;
                        }
                    }
                }


            }
        }

        if( glConfig.driverType == GLDRV_VULKAN )
        {

            if( var.nameGLSL == "in_Position" && var.type == "vec4" )
            {
                var.type = "vec3";
            }
        }

        inOutVars.Append( var );
    }

    src.ExpectTokenString( ";" );
}


struct precisionMapping_t
{
    const char* name;
    const char* precision;
};

static precisionMapping_t glslPrecisionMap[] =
        {

                { "in_Position",	"highp" },
                { "in_TexCoord",	"mediump" },
                { "in_Normal",		"mediump" },
                { "in_Tangent",		"mediump" },
                { "in_Color",		"mediump" },
                { "in_Color2",		"mediump" },

                { "vofi_Color",				"mediump" },
                { "vofi_SecondaryColor",	"mediump" },
                { "vofi_TexCoord0",	"highp" },
                { "vofi_TexCoord1",	"highp" },
                { "vofi_TexCoord2",	"highp" },
                { "vofi_TexCoord3",	"highp" },
                { "vofi_TexCoord4",	"highp" },
                { "vofi_TexCoord5",	"highp" },
                { "vofi_TexCoord6",	"highp" },
                { "vofi_TexCoord7",	"highp" },
                { "vofi_TexCoord8",	"highp" },
                { "vofi_TexCoord9",	"highp" },

                { "fo_FragColor",	"mediump" },

                { "gl_FragCoord",	"highp" },
                { "gl_FrontFacing", "mediump" },
                { "gl_FragDepth",	"highp" },
                { NULL, NULL }
        };

static precisionMapping_t samplerPrecisionMap[] =
        {
                { "sampler2D",			"mediump" },
                { "sampler3D",			"mediump" },
                { "samplerCube",		"mediump" },
                { "sampler2DShadow",		"mediump" },
                { "sampler2DArrayShadow",	"mediump" },
                { "sampler2DArray",		"mediump" },
                { "sampler2DMS",		"mediump" },
                { NULL, NULL }
        };

struct uniformPrecision_t
{
    const char* name;
    const char* precision;
};


static uniformPrecision_t uniformPrecisions[] =
        {
                { "rpScreenCorrectionFactor",	"mediump" },
                { "rpWindowCoord",			"mediump" },
                { "rpDiffuseModifier",		"mediump" },
                { "rpSpecularModifier",		"mediump" },
                { "rpLocalLightOrigin",		"highp" },
                { "rpLocalViewOrigin",		"highp" },
                { "rpLightProjectionS",		"highp" },
                { "rpLightProjectionT",		"highp" },
                { "rpLightProjectionQ",		"highp" },
                { "rpLightFalloffS",		"mediump" },
                { "rpBumpMatrixS",			"mediump" },
                { "rpBumpMatrixT",			"mediump" },
                { "rpDiffuseMatrixS",		"mediump" },
                { "rpDiffuseMatrixT",		"mediump" },
                { "rpSpecularMatrixS",		"mediump" },
                { "rpSpecularMatrixT",		"mediump" },
                { "rpVertexColorModulate",	"mediump" },
                { "rpVertexColorAdd",		"mediump" },
                { "rpColor",				"mediump" },
                { "rpViewOrigin",			"highp" },
                { "rpGlobalEyePos",			"highp" },
                { "rpMVPmatrixX",			"highp" },
                { "rpMVPmatrixY",			"highp" },
                { "rpMVPmatrixZ",			"highp" },
                { "rpMVPmatrixW",			"highp" },
                { "rpModelMatrixX",			"highp" },
                { "rpModelMatrixY",			"highp" },
                { "rpModelMatrixZ",			"highp" },
                { "rpModelMatrixW",			"highp" },
                { "rpProjectionMatrixX",	"highp" },
                { "rpProjectionMatrixY",	"highp" },
                { "rpProjectionMatrixZ",	"highp" },
                { "rpProjectionMatrixW",	"highp" },
                { "rpModelViewMatrixX",		"highp" },
                { "rpModelViewMatrixY",		"highp" },
                { "rpModelViewMatrixZ",		"highp" },
                { "rpModelViewMatrixW",		"highp" },
                { "rpTextureMatrixS",		"mediump" },
                { "rpTextureMatrixT",		"mediump" },
                { "rpTexGen0S",				"highp" },
                { "rpTexGen0T",				"highp" },
                { "rpTexGen0Q",				"highp" },
                { "rpTexGen0Enabled",		"mediump" },
                { "rpTexGen1S",				"highp" },
                { "rpTexGen1T",				"highp" },
                { "rpTexGen1Q",				"highp" },
                { "rpTexGen1Enabled",		"mediump" },
                { "rpWobbleSkyX",			"mediump" },
                { "rpWobbleSkyY",			"mediump" },
                { "rpWobbleSkyZ",			"mediump" },
                { "rpOverbright",			"mediump" },
                { "rpEnableSkinning",		"mediump" },
                { "rpAlphaTest",			"mediump" },
                { "rpAmbientColor",			"mediump" },
                { "rpGlobalLightOrigin",	"highp" },
                { "rpJitterTexScale",		"mediump" },
                { "rpJitterTexOffset",		"mediump" },
                { "rpCascadeDistances",		"highp" },
                { "rpShadowMatrices",		"highp" },
                { "rpShadowMatrix0Y",		"highp" },
                { "rpShadowMatrix0Z",		"highp" },
                { "rpShadowMatrix0W",		"highp" },
                { "rpShadowMatrix1X",		"highp" },
                { "rpShadowMatrix1Y",		"highp" },
                { "rpShadowMatrix1Z",		"highp" },
                { "rpShadowMatrix1W",		"highp" },
                { "rpShadowMatrix2X",		"highp" },
                { "rpShadowMatrix2Y",		"highp" },
                { "rpShadowMatrix2Z",		"highp" },
                { "rpShadowMatrix2W",		"highp" },
                { "rpShadowMatrix3X",		"highp" },
                { "rpShadowMatrix3Y",		"highp" },
                { "rpShadowMatrix3Z",		"highp" },
                { "rpShadowMatrix3W",		"highp" },
                { "rpShadowMatrix4X",		"highp" },
                { "rpShadowMatrix4Y",		"highp" },
                { "rpShadowMatrix4Z",		"highp" },
                { "rpShadowMatrix4W",		"highp" },
                { "rpShadowMatrix5X",		"highp" },
                { "rpShadowMatrix5Y",		"highp" },
                { "rpShadowMatrix5Z",		"highp" },
                { "rpShadowMatrix5W",		"highp" },
                { "rpUser0",				"mediump" },
                { "rpUser1",				"mediump" },
                { "rpUser2",				"mediump" },
                { "rpUser3",				"mediump" },
                { "rpUser4",				"mediump" },
                { "rpUser5",				"mediump" },
                { "rpUser6",				"mediump" },
                { "rpUser7",				"mediump" },
                { NULL, NULL }
        };


static const char* GetPrecisionForGLSLVar( const char* glslName )
{
    for( int i = 0; glslPrecisionMap[i].name != NULL; i++ )
    {
        if( idStr::Cmp( glslPrecisionMap[i].name, glslName ) == 0 )
            return glslPrecisionMap[i].precision;
    }
    return "";
}

static const char* GetPrecisionForInOutVariable( const inOutVariable_t& var )
{
    // VPOS is gl_FragCoord and must retain full precision even when the HLSL
    // declaration uses half for the legacy input structure.
    if( var.nameGLSL == "gl_FragCoord" )
        return GetPrecisionForGLSLVar( var.nameGLSL );

    if( glConfig.driverType == GLDRV_OPENGL_MESA && var.halfPrecision )
        return "mediump";

    return GetPrecisionForGLSLVar( var.nameGLSL );
}

static const char* GetPrecisionForSamplerType( const char* samplerType )
{
    for( int i = 0; samplerPrecisionMap[i].name != NULL; i++ )
    {
        if( idStr::Cmp( samplerPrecisionMap[i].name, samplerType ) == 0 )
            return samplerPrecisionMap[i].precision;
    }
    return "";
}

static const char* GetPrecisionForUniform( const char* name )
{
    for( int i = 0; uniformPrecisions[i].name != NULL; i++ )
    {
        if( idStr::Cmp( uniformPrecisions[i].name, name ) == 0 )
            return uniformPrecisions[i].precision;
    }
    return "highp";
}

static idStr ArmOptimizeShaderSafe( const idStr& glsl )
{
    idStr out;
    idLexer lex( LEXFL_NOFATALERRORS );
    lex.LoadMemory( glsl.c_str(), glsl.Length(), "arm_opt_safe" );

    idToken token;
    while( lex.ReadToken( &token ) )
    {

        for( int l = 0; l < token.linesCrossed; l++ )
            out += '\n';


        if( token == "if" )
        {

            lex.ExpectTokenString( "(" );
            idStr cond;
            int parenLevel = 1;
            while( lex.ReadToken( &token ) )
            {
                if( token == "(" ) parenLevel++;
                else if( token == ")" )
                {
                    parenLevel--;
                    if( parenLevel == 0 ) break;
                }
                cond += token;
                if( token.WhiteSpaceBeforeToken() ) cond += ' ';
            }


            if( !lex.CheckTokenString( "{" ) )
            {

                out += "if (" + cond + ")";

                continue;
            }


            idStr trueBlock;
            int braceLevel = 1;
            while( lex.ReadToken( &token ) )
            {
                if( token == "{" ) braceLevel++;
                else if( token == "}" )
                {
                    braceLevel--;
                    if( braceLevel == 0 ) break;
                }
                trueBlock += token;
                if( token.WhiteSpaceBeforeToken() ) trueBlock += ' ';
            }

            bool hasElse = false;
            idStr falseBlock;
            if( lex.PeekTokenString( "else" ) )
            {
                lex.ReadToken( &token );
                hasElse = true;
                if( lex.CheckTokenString( "{" ) )
                {
                    braceLevel = 1;
                    while( lex.ReadToken( &token ) )
                    {
                        if( token == "{" ) braceLevel++;
                        else if( token == "}" )
                        {
                            braceLevel--;
                            if( braceLevel == 0 ) break;
                        }
                        falseBlock += token;
                        if( token.WhiteSpaceBeforeToken() ) falseBlock += ' ';
                    }
                }
                else
                {
                    out += "if (" + cond + ") {\n" + trueBlock + "\n} else ";

                    idStr elseBody;
                    while( lex.ReadToken( &token ) && token != ";" )
                    {
                        elseBody += token;
                        if( token.WhiteSpaceBeforeToken() ) elseBody += ' ';
                    }
                    out += "if (" + cond + ") {\n" + trueBlock + "\n} else\n" + elseBody + ";";
                    continue;
                }
            }


            bool optimized = false;
            if( hasElse && trueBlock.Length() > 0 && falseBlock.Length() > 0 )
            {
                idLexer tlex( LEXFL_NOFATALERRORS );
                tlex.LoadMemory( trueBlock.c_str(), trueBlock.Length(), "true" );
                idStr varA, exprA;
                if( tlex.ReadToken( &token ) )
                {
                    varA = token;
                    if( tlex.CheckTokenString( "=" ) )
                    {
                        while( tlex.ReadToken( &token ) && token != ";" )
                            exprA += token + " ";
                        exprA.StripTrailing( ' ' );
                    }
                }

                idLexer flex( LEXFL_NOFATALERRORS );
                flex.LoadMemory( falseBlock.c_str(), falseBlock.Length(), "false" );
                idStr varB, exprB;
                if( flex.ReadToken( &token ) )
                {
                    varB = token;
                    if( flex.CheckTokenString( "=" ) )
                    {
                        while( flex.ReadToken( &token ) && token != ";" )
                            exprB += token + " ";
                        exprB.StripTrailing( ' ' );
                    }
                }

                if( varA == varB && exprA.Length() && exprB.Length() )
                {
                    out += va( "%s = mix( %s, %s, float( %s ) );\n", varA.c_str(), exprB.c_str(), exprA.c_str(), cond.c_str() );
                    optimized = true;
                }
            }

            if( !optimized )
            {

                out += "if (" + cond + ") {\n" + trueBlock + "\n}";
                if( hasElse )
                    out += " else {\n" + falseBlock + "\n}";
                out += "\n";
            }
            continue;
        }


        if( token.WhiteSpaceBeforeToken() && out.Length() && out[out.Length()-1] != '\n' )
            out += ' ';
        out += token;
    }

    return out;
}


/*
========================
ConvertCG2GLSL
========================
*/
idStr idRenderProgManager::ConvertCG2GLSL( const idStr& in, const char* name, rpStage_t stage, idStr& layout, bool vkGLSL, bool hasGPUSkinning, int shaderFeatures )
{
    idStr program;
    program.ReAllocate( in.Length() * 2, false );

    idList< inOutVariable_t, TAG_RENDERPROG > varsIn;
    idList< inOutVariable_t, TAG_RENDERPROG > varsOut;
    idList< idStr > uniformList;
    idList< idStr > samplerList;

    idLexer src( LEXFL_NOFATALERRORS );
    src.LoadMemory( in.c_str(), in.Length(), name );

    bool inMain = false;
    bool justEnteredMain = false;
    const bool textureLodBias = R_GLSLUsesTextureLodBias( name, stage );
    const bool readsDepth = R_GLSLReadsDepth( name, stage );
    const char* uniformArrayName = ( stage == SHADER_STAGE_VERTEX ) ? VERTEX_UNIFORM_ARRAY_NAME : FRAGMENT_UNIFORM_ARRAY_NAME;
    char newline[128] = { "\n" };

    idToken token;
    while( src.ReadToken( &token ) )
    {

        while( token == "uniform" && ( src.CheckTokenString( "float4" ) || src.CheckTokenString( "float4x4" ) ) )
        {
            src.ReadToken( &token );
            idStr uniform = token;


            if( src.CheckTokenString( ":" ) )
            {
                if( src.CheckTokenString( "register" ) )
                {
                    src.SkipUntilString( ";" );
                }
            }

            if( src.PeekTokenString( "[" ) )
            {
                while( src.ReadToken( &token ) )
                {
                    uniform += token;

                    if( token == "]" )
                    {
                        break;
                    }
                }
            }

            uniformList.Append( uniform );

            src.ReadToken( &token );
        }


        if( vkGLSL )
        {
            while( token == "uniform" &&
                   ( src.PeekTokenString( "sampler2D" ) ||
                     src.PeekTokenString( "samplerCUBE" ) ||
                     src.PeekTokenString( "sampler3D" ) ||
                     src.PeekTokenString( "sampler2DArrayShadow" ) ||
                     src.PeekTokenString( "sampler2DArray" ) ) )
            {
                idStr samplerEntry;


                src.ReadToken( &token );
                idStr samplerType = token;

                if( samplerType == "samplerCUBE" )
                    samplerType = "samplerCube";


                const char* prec = GetPrecisionForSamplerType( samplerType );
                if( prec[0] )
                {
                    samplerEntry += prec;
                    samplerEntry += " ";
                }
                samplerEntry += samplerType;
                samplerEntry += " ";


                src.ReadToken( &token );
                samplerEntry += token;

                samplerList.Append( samplerEntry );


                if( src.CheckTokenString( ":" ) )
                {
                    if( src.CheckTokenString( "register" ) )
                    {
                        src.SkipUntilString( ";" );
                    }
                }

                src.ReadToken( &token );
            }


            if( token == "uniform" && src.PeekTokenString( "matrices_ubo" ) )
            {
                hasGPUSkinning = true;
                src.SkipRestOfLine();
                continue;
            }
        }


        if( token == "struct" )
        {
            if( src.CheckTokenString( "VS_IN" ) )
            {
                ParseInOutStruct( src, AT_VS_IN, 0, varsIn );

                program += "\n\n";
                for( int i = 0; i < varsIn.Num(); i++ )
                {
                    if( varsIn[i].declareInOut )
                    {
                        const char* prec = GetPrecisionForInOutVariable( varsIn[i] );
                        idStr precStr = prec[0] ? idStr(prec) + " " : idStr("");


                        if( vkGLSL )
                        {
                            program += va( "layout( location = %i ) in %s%s %s;\n", i, precStr.c_str(), varsIn[i].type.c_str(), varsIn[i].nameGLSL.c_str() );
                        }
                        else
                        {
                            program += "in " + precStr + varsIn[i].type + " " + varsIn[i].nameGLSL + ";\n";
                        }
                    }
                }
                continue;
            }
            else if( src.CheckTokenString( "VS_OUT" ) )
            {
                ParseInOutStruct( src, AT_VS_OUT, AT_VS_OUT_RESERVED, varsOut );

                program += "\n";
                int numDeclareOut = 0;
                for( int i = 0; i < varsOut.Num(); i++ )
                {
                    if( varsOut[i].declareInOut )
                    {
                        const char* prec = GetPrecisionForInOutVariable( varsOut[i] );
                        idStr precStr = prec[0] ? idStr(prec) + " " : idStr("");

                        if( vkGLSL )
                        {
                            program += va( "layout( location = %i ) out %s%s %s;\n", numDeclareOut, precStr.c_str(), varsOut[i].type.c_str(), varsOut[i].nameGLSL.c_str() );
                        }
                        else
                        {
                            program += "out " + precStr + varsOut[i].type + " " + varsOut[i].nameGLSL + ";\n";
                        }
                        numDeclareOut++;
                    }
                }
                continue;
            }
            else if( src.CheckTokenString( "PS_IN" ) )
            {
                ParseInOutStruct( src, AT_PS_IN, AT_PS_IN_RESERVED, varsIn );

                program += "\n\n";
                int numDeclareOut = 0;
                for( int i = 0; i < varsIn.Num(); i++ )
                {
                    if( varsIn[i].declareInOut )
                    {
                        const char* prec = GetPrecisionForInOutVariable( varsIn[i] );
                        idStr precStr = prec[0] ? idStr(prec) + " " : idStr("");

                        if( vkGLSL )
                        {
                            program += va( "layout( location = %i ) in %s%s %s;\n", numDeclareOut, precStr.c_str(), varsIn[i].type.c_str(), varsIn[i].nameGLSL.c_str() );
                        }
                        else
                        {
                            program += "in " + precStr + varsIn[i].type + " " + varsIn[i].nameGLSL + ";\n";
                        }
                        numDeclareOut++;
                    }
                }
                inOutVariable_t var;
                var.type = "vec4";
                var.nameCg = "position";
                var.nameGLSL = "gl_FragCoord";
                var.halfPrecision = false;
                var.declareInOut = false;
                varsIn.Append( var );
                continue;
            }
            else if( src.CheckTokenString( "PS_OUT" ) )
            {
                ParseInOutStruct( src, AT_PS_OUT, AT_PS_OUT_RESERVED, varsOut );

                program += "\n";
                for( int i = 0; i < varsOut.Num(); i++ )
                {
                    if( varsOut[i].declareInOut )
                    {
                        const char* prec = GetPrecisionForInOutVariable( varsOut[i] );
                        if( readsDepth && varsOut[i].nameGLSL == "fo_FragColor" )
                        {
                            prec = "highp";		// the raw depth _cszBuffer keeps, see R_GLSLReadsDepth
                        }
                        idStr precStr = prec[0] ? idStr(prec) + " " : idStr("");

                        if( vkGLSL )
                        {
                            program += va( "layout( location = %i ) out %s%s %s;\n", i, precStr.c_str(), varsOut[i].type.c_str(), varsOut[i].nameGLSL.c_str() );
                        }
                        else
                        {
                            program += "out " + precStr + varsOut[i].type + " " + varsOut[i].nameGLSL + ";\n";
                        }
                    }
                }
                continue;
            }
        }


        if( token == "static" )
        {
            program += ( token.linesCrossed > 0 ) ? newline : ( token.WhiteSpaceBeforeToken() > 0 ? " " : "" );
            src.SkipWhiteSpace( true );
            continue;
        }


        if( token == ":" )
        {
            if( src.CheckTokenString( "register" ) )
            {
                src.SkipUntilString( ";" );
                program += ";";
                continue;
            }
        }


        if( token == "void" && src.CheckTokenString( "main" ) )
        {
            src.ExpectTokenString( "(" );
            while( src.ReadToken( &token ) )
            {
                if( token == ")" )
                {
                    break;
                }
            }

            program += "\nvoid main()";
            inMain = true;
            continue;
        }


        if( token == "const" && inMain )
        {
            program += ( token.linesCrossed > 0 ) ? newline : ( token.WhiteSpaceBeforeToken() > 0 ? " " : "" );
            src.SkipWhiteSpace( true );
            continue;
        }


        if( token == "{" )
        {
            program += ( token.linesCrossed > 0 ) ? newline : ( token.WhiteSpaceBeforeToken() > 0 ? " " : "" );
            program += "{";

            ID_INT len = Min( idStr::Length( newline ) + 1, (ID_INT)sizeof( newline ) - 1 );
            newline[len - 1] = '\t';
            newline[len - 0] = '\0';


            if( inMain && !justEnteredMain && ( stage == SHADER_STAGE_VERTEX ) && vkGLSL )
            {
                program += "\n\tvec4 position4 = vec4( in_Position, 1.0 );\n";
                justEnteredMain = true;
            }

            continue;
        }
        if( token == "}" )
        {
            ID_INT len = Max( idStr::Length( newline ) - 1, (ID_INT)0 );
            newline[len] = '\0';

            program += ( token.linesCrossed > 0 ) ? newline : ( token.WhiteSpaceBeforeToken() > 0 ? " " : "" );
            program += "}";
            continue;
        }


        // keep tex2D() instead of texture() so the lit surface programs get the biased one from the fragment insert
        if( textureLodBias && token.Cmp( "tex2D" ) == 0 )
        {
            program += ( token.linesCrossed > 0 ) ? newline : ( token.WhiteSpaceBeforeToken() > 0 ? " " : "" );
            program += token;
            continue;
        }

        bool foundType = false;
        for( int i = 0; typeConversion[i].typeCG != NULL; i++ )
        {
            if( token.Cmp( typeConversion[i].typeCG ) == 0 )
            {
                program += ( token.linesCrossed > 0 ) ? newline : ( token.WhiteSpaceBeforeToken() > 0 ? " " : "" );
                // Preserve HLSL half precision on GLES. It reduces FP32 work and
                // register pressure on mobile tile-based GPUs. Constructors stay unqualified.
                const bool isHalfType = ( token == "half" || token == "half2" || token == "half3" || token == "half4" );
                if( isHalfType && glConfig.driverType == GLDRV_OPENGL_MESA && !src.PeekTokenString( "(" ) )
                {
                    program += "mediump ";
                }
                program += typeConversion[i].typeGLSL;
                foundType = true;
                break;
            }
        }
        if( foundType )
        {
            continue;
        }



        bool isUniform = false;
        for( int i = 0; i < uniformList.Num(); i++ )
        {
            if( token == uniformList[i] )
            {
                program += ( token.linesCrossed > 0 ) ? newline : ( token.WhiteSpaceBeforeToken() > 0 ? " " : "" );



                if( idStr::Cmp( uniformList[i].c_str(), "rpShadowMatrices" ) == 0 )
                {
                    if( vkGLSL )
                    {
                        program += va( "%s[ ", uniformList[i].c_str() );
                    }
                    else
                    {

                        program += va( "%s[%d + ", uniformArrayName, i );
                    }

                    if( src.ExpectTokenString( "[" ) )
                    {
                        idStr uniformIndexing;

                        while( src.ReadToken( &token ) )
                        {
                            if( token == "]" )
                            {
                                break;
                            }

                            uniformIndexing += token;
                            uniformIndexing += " ";
                        }

                        program += uniformIndexing + "]";
                    }
                }
                else
                {
                    if( vkGLSL )
                    {
                        program += va( "%s", uniformList[i].c_str() );
                    }
                    else
                    {

                        program += va( "%s[%d]", uniformArrayName, i );
                    }


                    if( src.PeekTokenString( "[" ) )
                    {
                        src.ExpectTokenString( "[" );
                        idStr indexStr;
                        while( src.ReadToken( &token ) )
                        {
                            if( token == "]" )
                                break;
                            indexStr += token;
                            indexStr += " ";
                        }
                        program += "[" + indexStr + "]";
                    }
                }

                isUniform = true;
                break;
            }
        }
        if( isUniform )
        {
            continue;
        }


        if( src.CheckTokenString( "." ) )
        {
            if( token == "vertex" || token == "fragment" )
            {
                idToken member;
                src.ReadToken( &member );

                bool foundInOut = false;
                for( int i = 0; i < varsIn.Num(); i++ )
                {
                    if( member.Cmp( varsIn[i].nameCg ) == 0 )
                    {
                        program += ( token.linesCrossed > 0 ) ? newline : ( token.WhiteSpaceBeforeToken() > 0 ? " " : "" );

                        /*
                        RB: HACK use position4 instead of in_Position directly
                        because I can't figure out how to do strides with Vulkan
                        */
                        if( vkGLSL && ( varsIn[i].nameGLSL == "in_Position" ) )
                        {
                            program += "position4";
                        }
                        else
                        {
                            program += varsIn[i].nameGLSL;
                        }
                        foundInOut = true;
                        break;
                    }
                }
                if( !foundInOut )
                {
                    src.Error( "invalid input parameter %s.%s", token.c_str(), member.c_str() );
                    program += ( token.linesCrossed > 0 ) ? newline : ( token.WhiteSpaceBeforeToken() > 0 ? " " : "" );
                    program += token;
                    program += ".";
                    program += member;
                }
                continue;
            }

            if( token == "result" )
            {
                idToken member;
                src.ReadToken( &member );

                bool foundInOut = false;
                for( int i = 0; i < varsOut.Num(); i++ )
                {
                    if( member.Cmp( varsOut[i].nameCg ) == 0 )
                    {
                        program += ( token.linesCrossed > 0 ) ? newline : ( token.WhiteSpaceBeforeToken() > 0 ? " " : "" );
                        program += varsOut[i].nameGLSL;
                        foundInOut = true;
                        break;
                    }
                }
                if( !foundInOut )
                {
                    src.Error( "invalid output parameter %s.%s", token.c_str(), member.c_str() );
                    program += ( token.linesCrossed > 0 ) ? newline : ( token.WhiteSpaceBeforeToken() > 0 ? " " : "" );
                    program += token;
                    program += ".";
                    program += member;
                }
                continue;
            }

            program += ( token.linesCrossed > 0 ) ? newline : ( token.WhiteSpaceBeforeToken() > 0 ? " " : "" );
            program += token;
            program += ".";
            continue;
        }


        bool foundFunction = false;
        for( int i = 0; builtinConversion[i].nameCG != NULL; i++ )
        {
            if( token.Cmp( builtinConversion[i].nameCG ) == 0 )
            {
                program += ( token.linesCrossed > 0 ) ? newline : ( token.WhiteSpaceBeforeToken() > 0 ? " " : "" );
                program += builtinConversion[i].nameGLSL;
                foundFunction = true;
                break;
            }
        }
        if( foundFunction )
        {
            continue;
        }

        program += ( token.linesCrossed > 0 ) ? newline : ( token.WhiteSpaceBeforeToken() > 0 ? " " : "" );
        program += token;
    }

    idStr out;


    idStr filenameHint = "// filename " + idStr( name ) + "\n";


    if( stage == SHADER_STAGE_VERTEX )
    {
        switch( glConfig.driverType )
        {
            case GLDRV_OPENGL_MESA:
            {
                out.ReAllocate( idStr::Length( vertexInsert_GLSL_ES_3_00 ) + in.Length() * 2, false );
                idStr p(vertexInsert_GLSL_ES_3_00);
                p.Insert(filenameHint, p.Find('\n') + 1);
                out.Append(p);
                break;
            }

            default:
            {
#ifndef USE_VULKAN
                int glslVersion = glConfig.glVersion >= 3.3f ? glConfig.glVersion * 100 : 150;
                int major = (glslVersion / 100) * 100;
                int minor = round((glslVersion - major) / 10.0f) * 10;
                glslVersion = major + minor;
#else
                int glslVersion = 450;
#endif

                char* tvertexInsert = new char[idStr::Length(vertexInsert) + 16];
                sprintf(tvertexInsert, vertexInsert, glslVersion);
                out.ReAllocate( idStr::Length( tvertexInsert ) + in.Length() * 2, false );
                out += filenameHint;
                out += tvertexInsert;
                delete[] tvertexInsert;
                break;
            }
        }


    }
    else
    {
        switch( glConfig.driverType )
        {
            case GLDRV_OPENGL_MESA:
            {
                out.ReAllocate( idStr::Length( fragmentInsert_GLSL_ES_3_00 ) + in.Length() * 2, false );
                idStr p(fragmentInsert_GLSL_ES_3_00);
                if( textureLodBias )
                {
                    p.Replace( GLSL_ES_TEX2D, GLSL_ES_TEX2D_LOD_BIAS );
                }
                if( readsDepth )
                {
                    // before the tex2D() helpers: their sampler parameters take the default precision too
                    p.Replace( "precision mediump sampler2D;\n", "precision highp sampler2D;\n" );
                }
                if( R_GLSLClipIsAlphaTest( name, stage ) && !( shaderFeatures & IDBIT( USE_ALPHA_TEST ) ) )
                {
                    p.Replace( GLSL_ES_CLIP, GLSL_ES_CLIP_NONE );	// no alpha test, no discard
                }
                p.Insert(filenameHint, p.Find('\n') + 1);
                out.Append(p);
                break;
            }

            default:
            {
#ifndef USE_VULKAN
                int glslVersion = glConfig.glVersion >= 3.3f ? glConfig.glVersion * 100 : 150;
                int major = (glslVersion / 100) * 100;
                int minor = round((glslVersion - major) / 10.0f) * 10;
                glslVersion = major + minor;
#else
                int glslVersion = 450;
#endif
                char* tfragmentInsert = new char[idStr::Length(fragmentInsert) + 16];
                sprintf(tfragmentInsert, fragmentInsert, glslVersion);
                out.ReAllocate( idStr::Length( tfragmentInsert ) + in.Length() * 2, false );
                out += filenameHint;
                out += tfragmentInsert;
                delete[] tfragmentInsert;
                break;
            }
        }
    }


    if( uniformList.Num() > 0 )
    {
        if( vkGLSL )
        {
            out += "\n";
            if( stage == SHADER_STAGE_VERTEX )
            {
                out += "layout( binding = 0 ) uniform UBOV {\n";
            }
            else
            {

                out += va( "layout( binding = %i ) uniform UBOF {\n", hasGPUSkinning ? 2 : 1 );
            }

            for( int i = 0; i < uniformList.Num(); i++ )
            {
                const char* prec = GetPrecisionForUniform( uniformList[i] );
                out += va( "\t%s vec4 %s", prec, uniformList[i].c_str() );

                // TODO fix this ugly hack
                if( uniformList[i] == "rpShadowMatrices" )
                {
                    out += "[6*4]";
                }

                out += ";\n";
            }
            out += "};\n";

            if( hasGPUSkinning && ( stage == SHADER_STAGE_VERTEX ) )
            {
                out += "\nlayout( binding = 1 ) uniform UBO_MAT {\n";
                out += "\t vec4 matrices[ 408 ];\n";
                out += "};\n";
            }
        }
        else
        {
            int extraSize = 0;
            for( int i = 0; i < uniformList.Num(); i++ )
            {
                if( idStr::Cmp( uniformList[i].c_str(), "rpShadowMatrices" ) == 0 )
                {
                    extraSize += ( 6 * 4 );
                }
            }

            out += va( "\nuniform vec4 %s[%d];\n", uniformArrayName, uniformList.Num() + extraSize );
        }
    }


    if( vkGLSL )
    {
        int bindingOffset = 1;

        if( hasGPUSkinning )
        {
            bindingOffset++;
        }

        if( uniformList.Num() > 0 )
        {
            bindingOffset++;
        }

        for( int i = 0; i < samplerList.Num(); i++ )
        {
            out += va( "layout( binding = %i ) uniform %s;\n", i + bindingOffset , samplerList[i].c_str() );
        }
    }

    out += program;


    out = ArmOptimizeShaderSafe( out );

    layout += "uniforms [\n";
    for( int i = 0; i < uniformList.Num(); i++ )
    {
        layout += "\t";
        layout += uniformList[i];
        layout += "\n";
    }
    layout += "]\n";

    layout += "bindings [\n";

    if( uniformList.Num() > 0 )
    {
        layout += "\tubo\n";
    }

    if( hasGPUSkinning && ( stage == SHADER_STAGE_VERTEX ) )
    {
        layout += "\tubo\n";
    }

    for( int i = 0; i < samplerList.Num(); i++ )
    {
        layout += "\tsampler\n";
    }
    layout += "]\n";

    return out;
}



/*
================================================================================================
idRenderProgManager::FindGLSLProgram
================================================================================================
*/
int	 idRenderProgManager::FindGLSLProgram( const char* name, int vIndex, int fIndex )
{
    for( int i = 0; i < renderProgs.Num(); ++i )
    {
        if( ( renderProgs[i].vertexShaderIndex == vIndex ) && ( renderProgs[i].fragmentShaderIndex == fIndex ) )
        {
            return i;
        }
    }

    renderProg_t program;
    program.name = name;
    int index = renderProgs.Append( program );
    LoadGLSLProgram( index, vIndex, fIndex );
    return index;
}

/*
================================================================================================
idRenderProgManager::GetGLSLParmName
================================================================================================
*/
const char* idRenderProgManager::GetGLSLParmName( int rp ) const
{
    assert( rp < RENDERPARM_TOTAL );
    return GLSLParmNames[ rp ];
}


const char* idRenderProgManager::GetGLSLMacroName( shaderFeature_t sf ) const
{
    assert( sf < MAX_SHADER_MACRO_NAMES );
    return GLSLMacroNames[ sf ];
}


/*
================================================================================================
idRenderProgManager::SetUniformValue
================================================================================================
*/
void idRenderProgManager::SetUniformValue( const renderParm_t rp, const float* value )
{
#if !defined(USE_VULKAN)
    // most parms are set again with the value they already have,
    // only a real change makes the programs that use the parm upload again
    if (memcmp(uniforms[rp].ToFloatPtr(), value, 4 * sizeof(float)) == 0)
    {
        return;
    }
    uniformChangeSerial[rp] = ++uniformSerial;
#endif
    for( int i = 0; i < 4; i++ )
    {
        uniforms[rp][i] = value[i];
    }
}


/*
================================================================================================
idRenderProgManager::ZeroUniforms
================================================================================================
*/
void idRenderProgManager::ZeroUniforms()
{
    memset( uniforms.Ptr(), 0, uniforms.Allocated() );
#if !defined(USE_VULKAN)
    ++uniformSerial;
    for( int i = 0; i < RENDERPARM_TOTAL; i++ )
    {
        uniformChangeSerial[i] = uniformSerial;
    }
#endif
}
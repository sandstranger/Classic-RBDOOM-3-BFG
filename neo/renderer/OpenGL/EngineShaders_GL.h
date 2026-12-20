/*
===========================================================================

Doom 3 BFG Edition GPL Source Code
Copyright (C) 1993-2012 id Software LLC, a ZeniMax Media company.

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

===========================================================================
*/

#ifndef __ENGINESHADERS_GL_H__
#define __ENGINESHADERS_GL_H__

/*
================================================================================================

GLSL ES PROGRAMS OF THE ENGINE

Programs written here as GLSL ES 3.20, not HLSL in the game data: the renderprogs on the device
can be older than the engine. Their names start with _engine, idRenderProgManager::LoadShader
takes the source from R_EngineShaderSource.

================================================================================================
*/

static const char* const engineShaderCommon =
	"precision highp float;\n"
	"precision highp int;\n"
	"\n"
	"#define PI 3.14159265358979323846\n"
	"\n";

static const char* const engineShaderColorFunctions =
	"float LinearValue( float u )\n"
	"{\n"
	"	return ( u <= 0.04045 ) ? u / 12.92 : pow( ( u + 0.055 ) / 1.055, 2.4 );\n"
	"}\n"
	"\n"
	"vec3 sRGBToLinearRGB( vec3 rgb )\n"
	"{\n"
	"#if defined( USE_LINEAR_RGB )\n"
	"	return vec3( LinearValue( rgb.r ), LinearValue( rgb.g ), LinearValue( rgb.b ) );\n"
	"#else\n"
	"	return rgb;\n"
	"#endif\n"
	"}\n"
	"\n";

/*
================================================================================================

FORWARD MULTI LIGHT INTERACTIONS

A surface is drawn once for up to LB_SLOTS light stages, blended one one like the interactions,
into the target of the view. The surface values (bump, diffuse and specular maps with their
stage colors and the vertex color) are computed once, every slot adds what interaction.ps or
interactionAmbient.ps would add for its light stage.

The slots are in lightbatch_ubo (binding 1), LB_VEC4S vec4 per slot, in view space
(see idRenderBackend::LightBatchAddEntries):
	0		origin xyz, w type: 0 no shadows, 1 ambient, 2 spot, 3 point, 4 parallel shadow mapped
	1..4	the volume, view space to the 0..1 cube of the light
	5..8	projection s t q and falloff s, with the texture matrix of the stage
	9		light color rgb, the specular is twice it like the interactions
	10		x shadow atlas texel size, y depth bias scale, z 1 when the cache atlas holds the maps
			(the triangles facing away from a light: a draw only has the triangles of the slots
			rpUser0 turns on, those whose interactions' light tris hold them)
	11		parallel light cascade distances
	12..35	view space to shadow atlas, 4 rows per side
An unused slot has a zero volume and adds nothing.

LB_SHADOWS builds the shadow map code in (interactionSM with the atlases), the programs without
it are used for the draws whose lights have no shadow maps.

================================================================================================
*/

static const char* const forwardLightsCommon =
	"#define LB_VEC4S 36\n"
	"layout( std140 ) uniform lightbatch_ubo\n"
	"{\n"
	"	vec4 lightBatch[ LB_SLOTS * LB_VEC4S ];\n"
	"};\n"
	"\n"
	"bool LB_Inside( int b, vec4 position )\n"
	"{\n"
	"	vec4 volume = vec4( dot( position, lightBatch[ b + 1 ] ), dot( position, lightBatch[ b + 2 ] ), dot( position, lightBatch[ b + 3 ] ), dot( position, lightBatch[ b + 4 ] ) );\n"
	"	return !( volume.w <= 0.0 || any( lessThan( volume.xyz, vec3( 0.0 ) ) ) || any( greaterThan( volume.xyz, vec3( volume.w ) ) ) );\n"
	"}\n"
	"\n"
	"vec3 g_viewNormal;	// the surface's normal in view space, for the shadow lookups' normal offset\n"
	"\n"
	"#if defined( LB_SHADOWS )\n"
	"uniform mediump sampler2DArrayShadow samp3;	// the shadow atlas of the frame\n"
	"uniform mediump sampler2DArrayShadow samp4;	// the shadow cache\n"
	"uniform mediump sampler2D samp5;				// jitter\n"
	"\n"
	// interactionSM.ps with TBR_MOBILE: a cubic B-spline over 4x4 texels in four bilinear compares; 0 in full shadow
	"float LB_PCF( mediump sampler2DArrayShadow atlas, vec4 shadowTexcoord, float texelSize )\n"
	"{\n"
	"	vec2 mapTexel = shadowTexcoord.xy / texelSize - 0.5;\n"
	"	vec2 cell = floor( mapTexel );\n"
	"	vec2 f = mapTexel - cell;\n"
	"	vec2 f2 = f * f;\n"
	"	vec2 f3 = f2 * f;\n"
	"	vec2 w1 = 0.6666667 - f2 + 0.5 * f3;\n"
	"	vec2 w3 = f3 * 0.1666667;\n"
	"	vec2 near = 0.1666667 - 0.5 * f + 0.5 * f2 - w3 + w1;\n"
	"	vec2 far = 1.0 - near;\n"
	"	vec2 tapNear = ( cell - 0.5 + w1 / near ) * texelSize;\n"
	"	vec2 tapFar = ( cell + 1.5 + w3 / far ) * texelSize;\n"
	"	return near.y * ( near.x * textureGrad( atlas, vec4( tapNear.x, tapNear.y, shadowTexcoord.w, shadowTexcoord.z ), vec2( 0.0 ), vec2( 0.0 ) )\n"
	"			+ far.x * textureGrad( atlas, vec4( tapFar.x, tapNear.y, shadowTexcoord.w, shadowTexcoord.z ), vec2( 0.0 ), vec2( 0.0 ) ) )\n"
	"		+ far.y * ( near.x * textureGrad( atlas, vec4( tapNear.x, tapFar.y, shadowTexcoord.w, shadowTexcoord.z ), vec2( 0.0 ), vec2( 0.0 ) )\n"
	"			+ far.x * textureGrad( atlas, vec4( tapFar.x, tapFar.y, shadowTexcoord.w, shadowTexcoord.z ), vec2( 0.0 ), vec2( 0.0 ) ) );\n"
	"}\n"
	"\n"
	"float LB_Shadow( int b, float type, vec4 position, float viewDepth, vec3 toLight )\n"
	"{\n"
	"	int shadowIndex = 0;\n"
	"	if( type == 3.0 )\n"
	"	{\n"
	"		vec3 toLightGlobal = vec3( dot( rpModelMatrixX.xyz, toLight ), dot( rpModelMatrixY.xyz, toLight ), dot( rpModelMatrixZ.xyz, toLight ) );\n"
	"		vec3 absToLightGlobal = abs( toLightGlobal );\n"
	"		if( absToLightGlobal.x >= absToLightGlobal.y && absToLightGlobal.x >= absToLightGlobal.z )\n"
	"		{\n"
	"			shadowIndex = ( toLightGlobal.x > 0.0 ) ? 1 : 0;\n"
	"		}\n"
	"		else if( absToLightGlobal.y >= absToLightGlobal.z )\n"
	"		{\n"
	"			shadowIndex = ( toLightGlobal.y > 0.0 ) ? 3 : 2;\n"
	"		}\n"
	"		else\n"
	"		{\n"
	"			shadowIndex = ( toLightGlobal.z > 0.0 ) ? 5 : 4;\n"
	"		}\n"
	"	}\n"
	"	else if( type == 4.0 )\n"
	"	{\n"
	"		vec4 cascades = lightBatch[ b + 11 ];\n"
	"		shadowIndex = int( viewDepth >= cascades.x ) + int( viewDepth >= cascades.y ) + int( viewDepth >= cascades.z ) + int( viewDepth >= cascades.w );\n"
	"	}\n"
	"\n"
	"	int m = b + 12 + shadowIndex * 4;\n"
	"	vec4 shadowParms = lightBatch[ b + 10 ];\n"
	"	vec4 shadowTexcoord = vec4( dot( position, lightBatch[ m ] ), dot( position, lightBatch[ m + 1 ] ), dot( position, lightBatch[ m + 2 ] ), dot( position, lightBatch[ m + 3 ] ) );\n"
	// interactionSM.ps's normal offset: r_shadowMapNormalOffset (rpJitterTexScale.w) texels of the map along the normal,
	// a texel's size there from the side's rows (the atlas texel over how fast the lookup moves across the map)
	"	float shadowW = max( abs( shadowTexcoord.w ), 0.000001 );\n"
	"	vec3 mapSlope = lightBatch[ m ].xyz - ( shadowTexcoord.x / shadowW ) * lightBatch[ m + 3 ].xyz;\n"
	"	float texelSize = shadowParms.x * shadowW / max( length( mapSlope ), 0.000001 );\n"
	"	vec4 offsetPosition = vec4( position.xyz + g_viewNormal * ( rpJitterTexScale.w * texelSize ), 1.0 );\n"
	"	shadowTexcoord = vec4( dot( offsetPosition, lightBatch[ m ] ), dot( offsetPosition, lightBatch[ m + 1 ] ), dot( offsetPosition, lightBatch[ m + 2 ] ), dot( offsetPosition, lightBatch[ m + 3 ] ) );\n"
	"	shadowTexcoord.xyz /= shadowTexcoord.w;\n"
	"	shadowTexcoord.z = shadowTexcoord.z * shadowParms.y;\n"
	// the atlases are a single layer
	"	shadowTexcoord.w = 0.0;\n"
	"\n"
	"	if( shadowParms.z > 0.5 )\n"
	"	{\n"
	"		return LB_PCF( samp4, shadowTexcoord, shadowParms.x );\n"
	"	}\n"
	"	return LB_PCF( samp3, shadowTexcoord, shadowParms.x );\n"
	"}\n"
	"#endif\n"
	"\n"
	// what the light stage of slot b adds to the pixel
	// lightVectorT: the vector to the light in the tangent space of the vertexes, interpolated, as interaction.vs
	// gives it (normal, viewVector in that space too), so the slot lights the pixel as its interaction would
	"mediump vec3 LB_Light( int b, mediump sampler2D falloffMap, mediump sampler2D projectionMap, vec4 position, mediump vec3 normal,\n"
	"			   mediump vec3 viewVector, vec3 lightVectorT, mediump vec3 albedo, mediump vec3 specular, float viewDepth )\n"
	"{\n"
	"	if( !LB_Inside( b, position ) )\n"
	"	{\n"
	"		return vec3( 0.0 );\n"
	"	}\n"
	"\n"
	"	vec4 origin = lightBatch[ b ];\n"
	"	float type = origin.w;\n"
	"	vec3 toLight = origin.xyz - position.xyz;\n"
	"\n"
	"	vec3 lightProjection = vec3( dot( position, lightBatch[ b + 5 ] ), dot( position, lightBatch[ b + 6 ] ), dot( position, lightBatch[ b + 7 ] ) );\n"
	"	float falloff = dot( position, lightBatch[ b + 8 ] );\n"
	"	mediump vec4 lightFalloff = textureLod( falloffMap, vec2( falloff, 0.5 ), 0.0 );\n"
	"	mediump vec4 lightProj = textureLod( projectionMap, lightProjection.xy / lightProjection.z, 0.0 );\n"
	"	mediump vec3 lightColorParm = lightBatch[ b + 9 ].rgb;\n"
	"\n"
	"	if( type == 1.0 )\n"
	"	{\n"
	// interactionAmbient.ps, the specular map of an ambient light is black
	"		return albedo * sRGBToLinearRGB( lightColorParm ) * lightProj.rgb * lightFalloff.rgb;\n"
	"	}\n"
	"\n"
	"	mediump vec3 lightVector = normalize( lightVectorT );\n"
	"	mediump float ldotN = clamp( dot( normal, lightVector ), 0.0, 1.0 );\n"
	"#if defined( USE_HALF_LAMBERT )\n"
	"	mediump float halfLdotN = dot( normal, lightVector ) * 0.5 + 0.5;\n"
	"	halfLdotN *= halfLdotN;\n"
	"	mediump float lambert = mix( ldotN, halfLdotN, 0.5 );\n"
	"#else\n"
	"	mediump float lambert = ldotN;\n"
	"#endif\n"
	"\n"
	"	mediump vec3 halfAngleVector = normalize( lightVector + viewVector );\n"
	"	mediump float hdotN = clamp( dot( halfAngleVector, normal ), 0.0, 1.0 );\n"
	"	mediump float specularBase2 = hdotN * hdotN;\n"
	"	mediump float specularBase4 = specularBase2 * specularBase2;\n"
	"	mediump float specularBase8 = specularBase4 * specularBase4;\n"
	"\n"
	"	mediump vec3 diffuseColor = albedo * sRGBToLinearRGB( lightColorParm );\n"
	"	mediump vec3 specularColor = specular * ( specularBase8 * specularBase2 ) * sRGBToLinearRGB( lightColorParm * 2.0 );\n"
	"	mediump vec3 lightColor = sRGBToLinearRGB( lightProj.rgb * lightFalloff.rgb );\n"
	"\n"
	"	mediump vec3 color = ( diffuseColor + specularColor ) * lambert * lightColor;\n"
	"#if defined( LB_SHADOWS )\n"
	// a pixel the slot leaves black takes no taps: zero times its shadow (LB_Shadow reads level 0 explicitly)
	"	if( type >= 2.0 && any( notEqual( color, vec3( 0.0 ) ) ) )\n"
	"	{\n"
	"		color *= LB_Shadow( b, type, position, viewDepth, toLight );\n"
	"	}\n"
	"#endif\n"
	"	return color;\n"
	"}\n"
	"\n";

static const renderParm_t forwardLightsVertexParms[] =
{
	RENDERPARM_MVPMATRIX_X,
	RENDERPARM_MVPMATRIX_Y,
	RENDERPARM_MVPMATRIX_Z,
	RENDERPARM_MVPMATRIX_W,
	RENDERPARM_MODELVIEWMATRIX_X,
	RENDERPARM_MODELVIEWMATRIX_Y,
	RENDERPARM_MODELVIEWMATRIX_Z,
	RENDERPARM_BUMPMATRIX_S,
	RENDERPARM_BUMPMATRIX_T,
	RENDERPARM_DIFFUSEMATRIX_S,
	RENDERPARM_DIFFUSEMATRIX_T,
	RENDERPARM_SPECULARMATRIX_S,
	RENDERPARM_SPECULARMATRIX_T,
	RENDERPARM_VERTEXCOLOR_MODULATE,
	RENDERPARM_VERTEXCOLOR_ADD,
};

// the position the same way as the depth pass, the draws test depth equal against it
static const char* const forwardLightsVertexShader =
	"in highp vec4 in_Position;\n"
	// the position code is the renderprogs' word for word (with invariant gl_Position): the depth pass and these draws
	// must give a vertex the same depth bit for bit, depth equal, and compilers only promise that for the same code
	"float dot4( vec4 a, vec4 b ) { return dot( a, b ); }\n"
	"in vec2 in_TexCoord;\n"
	"in vec4 in_Normal;\n"
	"in vec4 in_Tangent;\n"
	"in vec4 in_Color;\n"
	"in vec4 in_Color2;\n"
	"#if defined( USE_GPU_SKINNING )\n"
	"uniform matrices_ubo { vec4 matrices[408]; };\n"
	"#endif\n"
	// _instanced: the same chunk of slots on several entities of one model surface, each instance's MVP and model view
	// (DrawForwardLightBatches), as the uniforms are for a single draw
	"#if defined( USE_GPU_INSTANCING )\n"
	"in vec4 in_InstanceMVPX;\n"
	"in vec4 in_InstanceMVPY;\n"
	"in vec4 in_InstanceMVPZ;\n"
	"in vec4 in_InstanceMVPW;\n"
	"in vec4 in_InstanceModelViewX;\n"
	"in vec4 in_InstanceModelViewY;\n"
	"in vec4 in_InstanceModelViewZ;\n"
	"#define FORWARD_MVP_X in_InstanceMVPX\n"
	"#define FORWARD_MVP_Y in_InstanceMVPY\n"
	"#define FORWARD_MVP_Z in_InstanceMVPZ\n"
	"#define FORWARD_MVP_W in_InstanceMVPW\n"
	"#define FORWARD_MV_X in_InstanceModelViewX\n"
	"#define FORWARD_MV_Y in_InstanceModelViewY\n"
	"#define FORWARD_MV_Z in_InstanceModelViewZ\n"
	"#else\n"
	"#define FORWARD_MVP_X rpMVPmatrixX\n"
	"#define FORWARD_MVP_Y rpMVPmatrixY\n"
	"#define FORWARD_MVP_Z rpMVPmatrixZ\n"
	"#define FORWARD_MVP_W rpMVPmatrixW\n"
	"#define FORWARD_MV_X rpModelViewMatrixX\n"
	"#define FORWARD_MV_Y rpModelViewMatrixY\n"
	"#define FORWARD_MV_Z rpModelViewMatrixZ\n"
	"#endif\n"
	"\n"
	// the slots' origins in view space (lightBatch[ slot * 36 ].xyz), for the vectors to the lights below
	"layout( std140 ) uniform lightbatch_ubo\n"
	"{\n"
	"	vec4 lightBatch[ 4 * 36 ];\n"
	"};\n"
	"\n"
	"out highp vec4 vofi_TexCoordBumpDiffuse;\n"
	"out highp vec2 vofi_TexCoordSpecular;\n"
	"out highp vec3 vofi_ToLight0;\n"
	"out highp vec3 vofi_ToLight1;\n"
	"out highp vec3 vofi_ToLight2;\n"
	"out highp vec3 vofi_ToLight3;\n"
	"out highp vec3 vofi_ToView;\n"
	"out highp vec3 vofi_ViewPosition;\n"
	"out highp vec3 vofi_ViewNormal;\n"
	"out mediump vec4 vofi_Color;\n"
	"\n"
	"void main()\n"
	"{\n"
	"	vec4 vNormal = in_Normal * 2.0 - 1.0;\n"
	"	vec4 vTangent = in_Tangent * 2.0 - 1.0;\n"
	"	vec3 vBitangent = cross( vNormal.xyz, vTangent.xyz ) * vTangent.w;\n"
	"\n"
	"#if defined( USE_GPU_SKINNING )\n"
	"	float w0 = in_Color2.x;\n"
	"	float w1 = in_Color2.y;\n"
	"	float w2 = in_Color2.z;\n"
	"	float w3 = in_Color2.w;\n"
	"\n"
	"	vec4 matX, matY, matZ;\n"
	"	int joint = int( in_Color.x * 255.1 * 3.0 );\n"
	"	matX = matrices[ joint + 0 ] * w0;\n"
	"	matY = matrices[ joint + 1 ] * w0;\n"
	"	matZ = matrices[ joint + 2 ] * w0;\n"
	"\n"
	"	joint = int( in_Color.y * 255.1 * 3.0 );\n"
	"	matX += matrices[ joint + 0 ] * w1;\n"
	"	matY += matrices[ joint + 1 ] * w1;\n"
	"	matZ += matrices[ joint + 2 ] * w1;\n"
	"\n"
	"	joint = int( in_Color.z * 255.1 * 3.0 );\n"
	"	matX += matrices[ joint + 0 ] * w2;\n"
	"	matY += matrices[ joint + 1 ] * w2;\n"
	"	matZ += matrices[ joint + 2 ] * w2;\n"
	"\n"
	"	joint = int( in_Color.w * 255.1 * 3.0 );\n"
	"	matX += matrices[ joint + 0 ] * w3;\n"
	"	matY += matrices[ joint + 1 ] * w3;\n"
	"	matZ += matrices[ joint + 2 ] * w3;\n"
	"\n"
	"	vec3 normal = normalize( vec3( dot( matX.xyz, vNormal.xyz ), dot( matY.xyz, vNormal.xyz ), dot( matZ.xyz, vNormal.xyz ) ) );\n"
	"	vec3 tangent = normalize( vec3( dot( matX.xyz, vTangent.xyz ), dot( matY.xyz, vTangent.xyz ), dot( matZ.xyz, vTangent.xyz ) ) );\n"
	"	vec3 bitangent = normalize( vec3( dot( matX.xyz, vBitangent ), dot( matY.xyz, vBitangent ), dot( matZ.xyz, vBitangent ) ) );\n"
	"	vec4 modelPosition;\n"
	"	modelPosition.x = dot4( matX, in_Position );\n"
	"	modelPosition.y = dot4( matY, in_Position );\n"
	"	modelPosition.z = dot4( matZ, in_Position );\n"
	"	modelPosition.w = 1.0;\n"
	"#else\n"
	"	vec4 modelPosition = in_Position;\n"
	"	vec3 normal = vNormal.xyz;\n"
	"	vec3 tangent = vTangent.xyz;\n"
	"	vec3 bitangent = vBitangent;\n"
	"#endif\n"
	"\n"
	"	gl_Position.x = dot4( modelPosition, FORWARD_MVP_X );\n"
	"	gl_Position.y = dot4( modelPosition, FORWARD_MVP_Y );\n"
	"	gl_Position.z = dot4( modelPosition, FORWARD_MVP_Z );\n"
	"	gl_Position.w = dot4( modelPosition, FORWARD_MVP_W );\n"
	"\n"
	"	vec4 texCoord = vec4( in_TexCoord.xy, 0.0, 1.0 );\n"
	"	vofi_TexCoordBumpDiffuse = vec4( dot( texCoord, rpBumpMatrixS ), dot( texCoord, rpBumpMatrixT ), dot( texCoord, rpDiffuseMatrixS ), dot( texCoord, rpDiffuseMatrixT ) );\n"
	"	vofi_TexCoordSpecular = vec2( dot( texCoord, rpSpecularMatrixS ), dot( texCoord, rpSpecularMatrixT ) );\n"
	"\n"
	// interaction.vs: the vectors to the light and to the eye in the tangent space of the vertex (the tangents as the
	// vertex has them, the vector to the eye normalized first), here from view space: the view matrix keeps the dot
	// products, a scaled model scales all three alike
	"	vec3 viewTangent = vec3( dot( FORWARD_MV_X.xyz, tangent ), dot( FORWARD_MV_Y.xyz, tangent ), dot( FORWARD_MV_Z.xyz, tangent ) );\n"
	"	vec3 viewBitangent = vec3( dot( FORWARD_MV_X.xyz, bitangent ), dot( FORWARD_MV_Y.xyz, bitangent ), dot( FORWARD_MV_Z.xyz, bitangent ) );\n"
	"	vec3 viewNormal = vec3( dot( FORWARD_MV_X.xyz, normal ), dot( FORWARD_MV_Y.xyz, normal ), dot( FORWARD_MV_Z.xyz, normal ) );\n"
	"	vofi_ViewPosition = vec3( dot( modelPosition, FORWARD_MV_X ), dot( modelPosition, FORWARD_MV_Y ), dot( modelPosition, FORWARD_MV_Z ) );\n"
	"	vofi_ViewNormal = viewNormal;\n"
	"	vec3 toLight = lightBatch[ 0 * 36 ].xyz - vofi_ViewPosition;\n"
	"	vofi_ToLight0 = vec3( dot( viewTangent, toLight ), dot( viewBitangent, toLight ), dot( viewNormal, toLight ) );\n"
	"	toLight = lightBatch[ 1 * 36 ].xyz - vofi_ViewPosition;\n"
	"	vofi_ToLight1 = vec3( dot( viewTangent, toLight ), dot( viewBitangent, toLight ), dot( viewNormal, toLight ) );\n"
	"	toLight = lightBatch[ 2 * 36 ].xyz - vofi_ViewPosition;\n"
	"	vofi_ToLight2 = vec3( dot( viewTangent, toLight ), dot( viewBitangent, toLight ), dot( viewNormal, toLight ) );\n"
	"	toLight = lightBatch[ 3 * 36 ].xyz - vofi_ViewPosition;\n"
	"	vofi_ToLight3 = vec3( dot( viewTangent, toLight ), dot( viewBitangent, toLight ), dot( viewNormal, toLight ) );\n"
	"	vec3 toView = normalize( -vofi_ViewPosition );\n"
	"	vofi_ToView = vec3( dot( viewTangent, toView ), dot( viewBitangent, toView ), dot( viewNormal, toView ) );\n"
	"\n"
	// interaction.vs: the skinned models have no vertex color
	"#if defined( USE_GPU_SKINNING )\n"
	"	vofi_Color = vec4( 1.0 );\n"
	"#else\n"
	"	vofi_Color = in_Color * rpVertexColorModulate + rpVertexColorAdd;\n"
	"#endif\n"
	"}\n";

static const renderParm_t forwardLightsFragmentParms[] =
{
	RENDERPARM_DIFFUSEMODIFIER,		// color of the diffuse stage
	RENDERPARM_SPECULARMODIFIER,	// color of the specular stage
	RENDERPARM_SCREENCORRECTIONFACTOR,
	RENDERPARM_JITTERTEXSCALE,
	RENDERPARM_JITTERTEXOFFSET,
	RENDERPARM_MODELMATRIX_X,		// view space to world space
	RENDERPARM_MODELMATRIX_Y,
	RENDERPARM_MODELMATRIX_Z,
	RENDERPARM_USER0,				// the slots the draw lights, 1 on (DrawForwardLightBatches)
};

static const char* const forwardLightsFragmentShader =
	"uniform mediump sampler2D samp0;	// bump map\n"
	"uniform mediump sampler2D samp1;	// specular map\n"
	"uniform mediump sampler2D samp2;	// diffuse map, YCoCg\n"
	"uniform mediump sampler2D samp6;	// falloff and projection of slot 0\n"
	"uniform mediump sampler2D samp7;\n"
	"uniform mediump sampler2D samp8;\n"
	"uniform mediump sampler2D samp9;\n"
	"uniform mediump sampler2D samp10;\n"
	"uniform mediump sampler2D samp11;\n"
	"uniform mediump sampler2D samp12;\n"
	"uniform mediump sampler2D samp13;\n"
	"uniform float " TEXTURE_LOD_BIAS_UNIFORM_NAME ";\n"
	"\n"
	"in highp vec4 vofi_TexCoordBumpDiffuse;\n"
	"in highp vec2 vofi_TexCoordSpecular;\n"
	"in highp vec3 vofi_ToLight0;\n"
	"in highp vec3 vofi_ToLight1;\n"
	"in highp vec3 vofi_ToLight2;\n"
	"in highp vec3 vofi_ToLight3;\n"
	"in highp vec3 vofi_ToView;\n"
	"in highp vec3 vofi_ViewPosition;\n"
	"in highp vec3 vofi_ViewNormal;\n"
	"in mediump vec4 vofi_Color;\n"
	"\n"
	"layout( location = 0 ) out mediump vec4 fo_Color;\n"
	"\n"
	"mediump vec3 ConvertYCoCgToRGB( mediump vec4 YCoCg )\n"
	"{\n"
	"	YCoCg.z = ( YCoCg.z * 31.875 ) + 1.0;\n"
	"	YCoCg.z = 1.0 / YCoCg.z;\n"
	"	YCoCg.xy *= YCoCg.z;\n"
	"	mediump vec3 rgbColor;\n"
	"	rgbColor.x = dot( YCoCg, vec4( 1.0, -1.0, 0.0, 1.0 ) );\n"
	"	rgbColor.y = dot( YCoCg, vec4( 0.0, 1.0, -0.50196078, 1.0 ) );\n"
	"	rgbColor.z = dot( YCoCg, vec4( -1.0, -1.0, 1.00392156, 1.0 ) );\n"
	"	return rgbColor;\n"
	"}\n"
	"\n"
	"void main()\n"
	"{\n"
	"	vec4 position = vec4( vofi_ViewPosition, 1.0 );\n"
	"	g_viewNormal = normalize( vofi_ViewNormal );\n"
	"\n"
	// everything with implicit derivatives first, LB_Light returns early for some pixels
	"	mediump vec4 bumpMap = texture( samp0, vofi_TexCoordBumpDiffuse.xy, " TEXTURE_LOD_BIAS_UNIFORM_NAME " );\n"
	"	mediump vec4 YCoCG = texture( samp2, vofi_TexCoordBumpDiffuse.zw, " TEXTURE_LOD_BIAS_UNIFORM_NAME " );\n"
	"	mediump vec4 specMapSRGB = texture( samp1, vofi_TexCoordSpecular, " TEXTURE_LOD_BIAS_UNIFORM_NAME " );\n"
	"\n"
	"	mediump vec3 diffuseMap = sRGBToLinearRGB( ConvertYCoCgToRGB( YCoCG ) );\n"
	"	mediump vec3 specMap = sRGBToLinearRGB( specMapSRGB.rgb );\n"
	"\n"
	"	mediump vec3 localNormal;\n"
	"	localNormal.xy = bumpMap.wy - 0.5;\n"
	"	localNormal.z = sqrt( abs( dot( localNormal.xy, localNormal.xy ) - 0.25 ) );\n"
	"	localNormal = normalize( localNormal );\n"
	"\n"
	// the lighting in tangent space, as interaction.ps
	"	mediump vec3 normal = localNormal;\n"
	"\n"
	// interaction.ps multiplies the sum with the vertex color, the same as both of them
	"	mediump vec3 albedo = diffuseMap * sRGBToLinearRGB( rpDiffuseModifier.rgb ) * vofi_Color.rgb;\n"
	"	mediump vec3 specular = specMap * sRGBToLinearRGB( rpSpecularModifier.rgb ) * vofi_Color.rgb;\n"
	"\n"
	"	mediump vec3 viewVector = normalize( vofi_ToView );\n"
	"	float viewDepth = -vofi_ViewPosition.z;\n"
	"\n"
	// the slots the draw's triangles get (rpUser0, DrawForwardLightBatches): those whose interactions draw them
	"	mediump vec3 color = vec3( 0.0 );\n"
	"	if( rpUser0.x > 0.5 )\n"
	"	{\n"
	"		color += LB_Light( 0 * LB_VEC4S, samp6, samp7, position, normal, viewVector, vofi_ToLight0, albedo, specular, viewDepth );\n"
	"	}\n"
	"	if( rpUser0.y > 0.5 )\n"
	"	{\n"
	"		color += LB_Light( 1 * LB_VEC4S, samp8, samp9, position, normal, viewVector, vofi_ToLight1, albedo, specular, viewDepth );\n"
	"	}\n"
	"	if( rpUser0.z > 0.5 )\n"
	"	{\n"
	"		color += LB_Light( 2 * LB_VEC4S, samp10, samp11, position, normal, viewVector, vofi_ToLight2, albedo, specular, viewDepth );\n"
	"	}\n"
	"	if( rpUser0.w > 0.5 )\n"
	"	{\n"
	"		color += LB_Light( 3 * LB_VEC4S, samp12, samp13, position, normal, viewVector, vofi_ToLight3, albedo, specular, viewDepth );\n"
	"	}\n"
	"\n"
	"	fo_Color = vec4( color, 1.0 );\n"
	"}\n";

/*
================================================================================================

SHADOW CACHE COPY

The static casters of a light from the shadow cache into its frame atlas tile, under the dynamic
casters drawn next. The viewport is the destination tile; rpUser0.z the cache texels per tile texel
(1, or about 2 for a tile a step below its light's LOD), rpUser0.xy the source's corner less the
destination's times z. A smaller tile takes the cache texel at its own texel's centre: the light's
projection does not depend on the tile's size, the depth is the one drawn at that point.

================================================================================================
*/

static const renderParm_t shadowCopyFragmentParms[] =
{
	RENDERPARM_USER0,
};

static const char* const screenQuadVertexShader =
	"in vec4 in_Position;\n"
	"\n"
	"void main()\n"
	"{\n"
	"	gl_Position = vec4( in_Position.xy, 0.0, 1.0 );\n"
	"}\n";

static const char* const shadowCopyFragmentShader =
	"uniform highp sampler2DArray samp0;	// the shadow cache, bound with a sampler without depth compare\n"
	"\n"
	"void main()\n"
	"{\n"
	"	ivec2 texel = ivec2( gl_FragCoord.xy * rpUser0.z + rpUser0.xy );\n"
	"	gl_FragDepth = texelFetch( samp0, ivec3( texel, 0 ), 0 ).x;\n"
	"}\n";

/*
================================================================================================

SHADOW CACHE COPIES AS INSTANCES

Every copy of a frame atlas pass in one draw (idRenderBackend::DrawShadowCacheCopies): an instance a
tile, its quad from gl_VertexID (glDrawArraysInstanced, six vertexes an instance) over the tile's
rectangle of the target's clip space, the copy's parms (rpUser0 of the copy above) flat to the pixels.

================================================================================================
*/

static const char* const shadowCopyInstancedVertexShader =
	"in vec4 in_InstanceMVPX;	// the frame tile in the target's clip space: x0, y0, x1, y1\n"
	"in vec4 in_InstanceMVPY;	// the copy: xy the cache texel of window texel 0 (the frame tile's corner scaled off), z the scale\n"
	"flat out vec4 v_copy;\n"
	"\n"
	"void main()\n"
	"{\n"
	"	const vec2 corners[6] = vec2[6]( vec2( 0.0, 0.0 ), vec2( 1.0, 0.0 ), vec2( 0.0, 1.0 ), vec2( 0.0, 1.0 ), vec2( 1.0, 0.0 ), vec2( 1.0, 1.0 ) );\n"
	"	vec2 corner = corners[gl_VertexID % 6];\n"
	"	gl_Position = vec4( mix( in_InstanceMVPX.xy, in_InstanceMVPX.zw, corner ), 0.0, 1.0 );\n"
	"	v_copy = in_InstanceMVPY;\n"
	"}\n";

static const char* const shadowCopyInstancedFragmentShader =
	"uniform highp sampler2DArray samp0;	// the shadow cache, bound with a sampler without depth compare\n"
	"flat in vec4 v_copy;\n"
	"\n"
	"void main()\n"
	"{\n"
	"	ivec2 texel = ivec2( gl_FragCoord.xy * v_copy.z + v_copy.xy );\n"
	"	gl_FragDepth = texelFetch( samp0, ivec3( texel, 0 ), 0 ).x;\n"
	"}\n";

/*
================================================================================================

SHADOW CASTERS IN TILES

The casters of every light and side of a shadow atlas pass (or of a shadow cache rebuild) in one
instanced draw per geometry and alpha tested stage (idRenderBackend::DrawTileCasters), where every
light side drew its own: an instance a caster, light and side. The instance's MVP is the side's,
its clip space is mapped into the tile's share of the target (the whole target is the viewport) and
clipped to the tile's rectangle with gl_ClipDistance (GL_EXT_clip_cull_distance), as the side's own
viewport and scissor kept it. _alphatest: the alpha tested stage's texture, as texture_color's
_alphatest variant tests it with vertex colour ignored (the stage alpha in rpColor).

================================================================================================
*/

static const renderParm_t tileCasterVertexParms[] =
{
	RENDERPARM_TEXTUREMATRIX_S,
	RENDERPARM_TEXTUREMATRIX_T,
};

static const renderParm_t tileCasterFragmentParms[] =
{
	RENDERPARM_COLOR,
	RENDERPARM_ALPHA_TEST,
};

static const char* const tileCasterVertexShader =
	"in vec4 in_Position;\n"
	"in vec4 in_InstanceMVPX;\n"
	"in vec4 in_InstanceMVPY;\n"
	"in vec4 in_InstanceMVPZ;\n"
	"in vec4 in_InstanceMVPW;\n"
	"in vec4 in_InstanceModelViewX;	// the tile: xy its share of the target's clip space, zw its centre there\n"
	"in vec4 in_InstanceModelViewY;	// the rectangle it is clipped to, the target's clip space: x0, y0, x1, y1\n"
	"#if defined( ALPHA_TEST )\n"
	"in vec2 in_TexCoord;\n"
	"out vec2 v_texCoord;\n"
	"#endif\n"
	"\n"
	"void main()\n"
	"{\n"
	"	vec4 clip = vec4( dot( in_Position, in_InstanceMVPX ), dot( in_Position, in_InstanceMVPY ),\n"
	"		dot( in_Position, in_InstanceMVPZ ), dot( in_Position, in_InstanceMVPW ) );\n"
	"	vec4 p = vec4( clip.xy * in_InstanceModelViewX.xy + in_InstanceModelViewX.zw * clip.w, clip.z, clip.w );\n"
	"	gl_Position = p;\n"
	"	gl_ClipDistance[0] = p.x - in_InstanceModelViewY.x * p.w;\n"
	"	gl_ClipDistance[1] = in_InstanceModelViewY.z * p.w - p.x;\n"
	"	gl_ClipDistance[2] = p.y - in_InstanceModelViewY.y * p.w;\n"
	"	gl_ClipDistance[3] = in_InstanceModelViewY.w * p.w - p.y;\n"
	"#if defined( ALPHA_TEST )\n"
	"	vec4 st = vec4( in_TexCoord.xy, 0.0, 1.0 );\n"
	"	v_texCoord = vec2( dot( st, rpTextureMatrixS ), dot( st, rpTextureMatrixT ) );\n"
	"#endif\n"
	"}\n";

static const char* const tileCasterFragmentShader =
	"#if defined( ALPHA_TEST )\n"
	"uniform sampler2D samp0;\n"
	"in vec2 v_texCoord;\n"
	"#endif\n"
	"\n"
	"void main()\n"
	"{\n"
	"#if defined( ALPHA_TEST )\n"
	"	if( texture( samp0, v_texCoord ).a * rpColor.a < rpAlphaTest.x )\n"
	"	{\n"
	"		discard;\n"
	"	}\n"
	"#endif\n"
	"}\n";

/*
================================================================================================

STENCIL VOLUME BATCHES

Up to SB_VOLUMES stencil volumes of a light in one draw (idRenderBackend::DrawStencilShadowBatch): their
shadow vertexes share a buffer, so nothing changes between their draws and the multi draw indirect queue
takes them as one. lightbatch_ubo holds each volume's local light origin and MVP rows (shadow.vs's
rpLocalLightOrigin and rpMVPmatrix*), then the volumes' first vertexes in the buffer, ascending, four a
vec4 (the unused ones past every vertex). A vertex's volume is the last whose first vertex is at most
gl_VertexID (each draw's base vertex is its volume's first vertex). The position is shadow.vs's word for
word, with the values its own draw would have as uniforms: the same position to the bit.

================================================================================================
*/

static const char* const shadowBatchVertexShader =
	"#define SB_VOLUMES 32\n"
	"layout( std140 ) uniform lightbatch_ubo\n"
	"{\n"
	"	vec4 lightBatch[ SB_VOLUMES * 5 + SB_VOLUMES / 4 ];\n"
	"};\n"
	"float dot4( vec4 a, vec4 b ) { return dot( a, b ); }\n"
	"in highp vec4 in_Position;\n"
	"\n"
	"void main()\n"
	"{\n"
	"	int k = 0;\n"
	"	float vertex = float( gl_VertexID );\n"
	"	for( int step = SB_VOLUMES / 2; step > 0; step >>= 1 )\n"
	"	{\n"
	"		int c = k + step;\n"
	"		if( lightBatch[ SB_VOLUMES * 5 + ( c >> 2 ) ][ c & 3 ] <= vertex )\n"
	"		{\n"
	"			k = c;\n"
	"		}\n"
	"	}\n"
	"	vec4 localLightOrigin = lightBatch[ k * 5 ];\n"
	"	vec4 vPos = in_Position - localLightOrigin;\n"
	"	vPos = ( vPos.wwww * localLightOrigin ) + vPos;\n"
	"	gl_Position.x = dot4( vPos, lightBatch[ k * 5 + 1 ] );\n"
	"	gl_Position.y = dot4( vPos, lightBatch[ k * 5 + 2 ] );\n"
	"	gl_Position.z = dot4( vPos, lightBatch[ k * 5 + 3 ] );\n"
	"	gl_Position.w = dot4( vPos, lightBatch[ k * 5 + 4 ] );\n"
	"}\n";

// the volumes count in the stencil only, colour writes off (shadow.ps's output goes nowhere)
static const char* const shadowBatchFragmentShader =
	"void main()\n"
	"{\n"
	"}\n";

/*
================================================================================================

TILE SSAO

The SSAO of Android, made for tile based GPUs (idRenderBackend::TileSSAOPrepass / TileSSAOApply): before the
render pass of the view begins, a depth pass at half the screen's size a side (TILE_SSAO_DIVISOR), the occlusion (SAO, McGuire et al. 2012:
the taps on a spiral within a radius of a metre, the normal from the depth) and a separable blur that stops at
depth edges, all at that size; in the view's render pass one full screen draw multiplies the scene by it, read
filtered. No pass of the view is split, no target of the scene is read.

================================================================================================
*/

static const renderParm_t tileSSAOFragmentParms[] =
{
	RENDERPARM_USER0,
	RENDERPARM_USER1,
	RENDERPARM_MODELMATRIX_X,
	RENDERPARM_MODELMATRIX_Y,
	RENDERPARM_MODELMATRIX_Z,
	RENDERPARM_MODELMATRIX_W,
};

static const char* const tileSSAOFragmentShader =
	"uniform highp sampler2D samp0;	// _ssaoDepth: the depth of the view at half its size\n"
	"\n"
	"layout( location = 0 ) out highp vec4 fo_Color;\n"
	"\n"
	"// rpUser0: x the pixels a unit long object a unit away covers, y the radius and z the bias (units), w the intensity\n"
	"// rpUser1: xy the view's corner in the target, zw one over its size\n"
	"// rpModelMatrixX..W: NDC to camera space\n"
	"const int NUM_TAPS = 8;\n"
	"const float NUM_SPIRAL_TURNS = 5.0;		// prime, the taps don't line up\n"
	"const float MIN_RADIUS = 1.5;			// pixels: a smaller disk has no taps but the pixel's own\n"
	"const float MAX_RADIUS = 48.0;			// pixels: a near surface does not sample half the screen\n"
	"\n"
	"ivec2 viewMin;\n"
	"ivec2 viewMax;\n"
	"\n"
	"vec3 CameraPosition( ivec2 p, float depth )\n"
	"{\n"
	"	vec4 ndc = vec4( ( vec2( p ) + 0.5 - rpUser1.xy ) * rpUser1.zw * 2.0 - 1.0, depth * 2.0 - 1.0, 1.0 );\n"
	"	vec4 c = vec4( dot( ndc, rpModelMatrixX ), dot( ndc, rpModelMatrixY ), dot( ndc, rpModelMatrixZ ), dot( ndc, rpModelMatrixW ) );\n"
	"	return c.xyz / c.w;\n"
	"}\n"
	"\n"
	"vec3 CameraPositionAt( ivec2 p )\n"
	"{\n"
	"	p = clamp( p, viewMin, viewMax );\n"
	"	return CameraPosition( p, texelFetch( samp0, p, 0 ).r );\n"
	"}\n"
	"\n"
	"void main()\n"
	"{\n"
	"	viewMin = ivec2( rpUser1.xy );\n"
	"	viewMax = ivec2( rpUser1.xy + 1.0 / rpUser1.zw + 0.5 ) - 1;\n"
	"	ivec2 p = clamp( ivec2( gl_FragCoord.xy ), viewMin, viewMax );\n"
	"\n"
	"	float depth = texelFetch( samp0, p, 0 ).r;\n"
	"	if( depth >= 0.99999 )\n"
	"	{\n"
	"		fo_Color = vec4( 1.0 );\n"
	"		return;\n"
	"	}\n"
	"	vec3 C = CameraPosition( p, depth );\n"
	"\n"
	"	// the normal from the neighbours, on each axis from the side nearer in depth: none across an edge\n"
	"	vec3 l = CameraPositionAt( p + ivec2( -1, 0 ) );\n"
	"	vec3 r = CameraPositionAt( p + ivec2( 1, 0 ) );\n"
	"	vec3 d = CameraPositionAt( p + ivec2( 0, -1 ) );\n"
	"	vec3 u = CameraPositionAt( p + ivec2( 0, 1 ) );\n"
	"	vec3 dx = ( abs( r.z - C.z ) < abs( C.z - l.z ) ) ? r - C : C - l;\n"
	"	vec3 dy = ( abs( u.z - C.z ) < abs( C.z - d.z ) ) ? u - C : C - d;\n"
	"	vec3 n = normalize( cross( dx, dy ) );\n"
	"\n"
	"	float ssDiskRadius = min( rpUser0.x * rpUser0.y / max( -C.z, 1.0 ), MAX_RADIUS );\n"
	"	if( ssDiskRadius <= MIN_RADIUS )\n"
	"	{\n"
	"		fo_Color = vec4( 1.0 );\n"
	"		return;\n"
	"	}\n"
	"\n"
	"	// interleaved gradient noise turns the spiral from pixel to pixel, the blur evens it out\n"
	"	float spin = 6.2831853 * fract( 52.9829189 * fract( dot( gl_FragCoord.xy, vec2( 0.06711056, 0.00583715 ) ) ) );\n"
	"	float radius2 = rpUser0.y * rpUser0.y;\n"
	"	float sum = 0.0;\n"
	"	for( int i = 0; i < NUM_TAPS; i++ )\n"
	"	{\n"
	"		float alpha = ( float( i ) + 0.5 ) / float( NUM_TAPS );\n"
	"		float angle = alpha * NUM_SPIRAL_TURNS * 6.2831853 + spin;\n"
	"		float ssR = max( 1.0, alpha * ssDiskRadius );\n"
	"		vec3 v = CameraPositionAt( p + ivec2( ssR * vec2( cos( angle ), sin( angle ) ) ) ) - C;\n"
	"		float vv = dot( v, v );\n"
	"		float vn = dot( v, n );\n"
	"		sum += max( 1.0 - vv / radius2, 0.0 ) * max( ( vn - rpUser0.z ) * inversesqrt( 0.001 + vv ), 0.0 );\n"
	"	}\n"
	"	// as AmbientOcclusion_AO: surfaces seen head on get a little less\n"
	"	sum *= mix( 1.0, max( 0.0, 1.5 * n.z ), 0.35 );\n"
	"	float A = pow( max( 0.0, 1.0 - sqrt( sum * ( 3.0 / float( NUM_TAPS ) ) ) ), rpUser0.w );\n"
	"	A = mix( 1.0, A, clamp( ssDiskRadius - MIN_RADIUS, 0.0, 1.0 ) );\n"
	"	fo_Color = vec4( A, A, A, 1.0 );\n"
	"}\n";

static const renderParm_t tileSSAOBlurFragmentParms[] =
{
	RENDERPARM_USER0,
	RENDERPARM_USER1,
	RENDERPARM_MODELMATRIX_Z,
	RENDERPARM_MODELMATRIX_W,
};

static const char* const tileSSAOBlurFragmentShader =
	"uniform highp sampler2D samp0;	// the occlusion to blur\n"
	"uniform highp sampler2D samp1;	// _ssaoDepth\n"
	"\n"
	"layout( location = 0 ) out highp vec4 fo_Color;\n"
	"\n"
	"// rpUser0: xy the step between the taps in texels\n"
	"// rpUser1: the view in the target, as for the occlusion\n"
	"// rpModelMatrixZ, rpModelMatrixW: NDC to camera space, their zw give the camera z of a depth\n"
	"float CameraZ( float depth )\n"
	"{\n"
	"	vec2 zw = vec2( depth * 2.0 - 1.0, 1.0 );\n"
	"	return dot( zw, rpModelMatrixZ.zw ) / dot( zw, rpModelMatrixW.zw );\n"
	"}\n"
	"\n"
	"void main()\n"
	"{\n"
	"	ivec2 viewMin = ivec2( rpUser1.xy );\n"
	"	ivec2 viewMax = ivec2( rpUser1.xy + 1.0 / rpUser1.zw + 0.5 ) - 1;\n"
	"	ivec2 p = clamp( ivec2( gl_FragCoord.xy ), viewMin, viewMax );\n"
	"	ivec2 dir = ivec2( rpUser0.xy );\n"
	"	float d0 = texelFetch( samp1, p, 0 ).r;\n"
	"	float z0 = CameraZ( d0 );\n"
	"	// the surface's slope along the blur in the depth buffer's values (a plane's are linear on the screen), from\n"
	"	// the neighbour nearer in depth: none across an edge. A tap is weighed by its distance from that plane, not\n"
	"	// from the pixel's depth, so a floor or a wall seen at a grazing angle is blurred along as far as a surface seen\n"
	"	// head on (weighed by the pixel's depth, its taps a few texels away were all 'across an edge': its noise stayed)\n"
	"	float dm = texelFetch( samp1, clamp( p - dir, viewMin, viewMax ), 0 ).r;\n"
	"	float dp = texelFetch( samp1, clamp( p + dir, viewMin, viewMax ), 0 ).r;\n"
	"	float slope = ( abs( dp - d0 ) < abs( d0 - dm ) ) ? dp - d0 : d0 - dm;\n"
	"	// a tap whose distance is 2.5% off the plane's there weighs 1/e: no occlusion bleeds across an edge\n"
	"	float sharpness = 40.0 / max( abs( z0 ), 1.0 );\n"
	"	// Gaussian, sigma 2 texels\n"
	"	const float gauss[5] = float[5]( 1.0, 0.8825, 0.6065, 0.3247, 0.1353 );\n"
	"	float sum = 0.0;\n"
	"	float weights = 0.0;\n"
	"	for( int i = -4; i <= 4; i++ )\n"
	"	{\n"
	"		ivec2 q = clamp( p + dir * i, viewMin, viewMax );\n"
	"		float z = CameraZ( texelFetch( samp1, q, 0 ).r );\n"
	"		float zPlane = CameraZ( min( d0 + slope * float( i ), 0.999999 ) );	// short of the far plane, at no distance\n"
	"		float w = gauss[ abs( i ) ] * exp( -abs( z - zPlane ) * sharpness );\n"
	"		sum += texelFetch( samp0, q, 0 ).r * w;\n"
	"		weights += w;\n"
	"	}\n"
	"	float ao = sum / weights;\n"
	"	fo_Color = vec4( ao, ao, ao, 1.0 );\n"
	"}\n";

static const renderParm_t tileSSAOApplyFragmentParms[] =
{
	RENDERPARM_USER0,
	RENDERPARM_USER1,
};

static const char* const tileSSAOApplyFragmentShader =
	"uniform highp sampler2D samp0;	// _ssao0, filtered linearly\n"
	"\n"
	"layout( location = 0 ) out mediump vec4 fo_Color;\n"
	"\n"
	"// rpUser0: xy the scale and zw the offset from a pixel of the scene to the occlusion's texture coordinate\n"
	"// rpUser1: xy and zw the corners of the view in that texture, a half texel in\n"
	"void main()\n"
	"{\n"
	"	vec2 st = clamp( gl_FragCoord.xy * rpUser0.xy + rpUser0.zw, rpUser1.xy, rpUser1.zw );\n"
	"	float ao = texture( samp0, st ).r;\n"
	"	fo_Color = vec4( ao, ao, ao, 1.0 );\n"
	"}\n";

/*
================================================================================================

THE SCENE GOING ON AFTER A CAPTURE

A view's capture of _currentRender (idRenderBackend::RestartSceneForCapture) ended the scene's render pass: the next one,
in fresh targets, begins with this draw over the whole target, texel for texel, the colour and the depth (gl_FragDepth)
the ended pass stored. Nothing is loaded into the tiles; _currentRender and _currentDepth are those textures.

================================================================================================
*/

static const char* const sceneRestoreFragmentShader =
	"uniform highp sampler2D samp0;	// the colour of the ended pass (sRGB of the HDR scene: decoded here, encoded again by the target)\n"
	"uniform highp sampler2D samp1;	// its depth stencil, the depth in .r\n"
	"\n"
	"layout( location = 0 ) out highp vec4 fo_Color;\n"
	"\n"
	"void main()\n"
	"{\n"
	"	ivec2 texel = ivec2( gl_FragCoord.xy );\n"
	"	fo_Color = texelFetch( samp0, texel, 0 );\n"
	"	gl_FragDepth = texelFetch( samp1, texel, 0 ).r;\n"
	"}\n";

/*
==================
R_IsEngineShader
==================
*/
static bool R_IsEngineShader( const char* name )
{
	return idStr::Icmpn( name, "_engine", 7 ) == 0;
}

/*
==================
R_EngineUniforms

The parms go into _va_ / _fa_ like the converted HLSL ones, see ConvertCG2GLSL
==================
*/
static void R_EngineUniforms( const renderParm_t* parms, int numParms, rpStage_t stage, idStr& glsl, idStr& layout )
{
	const char* arrayName = ( stage == SHADER_STAGE_VERTEX ) ? VERTEX_UNIFORM_ARRAY_NAME : FRAGMENT_UNIFORM_ARRAY_NAME;

	layout = "uniforms [\n";
	if( numParms > 0 )
	{
		glsl += va( "uniform vec4 %s[%d];\n", arrayName, numParms );
		for( int i = 0; i < numParms; i++ )
		{
			const char* parmName = renderProgManager.GetGLSLParmName( parms[i] );
			glsl += va( "#define %s %s[%d]\n", parmName, arrayName, i );
			layout += "\t";
			layout += parmName;
			layout += "\n";
		}
		glsl += "\n";
	}
	layout += "]\n";
}

/*
==================
R_EngineShaderSource

The source and the uniform layout of an engine program, by the name and suffix
idRenderProgManager::Init gives it
==================
*/
static bool R_EngineShaderSource( const char* name, const char* suffix, rpStage_t stage, idStr& glsl, idStr& layout )
{
	const char* body = NULL;
	const char* forwardFunctions = NULL;
	const renderParm_t* parms = NULL;
	int numParms = 0;
	bool colorFunctions = false;
	idStr defines;
	idStr extensions;	// right after the version

	if( idStr::Icmp( name, "_engine_forward" ) == 0 )
	{
		const bool skinned = ( idStr::Icmp( suffix, "_skinned" ) == 0 || idStr::Icmp( suffix, "_shadows_skinned" ) == 0 );
		const bool instanced = ( idStr::Icmp( suffix, "_instanced" ) == 0 || idStr::Icmp( suffix, "_shadows_instanced" ) == 0 );
		const bool shadows = ( idStr::Icmp( suffix, "_shadows" ) == 0 || idStr::Icmp( suffix, "_shadows_skinned" ) == 0
							   || idStr::Icmp( suffix, "_shadows_instanced" ) == 0 );
		if( !skinned && !shadows && !instanced && suffix[0] != '\0' )
		{
			idLib::Warning( "no engine program %s%s", name, suffix );
			return false;
		}
		if( stage == SHADER_STAGE_VERTEX )
		{
			body = forwardLightsVertexShader;
			parms = forwardLightsVertexParms;
			numParms = sizeof( forwardLightsVertexParms ) / sizeof( forwardLightsVertexParms[0] );
			if( skinned )
			{
				defines += "#define USE_GPU_SKINNING\n";
			}
			if( instanced )
			{
				defines += "#define USE_GPU_INSTANCING\n";
			}
		}
		else
		{
			body = forwardLightsFragmentShader;
			parms = forwardLightsFragmentParms;
			numParms = sizeof( forwardLightsFragmentParms ) / sizeof( forwardLightsFragmentParms[0] );
			colorFunctions = true;
			forwardFunctions = forwardLightsCommon;
			defines += "#define LB_SLOTS 4\n";
			if( shadows )
			{
				defines += "#define LB_SHADOWS\n";
			}
		}
	}
	else if( idStr::Icmp( name, "_engine_shadowbatch" ) == 0 )
	{
		body = ( stage == SHADER_STAGE_VERTEX ) ? shadowBatchVertexShader : shadowBatchFragmentShader;
	}
	else if( idStr::Icmp( name, "_engine_ssao" ) == 0 )
	{
		if( stage == SHADER_STAGE_VERTEX )
		{
			body = screenQuadVertexShader;
		}
		else if( suffix[0] == '\0' )
		{
			body = tileSSAOFragmentShader;
			parms = tileSSAOFragmentParms;
			numParms = sizeof( tileSSAOFragmentParms ) / sizeof( tileSSAOFragmentParms[0] );
		}
		else if( idStr::Icmp( suffix, "_blur" ) == 0 )
		{
			body = tileSSAOBlurFragmentShader;
			parms = tileSSAOBlurFragmentParms;
			numParms = sizeof( tileSSAOBlurFragmentParms ) / sizeof( tileSSAOBlurFragmentParms[0] );
		}
		else if( idStr::Icmp( suffix, "_apply" ) == 0 )
		{
			body = tileSSAOApplyFragmentShader;
			parms = tileSSAOApplyFragmentParms;
			numParms = sizeof( tileSSAOApplyFragmentParms ) / sizeof( tileSSAOApplyFragmentParms[0] );
		}
	}
	else if( idStr::Icmp( name, "_engine_shadowcopy" ) == 0 )
	{
		const bool instanced = ( idStr::Icmp( suffix, "_instanced" ) == 0 );
		if( stage == SHADER_STAGE_VERTEX )
		{
			body = instanced ? shadowCopyInstancedVertexShader : screenQuadVertexShader;
		}
		else if( instanced )
		{
			body = shadowCopyInstancedFragmentShader;
		}
		else
		{
			body = shadowCopyFragmentShader;
			parms = shadowCopyFragmentParms;
			numParms = sizeof( shadowCopyFragmentParms ) / sizeof( shadowCopyFragmentParms[0] );
		}
	}
	else if( idStr::Icmp( name, "_engine_scenerestore" ) == 0 )
	{
		body = ( stage == SHADER_STAGE_VERTEX ) ? screenQuadVertexShader : sceneRestoreFragmentShader;
	}
	else if( idStr::Icmp( name, "_engine_tilecasters" ) == 0 )
	{
		if( !glConfig.clipCullDistanceAvailable )
		{
			return false;	// the casters are drawn side by side
		}
		const bool alphaTest = ( idStr::Icmp( suffix, "_alphatest" ) == 0 );
		if( alphaTest )
		{
			defines += "#define ALPHA_TEST\n";
		}
		if( stage == SHADER_STAGE_VERTEX )
		{
			extensions += "#extension GL_EXT_clip_cull_distance : require\n";
			body = tileCasterVertexShader;
			if( alphaTest )
			{
				parms = tileCasterVertexParms;
				numParms = sizeof( tileCasterVertexParms ) / sizeof( tileCasterVertexParms[0] );
			}
		}
		else
		{
			body = tileCasterFragmentShader;
			if( alphaTest )
			{
				parms = tileCasterFragmentParms;
				numParms = sizeof( tileCasterFragmentParms ) / sizeof( tileCasterFragmentParms[0] );
			}
		}
	}

	if( body == NULL )
	{
		idLib::Warning( "no engine program %s%s", name, suffix );
		return false;
	}

	glsl = "#version 320 es\n";
	glsl += extensions;
	glsl += va( "// %s%s, engine program\n", name, suffix );

	if( stage == SHADER_STAGE_FRAGMENT )
	{
		if( r_useHDR.GetBool() )
		{
			defines += "#define USE_LINEAR_RGB\n";
		}
		if( r_useHalfLambertLighting.GetBool() )
		{
			defines += "#define USE_HALF_LAMBERT\n";
		}
	}
	glsl += defines;
	glsl += engineShaderCommon;
	if( stage == SHADER_STAGE_VERTEX )
	{
		// the position bit for bit as the renderprogs compute it (they declare it invariant too): the multi light draws
		// test the depth of the depth pass for equality, a compiler fusing the dot products another way breaks that
		glsl += "invariant gl_Position;\n\n";
	}

	R_EngineUniforms( parms, numParms, stage, glsl, layout );

	if( colorFunctions )
	{
		glsl += engineShaderColorFunctions;
	}
	if( forwardFunctions != NULL )
	{
		glsl += forwardFunctions;
	}
	glsl += body;
	return true;
}

#endif // __ENGINESHADERS_GL_H__

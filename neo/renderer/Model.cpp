/*
===========================================================================

Doom 3 BFG Edition GPL Source Code
Copyright (C) 1993-2012 id Software LLC, a ZeniMax Media company.
Copyright (C) 2012-2016 Robert Beckebans
Copyright (C) 2014-2016 Kot in Action Creative Artel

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
#include "Model_local.h"
#include "Model_ase.h"
#include "Model_lwo.h"
#include "Model_ma.h"
#include "Model_ColladaParser.h"

#if defined(ANDROID) && !defined(USE_VULKAN)
#include <SDL3/SDL.h>
#include <SDL3/SDL_system.h>
#include <math.h>
#include <stdint.h>
#endif

idCVar idRenderModelStatic::r_mergeModelSurfaces( "r_mergeModelSurfaces", "1", CVAR_BOOL | CVAR_RENDERER, "combine model surfaces with the same material" );
idCVar idRenderModelStatic::r_slopVertex( "r_slopVertex", "0.01", CVAR_RENDERER, "merge xyz coordinates this far apart" );
idCVar idRenderModelStatic::r_slopTexCoord( "r_slopTexCoord", "0.001", CVAR_RENDERER, "merge texture coordinates this far apart" );
idCVar idRenderModelStatic::r_slopNormal( "r_slopNormal", "0.02", CVAR_RENDERER, "merge normals that dot less than this" );


#if defined(ANDROID) && !defined(USE_VULKAN)
static idCVar r_staticBatching( "r_staticBatching", "1", CVAR_BOOL | CVAR_RENDERER, "Merge the surfaces of a static model that share a material" );
// The world batches are static world models (InitEmpty, by name), so a light with a prelight volume takes
// their shadows from it as from the areas' (cda0c683 had turned them off: as entities of the game's kind they
// built shadow volumes on top of the prelight ones). Their surfaces leave the areas' models, and their entity
// is referenced in the areas their triangles face into (idRenderWorldLocal::AddWorldModelEntities); being
// static world with the identity transform, r_mergeWorldSurfaces merges them every frame as the areas'.
// Off on Android: the world merge (r_mergeWorldSurfaces) already draws the visible area surfaces of a material in one
// draw, each light's and each shadow map side's, and a batch is drawn whole wherever one of its areas is seen and cast
// whole into every light. The Linux stand (four maps, 16 views, a process each): stencil shadows 3580 draws and 282172
// triangles with the batches, 3025 and 117882 without; shadow maps 4874 draws and 463002 triangles against 4254 and
// 265200, and the shadow maps nearer the stencil shadows without them (a door frame of comm1 they lit: 72 against 66,
// the stencil shadows 63). Frames otherwise the same (single pixels, shadow acne patterns).
#if defined(ANDROID) && !defined(USE_VULKAN)
static idCVar r_staticBatchingWorld( "r_staticBatchingWorld", "0", CVAR_BOOL | CVAR_RENDERER, "at map load, merge the world surfaces of a material and a 2048 unit cell across BSP areas into static world models of their own" );
#else
static idCVar r_staticBatchingWorld( "r_staticBatchingWorld", "1", CVAR_BOOL | CVAR_RENDERER, "at map load, merge the world surfaces of a material and a 2048 unit cell across BSP areas into static world models of their own" );
#endif
static idCVar r_staticBatchingDebug( "r_staticBatchingDebug", "1", CVAR_BOOL | CVAR_RENDERER, "Log static batching cache statistics" );

static const uint32_t STATIC_BATCH_CACHE_MAGIC = 0x53424348; // SBCH
static const uint32_t STATIC_BATCH_CACHE_VERSION = 2;
static const int STATIC_BATCH_CELL_SIZE = 2048;
static const int STATIC_BATCH_MAX_VERTS = 60000;
static const int STATIC_BATCH_MAX_SOURCE_SURFACES = 64;
static const uint32_t STATIC_BATCH_MAX_SURFACES = 65536;
static const uint32_t STATIC_BATCH_MAX_MATERIAL_NAME = 1023;

struct staticBatchCacheHeader_t
{
	uint32_t magic;
	uint32_t version;
	uint64_t sourceHash;
	uint32_t surfaceCount;
	uint32_t drawVertSize;
	uint32_t indexSize;
};

struct staticBatchCacheSurface_t
{
	int32_t id;
	int32_t numVerts;
	int32_t numIndexes;
	uint32_t generateNormals;
	uint32_t materialNameLength;
};

struct staticBatchGroupKey_t
{
	int cellX;
	int cellY;
	int cellZ;
	int sourceSurfaces;
	bool canMerge;
	bool generateNormals;
};

static void R_StaticBatchHashBytes( uint64_t& hash, const void* data, size_t bytes )
{
	const byte* p = (const byte*)data;
	for( size_t i = 0; i < bytes; ++i )
	{
		hash ^= p[i];
		hash *= 1099511628211ULL;
	}
}

template< typename T >
static void R_StaticBatchHashValue( uint64_t& hash, const T& value )
{
	R_StaticBatchHashBytes( hash, &value, sizeof( value ) );
}

static bool R_StaticBatchComputeSourceHash( const char* modelName, const idList<modelSurface_t, TAG_MODEL>& surfaces, uint64_t& hash )
{
	hash = 14695981039346656037ULL;
	if( modelName == NULL )
	{
		return false;
	}

	R_StaticBatchHashBytes( hash, modelName, strlen( modelName ) + 1 );
	const uint32_t cacheCellSize = STATIC_BATCH_CELL_SIZE;
	const uint32_t cacheMaxVerts = STATIC_BATCH_MAX_VERTS;
	const uint32_t cacheMaxSourceSurfaces = STATIC_BATCH_MAX_SOURCE_SURFACES;
	R_StaticBatchHashValue( hash, cacheCellSize );
	R_StaticBatchHashValue( hash, cacheMaxVerts );
	R_StaticBatchHashValue( hash, cacheMaxSourceSurfaces );
	const uint32_t surfaceCount = (uint32_t)surfaces.Num();
	R_StaticBatchHashValue( hash, surfaceCount );

	for( int i = 0; i < surfaces.Num(); ++i )
	{
		const modelSurface_t& surface = surfaces[i];
		const srfTriangles_t* tri = surface.geometry;
		if( surface.shader == NULL || tri == NULL || tri->verts == NULL || tri->indexes == NULL ||
			tri->numVerts <= 0 || tri->numIndexes <= 0 )
		{
			return false;
		}

		R_StaticBatchHashValue( hash, surface.id );
		R_StaticBatchHashBytes( hash, surface.shader->GetName(), strlen( surface.shader->GetName() ) + 1 );
		const uint32_t coverage = (uint32_t)surface.shader->Coverage();
		const int32_t deform = (int32_t)surface.shader->Deform();
		const uint32_t discrete = surface.shader->IsDiscrete() ? 1u : 0u;
		const uint32_t drawn = surface.shader->IsDrawn() ? 1u : 0u;
		const uint32_t backSides = surface.shader->ShouldCreateBackSides() ? 1u : 0u;
		const uint32_t castsShadow = surface.shader->SurfaceCastsShadow() ? 1u : 0u;
		const uint32_t receivesLighting = surface.shader->ReceivesLighting() ? 1u : 0u;
		R_StaticBatchHashValue( hash, coverage );
		R_StaticBatchHashValue( hash, deform );
		R_StaticBatchHashValue( hash, discrete );
		R_StaticBatchHashValue( hash, drawn );
		R_StaticBatchHashValue( hash, backSides );
		R_StaticBatchHashValue( hash, castsShadow );
		R_StaticBatchHashValue( hash, receivesLighting );
		R_StaticBatchHashValue( hash, tri->numVerts );
		R_StaticBatchHashValue( hash, tri->numIndexes );
		R_StaticBatchHashValue( hash, tri->generateNormals );
		R_StaticBatchHashBytes( hash, tri->verts, (size_t)tri->numVerts * sizeof( idDrawVert ) );
		R_StaticBatchHashBytes( hash, tri->indexes, (size_t)tri->numIndexes * sizeof( triIndex_t ) );
	}
	return true;
}

static bool R_StaticBatchGetCachePath( uint64_t sourceHash, idStr& path )
{
	const char* cacheRoot = SDL_GetAndroidCachePath();
	if( cacheRoot == NULL || cacheRoot[0] == '\0' )
	{
		return false;
	}

	const idStr folder = va( "%s/static_batching", cacheRoot );
	if( !SDL_CreateDirectory( folder.c_str() ) )
	{
		SDL_PathInfo info;
		if( !SDL_GetPathInfo( folder.c_str(), &info ) || info.type != SDL_PATHTYPE_DIRECTORY )
		{
			return false;
		}
	}

	path = va( "%s/%016llx.sbc", folder.c_str(), (unsigned long long)sourceHash );
	return true;
}

static bool R_StaticBatchReadExact( SDL_IOStream* stream, void* data, size_t bytes )
{
	return SDL_ReadIO( stream, data, bytes ) == bytes;
}

static bool R_StaticBatchWriteExact( SDL_IOStream* stream, const void* data, size_t bytes )
{
	return SDL_WriteIO( stream, data, bytes ) == bytes;
}

static void R_StaticBatchFreeSurfaces( idList<modelSurface_t, TAG_MODEL>& surfaces )
{
	for( int i = 0; i < surfaces.Num(); ++i )
	{
		if( surfaces[i].geometry != NULL )
		{
			R_FreeStaticTriSurf( surfaces[i].geometry );
			surfaces[i].geometry = NULL;
		}
	}
	surfaces.SetNum( 0 );
}

static bool R_StaticBatchLoadCache( const char* path, uint64_t sourceHash, idList<modelSurface_t, TAG_MODEL>& loadedSurfaces )
{
	SDL_IOStream* stream = SDL_IOFromFile( path, "rb" );
	if( stream == NULL )
	{
		return false;
	}

	staticBatchCacheHeader_t header;
	memset( &header, 0, sizeof( header ) );
	bool valid = R_StaticBatchReadExact( stream, &header, sizeof( header ) ) &&
		header.magic == STATIC_BATCH_CACHE_MAGIC &&
		header.version == STATIC_BATCH_CACHE_VERSION &&
		header.sourceHash == sourceHash &&
		header.drawVertSize == sizeof( idDrawVert ) &&
		header.indexSize == sizeof( triIndex_t ) &&
		header.surfaceCount > 0 && header.surfaceCount <= STATIC_BATCH_MAX_SURFACES;

	for( uint32_t i = 0; valid && i < header.surfaceCount; ++i )
	{
		staticBatchCacheSurface_t record;
		memset( &record, 0, sizeof( record ) );
		if( !R_StaticBatchReadExact( stream, &record, sizeof( record ) ) ||
			record.numVerts <= 0 || record.numVerts > STATIC_BATCH_MAX_VERTS ||
			record.numIndexes < 3 || record.numIndexes > 1200000 ||
			(record.numIndexes % 3) != 0 ||
			record.materialNameLength == 0 || record.materialNameLength > STATIC_BATCH_MAX_MATERIAL_NAME )
		{
			valid = false;
			break;
		}

		char materialName[ STATIC_BATCH_MAX_MATERIAL_NAME + 1 ];
		if( !R_StaticBatchReadExact( stream, materialName, record.materialNameLength ) )
		{
			valid = false;
			break;
		}
		materialName[ record.materialNameLength ] = '\0';

		const idMaterial* shader = declManager->FindMaterial( materialName );
		if( shader == NULL )
		{
			valid = false;
			break;
		}

		srfTriangles_t* tri = R_AllocStaticTriSurf();
		tri->numVerts = record.numVerts;
		tri->numIndexes = record.numIndexes;
		tri->generateNormals = (record.generateNormals != 0);
		R_AllocStaticTriSurfVerts( tri, tri->numVerts );
		R_AllocStaticTriSurfIndexes( tri, tri->numIndexes );

		const size_t vertexBytes = (size_t)tri->numVerts * sizeof( idDrawVert );
		const size_t indexBytes = (size_t)tri->numIndexes * sizeof( triIndex_t );
		if( !R_StaticBatchReadExact( stream, tri->verts, vertexBytes ) ||
			!R_StaticBatchReadExact( stream, tri->indexes, indexBytes ) )
		{
			R_FreeStaticTriSurf( tri );
			valid = false;
			break;
		}

		for( int index = 0; index < tri->numIndexes; ++index )
		{
			if( tri->indexes[index] >= tri->numVerts )
			{
				valid = false;
				break;
			}
		}
		if( !valid )
		{
			R_FreeStaticTriSurf( tri );
			break;
		}

		modelSurface_t surface;
		surface.id = record.id;
		surface.shader = shader;
		surface.geometry = tri;
		loadedSurfaces.Append( surface );
	}

	SDL_CloseIO( stream );
	if( !valid )
	{
		R_StaticBatchFreeSurfaces( loadedSurfaces );
		return false;
	}
	return true;
}

static bool R_StaticBatchSaveCache( const char* path, uint64_t sourceHash, const idList<modelSurface_t, TAG_MODEL>& surfaces )
{
	if( surfaces.Num() <= 0 || surfaces.Num() > (int)STATIC_BATCH_MAX_SURFACES )
	{
		return false;
	}

	staticBatchCacheHeader_t header;
	memset( &header, 0, sizeof( header ) );
	header.magic = STATIC_BATCH_CACHE_MAGIC;
	header.version = STATIC_BATCH_CACHE_VERSION;
	header.sourceHash = sourceHash;
	header.surfaceCount = (uint32_t)surfaces.Num();
	header.drawVertSize = sizeof( idDrawVert );
	header.indexSize = sizeof( triIndex_t );

	const idStr tempPath = va( "%s.tmp", path );
	SDL_IOStream* stream = SDL_IOFromFile( tempPath.c_str(), "wb" );
	if( stream == NULL )
	{
		return false;
	}

	bool valid = R_StaticBatchWriteExact( stream, &header, sizeof( header ) );
	for( int i = 0; valid && i < surfaces.Num(); ++i )
	{
		const modelSurface_t& surface = surfaces[i];
		const srfTriangles_t* tri = surface.geometry;
		if( surface.shader == NULL || tri == NULL || tri->verts == NULL || tri->indexes == NULL ||
			tri->numVerts <= 0 || tri->numVerts > STATIC_BATCH_MAX_VERTS ||
			tri->numIndexes < 3 || tri->numIndexes > 1200000 )
		{
			valid = false;
			break;
		}

		const char* materialName = surface.shader->GetName();
		const size_t materialNameLength = strlen( materialName );
		if( materialNameLength == 0 || materialNameLength > STATIC_BATCH_MAX_MATERIAL_NAME )
		{
			valid = false;
			break;
		}

		staticBatchCacheSurface_t record;
		record.id = surface.id;
		record.numVerts = tri->numVerts;
		record.numIndexes = tri->numIndexes;
		record.generateNormals = tri->generateNormals ? 1u : 0u;
		record.materialNameLength = (uint32_t)materialNameLength;
		valid = R_StaticBatchWriteExact( stream, &record, sizeof( record ) ) &&
			R_StaticBatchWriteExact( stream, materialName, materialNameLength ) &&
			R_StaticBatchWriteExact( stream, tri->verts, (size_t)tri->numVerts * sizeof( idDrawVert ) ) &&
			R_StaticBatchWriteExact( stream, tri->indexes, (size_t)tri->numIndexes * sizeof( triIndex_t ) );
	}

	const bool closed = SDL_CloseIO( stream );
	valid = valid && closed;
	if( valid && SDL_RenamePath( tempPath.c_str(), path ) )
	{
		return true;
	}
	SDL_RemovePath( tempPath.c_str() );
	return false;
}

static bool R_StaticBatchGetCell( const modelSurface_t& surface, staticBatchGroupKey_t& key )
{
	const srfTriangles_t* tri = surface.geometry;
	if( surface.shader == NULL || tri == NULL || tri->verts == NULL || tri->indexes == NULL ||
		tri->numVerts <= 0 || tri->numIndexes <= 0 ||
		!surface.shader->IsDrawn() ||
		surface.shader->Coverage() != MC_OPAQUE ||
		surface.shader->Deform() != DFRM_NONE ||
		surface.shader->IsDiscrete() )
	{
		key.canMerge = false;
		return false;
	}

	idBounds bounds;
	bounds.Clear();
	for( int i = 0; i < tri->numVerts; ++i )
	{
		bounds.AddPoint( tri->verts[i].xyz );
	}

	const float scale = 1.0f / (float)STATIC_BATCH_CELL_SIZE;
	key.cellX = (int)floorf( ( bounds[0][0] + bounds[1][0] ) * 0.5f * scale );
	key.cellY = (int)floorf( ( bounds[0][1] + bounds[1][1] ) * 0.5f * scale );
	key.cellZ = (int)floorf( ( bounds[0][2] + bounds[1][2] ) * 0.5f * scale );
	key.canMerge = true;
	key.generateNormals = tri->generateNormals;
	return true;
}

static int R_StaticBatchMergeSurfaces( idList<modelSurface_t, TAG_MODEL>& surfaces )
{
	const int originalSurfaceCount = surfaces.Num();
	idList<modelSurface_t, TAG_MODEL> mergedSurfaces;
	idList<staticBatchGroupKey_t, TAG_MODEL> groupKeys;
	int mergedCount = 0;

	for( int i = 0; i < originalSurfaceCount; ++i )
	{
		modelSurface_t surface = surfaces[i];
		staticBatchGroupKey_t key;
		memset( &key, 0, sizeof( key ) );
		R_StaticBatchGetCell( surface, key );
		key.sourceSurfaces = 1;

		bool merged = false;
		if( key.canMerge && surface.geometry->indexes != NULL && surface.geometry->numIndexes > 0 &&
			surface.geometry->numVerts <= STATIC_BATCH_MAX_VERTS )
		{
			for( int j = 0; j < mergedSurfaces.Num(); ++j )
			{
				if( !groupKeys[j].canMerge ||
					groupKeys[j].sourceSurfaces >= STATIC_BATCH_MAX_SOURCE_SURFACES ||
					mergedSurfaces[j].shader != surface.shader ||
					groupKeys[j].cellX != key.cellX || groupKeys[j].cellY != key.cellY || groupKeys[j].cellZ != key.cellZ ||
					groupKeys[j].generateNormals != key.generateNormals )
				{
					continue;
				}

				srfTriangles_t* target = mergedSurfaces[j].geometry;
				if( target == NULL ||
					target->numVerts + surface.geometry->numVerts > STATIC_BATCH_MAX_VERTS ||
					target->numIndexes + surface.geometry->numIndexes > 1200000 )
				{
					continue;
				}

				srfTriangles_t* combined = R_MergeTriangles( target, surface.geometry );
				if( combined == NULL )
				{
					continue;
				}
				combined->generateNormals = target->generateNormals;
				R_FreeStaticTriSurf( target );
				R_FreeStaticTriSurf( surface.geometry );
				mergedSurfaces[j].geometry = combined;
				++groupKeys[j].sourceSurfaces;
				merged = true;
				++mergedCount;
				break;
			}
		}

		if( !merged )
		{
			mergedSurfaces.Append( surface );
			groupKeys.Append( key );
		}
	}

	if( mergedCount > 0 )
	{
		surfaces.SetNum( 0 );
		for( int i = 0; i < mergedSurfaces.Num(); ++i )
		{
			surfaces.Append( mergedSurfaces[i] );
		}
	}
	return mergedCount;
}
#endif

static const byte BRM_VERSION = 108;
static const unsigned int BRM_MAGIC = ( 'B' << 24 ) | ( 'R' << 16 ) | ( 'M' << 8 ) | BRM_VERSION;

/*
================
idRenderModelStatic::idRenderModelStatic
================
*/
idRenderModelStatic::idRenderModelStatic()
{
	name = "<undefined>";
	bounds.Clear();
	lastModifiedFrame = 0;
	lastArchivedFrame = 0;
	overlaysAdded = 0;
	isStaticWorldModel = false;
	defaulted = false;
	purged = false;
	fastLoad = false;
	reloadable = true;
	levelLoadReferenced = false;
	hasDrawingSurfaces = true;
	hasInteractingSurfaces = true;
	hasShadowCastingSurfaces = true;
	timeStamp = 0;
	numInvertedJoints = 0;
	jointsInverted = NULL;
	jointsInvertedBuffer = 0;
}

/*
================
idRenderModelStatic::~idRenderModelStatic
================
*/
idRenderModelStatic::~idRenderModelStatic()
{
	PurgeModel();
}

/*
==============
idRenderModelStatic::Print
==============
*/
void idRenderModelStatic::Print() const
{
	common->Printf( "%s\n", name.c_str() );
	common->Printf( "Static model.\n" );
	common->Printf( "bounds: (%f %f %f) to (%f %f %f)\n",
					bounds[0][0], bounds[0][1], bounds[0][2],
					bounds[1][0], bounds[1][1], bounds[1][2] );
					
	common->Printf( "    verts  tris material\n" );
	for( int i = 0; i < NumSurfaces(); i++ )
	{
		const modelSurface_t*	surf = Surface( i );
		
		srfTriangles_t* tri = surf->geometry;
		const idMaterial* material = surf->shader;
		
		if( !tri )
		{
			common->Printf( "%2i: %s, NULL surface geometry\n", i, material->GetName() );
			continue;
		}
		
		common->Printf( "%2i: %5i %5i %s", i, tri->numVerts, tri->numIndexes / 3, material->GetName() );
		if( tri->generateNormals )
		{
			common->Printf( " (smoothed)\n" );
		}
		else
		{
			common->Printf( "\n" );
		}
	}
}

/*
==============
idRenderModelStatic::Memory
==============
*/
int idRenderModelStatic::Memory() const
{
	int	totalBytes = 0;
	
	totalBytes += sizeof( *this );
	totalBytes += name.DynamicMemoryUsed();
	totalBytes += surfaces.MemoryUsed();
	
	for( int j = 0; j < NumSurfaces(); j++ )
	{
		const modelSurface_t*	surf = Surface( j );
		if( !surf->geometry )
		{
			continue;
		}
		totalBytes += R_TriSurfMemory( surf->geometry );
	}
	
	return totalBytes;
}

/*
==============
idRenderModelStatic::List
==============
*/
void idRenderModelStatic::List() const
{
	int	totalTris = 0;
	int	totalVerts = 0;
	int	totalBytes = 0;
	
	totalBytes = Memory();
	
	char	closed = 'C';
	for( int j = 0; j < NumSurfaces(); j++ )
	{
		const modelSurface_t*	surf = Surface( j );
		if( !surf->geometry )
		{
			continue;
		}
		if( !surf->geometry->perfectHull )
		{
			closed = ' ';
		}
		totalTris += surf->geometry->numIndexes / 3;
		totalVerts += surf->geometry->numVerts;
	}
	common->Printf( "%c%4ik %3i %4i %4i %s", closed, totalBytes / 1024, NumSurfaces(), totalVerts, totalTris, Name() );
	
	if( IsDynamicModel() == DM_CACHED )
	{
		common->Printf( " (DM_CACHED)" );
	}
	if( IsDynamicModel() == DM_CONTINUOUS )
	{
		common->Printf( " (DM_CONTINUOUS)" );
	}
	if( defaulted )
	{
		common->Printf( " (DEFAULTED)" );
	}
	if( bounds[0][0] >= bounds[1][0] )
	{
		common->Printf( " (EMPTY BOUNDS)" );
	}
	if( bounds[1][0] - bounds[0][0] > 100000 )
	{
		common->Printf( " (HUGE BOUNDS)" );
	}
	
	common->Printf( "\n" );
}

/*
================
idRenderModelStatic::IsDefaultModel
================
*/
bool idRenderModelStatic::IsDefaultModel() const
{
	return defaulted;
}

/*
================
AddCubeFace
================
*/
static void AddCubeFace( srfTriangles_t* tri, idVec3 v1, idVec3 v2, idVec3 v3, idVec3 v4 )
{
	tri->verts[tri->numVerts + 0].Clear();
	tri->verts[tri->numVerts + 0].xyz = v1 * 8;
	tri->verts[tri->numVerts + 0].SetTexCoord( 0, 0 );
	
	tri->verts[tri->numVerts + 1].Clear();
	tri->verts[tri->numVerts + 1].xyz = v2 * 8;
	tri->verts[tri->numVerts + 1].SetTexCoord( 1, 0 );
	
	tri->verts[tri->numVerts + 2].Clear();
	tri->verts[tri->numVerts + 2].xyz = v3 * 8;
	tri->verts[tri->numVerts + 2].SetTexCoord( 1, 1 );
	
	tri->verts[tri->numVerts + 3].Clear();
	tri->verts[tri->numVerts + 3].xyz = v4 * 8;
	tri->verts[tri->numVerts + 3].SetTexCoord( 0, 1 );
	
	tri->indexes[tri->numIndexes + 0] = tri->numVerts + 0;
	tri->indexes[tri->numIndexes + 1] = tri->numVerts + 1;
	tri->indexes[tri->numIndexes + 2] = tri->numVerts + 2;
	tri->indexes[tri->numIndexes + 3] = tri->numVerts + 0;
	tri->indexes[tri->numIndexes + 4] = tri->numVerts + 2;
	tri->indexes[tri->numIndexes + 5] = tri->numVerts + 3;
	
	tri->numVerts += 4;
	tri->numIndexes += 6;
}

/*
================
idRenderModelStatic::MakeDefaultModel
================
*/
void idRenderModelStatic::MakeDefaultModel()
{

	defaulted = true;
	
	// throw out any surfaces we already have
	PurgeModel();
	
	// create one new surface
	modelSurface_t	surf;
	
	srfTriangles_t* tri = R_AllocStaticTriSurf();
	
	surf.shader = tr.defaultMaterial;
	surf.geometry = tri;
	
	R_AllocStaticTriSurfVerts( tri, 24 );
	R_AllocStaticTriSurfIndexes( tri, 36 );
	
	AddCubeFace( tri, idVec3( -1, 1, 1 ), idVec3( 1, 1, 1 ), idVec3( 1, -1, 1 ), idVec3( -1, -1, 1 ) );
	AddCubeFace( tri, idVec3( -1, 1, -1 ), idVec3( -1, -1, -1 ), idVec3( 1, -1, -1 ), idVec3( 1, 1, -1 ) );
	
	AddCubeFace( tri, idVec3( 1, -1, 1 ), idVec3( 1, 1, 1 ), idVec3( 1, 1, -1 ), idVec3( 1, -1, -1 ) );
	AddCubeFace( tri, idVec3( -1, -1, 1 ), idVec3( -1, -1, -1 ), idVec3( -1, 1, -1 ), idVec3( -1, 1, 1 ) );
	
	AddCubeFace( tri, idVec3( -1, -1, 1 ), idVec3( 1, -1, 1 ), idVec3( 1, -1, -1 ), idVec3( -1, -1, -1 ) );
	AddCubeFace( tri, idVec3( -1, 1, 1 ), idVec3( -1, 1, -1 ), idVec3( 1, 1, -1 ), idVec3( 1, 1, 1 ) );
	
	tri->generateNormals = true;
	
	AddSurface( surf );
	FinishSurfaces();
}

/*
================
idRenderModelStatic::PartialInitFromFile
================
*/
void idRenderModelStatic::PartialInitFromFile( const char* fileName )
{
	fastLoad = true;
	InitFromFile( fileName );
}

/*
================
idRenderModelStatic::InitFromFile
================
*/
void idRenderModelStatic::InitFromFile( const char* fileName )
{
	bool loaded;
	idStr extension;
	
	InitEmpty( fileName );
	
	// FIXME: load new .proc map format
	
	name.ExtractFileExtension( extension );
	
	if( extension.Icmp( "ase" ) == 0 )
	{
		loaded		= LoadASE( name );
		reloadable	= true;
	}
// RB: added dae
	else if( extension.Icmp( "dae" ) == 0 )
	{
		loaded		= LoadDAE( name );
		reloadable	= true;
	}
// RB end
	else if( extension.Icmp( "lwo" ) == 0 )
	{
		loaded		= LoadLWO( name );
		reloadable	= true;
	}
	else if( extension.Icmp( "ma" ) == 0 )
	{
		loaded		= LoadMA( name );
		reloadable	= true;
	}
	else
	{
		common->Warning( "idRenderModelStatic::InitFromFile: unknown type for model: \'%s\'", name.c_str() );
		loaded		= false;
	}
	
	if( !loaded )
	{
		common->Warning( "Couldn't load model: '%s'", name.c_str() );
		MakeDefaultModel();
		return;
	}
	
	// it is now available for use
	purged = false;
	
	// create the bounds for culling and dynamic surface creation
	FinishSurfaces();
}

/*
========================
idRenderModelStatic::LoadBinaryModel
========================
*/
bool idRenderModelStatic::LoadBinaryModel( idFile* file, const ID_TIME_T sourceTimeStamp )
{
	if( file == NULL )
	{
		return false;
	}
	
	unsigned int magic = 0;
	file->ReadBig( magic );
	if( magic != BRM_MAGIC )
	{
		return false;
	}
	
	file->ReadBig( timeStamp );
	
	// RB: source might be from .resources, so we ignore the time stamp and assume a release build
	if( !fileSystem->InProductionMode() && ( sourceTimeStamp != FILE_NOT_FOUND_TIMESTAMP ) && ( sourceTimeStamp != 0 ) && ( sourceTimeStamp != timeStamp ) )
	{
		return false;
	}
	// RB end
	
	common->UpdateLevelLoadPacifier();
	
	int numSurfaces;
	file->ReadBig( numSurfaces );
	surfaces.SetNum( numSurfaces );
	for( int i = 0; i < surfaces.Num(); i++ )
	{
		file->ReadBig( surfaces[i].id );
		idStr materialName;
		file->ReadString( materialName );
		if( materialName.IsEmpty() )
		{
			surfaces[i].shader = NULL;
		}
		else
		{
			surfaces[i].shader = declManager->FindMaterial( materialName );
		}
		
		bool isGeometry;
		file->ReadBig( isGeometry );
		surfaces[i].geometry = NULL;
		if( isGeometry )
		{
			bool temp;
			
			surfaces[i].geometry = R_AllocStaticTriSurf();
			
			// Read the contents of srfTriangles_t
			srfTriangles_t& tri = *surfaces[i].geometry;
			
			file->ReadVec3( tri.bounds[0] );
			file->ReadVec3( tri.bounds[1] );
			
			int ambientViewCount = 0;	// FIXME: remove
			file->ReadBig( ambientViewCount );
			file->ReadBig( tri.generateNormals );
			file->ReadBig( tri.tangentsCalculated );
			file->ReadBig( tri.perfectHull );
			file->ReadBig( tri.referencedIndexes );
			
			file->ReadBig( tri.numVerts );
			tri.verts = NULL;
			int numInFile = 0;
			file->ReadBig( numInFile );
			if( numInFile > 0 )
			{
				R_AllocStaticTriSurfVerts( &tri, tri.numVerts );
				assert( tri.verts != NULL );
				for( int j = 0; j < tri.numVerts; j++ )
				{
					file->ReadVec3( tri.verts[j].xyz );
					file->ReadBigArray( tri.verts[j].st, 2 );
					file->ReadBigArray( tri.verts[j].normal, 4 );
					file->ReadBigArray( tri.verts[j].tangent, 4 );
					file->ReadBigArray( tri.verts[j].color, sizeof( tri.verts[j].color ) / sizeof( tri.verts[j].color[0] ) );
					file->ReadBigArray( tri.verts[j].color2, sizeof( tri.verts[j].color2 ) / sizeof( tri.verts[j].color2[0] ) );
				}
			}
			
			file->ReadBig( numInFile );
			if( numInFile == 0 )
			{
				tri.preLightShadowVertexes = NULL;
			}
			else
			{
				R_AllocStaticTriSurfPreLightShadowVerts( &tri, numInFile );
				for( int j = 0; j < numInFile; j++ )
				{
					file->ReadVec4( tri.preLightShadowVertexes[ j ].xyzw );
				}
			}
			
			file->ReadBig( tri.numIndexes );
			tri.indexes = NULL;
			tri.silIndexes = NULL;
			if( tri.numIndexes > 0 )
			{
				R_AllocStaticTriSurfIndexes( &tri, tri.numIndexes );
				file->ReadBigArray( tri.indexes, tri.numIndexes );
			}
			file->ReadBig( numInFile );
			if( numInFile > 0 )
			{
				R_AllocStaticTriSurfSilIndexes( &tri, tri.numIndexes );
				file->ReadBigArray( tri.silIndexes, tri.numIndexes );
			}
			
			file->ReadBig( tri.numMirroredVerts );
			tri.mirroredVerts = NULL;
			if( tri.numMirroredVerts > 0 )
			{
				R_AllocStaticTriSurfMirroredVerts( &tri, tri.numMirroredVerts );
				file->ReadBigArray( tri.mirroredVerts, tri.numMirroredVerts );
			}
			
			file->ReadBig( tri.numDupVerts );
			tri.dupVerts = NULL;
			if( tri.numDupVerts > 0 )
			{
				R_AllocStaticTriSurfDupVerts( &tri, tri.numDupVerts );
				file->ReadBigArray( tri.dupVerts, tri.numDupVerts * 2 );
			}
			
			file->ReadBig( tri.numSilEdges );
			tri.silEdges = NULL;
			if( tri.numSilEdges > 0 )
			{
				R_AllocStaticTriSurfSilEdges( &tri, tri.numSilEdges );
				assert( tri.silEdges != NULL );
				for( int j = 0; j < tri.numSilEdges; j++ )
				{
					file->ReadBig( tri.silEdges[j].p1 );
					file->ReadBig( tri.silEdges[j].p2 );
					file->ReadBig( tri.silEdges[j].v1 );
					file->ReadBig( tri.silEdges[j].v2 );
				}
			}
			
			file->ReadBig( temp );
			tri.dominantTris = NULL;
			if( temp )
			{
				R_AllocStaticTriSurfDominantTris( &tri, tri.numVerts );
				assert( tri.dominantTris != NULL );
				for( int j = 0; j < tri.numVerts; j++ )
				{
					file->ReadBig( tri.dominantTris[j].v2 );
					file->ReadBig( tri.dominantTris[j].v3 );
					file->ReadFloat( tri.dominantTris[j].normalizationScale[0] );
					file->ReadFloat( tri.dominantTris[j].normalizationScale[1] );
					file->ReadFloat( tri.dominantTris[j].normalizationScale[2] );
				}
			}
			
			file->ReadBig( tri.numShadowIndexesNoFrontCaps );
			file->ReadBig( tri.numShadowIndexesNoCaps );
			file->ReadBig( tri.shadowCapPlaneBits );
			
			tri.ambientSurface = NULL;
			tri.nextDeferredFree = NULL;
			tri.indexCache = 0;
			tri.ambientCache = 0;
			tri.shadowCache = 0;
		}
	}
	
	file->ReadVec3( bounds[0] );
	file->ReadVec3( bounds[1] );
	
	file->ReadBig( overlaysAdded );
	file->ReadBig( lastModifiedFrame );
	file->ReadBig( lastArchivedFrame );
	file->ReadString( name );
	file->ReadBig( isStaticWorldModel );
	file->ReadBig( defaulted );
	file->ReadBig( purged );
	file->ReadBig( fastLoad );
	file->ReadBig( reloadable );
	file->ReadBig( levelLoadReferenced );		// should this actually be saved/loaded?
	file->ReadBig( hasDrawingSurfaces );
	file->ReadBig( hasInteractingSurfaces );
	file->ReadBig( hasShadowCastingSurfaces );
	
	return true;
}

/*
========================
idRenderModelStatic::WriteBinaryModel
========================
*/
void idRenderModelStatic::WriteBinaryModel( idFile* file, ID_TIME_T* _timeStamp ) const
{
	if( file == NULL )
	{
		common->Printf( "Failed to WriteBinaryModel\n" );
		return;
	}
	
	file->WriteBig( BRM_MAGIC );
	
	if( _timeStamp != NULL )
	{
		file->WriteBig( *_timeStamp );
	}
	else
	{
		file->WriteBig( timeStamp );
	}
	
	file->WriteBig( surfaces.Num() );
	for( int i = 0; i < surfaces.Num(); i++ )
	{
		file->WriteBig( surfaces[i].id );
		if( surfaces[i].shader != NULL && surfaces[i].shader->GetName() != NULL )
		{
			file->WriteString( surfaces[i].shader->GetName() );
		}
		else
		{
			file->WriteString( "" );
		}
		
		file->WriteBig( surfaces[i].geometry != NULL );
		if( surfaces[i].geometry != NULL )
		{
			srfTriangles_t& tri = *surfaces[i].geometry;
			
			file->WriteVec3( tri.bounds[0] );
			file->WriteVec3( tri.bounds[1] );
			
			int ambientViewCount = 0;	// FIXME: remove
			file->WriteBig( ambientViewCount );
			file->WriteBig( tri.generateNormals );
			file->WriteBig( tri.tangentsCalculated );
			file->WriteBig( tri.perfectHull );
			file->WriteBig( tri.referencedIndexes );
			
			// shadow models use numVerts but have no verts
			file->WriteBig( tri.numVerts );
			if( tri.verts != NULL )
			{
				file->WriteBig( tri.numVerts );
			}
			else
			{
				file->WriteBig( ( int ) 0 );
			}
			
			if( tri.numVerts > 0 && tri.verts != NULL )
			{
				for( int j = 0; j < tri.numVerts; j++ )
				{
					file->WriteVec3( tri.verts[j].xyz );
					file->WriteBigArray( tri.verts[j].st, 2 );
					file->WriteBigArray( tri.verts[j].normal, 4 );
					file->WriteBigArray( tri.verts[j].tangent, 4 );
					file->WriteBigArray( tri.verts[j].color, sizeof( tri.verts[j].color ) / sizeof( tri.verts[j].color[0] ) );
					file->WriteBigArray( tri.verts[j].color2, sizeof( tri.verts[j].color2 ) / sizeof( tri.verts[j].color2[0] ) );
				}
			}
			
			if( tri.preLightShadowVertexes != NULL )
			{
				file->WriteBig( tri.numVerts * 2 );
				for( int j = 0; j < tri.numVerts * 2; j++ )
				{
					file->WriteVec4( tri.preLightShadowVertexes[ j ].xyzw );
				}
			}
			else
			{
				file->WriteBig( ( int ) 0 );
			}
			
			file->WriteBig( tri.numIndexes );
			
			if( tri.numIndexes > 0 )
			{
				file->WriteBigArray( tri.indexes, tri.numIndexes );
			}
			
			if( tri.silIndexes != NULL )
			{
				file->WriteBig( tri.numIndexes );
			}
			else
			{
				file->WriteBig( ( int ) 0 );
			}
			
			if( tri.numIndexes > 0 && tri.silIndexes != NULL )
			{
				file->WriteBigArray( tri.silIndexes, tri.numIndexes );
			}
			
			file->WriteBig( tri.numMirroredVerts );
			if( tri.numMirroredVerts > 0 )
			{
				file->WriteBigArray( tri.mirroredVerts, tri.numMirroredVerts );
			}
			
			file->WriteBig( tri.numDupVerts );
			if( tri.numDupVerts > 0 )
			{
				file->WriteBigArray( tri.dupVerts, tri.numDupVerts * 2 );
			}
			
			file->WriteBig( tri.numSilEdges );
			if( tri.numSilEdges > 0 )
			{
				for( int j = 0; j < tri.numSilEdges; j++ )
				{
					file->WriteBig( tri.silEdges[j].p1 );
					file->WriteBig( tri.silEdges[j].p2 );
					file->WriteBig( tri.silEdges[j].v1 );
					file->WriteBig( tri.silEdges[j].v2 );
				}
			}
			
			file->WriteBig( tri.dominantTris != NULL );
			if( tri.dominantTris != NULL )
			{
				for( int j = 0; j < tri.numVerts; j++ )
				{
					file->WriteBig( tri.dominantTris[j].v2 );
					file->WriteBig( tri.dominantTris[j].v3 );
					file->WriteFloat( tri.dominantTris[j].normalizationScale[0] );
					file->WriteFloat( tri.dominantTris[j].normalizationScale[1] );
					file->WriteFloat( tri.dominantTris[j].normalizationScale[2] );
				}
			}
			
			file->WriteBig( tri.numShadowIndexesNoFrontCaps );
			file->WriteBig( tri.numShadowIndexesNoCaps );
			file->WriteBig( tri.shadowCapPlaneBits );
		}
	}
	
	file->WriteVec3( bounds[0] );
	file->WriteVec3( bounds[1] );
	file->WriteBig( overlaysAdded );
	file->WriteBig( lastModifiedFrame );
	file->WriteBig( lastArchivedFrame );
	file->WriteString( name );
	
	// shadowHull
	
	file->WriteBig( isStaticWorldModel );
	file->WriteBig( defaulted );
	file->WriteBig( purged );
	file->WriteBig( fastLoad );
	file->WriteBig( reloadable );
	file->WriteBig( levelLoadReferenced );
	file->WriteBig( hasDrawingSurfaces );
	file->WriteBig( hasInteractingSurfaces );
	file->WriteBig( hasShadowCastingSurfaces );
}

// RB begin
void idRenderModelStatic::ExportOBJ( idFile* objFile, idFile* mtlFile, ID_TIME_T* _timeStamp ) const
{
	if( objFile == NULL || mtlFile == NULL )
	{
		common->Printf( "Failed to ExportOBJ\n" );
		return;
	}
	
	//objFile->Printf( "// generated by %s\n//\n\n", ENGINE_VERSION );
	
	int numVerts = 0;
	idList< const idMaterial* > materials;
	
	for( int i = 0; i < surfaces.Num(); i++ )
	{
		// shadow models use numVerts but have no verts
		if( ( surfaces[i].geometry != NULL ) && ( surfaces[i].geometry->numVerts > 0 ) && ( surfaces[i].geometry->numIndexes > 0 ) && ( surfaces[i].geometry->verts != NULL ) )
		{
			objFile->Printf( "o Geometry.%i\n", surfaces[i].id );
			
			srfTriangles_t& tri = *surfaces[i].geometry;
			
			//file->WriteVec3( tri.bounds[0] );
			//file->WriteVec3( tri.bounds[1] );
			
			// TODO print additional info ?
			
			//file->WriteBig( tri.generateNormals );
			//file->WriteBig( tri.tangentsCalculated );
			//file->WriteBig( tri.perfectHull );
			//file->WriteBig( tri.referencedIndexes );
			
			if( tri.numVerts > 0 && tri.verts != NULL )
			{
				for( int j = 0; j < tri.numVerts; j++ )
				{
					objFile->Printf( "v %1.6f %1.6f %1.6f\n", tri.verts[j].xyz.x, tri.verts[j].xyz.y, tri.verts[j].xyz.z );
				}
				
				for( int j = 0; j < tri.numVerts; j++ )
				{
					const idVec2 vST =  tri.verts[j].GetTexCoord();
					
					objFile->Printf( "vt %1.6f %1.6f\n", vST.x, 1.0f - vST.y );
				}
				
				for( int j = 0; j < tri.numVerts; j++ )
				{
					const idVec3 n = tri.verts[j].GetNormalRaw();
					
					objFile->Printf( "vn %1.6f %1.6f %1.6f\n", n.x, n.y, n.z );
				}
				
				//file->WriteBigArray( tri.verts[j].st, 2 );
				//file->WriteBigArray( tri.verts[j].normal, 4 );
				//file->WriteBigArray( tri.verts[j].tangent, 4 );
				//file->WriteBigArray( tri.verts[j].color, sizeof( tri.verts[j].color ) / sizeof( tri.verts[j].color[0] ) );
				//file->WriteBigArray( tri.verts[j].color2, sizeof( tri.verts[j].color2 ) / sizeof( tri.verts[j].color2[0] ) );
			}
			
			if( surfaces[i].shader != NULL && surfaces[i].shader->GetName() != NULL )
			{
				objFile->Printf( "usemtl %s\n", surfaces[i].shader->GetName() );
				
				materials.AddUnique( surfaces[i].shader );
			}
			
			objFile->Printf( "s 1\n" );
			
			for( int j = 0; j < tri.numIndexes; j += 3 )
			{
				objFile->Printf( "f %i/%i/%i %i/%i/%i %i/%i/%i\n",
								 tri.indexes[j + 2] + 1 + numVerts,
								 tri.indexes[j + 2] + 1 + numVerts,
								 tri.indexes[j + 2] + 1 + numVerts,
								 
								 tri.indexes[j + 1] + 1 + numVerts,
								 tri.indexes[j + 1] + 1 + numVerts,
								 tri.indexes[j + 1] + 1 + numVerts,
								 
								 tri.indexes[j + 0] + 1 + numVerts,
								 tri.indexes[j + 0] + 1 + numVerts,
								 tri.indexes[j + 0] + 1 + numVerts );
			}
			
			objFile->Printf( "\n" );
			
			numVerts += tri.numVerts;
		}
	}
	
	for( int i = 0; i < materials.Num(); i++ )
	{
		const idMaterial* material = materials[i];
		
		mtlFile->Printf( "newmtl %s\n", material->GetName() );
		
		if( material->GetFastPathDiffuseImage() )
		{
			idStr path = material->GetFastPathDiffuseImage()->GetName();
			path.SlashesToBackSlashes();
			path.DefaultFileExtension( ".tga" );
			
			mtlFile->Printf( "\tmap_Kd //..\\..\\..\\%s\n", path.c_str() );
		}
		else if( material->GetEditorImage() )
		{
			idStr path = material->GetEditorImage()->GetName();
			path.SlashesToBackSlashes();
			path.DefaultFileExtension( ".tga" );
			
			mtlFile->Printf( "\tmap_Kd //..\\..\\..\\%s\n", path.c_str() );
		}
		
		
		mtlFile->Printf( "\n" );
	}
}
// RB end

/*
================
idRenderModelStatic::LoadModel
================
*/
void idRenderModelStatic::LoadModel()
{
	PurgeModel();
	InitFromFile( name );
}

/*
================
idRenderModelStatic::InitEmpty
================
*/
void idRenderModelStatic::InitEmpty( const char* fileName )
{
	// model names of the form _area* are static parts of the
	// world, and have already been considered for optimized shadows
	// other model names are inline entity models, and need to be
	// shadowed normally. The world's static batches (_staticbatch_*,
	// R_BuildWorldStaticBatches) are made of areas' surfaces: static
	// parts of the world too
	if( !idStr::Cmpn( fileName, "_area", 5 ) || !idStr::Cmpn( fileName, "_staticbatch_", 13 ) )
	{
		isStaticWorldModel = true;
	}
	else
	{
		isStaticWorldModel = false;
	}
	
	name = fileName;
	reloadable = false;	// if it didn't come from a file, we can't reload it
	PurgeModel();
	purged = false;
	bounds.Zero();
}

/*
================
idRenderModelStatic::AddSurface
================
*/
void idRenderModelStatic::AddSurface( modelSurface_t surface )
{
	surfaces.Append( surface );
	if( surface.geometry )
	{
		bounds += surface.geometry->bounds;
	}
}

/*
================
idRenderModelStatic::Name
================
*/
const char* idRenderModelStatic::Name() const
{
	return name;
}

/*
================
idRenderModelStatic::Timestamp
================
*/
ID_TIME_T idRenderModelStatic::Timestamp() const
{
	return timeStamp;
}

/*
================
idRenderModelStatic::NumSurfaces
================
*/
int idRenderModelStatic::NumSurfaces() const
{
	return surfaces.Num();
}

/*
================
idRenderModelStatic::NumBaseSurfaces
================
*/
int idRenderModelStatic::NumBaseSurfaces() const
{
	return surfaces.Num() - overlaysAdded;
}

/*
================
idRenderModelStatic::Surface
================
*/
const modelSurface_t* idRenderModelStatic::Surface( int surfaceNum ) const
{
	return &surfaces[surfaceNum];
}

/*
================
idRenderModelStatic::AllocSurfaceTriangles
================
*/
srfTriangles_t* idRenderModelStatic::AllocSurfaceTriangles( int numVerts, int numIndexes ) const
{
	srfTriangles_t* tri = R_AllocStaticTriSurf();
	R_AllocStaticTriSurfVerts( tri, numVerts );
	R_AllocStaticTriSurfIndexes( tri, numIndexes );
	return tri;
}

/*
================
idRenderModelStatic::FreeSurfaceTriangles
================
*/
void idRenderModelStatic::FreeSurfaceTriangles( srfTriangles_t* tris ) const
{
	R_FreeStaticTriSurf( tris );
}

/*
================
idRenderModelStatic::IsStaticWorldModel
================
*/
bool idRenderModelStatic::IsStaticWorldModel() const
{
	return isStaticWorldModel;
}

/*
================
R_DeformLeavesBounds
================
*/
bool R_DeformLeavesBounds( const idMaterial* shader, const idDeclSkin* skin )
{
	if( shader != NULL && skin != NULL )
	{
		shader = skin->RemapShaderBySkin( shader );
	}
	if( shader == NULL )
	{
		return false;
	}
	switch( shader->Deform() )
	{
		case DFRM_NONE:
		case DFRM_TURB:		// the texture coordinates
		case DFRM_EYEBALL:	// the texture coordinates of the skinned vertices
			return false;
		default:
			return true;
	}
}

/*
================
idRenderModelStatic::HasUnboundedDeforms
================
*/
bool idRenderModelStatic::HasUnboundedDeforms( const idDeclSkin* skin ) const
{
	for( int i = 0; i < surfaces.Num(); i++ )
	{
		if( R_DeformLeavesBounds( surfaces[i].shader, skin ) )
		{
			return true;
		}
	}
	return false;
}

/*
================
idRenderModelStatic::IsDynamicModel
================
*/
dynamicModel_t idRenderModelStatic::IsDynamicModel() const
{
	// dynamic subclasses will override this
	return DM_STATIC;
}

/*
================
idRenderModelStatic::IsReloadable
================
*/
bool idRenderModelStatic::IsReloadable() const
{
	return reloadable;
}

/*
================
idRenderModelStatic::Bounds
================
*/
idBounds idRenderModelStatic::Bounds( const struct renderEntity_s* mdef ) const
{
	return bounds;
}

/*
================
idRenderModelStatic::DepthHack
================
*/
float idRenderModelStatic::DepthHack() const
{
	return 0.0f;
}

/*
================
idRenderModelStatic::InstantiateDynamicModel
================
*/
idRenderModel* idRenderModelStatic::InstantiateDynamicModel( const struct renderEntity_s* ent, const viewDef_t* view, idRenderModel* cachedModel )
{
	if( cachedModel )
	{
		delete cachedModel;
		cachedModel = NULL;
	}
	common->Error( "InstantiateDynamicModel called on static model '%s'", name.c_str() );
	return NULL;
}

/*
================
idRenderModelStatic::NumJoints
================
*/
int idRenderModelStatic::NumJoints() const
{
	return 0;
}

/*
================
idRenderModelStatic::GetJoints
================
*/
const idMD5Joint* idRenderModelStatic::GetJoints() const
{
	return NULL;
}

/*
================
idRenderModelStatic::GetJointHandle
================
*/
jointHandle_t idRenderModelStatic::GetJointHandle( const char* _name ) const
{
	return INVALID_JOINT;
}

/*
================
idRenderModelStatic::GetJointName
================
*/
const char* idRenderModelStatic::GetJointName( jointHandle_t handle ) const
{
	return "";
}

/*
================
idRenderModelStatic::GetDefaultPose
================
*/
const idJointQuat* idRenderModelStatic::GetDefaultPose() const
{
	return NULL;
}

/*
================
idRenderModelStatic::NearestJoint
================
*/
int idRenderModelStatic::NearestJoint( int surfaceNum, int a, int b, int c ) const
{
	return INVALID_JOINT;
}


//=====================================================================



void idRenderModelStatic::ApplyStaticBatching( bool rebuildDerived )
{
#if defined(ANDROID) && !defined(USE_VULKAN)
	if( !r_staticBatching.GetBool() || fastLoad || isStaticWorldModel || surfaces.Num() == 0 )
	{
		return;
	}

	// Binary .bproc maps contain surfaces that have already passed through
	// FinishSurfaces(). Only world-area geometry is eligible on this path.
	if( rebuildDerived && !isStaticWorldModel )
	{
		return;
	}

	const bool report = r_staticBatchingDebug.GetBool() && ( rebuildDerived || isStaticWorldModel );
	if( report )
	{
		common->Printf( "Static batching evaluating: %s (%d surfaces)\n", name.c_str(), surfaces.Num() );
	}

	if( surfaces.Num() < 2 )
	{
		if( report )
		{
			common->Printf( "Static batching skipped: %s (%d surfaces, nothing to merge)\n", name.c_str(), surfaces.Num() );
		}
		return;
	}

	bool rebuildAllDerived = false;
	bool rebuildMergedDerived = false;

	uint64_t sourceHash = 0;
	const bool sourceCanBeCached = R_StaticBatchComputeSourceHash( name.c_str(), surfaces, sourceHash );
	idStr cachePath;
	const bool cachePathReady = sourceCanBeCached && R_StaticBatchGetCachePath( sourceHash, cachePath );
	idList<modelSurface_t, TAG_MODEL> cachedSurfaces;
	bool cacheHit = false;

	if( cachePathReady )
	{
		cacheHit = R_StaticBatchLoadCache( cachePath.c_str(), sourceHash, cachedSurfaces );
	}

	if( cacheHit )
	{
		rebuildAllDerived = true;
		const int oldSurfaceCount = surfaces.Num();
		R_StaticBatchFreeSurfaces( surfaces );
		for( int i = 0; i < cachedSurfaces.Num(); ++i )
		{
			surfaces.Append( cachedSurfaces[i] );
		}
		cachedSurfaces.SetNum( 0 );

		if( r_staticBatchingDebug.GetBool() )
		{
			common->Printf( "Static batching cache hit: %s (%d -> %d surfaces)\n", name.c_str(), oldSurfaceCount, surfaces.Num() );
		}
	}
	else
	{
		const int oldSurfaceCount = surfaces.Num();
		const int mergedCount = R_StaticBatchMergeSurfaces( surfaces );
		rebuildMergedDerived = mergedCount > 0;
		if( mergedCount > 0 )
		{
			bool saved = false;
			if( cachePathReady )
			{
				saved = R_StaticBatchSaveCache( cachePath.c_str(), sourceHash, surfaces );
			}
			if( r_staticBatchingDebug.GetBool() )
			{
				common->Printf( "Static batching generated: %s (%d -> %d surfaces), cache %s\n",
					name.c_str(), oldSurfaceCount, surfaces.Num(), saved ? "saved" : "unavailable" );
			}
		}
		else if( r_staticBatchingDebug.GetBool() )
		{
			common->Printf( "Static batching skipped: %s (%d surfaces, no compatible merges)\n",
				name.c_str(), oldSurfaceCount );
		}
	}
	if( rebuildDerived && ( rebuildAllDerived || rebuildMergedDerived ) )
	{
		for( int i = 0; i < surfaces.Num(); ++i )
		{
			srfTriangles_t* tri = surfaces[i].geometry;
			if( tri == NULL )
			{
				continue;
			}

			// Cache payloads and newly merged triangles only contain vertices
			// and indexes. Rebuild silhouette, tangent and bound data for them.
			if( rebuildAllDerived || tri->silIndexes == NULL )
			{
				R_CleanupTriangles( tri, tri->generateNormals, true, surfaces[i].shader->UseUnsmoothedTangents() );
			}
		}
	}
#endif
}


void R_BuildWorldStaticBatches( idList<idRenderModel*, TAG_MODEL>& localModels, const char* mapName, idList<idRenderModel*, TAG_MODEL>& outBatches )
{
	outBatches.SetNum( 0 );
#if defined(ANDROID) && !defined(USE_VULKAN)
	// InitFromMap can reuse an already-loaded map without rebuilding its geometry.
	// In that case the original area surfaces are already disabled and these batch
	// models are the persistent representation that must be registered again.
	for( int i = 0; i < localModels.Num(); ++i )
	{
		if( localModels[i] != NULL && idStr::Cmpn( localModels[i]->Name(), "_staticbatch_", 13 ) == 0 )
		{
			outBatches.Append( localModels[i] );
		}
	}
	if( outBatches.Num() > 0 || !r_staticBatching.GetBool() || !r_staticBatchingWorld.GetBool() )
	{
		return;
	}

	struct worldBatchGroup_t
	{
		const idMaterial* shader;
		staticBatchGroupKey_t key;
		int sourceCount;
		int totalVerts;
		int totalIndexes;
	};

	struct worldBatchSource_t
	{
		idRenderModelStatic* model;
		int surfaceIndex;
		int groupIndex;
		bool batched;
	};

	idList<worldBatchGroup_t, TAG_MODEL> groups;
	idList<worldBatchSource_t, TAG_MODEL> sources;
	int eligibleSurfaces = 0;
	int batchedSourceSurfaces = 0;
	int cacheHits = 0;
	int cacheMisses = 0;

	// The BSP compiler already groups surfaces by material inside each _area.
	// Build new batches across all areas so repeated materials can share one draw.
	for( int modelIndex = 0; modelIndex < localModels.Num(); ++modelIndex )
	{
		idRenderModel* baseModel = localModels[modelIndex];
		if( baseModel == NULL || !baseModel->IsStaticWorldModel() ||
			idStr::Cmpn( baseModel->Name(), "_area", 5 ) != 0 )
		{
			continue;
		}

		idRenderModelStatic* areaModel = static_cast<idRenderModelStatic*>( baseModel );
		for( int surfaceIndex = 0; surfaceIndex < areaModel->surfaces.Num(); ++surfaceIndex )
		{
			const modelSurface_t& surface = areaModel->surfaces[surfaceIndex];
			staticBatchGroupKey_t key;
			memset( &key, 0, sizeof( key ) );

			bool skyStage = false;
			for( int stage = 0; surface.shader != NULL && stage < surface.shader->GetNumStages(); stage++ )
			{
				const texgen_t texgen = surface.shader->GetStage( stage )->texture.texgen;
				skyStage |= texgen == TG_SKYBOX_CUBE || texgen == TG_WOBBLESKY_CUBE;
			}
			// never the sky (an area's needsPortalSky reads its surfaces), mirrors and remote views
			if( !R_StaticBatchGetCell( surface, key ) ||
				surface.shader->ShouldCreateBackSides() ||
				surface.shader->IsLOD() ||
				surface.shader->IsPortalSky() || surface.shader->HasSubview() || skyStage ||
				idStr::Icmp( surface.shader->GetName(), "textures/smf/portal_sky" ) == 0 ||
				surface.geometry->numVerts > STATIC_BATCH_MAX_VERTS ||
				surface.geometry->numIndexes > 1200000 )
			{
				continue;
			}

			++eligibleSurfaces;
			int groupIndex = -1;
			for( int i = 0; i < groups.Num(); ++i )
			{
				worldBatchGroup_t& group = groups[i];
				if( group.shader != surface.shader ||
					group.key.cellX != key.cellX || group.key.cellY != key.cellY || group.key.cellZ != key.cellZ ||
					group.key.generateNormals != key.generateNormals ||
					group.sourceCount >= STATIC_BATCH_MAX_SOURCE_SURFACES ||
					group.totalVerts + surface.geometry->numVerts > STATIC_BATCH_MAX_VERTS ||
					group.totalIndexes + surface.geometry->numIndexes > 1200000 )
				{
					continue;
				}
				groupIndex = i;
				break;
			}

			if( groupIndex < 0 )
			{
				worldBatchGroup_t newGroup;
				memset( &newGroup, 0, sizeof( newGroup ) );
				newGroup.shader = surface.shader;
				newGroup.key = key;
				groupIndex = groups.Append( newGroup );
			}

			worldBatchGroup_t& group = groups[groupIndex];
			++group.sourceCount;
			group.totalVerts += surface.geometry->numVerts;
			group.totalIndexes += surface.geometry->numIndexes;

			worldBatchSource_t source;
			source.model = areaModel;
			source.surfaceIndex = surfaceIndex;
			source.groupIndex = groupIndex;
			source.batched = false;
			sources.Append( source );
		}
	}

	int createdBatches = 0;
	for( int groupIndex = 0; groupIndex < groups.Num(); ++groupIndex )
	{
		const worldBatchGroup_t& group = groups[groupIndex];
		if( group.sourceCount < 2 )
		{
			continue;
		}

		// Hash the existing CPU meshes first. On a cache hit, do not duplicate or merge them.
		idList<modelSurface_t, TAG_MODEL> hashSurfaces;
		for( int i = 0; i < sources.Num(); ++i )
		{
			if( sources[i].groupIndex != groupIndex )
			{
				continue;
			}
			modelSurface_t hashSurface = sources[i].model->surfaces[sources[i].surfaceIndex];
			hashSurface.id = sources[i].surfaceIndex; // stable ID; BSP proc surface IDs are not always initialized
			hashSurfaces.Append( hashSurface );
		}

		if( hashSurfaces.Num() != group.sourceCount )
		{
			continue;
		}

		idStr batchKey = va( "%s|world-static-batch|%s|cell:%d:%d:%d|normals:%d|group:%d",
			mapName != NULL ? mapName : "", group.shader->GetName(),
			group.key.cellX, group.key.cellY, group.key.cellZ,
			group.key.generateNormals ? 1 : 0, groupIndex );

		uint64_t sourceHash = 0;
		const bool canHash = R_StaticBatchComputeSourceHash( batchKey.c_str(), hashSurfaces, sourceHash );
		idStr cachePath;
		const bool cachePathReady = canHash && R_StaticBatchGetCachePath( sourceHash, cachePath );
		idList<modelSurface_t, TAG_MODEL> batchSurfaces;
		bool cacheHit = false;
		if( cachePathReady )
		{
			cacheHit = R_StaticBatchLoadCache( cachePath.c_str(), sourceHash, batchSurfaces );
		}

		bool cacheSaved = false;
		if( cacheHit )
		{
			++cacheHits;
		}
		else
		{
			// Cache miss: now allocate independent geometry that the merge helper can own.
			idList<modelSurface_t, TAG_MODEL> sourceCopies;
			for( int i = 0; i < sources.Num(); ++i )
			{
				if( sources[i].groupIndex != groupIndex )
				{
					continue;
				}

				const modelSurface_t& original = sources[i].model->surfaces[sources[i].surfaceIndex];
				const srfTriangles_t* originalTri = original.geometry;
				srfTriangles_t* copyTri = R_AllocStaticTriSurf();
				copyTri->numVerts = originalTri->numVerts;
				copyTri->numIndexes = originalTri->numIndexes;
				copyTri->generateNormals = originalTri->generateNormals;
				R_AllocStaticTriSurfVerts( copyTri, copyTri->numVerts );
				R_AllocStaticTriSurfIndexes( copyTri, copyTri->numIndexes );
				memcpy( copyTri->verts, originalTri->verts, (size_t)copyTri->numVerts * sizeof( idDrawVert ) );
				memcpy( copyTri->indexes, originalTri->indexes, (size_t)copyTri->numIndexes * sizeof( triIndex_t ) );

				modelSurface_t copiedSurface = original;
				copiedSurface.id = sources[i].surfaceIndex;
				copiedSurface.geometry = copyTri;
				sourceCopies.Append( copiedSurface );
			}

			if( sourceCopies.Num() != group.sourceCount )
			{
				R_StaticBatchFreeSurfaces( sourceCopies );
				continue;
			}

			const int mergedCount = R_StaticBatchMergeSurfaces( sourceCopies );
			if( mergedCount <= 0 || sourceCopies.Num() != 1 )
			{
				R_StaticBatchFreeSurfaces( sourceCopies );
				R_StaticBatchFreeSurfaces( batchSurfaces );
				if( r_staticBatchingDebug.GetBool() )
				{
					common->Printf( "Static batching skipped: world %s / %s (%d surfaces, merge failed)\n",
						mapName != NULL ? mapName : "<unknown>", group.shader->GetName(), group.sourceCount );
				}
				continue;
			}

			batchSurfaces.Append( sourceCopies[0] );
			sourceCopies.SetNum( 0 ); // transfer ownership to batchSurfaces
			if( cachePathReady )
			{
				cacheSaved = R_StaticBatchSaveCache( cachePath.c_str(), sourceHash, batchSurfaces );
			}
			++cacheMisses;
		}

		if( batchSurfaces.Num() != 1 || batchSurfaces[0].geometry == NULL )
		{
			R_StaticBatchFreeSurfaces( batchSurfaces );
			continue;
		}

		idStr batchModelName = va( "_staticbatch_%016llx", (unsigned long long)sourceHash );
		idRenderModel* batchModel = renderModelManager->AllocModel();
		batchModel->InitEmpty( batchModelName.c_str() );
		batchModel->AddSurface( batchSurfaces[0] );
		batchSurfaces.SetNum( 0 ); // transfer ownership of the geometry to the model
		batchModel->FinishSurfaces();
		renderModelManager->AddModel( batchModel );
		localModels.Append( batchModel );
		outBatches.Append( batchModel );

		// the sources leave their areas' models below, once every group has read them
		for( int i = 0; i < sources.Num(); ++i )
		{
			if( sources[i].groupIndex == groupIndex )
			{
				sources[i].batched = true;
			}
		}
		batchedSourceSurfaces += group.sourceCount;
		++createdBatches;

		if( r_staticBatchingDebug.GetBool() )
		{
			if( cacheHit )
			{
				common->Printf( "Static batching cache hit: %s (%d -> 1 surfaces)\n",
					batchKey.c_str(), group.sourceCount );
			}
			else
			{
				common->Printf( "Static batching generated: %s (%d -> 1 surfaces), cache %s\n",
					batchKey.c_str(), group.sourceCount, cacheSaved ? "saved" : "unavailable" );
			}
		}
	}

	// The batched surfaces out of their areas' models: their geometry freed, not kept with no indexes (the
	// batches hold it), the ids the indexes again; the models' bounds stay the areas'. The sources come area by
	// area, surface by surface.
	for( int i = 0; i < sources.Num(); )
	{
		idRenderModelStatic* areaModel = sources[i].model;
		idList<bool> taken;
		taken.SetNum( areaModel->surfaces.Num() );
		for( int s = 0; s < taken.Num(); s++ )
		{
			taken[s] = false;
		}
		bool any = false;
		for( ; i < sources.Num() && sources[i].model == areaModel; i++ )
		{
			if( sources[i].batched )
			{
				taken[sources[i].surfaceIndex] = true;
				any = true;
			}
		}
		if( !any )
		{
			continue;
		}
		idList<modelSurface_t, TAG_MODEL> kept;
		for( int s = 0; s < areaModel->surfaces.Num(); s++ )
		{
			if( taken[s] )
			{
				R_FreeStaticTriSurf( areaModel->surfaces[s].geometry );
			}
			else
			{
				modelSurface_t surface = areaModel->surfaces[s];
				surface.id = kept.Num();
				kept.Append( surface );
			}
		}
		areaModel->surfaces = kept;
	}

	if( createdBatches > 0 )
	{
		common->Printf( "Static batching: %d world surfaces of %s in %d batches\n", batchedSourceSurfaces,
			mapName != NULL ? mapName : "<unknown>", createdBatches );
	}
	if( r_staticBatchingDebug.GetBool() )
	{
		common->Printf( "Static batching world summary: %s, eligible=%d, batched=%d, batches=%d, cacheHits=%d, cacheMisses=%d\n",
			mapName != NULL ? mapName : "<unknown>", eligibleSurfaces, batchedSourceSurfaces, createdBatches, cacheHits, cacheMisses );
	}
#endif
}

/*
================
idRenderModelStatic::FinishSurfaces

The mergeShadows option allows surfaces with different textures to share
silhouette edges for shadow calculation, instead of leaving shared edges
hanging.

If any of the original shaders have the noSelfShadow flag set, the surfaces
can't be merged, because they will need to be drawn in different order.

If there is only one surface, a separate merged surface won't be generated.

A model with multiple surfaces can't later have a skinned shader change the
state of the noSelfShadow flag.

-----------------

Creates mirrored copies of two sided surfaces with normal maps, which would
otherwise light funny.

Extends the bounds of deformed surfaces so they don't cull incorrectly at screen edges.

================
*/
void idRenderModelStatic::FinishSurfaces()
{
	int			i;
	int			totalVerts, totalIndexes;

	hasDrawingSurfaces = false;
	hasInteractingSurfaces = false;
	hasShadowCastingSurfaces = false;
	purged = false;
	
	// make sure we don't have a huge bounds even if we don't finish everything
	bounds.Zero();
	
	
	if( surfaces.Num() == 0 )
	{
		return;
	}
	
	// renderBump doesn't care about most of this
	if( fastLoad )
	{
		bounds.Zero();
		for( i = 0; i < surfaces.Num(); i++ )
		{
			const modelSurface_t*	surf = &surfaces[i];
			
			R_BoundTriSurf( surf->geometry );
			bounds.AddBounds( surf->geometry->bounds );
		}
		
		return;
	}
	
	// cleanup all the final surfaces, but don't create sil edges
	totalVerts = 0;
	totalIndexes = 0;
	
	// decide if we are going to merge all the surfaces into one shadower
	int	numOriginalSurfaces = surfaces.Num();
	
	// make sure there aren't any NULL shaders or geometry
	for( i = 0; i < numOriginalSurfaces; i++ )
	{
		const modelSurface_t*	surf = &surfaces[i];
		
		if( surf->geometry == NULL || surf->shader == NULL )
		{
			MakeDefaultModel();
			common->Error( "Model %s, surface %i had NULL geometry", name.c_str(), i );
		}
		if( surf->shader == NULL )
		{
			MakeDefaultModel();
			common->Error( "Model %s, surface %i had NULL shader", name.c_str(), i );
		}
	}
	

	ApplyStaticBatching( false );


	numOriginalSurfaces = surfaces.Num();

	// duplicate and reverse triangles for two sided bump mapped surfaces

	// note that this won't catch surfaces that have their shaders dynamically
	// changed, and won't work with animated models.
	// It is better to create completely separate surfaces, rather than
	// add vertexes and indexes to the existing surface, because the
	// tangent generation wouldn't like the acute shared edges
	for( i = 0; i < numOriginalSurfaces; i++ )
	{
		const modelSurface_t*	surf = &surfaces[i];
		
		if( surf->shader->ShouldCreateBackSides() )
		{
			srfTriangles_t* newTri;
			
			newTri = R_CopyStaticTriSurf( surf->geometry );
			R_ReverseTriangles( newTri );
			
			modelSurface_t	newSurf;
			
			newSurf.shader = surf->shader;
			newSurf.geometry = newTri;
			
			AddSurface( newSurf );
		}
	}
	
	// clean the surfaces
	for( i = 0; i < surfaces.Num(); i++ )
	{
		const modelSurface_t*	surf = &surfaces[i];
		
		R_CleanupTriangles( surf->geometry, surf->geometry->generateNormals, true, surf->shader->UseUnsmoothedTangents() );
		if( surf->shader->SurfaceCastsShadow() )
		{
			totalVerts += surf->geometry->numVerts;
			totalIndexes += surf->geometry->numIndexes;
		}
	}
	
	// add up the total surface area for development information
	for( i = 0; i < surfaces.Num(); i++ )
	{
		const modelSurface_t*	surf = &surfaces[i];
		srfTriangles_t*	tri = surf->geometry;
		
		for( int j = 0; j < tri->numIndexes; j += 3 )
		{
			float	area = idWinding::TriangleArea( tri->verts[tri->indexes[j]].xyz,
													tri->verts[tri->indexes[j + 1]].xyz,  tri->verts[tri->indexes[j + 2]].xyz );
			const_cast<idMaterial*>( surf->shader )->AddToSurfaceArea( area );
		}
	}
	
	// set flags for whole-model rejection
	for( i = 0; i < surfaces.Num(); i++ )
	{
		const modelSurface_t*	surf = &surfaces[i];
		if( surf->shader->IsDrawn() )
		{
			hasDrawingSurfaces = true;
		}
		if( surf->shader->SurfaceCastsShadow() )
		{
			hasShadowCastingSurfaces = true;
		}
		if( surf->shader->ReceivesLighting() )
		{
			hasInteractingSurfaces = true;
		}
		if( strstr( surf->shader->GetName(), "trigger" ) )
		{
			static int breakHere;
			breakHere++;
		}
	}
	
	// calculate the bounds
	if( surfaces.Num() == 0 )
	{
		bounds.Zero();
	}
	else
	{
		bounds.Clear();
		for( i = 0; i < surfaces.Num(); i++ )
		{
			modelSurface_t*	surf = &surfaces[i];
			
			// if the surface has a deformation, increase the bounds
			// the amount here is somewhat arbitrary, designed to handle
			// autosprites and flares, but could be done better with exact
			// deformation information.
			// Note that this doesn't handle deformations that are skinned in
			// at run time...
			if( surf->shader->Deform() != DFRM_NONE )
			{
				srfTriangles_t*	tri = surf->geometry;
				idVec3	mid = ( tri->bounds[1] + tri->bounds[0] ) * 0.5f;
				float	radius = ( tri->bounds[0] - mid ).Length();
				radius += 20.0f;
				
				tri->bounds[0][0] = mid[0] - radius;
				tri->bounds[0][1] = mid[1] - radius;
				tri->bounds[0][2] = mid[2] - radius;
				
				tri->bounds[1][0] = mid[0] + radius;
				tri->bounds[1][1] = mid[1] + radius;
				tri->bounds[1][2] = mid[2] + radius;
			}
			
			// add to the model bounds
			bounds.AddBounds( surf->geometry->bounds );
			
		}
	}
}


typedef struct matchVert_s
{
	struct matchVert_s*	next;
	int		v, tv;
	byte	color[4];
	idVec3	normal;
} matchVert_t;

bool idRenderModelStatic::ConvertDAEToModelSurfaces( const ColladaParser* dae )
{
	Collada::Node**		object;
	Collada::Mesh**		mesh;
	Collada::MeshInstance* meshInstance;
//	Collada::Material**	material;
	const idMaterial*	im1, *im2;
	srfTriangles_t*		tri;
	int					objectNum;
	int					i, j, k;
	int					index, v, tv;
	int* 				vRemap;
	int* 				tvRemap;
	matchVert_t* 		mvTable;	// all of the match verts
	matchVert_t** 		mvHash;		// points inside mvTable for each xyz index
	matchVert_t* 		lastmv;
	matchVert_t* 		mv;
	idVec3				normal;
	float				uOffset, vOffset, textureSin, textureCos;
	float				uTiling, vTiling;
	int* 				mergeTo;
	byte* 				color;
	static byte	identityColor[4] = { 255, 255, 255, 255 };
	modelSurface_t		surf, *modelSurf;
	
	
	if( dae->mNodeLibrary.Num() < 1 )
	{
		return false;
	}
	
	timeStamp = dae->mReader->getTimestamp();
	
	// the modeling programs can save out multiple surfaces with a common
	// material, but we would like to mege them together where possible
	// meaning that this->NumSurfaces() <= ase->objects.currentElements
	mergeTo = ( int* )_alloca( dae->mNodeLibrary.Num() * sizeof( *mergeTo ) );
	surf.geometry = NULL;
	
	if( dae->mMaterialLibrary.Num() == 0 )
	{
		// if we don't have any materials, dump everything into a single surface
		surf.shader = tr.defaultMaterial;
		surf.id = 0;
		this->AddSurface( surf );
		for( i = 0 ; i < dae->mNodeLibrary.Num() ; i++ )
		{
			mergeTo[i] = 0;
		}
	}
	else if( !r_mergeModelSurfaces.GetBool() )
	{
		// don't merge any
		for( i = 0; i < dae->mNodeLibrary.Num(); i++ )
		{
			mergeTo[i] = i;
			object = dae->mNodeLibrary.GetIndex( i ); //object = ase->objects[i];
			
			if( ( *object )->mMeshes.Num() <= 0 )
				continue;
				
			meshInstance = &( *object )->mMeshes[0]; //mesh = &object->mesh;
			
			idStr matName = "_default";
			if( meshInstance->mMaterials.Num() > 0 )
			{
				matName = meshInstance->mMaterials[ 0 ]; //material = ase->materials[object->materialRef];
				
				matName.Replace( "_", "/" );
				matName.StripTrailingOnce( "-material" );
			}
			
			surf.shader = declManager->FindMaterial( matName );
			surf.id = this->NumSurfaces();
			this->AddSurface( surf );
		}
	}
	else
	{
		// search for material matches
		for( i = 0 ; i < dae->mNodeLibrary.Num() ; i++ )
		{
			object = dae->mNodeLibrary.GetIndex( i );
			
			if( ( *object )->mMeshes.Num() <= 0 )
				continue;
				
			meshInstance = &( *object )->mMeshes[0]; //mesh = &object->mesh;
			
			idStr matName = "_default";
			if( meshInstance->mMaterials.Num() > 0 )
			{
				matName = meshInstance->mMaterials[ 0 ]; //material = ase->materials[object->materialRef];
				
				matName.Replace( "_", "/" );
				matName.StripTrailingOnce( "-material" );
			}
			
			im1 = declManager->FindMaterial( matName );
			if( im1->IsDiscrete() )
			{
				// flares, autosprites, etc
				j = this->NumSurfaces();
			}
			else
			{
				for( j = 0 ; j < this->NumSurfaces() ; j++ )
				{
					modelSurf = &this->surfaces[j];
					im2 = modelSurf->shader;
					if( im1 == im2 )
					{
						// merge this
						mergeTo[i] = j;
						break;
					}
				}
			}
			if( j == this->NumSurfaces() )
			{
				// didn't merge
				mergeTo[i] = j;
				surf.shader = im1;
				surf.id = this->NumSurfaces();
				this->AddSurface( surf );
			}
		}
	}
	
	idVectorSubset<idVec3, 3> vertexSubset;
	idVectorSubset<idVec2, 2> texCoordSubset;
	
	// build the surfaces
	for( objectNum = 0; objectNum < dae->mNodeLibrary.Num(); objectNum++ )
	{
		object = ( dae->mNodeLibrary.GetIndex( objectNum ) ); //object = ase->objects[objectNum];
		
		if( ( *object )->mMeshes.Num() <= 0 )
			continue;
			
		meshInstance = &( *object )->mMeshes[0]; //mesh = &object->mesh;
		
		idStr matName = "_default";
#if 0
		if( meshInstance->mMaterials.Num() )
		{
			const Collada::SemanticMappingTable* mappingTable = meshInstance->mMaterials.GetIndex( 0 );
			idStr materialId = mappingTable->mMatName;
			
			if( dae->mMaterialLibrary.Get( materialId, &material ) )
			{
				matName = ( *material )->mEffect;
			}
		}
#else
		if( meshInstance->mMaterials.Num() > 0 )
		{
			matName = meshInstance->mMaterials[ 0 ]; //material = ase->materials[object->materialRef];
		
			matName.Replace( "_", "/" );
			matName.StripTrailingOnce( "-material" );
		}
		
#endif
		im1 = declManager->FindMaterial( matName );
		
		// It seems like the tools our artists are using often generate
		// verts and texcoords slightly separated that should be merged
		// note that we really should combine the surfaces with common materials
		// before doing this operation, because we can miss a slop combination
		// if they are in different surfaces
		
		idStr meshId = ( meshInstance )->mMeshOrController;
		dae->mMeshLibrary.Get( meshId, &mesh );
		
		bool normalsParsed = ( * mesh )->mNormals.Num() > 0; //mesh->normalsParsed;
		
		// completely ignore any explict normals on surfaces with a renderbump command
		// which will guarantee the best contours and least vertexes.
		const char* rb = im1->GetRenderBump();
		if( rb && rb[0] )
		{
			normalsParsed = false;
		}
		
		
		// TODO calculate nodeTransforms recursively using the scene hierarchy
		
		// transform vertex positions and normals
		idMat4 nodeTransform = dae->CalculateResultTransform( ( *object )->mTransforms );
		
		// reset origin to zero for root node
		if( objectNum == 0 )
		{
			nodeTransform[0][3] = 0;
			nodeTransform[1][3] = 0;
			nodeTransform[2][3] = 0;
		}
		
		
		for( j = 0; j < ( *mesh )->mPositions.Num(); j++ )
		{
			const idVec3& p = ( *mesh )->mPositions[j];
			
			( *mesh )->mPositions[ j ] = nodeTransform * p;
		}
		
		for( j = 0; j < ( *mesh )->mNormals.Num(); j++ )
		{
			const idVec3& n = ( *mesh )->mNormals[j];
			
			idVec4 n2( n.x, n.y, n.z, 0 );
			n2 = nodeTransform * n2;
			n2.Normalize();
			
			( *mesh )->mNormals[ j ] = n2.ToVec3();
		}
		
		
		vRemap = ( int* )R_StaticAlloc( ( *mesh )->mPositions.Num() * sizeof( vRemap[0] ) );
		
#if 0
		for( j = 0; j < ( *mesh )->mPositions.Num(); j++ )
		{
			vRemap[j] = j;
		}
#else
		if( fastLoad )
		{
			// renderbump doesn't care about vertex count
			for( j = 0; j < ( *mesh )->mPositions.Num(); j++ )
			{
				vRemap[j] = j;
			}
		}
		else
		{
			float vertexEpsilon = r_slopVertex.GetFloat();
			float expand = 2 * 32 * vertexEpsilon;
			idVec3 mins, maxs;
		
			SIMDProcessor->MinMax( mins, maxs, &( *mesh )->mPositions[0], ( *mesh )->mPositions.Num() );
			mins -= idVec3( expand, expand, expand );
			maxs += idVec3( expand, expand, expand );
			vertexSubset.Init( mins, maxs, 32, 1024 );
			for( j = 0; j < ( *mesh )->mPositions.Num(); j++ )
			{
				vRemap[j] = vertexSubset.FindVector( &( *mesh )->mPositions[0], j, vertexEpsilon );
			}
		}
#endif
		
		tvRemap = ( int* )R_StaticAlloc( ( *mesh )->mTexCoords.Num() * sizeof( tvRemap[0] ) );
		
#if 0
		for( j = 0; j < ( *mesh )->mTexCoords.Num(); j++ )
		{
			tvRemap[j] = j;
		}
#else
		if( fastLoad )
		{
			// renderbump doesn't care about vertex count
			for( j = 0; j < ( *mesh )->mTexCoords.Num(); j++ )
			{
				tvRemap[j] = j;
			}
		}
		else
		{
			float texCoordEpsilon = r_slopTexCoord.GetFloat();
			float expand = 2 * 32 * texCoordEpsilon;
			idVec2 mins, maxs;
		
			SIMDProcessor->MinMax( mins, maxs, &( *mesh )->mTexCoords[0], ( *mesh )->mTexCoords.Num() );
			mins -= idVec2( expand, expand );
			maxs += idVec2( expand, expand );
			texCoordSubset.Init( mins, maxs, 32, 1024 );
			for( j = 0; j < ( *mesh )->mTexCoords.Num(); j++ )
			{
				tvRemap[j] = texCoordSubset.FindVector( &( *mesh )->mTexCoords[0], j, texCoordEpsilon );
			}
		}
#endif
		
		// we need to find out how many unique vertex / texcoord combinations
		// there are, because ASE tracks them separately but we need them unified
		
		// the maximum possible number of combined vertexes is the number of indexes
		mvTable = ( matchVert_t* )R_ClearedStaticAlloc( ( *mesh )->mFacePosIndices.Num() * sizeof( mvTable[0] ) );
		
		// we will have a hash chain based on the xyz values
		mvHash = ( matchVert_t** )R_ClearedStaticAlloc( ( *mesh )->mPositions.Num() * sizeof( mvHash[0] ) );
		
		// allocate triangle surface
		tri = R_AllocStaticTriSurf();
		tri->numVerts = 0;
		tri->numIndexes = 0;
		R_AllocStaticTriSurfIndexes( tri, ( *mesh )->mFacePosIndices.Num() ); //mesh->numFaces * 3 );
		tri->generateNormals = !normalsParsed;
		
		// init default normal, color and tex coord index
		normal.Zero();
		color = identityColor;
		tv = 0;
		
		// find all the unique combinations
		float normalEpsilon = 1.0f - r_slopNormal.GetFloat();
		
		for( j = 0; j < ( ( *mesh )->mFacePosIndices.Num() / 3 ); j++ )
			//for( j = 0; j < ( *mesh )->mFacePosIndices.Num(); j++ )
		{
			// construct triangles in reverse order
			for( k = 2; k >= 0; k-- )
				//for( k = 0; k < 3; k++ )
			{
				//v = mesh->faces[j].vertexNum[k];
				
				//v = ( *mesh )->mFacePosIndices[j];
				index = j * 3 + k;
				
				if( index < 0 || index >= ( *mesh )->mPositions.Num() )
				{
					common->Error( "ConvertDAEToModelSurfaces: bad vertex index in DAE file %s", name.c_str() );
				}
				
				// collapse the position if it was slightly offset
				v = vRemap[ index ];
				
#if 1
				// we may or may not have texcoords to compare
				//if( mesh->numTVFaces == mesh->numFaces && mesh->numTVertexes != 0 )
				if( ( *mesh )->mTexCoords.Num() )
				{
					tv = index; //tv = mesh->faces[j].tVertexNum[k];
					
					if( tv < 0 || tv >= ( *mesh )->mTexCoords.Num() )
					{
						common->Error( "ConvertDAEToModelSurfaces: bad tex coord index in DAE file %s", name.c_str() );
					}
					
					// collapse the tex coord if it was slightly offset
					tv = tvRemap[tv];
				}
				
				
				// we may or may not have normals to compare
				if( normalsParsed )
				{
					normal = ( *mesh )->mNormals[ index ]; //mesh->faces[j].vertexNormals[k];
				}
				
				// we may or may not have colors to compare
				if( ( *mesh )->mColors.Num() > 0 )
				{
					color = ( byte* ) & ( *mesh )->mColors[ index ]; //mesh->faces[j].vertexColors[k];
				}
#endif
				// find a matching vert
				for( lastmv = NULL, mv = mvHash[v]; mv != NULL; lastmv = mv, mv = mv->next )
				{
#if 1
					if( mv->tv != tv )
					{
						continue;
					}
					
					if( *( unsigned* )mv->color != *( unsigned* )color )
					{
						continue;
					}
					
					if( !normalsParsed )
					{
						// if we are going to create the normals, just
						// matching texcoords is enough
						break;
					}
					
					if( mv->normal * normal > normalEpsilon )
					{
						break;		// we already have this one
					}
#endif
				}
				
				if( !mv )
				{
					// allocate a new match vert and link to hash chain
					mv = &mvTable[ tri->numVerts ];
					mv->v = v;
					mv->tv = tv;
					mv->normal = normal;
					*( unsigned* )mv->color = *( unsigned* )color;
					mv->next = NULL;
					
					if( lastmv )
					{
						lastmv->next = mv;
					}
					else
					{
						mvHash[v] = mv;
					}
					tri->numVerts++;
				}
				
				tri->indexes[tri->numIndexes] = mv - mvTable;
				tri->numIndexes++;
			}
		}
		
		// allocate space for the indexes and copy them
		if( tri->numIndexes > ( *mesh )->mFacePosIndices.Num() )// mesh->numFaces * 3 )
		{
			common->FatalError( "ConvertDAEToModelSurfaces: index miscount in DAE file %s", name.c_str() );
		}
		if( tri->numVerts > ( *mesh )->mFacePosIndices.Num() ) //mesh->numFaces * 3 )
		{
			common->FatalError( "ConvertDAEToModelSurfaces: vertex miscount in DAE file %s", name.c_str() );
		}
		
		// an ASE allows the texture coordinates to be scaled, translated, and rotated
		//if( ase->materials.Num() == 0 )
		{
			uOffset = vOffset = 0.0f;
			uTiling = vTiling = 1.0f;
			textureSin = 0.0f;
			textureCos = 1.0f;
		}
		/*
		else
		{
			material = ase->materials[object->materialRef];
			uOffset = -material->uOffset;
			vOffset = material->vOffset;
			uTiling = material->uTiling;
			vTiling = material->vTiling;
			textureSin = idMath::Sin( material->angle );
			textureCos = idMath::Cos( material->angle );
		}
		*/
		
		// now allocate and generate the combined vertexes
		R_AllocStaticTriSurfVerts( tri, tri->numVerts );
		for( j = 0; j < tri->numVerts; j++ )
		{
			mv = &mvTable[j];
			tri->verts[ j ].Clear();
			tri->verts[ j ].xyz = ( *mesh )->mPositions[ mv->v ];
			tri->verts[ j ].SetNormal( mv->normal );
			*( unsigned* )tri->verts[j].color = *( unsigned* )mv->color;
			
			//if( mesh->numTVFaces == mesh->numFaces && mesh->numTVertexes != 0 )
			if( ( *mesh )->mTexCoords.Num() > 0 )
			{
				const idVec2& tv1 = ( *mesh )->mTexCoords[ mv->tv ];
				float u = tv1.x * uTiling + uOffset;
				float v_ = tv1.y * vTiling + vOffset;
				tri->verts[ j ].SetTexCoord( u * textureCos + v_ * textureSin, u * -textureSin + v_ * textureCos );
			}
		}
		
		R_StaticFree( mvTable );
		R_StaticFree( mvHash );
		R_StaticFree( tvRemap );
		R_StaticFree( vRemap );
		
		// see if we need to merge with a previous surface of the same material
		modelSurf = &this->surfaces[mergeTo[ objectNum ]];
		srfTriangles_t*	mergeTri = modelSurf->geometry;
		if( !mergeTri )
		{
			modelSurf->geometry = tri;
		}
		else
		{
			modelSurf->geometry = R_MergeTriangles( mergeTri, tri );
			R_FreeStaticTriSurf( tri );
			R_FreeStaticTriSurf( mergeTri );
		}
	}
	
	return true;
}

/*
=================
idRenderModelStatic::ConvertASEToModelSurfaces
=================
*/
bool idRenderModelStatic::ConvertASEToModelSurfaces( const struct aseModel_s* ase )
{
	aseObject_t* 	object;
	aseMesh_t* 		mesh;
	aseMaterial_t* 	material;
	const idMaterial* im1, *im2;
	srfTriangles_t* tri;
	int				objectNum;
	int				i, j, k;
	int				v, tv;
	int* 			vRemap;
	int* 			tvRemap;
	matchVert_t* 	mvTable;	// all of the match verts
	matchVert_t** 	mvHash;		// points inside mvTable for each xyz index
	matchVert_t* 	lastmv;
	matchVert_t* 	mv;
	idVec3			normal;
	float			uOffset, vOffset, textureSin, textureCos;
	float			uTiling, vTiling;
	int* 			mergeTo;
	byte* 			color;
	static byte	identityColor[4] = { 255, 255, 255, 255 };
	modelSurface_t	surf, *modelSurf;
	
	if( !ase )
	{
		return false;
	}
	if( ase->objects.Num() < 1 )
	{
		return false;
	}
	
	timeStamp = ase->timeStamp;
	
	// the modeling programs can save out multiple surfaces with a common
	// material, but we would like to mege them together where possible
	// meaning that this->NumSurfaces() <= ase->objects.currentElements
	mergeTo = ( int* )_alloca( ase->objects.Num() * sizeof( *mergeTo ) );
	surf.geometry = NULL;
	if( ase->materials.Num() == 0 )
	{
		// if we don't have any materials, dump everything into a single surface
		surf.shader = tr.defaultMaterial;
		surf.id = 0;
		this->AddSurface( surf );
		for( i = 0; i < ase->objects.Num(); i++ )
		{
			mergeTo[i] = 0;
		}
	}
	else if( !r_mergeModelSurfaces.GetBool() )
	{
		// don't merge any
		for( i = 0; i < ase->objects.Num(); i++ )
		{
			mergeTo[i] = i;
			object = ase->objects[i];
			material = ase->materials[object->materialRef];
			surf.shader = declManager->FindMaterial( material->name );
			surf.id = this->NumSurfaces();
			this->AddSurface( surf );
		}
	}
	else
	{
		// search for material matches
		for( i = 0; i < ase->objects.Num(); i++ )
		{
			object = ase->objects[i];
			material = ase->materials[object->materialRef];
			im1 = declManager->FindMaterial( material->name );
			if( im1->IsDiscrete() )
			{
				// flares, autosprites, etc
				j = this->NumSurfaces();
			}
			else
			{
				for( j = 0; j < this->NumSurfaces(); j++ )
				{
					modelSurf = &this->surfaces[j];
					im2 = modelSurf->shader;
					if( im1 == im2 )
					{
						// merge this
						mergeTo[i] = j;
						break;
					}
				}
			}
			if( j == this->NumSurfaces() )
			{
				// didn't merge
				mergeTo[i] = j;
				surf.shader = im1;
				surf.id = this->NumSurfaces();
				this->AddSurface( surf );
			}
		}
	}
	
	idVectorSubset<idVec3, 3> vertexSubset;
	idVectorSubset<idVec2, 2> texCoordSubset;
	
	// build the surfaces
	for( objectNum = 0; objectNum < ase->objects.Num(); objectNum++ )
	{
		object = ase->objects[objectNum];
		mesh = &object->mesh;
		material = ase->materials[object->materialRef];
		im1 = declManager->FindMaterial( material->name );
		
		bool normalsParsed = mesh->normalsParsed;
		
		// completely ignore any explict normals on surfaces with a renderbump command
		// which will guarantee the best contours and least vertexes.
		const char* rb = im1->GetRenderBump();
		if( rb != NULL && rb[0] != '\0' )
		{
			normalsParsed = false;
		}
		
		// It seems like the tools our artists are using often generate
		// verts and texcoords slightly separated that should be merged
		// note that we really should combine the surfaces with common materials
		// before doing this operation, because we can miss a slop combination
		// if they are in different surfaces
		
		vRemap = ( int* )R_StaticAlloc( mesh->numVertexes * sizeof( vRemap[0] ), TAG_MODEL );
		
		if( fastLoad )
		{
			// renderbump doesn't care about vertex count
			for( j = 0; j < mesh->numVertexes; j++ )
			{
				vRemap[j] = j;
			}
		}
		else
		{
			float vertexEpsilon = r_slopVertex.GetFloat();
			float expand = 2 * 32 * vertexEpsilon;
			idVec3 mins, maxs;
			
			SIMDProcessor->MinMax( mins, maxs, mesh->vertexes, mesh->numVertexes );
			mins -= idVec3( expand, expand, expand );
			maxs += idVec3( expand, expand, expand );
			vertexSubset.Init( mins, maxs, 32, 1024 );
			for( j = 0; j < mesh->numVertexes; j++ )
			{
				vRemap[j] = vertexSubset.FindVector( mesh->vertexes, j, vertexEpsilon );
			}
		}
		
		tvRemap = ( int* )R_StaticAlloc( mesh->numTVertexes * sizeof( tvRemap[0] ), TAG_MODEL );
		
		if( fastLoad )
		{
			// renderbump doesn't care about vertex count
			for( j = 0; j < mesh->numTVertexes; j++ )
			{
				tvRemap[j] = j;
			}
		}
		else
		{
			float texCoordEpsilon = r_slopTexCoord.GetFloat();
			float expand = 2 * 32 * texCoordEpsilon;
			idVec2 mins, maxs;
			
			SIMDProcessor->MinMax( mins, maxs, mesh->tvertexes, mesh->numTVertexes );
			mins -= idVec2( expand, expand );
			maxs += idVec2( expand, expand );
			texCoordSubset.Init( mins, maxs, 32, 1024 );
			for( j = 0; j < mesh->numTVertexes; j++ )
			{
				tvRemap[j] = texCoordSubset.FindVector( mesh->tvertexes, j, texCoordEpsilon );
			}
		}
		
		// we need to find out how many unique vertex / texcoord combinations
		// there are, because ASE tracks them separately but we need them unified
		
		// the maximum possible number of combined vertexes is the number of indexes
		mvTable = ( matchVert_t* )R_ClearedStaticAlloc( mesh->numFaces * 3 * sizeof( mvTable[0] ) );
		
		// we will have a hash chain based on the xyz values
		mvHash = ( matchVert_t** )R_ClearedStaticAlloc( mesh->numVertexes * sizeof( mvHash[0] ) );
		
		// allocate triangle surface
		tri = R_AllocStaticTriSurf();
		tri->numVerts = 0;
		tri->numIndexes = 0;
		R_AllocStaticTriSurfIndexes( tri, mesh->numFaces * 3 );
		tri->generateNormals = !normalsParsed;
		
		// init default normal, color and tex coord index
		normal.Zero();
		color = identityColor;
		tv = 0;
		
		// find all the unique combinations
		float normalEpsilon = 1.0f - r_slopNormal.GetFloat();
		for( j = 0; j < mesh->numFaces; j++ )
		{
			for( k = 0; k < 3; k++ )
			{
				v = mesh->faces[j].vertexNum[k];
				
				if( v < 0 || v >= mesh->numVertexes )
				{
					common->Error( "ConvertASEToModelSurfaces: bad vertex index in ASE file %s", name.c_str() );
				}
				
				// collapse the position if it was slightly offset
				v = vRemap[v];
				
				// we may or may not have texcoords to compare
				if( mesh->numTVFaces == mesh->numFaces && mesh->numTVertexes != 0 )
				{
					tv = mesh->faces[j].tVertexNum[k];
					if( tv < 0 || tv >= mesh->numTVertexes )
					{
						common->Error( "ConvertASEToModelSurfaces: bad tex coord index in ASE file %s", name.c_str() );
					}
					// collapse the tex coord if it was slightly offset
					tv = tvRemap[tv];
				}
				
				// we may or may not have normals to compare
				if( normalsParsed )
				{
					normal = mesh->faces[j].vertexNormals[k];
				}
				
				// we may or may not have colors to compare
				if( mesh->colorsParsed )
				{
					color = mesh->faces[j].vertexColors[k];
				}
				
				// find a matching vert
				for( lastmv = NULL, mv = mvHash[v]; mv != NULL; lastmv = mv, mv = mv->next )
				{
					if( mv->tv != tv )
					{
						continue;
					}
					if( *( unsigned* )mv->color != *( unsigned* )color )
					{
						continue;
					}
					if( !normalsParsed )
					{
						// if we are going to create the normals, just
						// matching texcoords is enough
						break;
					}
					if( mv->normal * normal > normalEpsilon )
					{
						break;		// we already have this one
					}
				}
				if( !mv )
				{
					// allocate a new match vert and link to hash chain
					mv = &mvTable[ tri->numVerts ];
					mv->v = v;
					mv->tv = tv;
					mv->normal = normal;
					*( unsigned* )mv->color = *( unsigned* )color;
					mv->next = NULL;
					if( lastmv )
					{
						lastmv->next = mv;
					}
					else
					{
						mvHash[v] = mv;
					}
					tri->numVerts++;
				}
				
				tri->indexes[tri->numIndexes] = mv - mvTable;
				tri->numIndexes++;
			}
		}
		
		// allocate space for the indexes and copy them
		if( tri->numIndexes > mesh->numFaces * 3 )
		{
			common->FatalError( "ConvertASEToModelSurfaces: index miscount in ASE file %s", name.c_str() );
		}
		if( tri->numVerts > mesh->numFaces * 3 )
		{
			common->FatalError( "ConvertASEToModelSurfaces: vertex miscount in ASE file %s", name.c_str() );
		}
		
		// an ASE allows the texture coordinates to be scaled, translated, and rotated
		if( ase->materials.Num() == 0 )
		{
			uOffset = vOffset = 0.0f;
			uTiling = vTiling = 1.0f;
			textureSin = 0.0f;
			textureCos = 1.0f;
		}
		else
		{
			material = ase->materials[object->materialRef];
			uOffset = -material->uOffset;
			vOffset = material->vOffset;
			uTiling = material->uTiling;
			vTiling = material->vTiling;
			textureSin = idMath::Sin( material->angle );
			textureCos = idMath::Cos( material->angle );
		}
		
		// now allocate and generate the combined vertexes
		R_AllocStaticTriSurfVerts( tri, tri->numVerts );
		
		for( j = 0; j < tri->numVerts; j++ )
		{
			mv = &mvTable[j];
			tri->verts[ j ].Clear();
			tri->verts[ j ].xyz = mesh->vertexes[ mv->v ];
			tri->verts[ j ].SetNormal( mv->normal );
			*( unsigned* )tri->verts[j].color = *( unsigned* )mv->color;
			if( mesh->numTVFaces == mesh->numFaces && mesh->numTVertexes != 0 )
			{
				const idVec2& tv1 = mesh->tvertexes[ mv->tv ];
				float u = tv1.x * uTiling + uOffset;
				float v_ = tv1.y * vTiling + vOffset;
				tri->verts[j].SetTexCoord( u * textureCos + v_ * textureSin, u * -textureSin + v_ * textureCos );
			}
		}
		
		R_StaticFree( mvTable );
		R_StaticFree( mvHash );
		R_StaticFree( tvRemap );
		R_StaticFree( vRemap );
		
		// see if we need to merge with a previous surface of the same material
		modelSurf = &this->surfaces[mergeTo[ objectNum ]];
		srfTriangles_t*	mergeTri = modelSurf->geometry;
		if( !mergeTri )
		{
			modelSurf->geometry = tri;
		}
		else
		{
			modelSurf->geometry = R_MergeTriangles( mergeTri, tri );
			R_FreeStaticTriSurf( tri );
			R_FreeStaticTriSurf( mergeTri );
		}
	}
	
	return true;
}

/*
=================
idRenderModelStatic::ConvertLWOToModelSurfaces
=================
*/
bool idRenderModelStatic::ConvertLWOToModelSurfaces( const struct st_lwObject* lwo )
{
	const idMaterial* im1, *im2;
	srfTriangles_t*	tri;
	lwSurface* 		lwoSurf;
	int				numTVertexes;
	int				i, j, k;
	int				v, tv;
	idVec3* 		vList;
	int* 			vRemap;
	idVec2* 		tvList;
	int* 			tvRemap;
	matchVert_t* 	mvTable;	// all of the match verts
	matchVert_t** 	mvHash;		// points inside mvTable for each xyz index
	matchVert_t* 	lastmv;
	matchVert_t* 	mv;
	idVec3			normal;
	int* 			mergeTo;
	byte			color[4];
	modelSurface_t	surf, *modelSurf;
	
	if( !lwo )
	{
		return false;
	}
	if( lwo->surf == NULL )
	{
		return false;
	}
	
	timeStamp = lwo->timeStamp;
	
	// count the number of surfaces
	i = 0;
	for( lwoSurf = lwo->surf; lwoSurf; lwoSurf = lwoSurf->next )
	{
		i++;
	}
	
	// the modeling programs can save out multiple surfaces with a common
	// material, but we would like to merge them together where possible
	mergeTo = ( int* )_alloca( i * sizeof( mergeTo[0] ) );
	memset( &surf, 0, sizeof( surf ) );
	
	if( !r_mergeModelSurfaces.GetBool() )
	{
		// don't merge any
		for( lwoSurf = lwo->surf, i = 0; lwoSurf; lwoSurf = lwoSurf->next, i++ )
		{
			mergeTo[i] = i;
			surf.shader = declManager->FindMaterial( lwoSurf->name );
			surf.id = this->NumSurfaces();
			this->AddSurface( surf );
		}
	}
	else
	{
		// search for material matches
		for( lwoSurf = lwo->surf, i = 0; lwoSurf; lwoSurf = lwoSurf->next, i++ )
		{
			im1 = declManager->FindMaterial( lwoSurf->name );
			if( im1->IsDiscrete() )
			{
				// flares, autosprites, etc
				j = this->NumSurfaces();
			}
			else
			{
				for( j = 0; j < this->NumSurfaces(); j++ )
				{
					modelSurf = &this->surfaces[j];
					im2 = modelSurf->shader;
					if( im1 == im2 )
					{
						// merge this
						mergeTo[i] = j;
						break;
					}
				}
			}
			if( j == this->NumSurfaces() )
			{
				// didn't merge
				mergeTo[i] = j;
				surf.shader = im1;
				surf.id = this->NumSurfaces();
				this->AddSurface( surf );
			}
		}
	}
	
	idVectorSubset<idVec3, 3> vertexSubset;
	idVectorSubset<idVec2, 2> texCoordSubset;
	
	// we only ever use the first layer
	lwLayer* layer = lwo->layer;
	
	// vertex positions
	if( layer->point.count <= 0 )
	{
		common->Warning( "ConvertLWOToModelSurfaces: model \'%s\' has bad or missing vertex data", name.c_str() );
		return false;
	}
	
	vList = ( idVec3* )R_StaticAlloc( layer->point.count * sizeof( vList[0] ), TAG_MODEL );
	for( j = 0; j < layer->point.count; j++ )
	{
		vList[j].x = layer->point.pt[j].pos[0];
		vList[j].y = layer->point.pt[j].pos[2];
		vList[j].z = layer->point.pt[j].pos[1];
	}
	
	// vertex texture coords
	numTVertexes = 0;
	
	if( layer->nvmaps )
	{
		for( lwVMap* vm = layer->vmap; vm; vm = vm->next )
		{
			if( vm->type == LWID_( 'T', 'X', 'U', 'V' ) )
			{
				numTVertexes += vm->nverts;
			}
		}
	}
	
	if( numTVertexes )
	{
		tvList = ( idVec2* )Mem_Alloc( numTVertexes * sizeof( tvList[0] ), TAG_MODEL );
		int offset = 0;
		for( lwVMap* vm = layer->vmap; vm; vm = vm->next )
		{
			if( vm->type == LWID_( 'T', 'X', 'U', 'V' ) )
			{
				vm->offset = offset;
				for( k = 0; k < vm->nverts; k++ )
				{
					tvList[k + offset].x = vm->val[k][0];
					tvList[k + offset].y = 1.0f - vm->val[k][1];	// invert the t
				}
				offset += vm->nverts;
			}
		}
	}
	else
	{
		common->Warning( "ConvertLWOToModelSurfaces: model \'%s\' has bad or missing uv data", name.c_str() );
		numTVertexes = 1;
		tvList = ( idVec2* )Mem_ClearedAlloc( numTVertexes * sizeof( tvList[0] ), TAG_MODEL );
	}
	
	// It seems like the tools our artists are using often generate
	// verts and texcoords slightly separated that should be merged
	// note that we really should combine the surfaces with common materials
	// before doing this operation, because we can miss a slop combination
	// if they are in different surfaces
	
	vRemap = ( int* )R_StaticAlloc( layer->point.count * sizeof( vRemap[0] ), TAG_MODEL );
	
	if( fastLoad )
	{
		// renderbump doesn't care about vertex count
		for( j = 0; j < layer->point.count; j++ )
		{
			vRemap[j] = j;
		}
	}
	else
	{
		float vertexEpsilon = r_slopVertex.GetFloat();
		float expand = 2 * 32 * vertexEpsilon;
		idVec3 mins, maxs;
		
		SIMDProcessor->MinMax( mins, maxs, vList, layer->point.count );
		mins -= idVec3( expand, expand, expand );
		maxs += idVec3( expand, expand, expand );
		vertexSubset.Init( mins, maxs, 32, 1024 );
		for( j = 0; j < layer->point.count; j++ )
		{
			vRemap[j] = vertexSubset.FindVector( vList, j, vertexEpsilon );
		}
	}
	
	tvRemap = ( int* )R_StaticAlloc( numTVertexes * sizeof( tvRemap[0] ), TAG_MODEL );
	
	if( fastLoad )
	{
		// renderbump doesn't care about vertex count
		for( j = 0; j < numTVertexes; j++ )
		{
			tvRemap[j] = j;
		}
	}
	else
	{
		float texCoordEpsilon = r_slopTexCoord.GetFloat();
		float expand = 2 * 32 * texCoordEpsilon;
		idVec2 mins, maxs;
		
		SIMDProcessor->MinMax( mins, maxs, tvList, numTVertexes );
		mins -= idVec2( expand, expand );
		maxs += idVec2( expand, expand );
		texCoordSubset.Init( mins, maxs, 32, 1024 );
		for( j = 0; j < numTVertexes; j++ )
		{
			tvRemap[j] = texCoordSubset.FindVector( tvList, j, texCoordEpsilon );
		}
	}
	
	// build the surfaces
	for( lwoSurf = lwo->surf, i = 0; lwoSurf; lwoSurf = lwoSurf->next, i++ )
	{
		im1 = declManager->FindMaterial( lwoSurf->name );
		
		bool normalsParsed = true;
		
		// completely ignore any explict normals on surfaces with a renderbump command
		// which will guarantee the best contours and least vertexes.
		const char* rb = im1->GetRenderBump();
		if( rb && rb[0] )
		{
			normalsParsed = false;
		}
		
		// we need to find out how many unique vertex / texcoord combinations there are
		
		// the maximum possible number of combined vertexes is the number of indexes
		mvTable = ( matchVert_t* )R_ClearedStaticAlloc( layer->polygon.count * 3 * sizeof( mvTable[0] ) );
		
		// we will have a hash chain based on the xyz values
		mvHash = ( matchVert_t** )R_ClearedStaticAlloc( layer->point.count * sizeof( mvHash[0] ) );
		
		// allocate triangle surface
		tri = R_AllocStaticTriSurf();
		tri->numVerts = 0;
		tri->numIndexes = 0;
		R_AllocStaticTriSurfIndexes( tri, layer->polygon.count * 3 );
		tri->generateNormals = !normalsParsed;
		
		// find all the unique combinations
		float	normalEpsilon;
		if( fastLoad )
		{
			normalEpsilon = 1.0f;	// don't merge unless completely exact
		}
		else
		{
			normalEpsilon = 1.0f - r_slopNormal.GetFloat();
		}
		for( j = 0; j < layer->polygon.count; j++ )
		{
			lwPolygon* poly = &layer->polygon.pol[j];
			
			if( poly->surf.ptr != lwoSurf )
			{
				continue;
			}
			
			if( poly->nverts != 3 )
			{
				common->Warning( "ConvertLWOToModelSurfaces: model %s has too many verts for a poly! Make sure you triplet it down", name.c_str() );
				continue;
			}
			
			for( k = 0; k < 3; k++ )
			{
			
				v = vRemap[poly->v[k].index];
				
				normal.x = poly->v[k].norm[0];
				normal.y = poly->v[k].norm[2];
				normal.z = poly->v[k].norm[1];
				
				// LWO models aren't all that pretty when it comes down to the floating point values they store
				normal.FixDegenerateNormal();
				
				tv = 0;
				
				color[0] = lwoSurf->color.rgb[0] * 255;
				color[1] = lwoSurf->color.rgb[1] * 255;
				color[2] = lwoSurf->color.rgb[2] * 255;
				color[3] = 255;
				
				// first set attributes from the vertex
				lwPoint*	pt = &layer->point.pt[poly->v[k].index];
				int nvm;
				for( nvm = 0; nvm < pt->nvmaps; nvm++ )
				{
					lwVMapPt* vm = &pt->vm[nvm];
					
					if( vm->vmap->type == LWID_( 'T', 'X', 'U', 'V' ) )
					{
						tv = tvRemap[vm->index + vm->vmap->offset];
					}
					if( vm->vmap->type == LWID_( 'R', 'G', 'B', 'A' ) )
					{
						for( int chan = 0; chan < 4; chan++ )
						{
							color[chan] = 255 * vm->vmap->val[vm->index][chan];
						}
					}
				}
				
				// then override with polygon attributes
				for( nvm = 0; nvm < poly->v[k].nvmaps; nvm++ )
				{
					lwVMapPt* vm = &poly->v[k].vm[nvm];
					
					if( vm->vmap->type == LWID_( 'T', 'X', 'U', 'V' ) )
					{
						tv = tvRemap[vm->index + vm->vmap->offset];
					}
					if( vm->vmap->type == LWID_( 'R', 'G', 'B', 'A' ) )
					{
						for( int chan = 0; chan < 4; chan++ )
						{
							color[chan] = 255 * vm->vmap->val[vm->index][chan];
						}
					}
				}
				
				// find a matching vert
				for( lastmv = NULL, mv = mvHash[v]; mv != NULL; lastmv = mv, mv = mv->next )
				{
					if( mv->tv != tv )
					{
						continue;
					}
					if( *( unsigned* )mv->color != *( unsigned* )color )
					{
						continue;
					}
					if( !normalsParsed )
					{
						// if we are going to create the normals, just
						// matching texcoords is enough
						break;
					}
					if( mv->normal * normal > normalEpsilon )
					{
						break;		// we already have this one
					}
				}
				if( !mv )
				{
					// allocate a new match vert and link to hash chain
					mv = &mvTable[ tri->numVerts ];
					mv->v = v;
					mv->tv = tv;
					mv->normal = normal;
					*( unsigned* )mv->color = *( unsigned* )color;
					mv->next = NULL;
					if( lastmv )
					{
						lastmv->next = mv;
					}
					else
					{
						mvHash[v] = mv;
					}
					tri->numVerts++;
				}
				
				tri->indexes[tri->numIndexes] = mv - mvTable;
				tri->numIndexes++;
			}
		}
		
		// allocate space for the indexes and copy them
		if( tri->numIndexes > layer->polygon.count * 3 )
		{
			common->FatalError( "ConvertLWOToModelSurfaces: index miscount in LWO file %s", name.c_str() );
		}
		if( tri->numVerts > layer->polygon.count * 3 )
		{
			common->FatalError( "ConvertLWOToModelSurfaces: vertex miscount in LWO file %s", name.c_str() );
		}
		
		// now allocate and generate the combined vertexes
		R_AllocStaticTriSurfVerts( tri, tri->numVerts );
		
		for( j = 0; j < tri->numVerts; j++ )
		{
			mv = &mvTable[j];
			tri->verts[ j ].Clear();
			tri->verts[ j ].xyz = vList[ mv->v ];
			tri->verts[ j ].SetTexCoord( tvList[ mv->tv ] );
			tri->verts[ j ].SetNormal( mv->normal );
			*( unsigned* )tri->verts[j].color = *( unsigned* )mv->color;
		}
		
		R_StaticFree( mvTable );
		R_StaticFree( mvHash );
		
		// see if we need to merge with a previous surface of the same material
		modelSurf = &this->surfaces[mergeTo[ i ]];
		srfTriangles_t*	mergeTri = modelSurf->geometry;
		if( !mergeTri )
		{
			modelSurf->geometry = tri;
		}
		else
		{
			modelSurf->geometry = R_MergeTriangles( mergeTri, tri );
			R_FreeStaticTriSurf( tri );
			R_FreeStaticTriSurf( mergeTri );
		}
	}
	
	R_StaticFree( tvRemap );
	R_StaticFree( vRemap );
	R_StaticFree( tvList );
	R_StaticFree( vList );
	
	return true;
}

/*
=================
idRenderModelStatic::ConvertLWOToASE
=================
*/
struct aseModel_s* idRenderModelStatic::ConvertLWOToASE( const struct st_lwObject* obj, const char* fileName )
{
	int j, k;
	aseModel_t* ase;
	
	if( !obj )
	{
		return NULL;
	}
	
	// NOTE: using new operator because aseModel_t contains idList class objects
	ase = new( TAG_MODEL ) aseModel_t;
	ase->timeStamp = obj->timeStamp;
	ase->objects.Resize( obj->nlayers, obj->nlayers );
	
	int materialRef = 0;
	
	for( lwSurface* surf = obj->surf; surf; surf = surf->next )
	{
	
		aseMaterial_t* mat = ( aseMaterial_t* )Mem_ClearedAlloc( sizeof( *mat ), TAG_MODEL );
		strcpy( mat->name, surf->name );
		mat->uTiling = mat->vTiling = 1;
		mat->angle = mat->uOffset = mat->vOffset = 0;
		ase->materials.Append( mat );
		
		lwLayer* layer = obj->layer;
		
		aseObject_t* object = ( aseObject_t* )Mem_ClearedAlloc( sizeof( *object ), TAG_MODEL );
		object->materialRef = materialRef++;
		
		aseMesh_t* mesh = &object->mesh;
		ase->objects.Append( object );
		
		mesh->numFaces = layer->polygon.count;
		mesh->numTVFaces = mesh->numFaces;
		mesh->faces = ( aseFace_t* )Mem_Alloc( mesh->numFaces  * sizeof( mesh->faces[0] ), TAG_MODEL );
		
		mesh->numVertexes = layer->point.count;
		mesh->vertexes = ( idVec3* )Mem_Alloc( mesh->numVertexes * sizeof( mesh->vertexes[0] ), TAG_MODEL );
		
		// vertex positions
		if( layer->point.count <= 0 )
		{
			common->Warning( "ConvertLWOToASE: model \'%s\' has bad or missing vertex data", name.c_str() );
		}
		
		for( j = 0; j < layer->point.count; j++ )
		{
			mesh->vertexes[j].x = layer->point.pt[j].pos[0];
			mesh->vertexes[j].y = layer->point.pt[j].pos[2];
			mesh->vertexes[j].z = layer->point.pt[j].pos[1];
		}
		
		// vertex texture coords
		mesh->numTVertexes = 0;
		
		if( layer->nvmaps )
		{
			for( lwVMap* vm = layer->vmap; vm; vm = vm->next )
			{
				if( vm->type == LWID_( 'T', 'X', 'U', 'V' ) )
				{
					mesh->numTVertexes += vm->nverts;
				}
			}
		}
		
		if( mesh->numTVertexes )
		{
			mesh->tvertexes = ( idVec2* )Mem_Alloc( mesh->numTVertexes * sizeof( mesh->tvertexes[0] ), TAG_MODEL );
			int offset = 0;
			for( lwVMap* vm = layer->vmap; vm; vm = vm->next )
			{
				if( vm->type == LWID_( 'T', 'X', 'U', 'V' ) )
				{
					vm->offset = offset;
					for( k = 0; k < vm->nverts; k++ )
					{
						mesh->tvertexes[k + offset].x = vm->val[k][0];
						mesh->tvertexes[k + offset].y = 1.0f - vm->val[k][1];	// invert the t
					}
					offset += vm->nverts;
				}
			}
		}
		else
		{
			common->Warning( "ConvertLWOToASE: model \'%s\' has bad or missing uv data", fileName );
			mesh->numTVertexes = 1;
			mesh->tvertexes = ( idVec2* )Mem_ClearedAlloc( mesh->numTVertexes * sizeof( mesh->tvertexes[0] ), TAG_MODEL );
		}
		
		mesh->normalsParsed = true;
		mesh->colorsParsed = true;	// because we are falling back to the surface color
		
		// triangles
		int faceIndex = 0;
		for( j = 0; j < layer->polygon.count; j++ )
		{
			lwPolygon* poly = &layer->polygon.pol[j];
			
			if( poly->surf.ptr != surf )
			{
				continue;
			}
			
			if( poly->nverts != 3 )
			{
				common->Warning( "ConvertLWOToASE: model %s has too many verts for a poly! Make sure you triplet it down", fileName );
				continue;
			}
			
			mesh->faces[faceIndex].faceNormal.x = poly->norm[0];
			mesh->faces[faceIndex].faceNormal.y = poly->norm[2];
			mesh->faces[faceIndex].faceNormal.z = poly->norm[1];
			
			for( k = 0; k < 3; k++ )
			{
			
				mesh->faces[faceIndex].vertexNum[k] = poly->v[k].index;
				
				mesh->faces[faceIndex].vertexNormals[k].x = poly->v[k].norm[0];
				mesh->faces[faceIndex].vertexNormals[k].y = poly->v[k].norm[2];
				mesh->faces[faceIndex].vertexNormals[k].z = poly->v[k].norm[1];
				
				// complete fallbacks
				mesh->faces[faceIndex].tVertexNum[k] = 0;
				
				mesh->faces[faceIndex].vertexColors[k][0] = surf->color.rgb[0] * 255;
				mesh->faces[faceIndex].vertexColors[k][1] = surf->color.rgb[1] * 255;
				mesh->faces[faceIndex].vertexColors[k][2] = surf->color.rgb[2] * 255;
				mesh->faces[faceIndex].vertexColors[k][3] = 255;
				
				// first set attributes from the vertex
				lwPoint*	pt = &layer->point.pt[poly->v[k].index];
				int nvm;
				for( nvm = 0; nvm < pt->nvmaps; nvm++ )
				{
					lwVMapPt* vm = &pt->vm[nvm];
					
					if( vm->vmap->type == LWID_( 'T', 'X', 'U', 'V' ) )
					{
						mesh->faces[faceIndex].tVertexNum[k] = vm->index + vm->vmap->offset;
					}
					if( vm->vmap->type == LWID_( 'R', 'G', 'B', 'A' ) )
					{
						for( int chan = 0; chan < 4; chan++ )
						{
							mesh->faces[faceIndex].vertexColors[k][chan] = 255 * vm->vmap->val[vm->index][chan];
						}
					}
				}
				
				// then override with polygon attributes
				for( nvm = 0; nvm < poly->v[k].nvmaps; nvm++ )
				{
					lwVMapPt* vm = &poly->v[k].vm[nvm];
					
					if( vm->vmap->type == LWID_( 'T', 'X', 'U', 'V' ) )
					{
						mesh->faces[faceIndex].tVertexNum[k] = vm->index + vm->vmap->offset;
					}
					if( vm->vmap->type == LWID_( 'R', 'G', 'B', 'A' ) )
					{
						for( int chan = 0; chan < 4; chan++ )
						{
							mesh->faces[faceIndex].vertexColors[k][chan] = 255 * vm->vmap->val[vm->index][chan];
						}
					}
				}
			}
			
			faceIndex++;
		}
		
		mesh->numFaces = faceIndex;
		mesh->numTVFaces = faceIndex;
		
		aseFace_t* newFaces = ( aseFace_t* )Mem_Alloc( mesh->numFaces * sizeof( mesh->faces[0] ), TAG_MODEL );
		memcpy( newFaces, mesh->faces, sizeof( mesh->faces[0] ) * mesh->numFaces );
		Mem_Free( mesh->faces );
		mesh->faces = newFaces;
	}
	
	return ase;
}

/*
=================
idRenderModelStatic::ConvertMAToModelSurfaces
=================
*/
bool idRenderModelStatic::ConvertMAToModelSurfaces( const struct maModel_s* ma )
{

	maObject_t* 	object;
	maMesh_t* 		mesh;
	maMaterial_t* 	material;
	
	const idMaterial* im1, *im2;
	srfTriangles_t* tri;
	int				objectNum;
	int				i, j, k;
	int				v, tv;
	int* 			vRemap;
	int* 			tvRemap;
	matchVert_t* 	mvTable;	// all of the match verts
	matchVert_t** 	mvHash;		// points inside mvTable for each xyz index
	matchVert_t* 	lastmv;
	matchVert_t* 	mv;
	idVec3			normal;
	float			uOffset, vOffset, textureSin, textureCos;
	float			uTiling, vTiling;
	int* 			mergeTo;
	byte* 			color;
	static byte	identityColor[4] = { 255, 255, 255, 255 };
	modelSurface_t	surf, *modelSurf;
	
	if( !ma )
	{
		return false;
	}
	if( ma->objects.Num() < 1 )
	{
		return false;
	}
	
	timeStamp = ma->timeStamp;
	
	// the modeling programs can save out multiple surfaces with a common
	// material, but we would like to mege them together where possible
	// meaning that this->NumSurfaces() <= ma->objects.currentElements
	mergeTo = ( int* )_alloca( ma->objects.Num() * sizeof( *mergeTo ) );
	
	surf.geometry = NULL;
	if( ma->materials.Num() == 0 )
	{
		// if we don't have any materials, dump everything into a single surface
		surf.shader = tr.defaultMaterial;
		surf.id = 0;
		this->AddSurface( surf );
		for( i = 0; i < ma->objects.Num(); i++ )
		{
			mergeTo[i] = 0;
		}
	}
	else if( !r_mergeModelSurfaces.GetBool() )
	{
		// don't merge any
		for( i = 0; i < ma->objects.Num(); i++ )
		{
			mergeTo[i] = i;
			object = ma->objects[i];
			if( object->materialRef >= 0 )
			{
				material = ma->materials[object->materialRef];
				surf.shader = declManager->FindMaterial( material->name );
			}
			else
			{
				surf.shader = tr.defaultMaterial;
			}
			surf.id = this->NumSurfaces();
			this->AddSurface( surf );
		}
	}
	else
	{
		// search for material matches
		for( i = 0; i < ma->objects.Num(); i++ )
		{
			object = ma->objects[i];
			if( object->materialRef >= 0 )
			{
				material = ma->materials[object->materialRef];
				im1 = declManager->FindMaterial( material->name );
			}
			else
			{
				im1 = tr.defaultMaterial;
			}
			if( im1->IsDiscrete() )
			{
				// flares, autosprites, etc
				j = this->NumSurfaces();
			}
			else
			{
				for( j = 0; j < this->NumSurfaces(); j++ )
				{
					modelSurf = &this->surfaces[j];
					im2 = modelSurf->shader;
					if( im1 == im2 )
					{
						// merge this
						mergeTo[i] = j;
						break;
					}
				}
			}
			if( j == this->NumSurfaces() )
			{
				// didn't merge
				mergeTo[i] = j;
				surf.shader = im1;
				surf.id = this->NumSurfaces();
				this->AddSurface( surf );
			}
		}
	}
	
	idVectorSubset<idVec3, 3> vertexSubset;
	idVectorSubset<idVec2, 2> texCoordSubset;
	
	// build the surfaces
	for( objectNum = 0; objectNum < ma->objects.Num(); objectNum++ )
	{
		object = ma->objects[objectNum];
		mesh = &object->mesh;
		if( object->materialRef >= 0 )
		{
			material = ma->materials[object->materialRef];
			im1 = declManager->FindMaterial( material->name );
		}
		else
		{
			im1 = tr.defaultMaterial;
		}
		
		bool normalsParsed = mesh->normalsParsed;
		
		// completely ignore any explict normals on surfaces with a renderbump command
		// which will guarantee the best contours and least vertexes.
		const char* rb = im1->GetRenderBump();
		if( rb != NULL && rb[0] != '\0' )
		{
			normalsParsed = false;
		}
		
		// It seems like the tools our artists are using often generate
		// verts and texcoords slightly separated that should be merged
		// note that we really should combine the surfaces with common materials
		// before doing this operation, because we can miss a slop combination
		// if they are in different surfaces
		
		vRemap = ( int* )R_StaticAlloc( mesh->numVertexes * sizeof( vRemap[0] ), TAG_MODEL );
		
		if( fastLoad )
		{
			// renderbump doesn't care about vertex count
			for( j = 0; j < mesh->numVertexes; j++ )
			{
				vRemap[j] = j;
			}
		}
		else
		{
			float vertexEpsilon = r_slopVertex.GetFloat();
			float expand = 2 * 32 * vertexEpsilon;
			idVec3 mins, maxs;
			
			SIMDProcessor->MinMax( mins, maxs, mesh->vertexes, mesh->numVertexes );
			mins -= idVec3( expand, expand, expand );
			maxs += idVec3( expand, expand, expand );
			vertexSubset.Init( mins, maxs, 32, 1024 );
			for( j = 0; j < mesh->numVertexes; j++ )
			{
				vRemap[j] = vertexSubset.FindVector( mesh->vertexes, j, vertexEpsilon );
			}
		}
		
		tvRemap = ( int* )R_StaticAlloc( mesh->numTVertexes * sizeof( tvRemap[0] ), TAG_MODEL );
		
		if( fastLoad )
		{
			// renderbump doesn't care about vertex count
			for( j = 0; j < mesh->numTVertexes; j++ )
			{
				tvRemap[j] = j;
			}
		}
		else
		{
			float texCoordEpsilon = r_slopTexCoord.GetFloat();
			float expand = 2 * 32 * texCoordEpsilon;
			idVec2 mins, maxs;
			
			SIMDProcessor->MinMax( mins, maxs, mesh->tvertexes, mesh->numTVertexes );
			mins -= idVec2( expand, expand );
			maxs += idVec2( expand, expand );
			texCoordSubset.Init( mins, maxs, 32, 1024 );
			for( j = 0; j < mesh->numTVertexes; j++ )
			{
				tvRemap[j] = texCoordSubset.FindVector( mesh->tvertexes, j, texCoordEpsilon );
			}
		}
		
		// we need to find out how many unique vertex / texcoord / color combinations
		// there are, because MA tracks them separately but we need them unified
		
		// the maximum possible number of combined vertexes is the number of indexes
		mvTable = ( matchVert_t* )R_ClearedStaticAlloc( mesh->numFaces * 3 * sizeof( mvTable[0] ) );
		
		// we will have a hash chain based on the xyz values
		mvHash = ( matchVert_t** )R_ClearedStaticAlloc( mesh->numVertexes * sizeof( mvHash[0] ) );
		
		// allocate triangle surface
		tri = R_AllocStaticTriSurf();
		tri->numVerts = 0;
		tri->numIndexes = 0;
		R_AllocStaticTriSurfIndexes( tri, mesh->numFaces * 3 );
		tri->generateNormals = !normalsParsed;
		
		// init default normal, color and tex coord index
		normal.Zero();
		color = identityColor;
		tv = 0;
		
		// find all the unique combinations
		float normalEpsilon = 1.0f - r_slopNormal.GetFloat();
		for( j = 0; j < mesh->numFaces; j++ )
		{
			for( k = 0; k < 3; k++ )
			{
				v = mesh->faces[j].vertexNum[k];
				
				if( v < 0 || v >= mesh->numVertexes )
				{
					common->Error( "ConvertMAToModelSurfaces: bad vertex index in MA file %s", name.c_str() );
				}
				
				// collapse the position if it was slightly offset
				v = vRemap[v];
				
				// we may or may not have texcoords to compare
				if( mesh->numTVertexes != 0 )
				{
					tv = mesh->faces[j].tVertexNum[k];
					if( tv < 0 || tv >= mesh->numTVertexes )
					{
						common->Error( "ConvertMAToModelSurfaces: bad tex coord index in MA file %s", name.c_str() );
					}
					// collapse the tex coord if it was slightly offset
					tv = tvRemap[tv];
				}
				
				// we may or may not have normals to compare
				if( normalsParsed )
				{
					normal = mesh->faces[j].vertexNormals[k];
				}
				
				//BSM: Todo: Fix the vertex colors
				// we may or may not have colors to compare
				if( mesh->faces[j].vertexColors[k] != -1 && mesh->faces[j].vertexColors[k] != -999 )
				{
				
					color = &mesh->colors[mesh->faces[j].vertexColors[k] * 4];
				}
				
				// find a matching vert
				for( lastmv = NULL, mv = mvHash[v]; mv != NULL; lastmv = mv, mv = mv->next )
				{
					if( mv->tv != tv )
					{
						continue;
					}
					if( *( unsigned* )mv->color != *( unsigned* )color )
					{
						continue;
					}
					if( !normalsParsed )
					{
						// if we are going to create the normals, just
						// matching texcoords is enough
						break;
					}
					if( mv->normal * normal > normalEpsilon )
					{
						break;		// we already have this one
					}
				}
				if( !mv )
				{
					// allocate a new match vert and link to hash chain
					mv = &mvTable[ tri->numVerts ];
					mv->v = v;
					mv->tv = tv;
					mv->normal = normal;
					*( unsigned* )mv->color = *( unsigned* )color;
					mv->next = NULL;
					if( lastmv )
					{
						lastmv->next = mv;
					}
					else
					{
						mvHash[v] = mv;
					}
					tri->numVerts++;
				}
				
				tri->indexes[tri->numIndexes] = mv - mvTable;
				tri->numIndexes++;
			}
		}
		
		// allocate space for the indexes and copy them
		if( tri->numIndexes > mesh->numFaces * 3 )
		{
			common->FatalError( "ConvertMAToModelSurfaces: index miscount in MA file %s", name.c_str() );
		}
		if( tri->numVerts > mesh->numFaces * 3 )
		{
			common->FatalError( "ConvertMAToModelSurfaces: vertex miscount in MA file %s", name.c_str() );
		}
		
		// an MA allows the texture coordinates to be scaled, translated, and rotated
		//BSM: Todo: Does Maya support this and if so how
		//if ( ase->materials.Num() == 0 ) {
		uOffset = vOffset = 0.0f;
		uTiling = vTiling = 1.0f;
		textureSin = 0.0f;
		textureCos = 1.0f;
		//} else {
		//	material = ase->materials[object->materialRef];
		//	uOffset = -material->uOffset;
		//	vOffset = material->vOffset;
		//	uTiling = material->uTiling;
		//	vTiling = material->vTiling;
		//	textureSin = idMath::Sin( material->angle );
		//	textureCos = idMath::Cos( material->angle );
		//}
		
		// now allocate and generate the combined vertexes
		R_AllocStaticTriSurfVerts( tri, tri->numVerts );
		
		for( j = 0; j < tri->numVerts; j++ )
		{
			mv = &mvTable[j];
			tri->verts[ j ].Clear();
			tri->verts[ j ].xyz = mesh->vertexes[ mv->v ];
			tri->verts[ j ].SetNormal( mv->normal );
			*( unsigned* )tri->verts[j].color = *( unsigned* )mv->color;
			if( mesh->numTVertexes != 0 )
			{
				const idVec2& tv1 = mesh->tvertexes[ mv->tv ];
				float u = tv1.x * uTiling + uOffset;
				float v_ = tv1.y * vTiling + vOffset;
				tri->verts[j].SetTexCoord( u * textureCos + v_ * textureSin, u * -textureSin + v_ * textureCos );
			}
		}
		
		R_StaticFree( mvTable );
		R_StaticFree( mvHash );
		R_StaticFree( tvRemap );
		R_StaticFree( vRemap );
		
		// see if we need to merge with a previous surface of the same material
		modelSurf = &this->surfaces[mergeTo[ objectNum ]];
		srfTriangles_t*	mergeTri = modelSurf->geometry;
		if( !mergeTri )
		{
			modelSurf->geometry = tri;
		}
		else
		{
			modelSurf->geometry = R_MergeTriangles( mergeTri, tri );
			R_FreeStaticTriSurf( tri );
			R_FreeStaticTriSurf( mergeTri );
		}
	}
	
	return true;
}

/*
=================
idRenderModelStatic::LoadASE
=================
*/
bool idRenderModelStatic::LoadASE( const char* fileName )
{
	aseModel_t* ase;
	
	ase = ASE_Load( fileName );
	if( ase == NULL )
	{
		return false;
	}
	
	ConvertASEToModelSurfaces( ase );
	
	ASE_Free( ase );
	
	return true;
}

/*
=================
idRenderModelStatic::LoadLWO
=================
*/
bool idRenderModelStatic::LoadLWO( const char* fileName )
{
	unsigned int failID;
	int failPos;
	lwObject* lwo;
	
	lwo = lwGetObject( fileName, &failID, &failPos );
	if( lwo == NULL )
	{
		return false;
	}
	
	ConvertLWOToModelSurfaces( lwo );
	
	lwFreeObject( lwo );
	
	return true;
}

/*
=================
idRenderModelStatic::LoadMA
=================
*/
bool idRenderModelStatic::LoadMA( const char* fileName )
{
	maModel_t* ma;
	
	ma = MA_Load( fileName );
	if( ma == NULL )
	{
		return false;
	}
	
	ConvertMAToModelSurfaces( ma );
	
	MA_Free( ma );
	
	return true;
}

// RB: added COLLADA support
bool idRenderModelStatic::LoadDAE( const char* fileName )
{
	bool loaded = false;
	
#if defined(USE_EXCEPTIONS)
	try
#endif
	{
		idTimer timer;
		timer.Start();
		
		ColladaParser parser( fileName );
		
		loaded = ConvertDAEToModelSurfaces( &parser );
		
		timer.Stop();
		
		common->Printf( "...loaded '%s' in %5.2f seconds\n", fileName, timer.Milliseconds() / 1000.0 );
	}
#if defined(USE_EXCEPTIONS)
	catch( idException& e )
	{
		common->Warning( "%s", e.GetError() );
	}
#endif
	
	return loaded;
}
// RB end

//=============================================================================

/*
================
idRenderModelStatic::PurgeModel
================
*/
void idRenderModelStatic::PurgeModel()
{
	for( int i = 0; i < surfaces.Num(); i++ )
	{
		modelSurface_t* surf = &surfaces[i];
		
		if( surf->geometry )
		{
			R_FreeStaticTriSurf( surf->geometry );
		}
	}
	surfaces.Clear();
	
	if( jointsInverted != NULL )
	{
		Mem_Free( jointsInverted );
		jointsInverted = NULL;
	}
	
	purged = true;
}

/*
==============
idRenderModelStatic::FreeVertexCache

We are about to restart the vertex cache, so dump everything
==============
*/
void idRenderModelStatic::FreeVertexCache()
{
	for( int j = 0; j < surfaces.Num(); j++ )
	{
		srfTriangles_t* tri = surfaces[j].geometry;
		if( tri == NULL )
		{
			continue;
		}
		R_FreeStaticTriSurfVertexCaches( tri );
	}
}

/*
================
idRenderModelStatic::ReadFromDemoFile
================
*/
void idRenderModelStatic::ReadFromDemoFile( class idDemoFile* f )
{
	PurgeModel();
	
	InitEmpty( f->ReadHashString() );
	
	int i, j, numSurfaces;
	f->ReadInt( numSurfaces );
	
	for( i = 0; i < numSurfaces; i++ )
	{
		modelSurface_t	surf;
		
		surf.shader = declManager->FindMaterial( f->ReadHashString() );
		
		srfTriangles_t*	tri = R_AllocStaticTriSurf();
		
		f->ReadInt( tri->numIndexes );
		R_AllocStaticTriSurfIndexes( tri, tri->numIndexes );
		for( j = 0; j < tri->numIndexes; ++j )
			f->ReadInt( ( int& )tri->indexes[j] );
			
		f->ReadInt( tri->numVerts );
		R_AllocStaticTriSurfVerts( tri, tri->numVerts );
		
		idVec3 tNormal, tTangent, tBiTangent;
		for( j = 0; j < tri->numVerts; ++j )
		{
			f->ReadVec3( tri->verts[j].xyz );
			f->ReadBigArray( tri->verts[j].st, 2 );
			f->ReadBigArray( tri->verts[j].normal, 4 );
			f->ReadBigArray( tri->verts[j].tangent, 4 );
			f->ReadUnsignedChar( tri->verts[j].color[0] );
			f->ReadUnsignedChar( tri->verts[j].color[1] );
			f->ReadUnsignedChar( tri->verts[j].color[2] );
			f->ReadUnsignedChar( tri->verts[j].color[3] );
		}
		
		surf.geometry = tri;
		
		this->AddSurface( surf );
	}
	this->FinishSurfaces();
}

/*
================
idRenderModelStatic::WriteToDemoFile
================
*/
void idRenderModelStatic::WriteToDemoFile( class idDemoFile* f )
{
	// note that it has been updated
	lastArchivedFrame = tr.frameCount;
	
	f->WriteHashString( this->Name() );
	
	int i, j, iData = surfaces.Num();
	f->WriteInt( iData );
	
	for( i = 0; i < surfaces.Num(); i++ )
	{
		const modelSurface_t*	surf = &surfaces[i];
		
		f->WriteHashString( surf->shader->GetName() );
		
		srfTriangles_t* tri = surf->geometry;
		f->WriteInt( tri->numIndexes );
		for( j = 0; j < tri->numIndexes; ++j )
			f->WriteInt( ( int& )tri->indexes[j] );
		f->WriteInt( tri->numVerts );
		for( j = 0; j < tri->numVerts; ++j )
		{
			f->WriteVec3( tri->verts[j].xyz );
			f->WriteBigArray( tri->verts[j].st, 2 );
			f->WriteBigArray( tri->verts[j].normal, 4 );
			f->WriteBigArray( tri->verts[j].tangent, 4 );
			f->WriteUnsignedChar( tri->verts[j].color[0] );
			f->WriteUnsignedChar( tri->verts[j].color[1] );
			f->WriteUnsignedChar( tri->verts[j].color[2] );
			f->WriteUnsignedChar( tri->verts[j].color[3] );
		}
	}
}

/*
================
idRenderModelStatic::IsLoaded
================
*/
bool idRenderModelStatic::IsLoaded()
{
	return !purged;
}

/*
================
idRenderModelStatic::SetLevelLoadReferenced
================
*/
void idRenderModelStatic::SetLevelLoadReferenced( bool referenced )
{
	levelLoadReferenced = referenced;
}

/*
================
idRenderModelStatic::IsLevelLoadReferenced
================
*/
bool idRenderModelStatic::IsLevelLoadReferenced()
{
	return levelLoadReferenced;
}

/*
=================
idRenderModelStatic::TouchData
=================
*/
void idRenderModelStatic::TouchData()
{
	for( int i = 0; i < surfaces.Num(); i++ )
	{
		const modelSurface_t*	surf = &surfaces[i];
		
		// re-find the material to make sure it gets added to the
		// level keep list
		declManager->FindMaterial( surf->shader->GetName() );
	}
}

/*
=================
idRenderModelStatic::DeleteSurfaceWithId
=================
*/
bool idRenderModelStatic::DeleteSurfaceWithId( int id )
{
	int i;
	
	for( i = 0; i < surfaces.Num(); i++ )
	{
		if( surfaces[i].id == id )
		{
			R_FreeStaticTriSurf( surfaces[i].geometry );
			surfaces.RemoveIndex( i );
			return true;
		}
	}
	return false;
}

/*
=================
idRenderModelStatic::DeleteSurfacesWithNegativeId
=================
*/
void idRenderModelStatic::DeleteSurfacesWithNegativeId()
{
	for( int i = 0; i < surfaces.Num(); i++ )
	{
		if( surfaces[i].id < 0 )
		{
			R_FreeStaticTriSurf( surfaces[i].geometry );
			surfaces.RemoveIndex( i );
			i--;
		}
	}
}

/*
=================
idRenderModelStatic::FindSurfaceWithId
=================
*/
bool idRenderModelStatic::FindSurfaceWithId( int id, int& surfaceNum ) const
{
	for( int i = 0; i < surfaces.Num(); i++ )
	{
		if( surfaces[i].id == id )
		{
			surfaceNum = i;
			return true;
		}
	}
	return false;
}

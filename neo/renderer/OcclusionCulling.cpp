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

#include "precompiled.h"
#pragma hdrstop

#include "RenderCommon.h"

#include <algorithm>

idCVar r_useOcclusionCulling( "r_useOcclusionCulling", "1", CVAR_RENDERER | CVAR_INTEGER, "1 = while it is worth the processor's time (the buffer is not drawn where it hides too little, and asked again twice a second), 2 = always, 0 = never: cull entities, surfaces, lights and shadow casters hidden behind the opaque static world (CPU depth buffer of the primary view, conservative)" );
idCVar r_useScreenRectCulling( "r_useScreenRectCulling", "1", CVAR_RENDERER | CVAR_BOOL, "cull entities and surfaces whose projected bounds miss the scissor rect of the portals they are seen through, give the interactions the rect of their surface (r_useShadowSurfaceScissor then shrinks the light scissor to them)" );
idCVar r_usePortalVolumeCulling( "r_usePortalVolumeCulling", "1", CVAR_RENDERER | CVAR_BOOL, "cull the surfaces of the models seen through portals by the planes of the portal chains they are seen through, not just by the rect around them" );
idCVar r_useShadowCasterCulling( "r_useShadowCasterCulling", "1", CVAR_RENDERER | CVAR_BOOL, "cull shadow casters whose shadow can't reach a visible pixel of the light: outside its scissor rect or hidden behind the static world" );
idCVar r_useFacingCulling( "r_useFacingCulling", "1", CVAR_RENDERER | CVAR_BOOL, "cull a static model's one-sided surface, and its lighting by a light, whose triangles all face away from the eye (up to 256 triangles, no deform)" );
idCVar r_useLightSurfaceCulling( "r_useLightSurfaceCulling", "1", CVAR_RENDERER | CVAR_BOOL, "cull a surface's lighting by a light where the triangles the light reaches project outside the light's rect or hide behind the static world (its shadow is still cast)" );
idCVar r_occlusionMinPixels( "r_occlusionMinPixels", "16", CVAR_RENDERER | CVAR_FLOAT, "an occluder polygon that covers less than this many pixels of the occlusion buffer (256 wide) at its cluster's distance is left out of it, 0 = none is (stand, 96 views: 16 hides as much as 0 with a sixth fewer polygons drawn)" );
idCVar r_showCulling( "r_showCulling", "0", CVAR_RENDERER | CVAR_BOOL, "print the culling counters of the primary view" );

idOcclusionCulling occlusionCulling;

static const float	OCC_NEAR_CLIP_SCALE = 1.01f;	// occluders are clipped a little beyond the near plane
static const float	OCC_DEPTH_MARGIN = 0.5f;	// units a box must be behind the occluders
static const float	OCC_DEPTH_SCALE = 0.002f;	// plus this fraction of its distance
static const float	OCC_EDGE_EPSILON = 0.01f;	// pixels a covered pixel must be inside each occluder edge
static const int	OCC_MAX_POLY_VERTS = 16;
static const int	OCC_CLUSTER_POLYS = 32;
static const float	OCC_MIN_POLY_AREA = 16.0f;	// square units: smaller polygons rarely cover a whole pixel
static const float	OCC_PLANE_NORMAL_EPSILON = 0.99999f;
static const float	OCC_PLANE_DIST_EPSILON = 0.01f;

// r_useOcclusionCulling 1. What a view's buffer is worth: the draws it saves, by what it hid. Stand, 96 views of 12
// maps with the buffer and without, least squares of the draws saved: a hidden entity is six draws (its surfaces, each
// again in every light), a surface 1.2, a light's lighting of a surface 1.4, a light 2.4. A light and a shadow caster
// count for more than those draws here: their shadow volumes fill the stencil behind the walls too (depth fail), and
// those are not in that count. Each draw at OCC_DRAW_MICROSEC of a phone's core for the front end, the back end and
// the driver together. What the buffer costs: drawing it, measured, and OCC_TEST_MICROSEC a box asked of it.
// (That buffer cost the front end a quarter of its time and hid nothing at all in 52 of the 96 views.)
static const float	OCC_DRAWS_ENTITY = 6.0f;
static const float	OCC_DRAWS_SURFACE = 1.25f;
static const float	OCC_DRAWS_INTERACTION = 1.5f;
static const float	OCC_DRAWS_LIGHT = 6.0f;
static const float	OCC_DRAWS_SHADOW = 2.0f;
static const float	OCC_DRAW_MICROSEC = 20.0f;
static const float	OCC_TEST_MICROSEC = 0.15f;
static const int	OCC_IDLE_VIEWS = 4;		// so many views in a row not worth it: no buffer for the next views
static const int	OCC_SLEEP_VIEWS = 30;	// then one view with a buffer in so many, to ask again

/*
===============================================================================

The part of a volume in the view frustum

A box (or a light's volume) crossing the near plane was taken as seen: the floor, the ceiling and the walls of the room
around the eye, the trims along them, cross it out of the view. Measured in the GLES3 renderer of PREY (the port of
this file), 2026-12-17: 20-60% of the tests gave up so. The part in the view frustum is what can be seen: the volume's
faces clipped to the frustum's planes in clip space (linear there). Its vertices are those of the clipped faces but
the ones inside the volume, which are only the corners of the near plane's rect (the frustum's edges meet nowhere else
in front of the eye): a volume holding one of those holds the eye's own pixels, nothing can hide it.

===============================================================================
*/

static ID_INLINE idVec4 R_OccClip( const idRenderMatrix& mvp, const idVec3& p )
{
	return idVec4( mvp[0][0] * p.x + mvp[0][1] * p.y + mvp[0][2] * p.z + mvp[0][3],
				   mvp[1][0] * p.x + mvp[1][1] * p.y + mvp[1][2] * p.z + mvp[1][3],
				   mvp[2][0] * p.x + mvp[2][1] * p.y + mvp[2][2] * p.z + mvp[2][3],
				   mvp[3][0] * p.x + mvp[3][1] * p.y + mvp[3][2] * p.z + mvp[3][3] );
}

static ID_INLINE float R_OccFrustumSide( int plane, const idVec4& c, float nearW )
{
	switch( plane )
	{
		case 0:
			return c.w - nearW;
		case 1:
			return c.w + c.x;
		case 2:
			return c.w - c.x;
		case 3:
			return c.w + c.y;
		default:
			return c.w - c.y;
	}
}

// the near plane rect's corners (clip ( +-nearW, +-nearW, w = nearW )) in the space of mvp: its rows 0, 1 and 3
// ( m [p 1] = c ) solved for p; false where they can't be (no perspective view)
static bool R_OccNearCorners( const idRenderMatrix& mvp, float nearW, idVec3 corners[4] )
{
	idMat3 a;
	idVec3 b;
	static const int rows[3] = { 0, 1, 3 };
	for( int i = 0; i < 3; i++ )
	{
		for( int j = 0; j < 3; j++ )
		{
			a[i][j] = mvp[ rows[i] ][j];
		}
		b[i] = mvp[ rows[i] ][3];
	}
	if( !a.InverseSelf() )
	{
		return false;
	}
	for( int corner = 0; corner < 4; corner++ )
	{
		const idVec3 target( ( ( corner & 1 ) ? nearW : -nearW ) - b[0], ( ( corner & 2 ) ? nearW : -nearW ) - b[1], nearW - b[2] );
		for( int i = 0; i < 3; i++ )
		{
			corners[corner][i] = a[i][0] * target[0] + a[i][1] * target[1] + a[i][2] * target[2];
		}
	}
	return true;
}

struct occClipExtent_t
{
	float	minX, maxX, minY, maxY;		// NDC
	float	nearestW;
	bool	inside;
	occClipExtent_t() : minX( 1e30f ), maxX( -1e30f ), minY( 1e30f ), maxY( -1e30f ), nearestW( 1e30f ), inside( false ) {}
};

// a face of a convex volume (clip space, at most 8 vertexes) clipped to the frustum, its vertexes added to the extent
static void R_OccClipFace( const idVec4* face, int numVerts, float nearW, occClipExtent_t& extent )
{
	idVec4 poly[2][16];
	int num = numVerts;
	int cur = 0;
	for( int k = 0; k < numVerts; k++ )
	{
		poly[0][k] = face[k];
	}
	for( int plane = 0; plane < 5 && num > 0; plane++ )
	{
		const idVec4* in = poly[cur];
		idVec4* out = poly[cur ^ 1];
		float side[16];
		for( int i = 0; i < num; i++ )
		{
			side[i] = R_OccFrustumSide( plane, in[i], nearW );
		}
		int kept = 0;
		for( int i = 0; i < num; i++ )
		{
			const int j = ( i + 1 ) % num;
			if( side[i] >= 0.0f )
			{
				out[ kept++ ] = in[i];
			}
			if( ( side[i] >= 0.0f ) != ( side[j] >= 0.0f ) )
			{
				const float t = side[i] / ( side[i] - side[j] );
				out[ kept++ ] = in[i] + ( in[j] - in[i] ) * t;
			}
		}
		num = kept;
		cur ^= 1;
	}
	for( int i = 0; i < num; i++ )
	{
		const idVec4& c = poly[cur][i];
		const float w = Max( c.w, nearW );
		extent.minX = Min( extent.minX, c.x / w );
		extent.maxX = Max( extent.maxX, c.x / w );
		extent.minY = Min( extent.minY, c.y / w );
		extent.maxY = Max( extent.maxY, c.y / w );
		extent.nearestW = Min( extent.nearestW, w );
		extent.inside = true;
	}
}

/*
===============================================================================

Occluder polygons of a static world model

===============================================================================
*/

class idOccluderModel
{
public:
	struct poly_t
	{
		int				firstVert;
		int				numVerts;
		idPlane			plane;			// normal toward the drawn side
		float			area;			// square units
		bool			twoSided;
	};
	struct cluster_t
	{
		idBounds		bounds;
		int				firstPoly;
		int				numPolys;
	};

	const idRenderModel*	model;
	uint32				signature;
	idList<idVec3>		verts;
	idList<poly_t>		polys;
	idList<cluster_t>	clusters;

	void				Build( const idRenderModel* model );
	static uint32		Signature( const idRenderModel* model );
};

/*
==================
idOccluderModel::Signature

Changes when the model's surfaces do (a reloaded model, another model at the same address).
==================
*/
uint32 idOccluderModel::Signature( const idRenderModel* model )
{
	uint32 sig = ( uint32 )model->NumSurfaces() * 2654435761u;
	for( int i = 0; i < model->NumSurfaces(); i++ )
	{
		const modelSurface_t* surf = model->Surface( i );
		const uint64 tri = ( uint64 )( uintptr_t )surf->geometry;
		const uint64 shader = ( uint64 )( uintptr_t )surf->shader;
		sig = sig * 31u + ( uint32 )( tri ^ ( tri >> 32 ) );
		sig = sig * 31u + ( uint32 )( shader ^ ( shader >> 32 ) );
		if( surf->geometry != NULL )
		{
			sig = sig * 31u + ( uint32 )surf->geometry->numIndexes * 7u + ( uint32 )surf->geometry->numVerts;
		}
	}
	return sig;
}

/*
==================
idOccluderModel::Build

The triangles of the opaque surfaces (idMaterial::IsStaticOccluder), with their GPU facing: a front sided material
is drawn where the triangle appears clockwise (GLS_CULL_FRONTSIDED culls GL_FRONT), so the drawn side is the one
(c - a) x (b - a) points to. Triangles whose vertex normals disagree are left out. Coplanar triangles sharing an edge
are merged greedily into convex polygons (a slightly concave merge still rasterizes inside the polygon: the edge
half planes of a polygon only meet inside it).
==================
*/
void idOccluderModel::Build( const idRenderModel* m )
{
	const int startTime = Sys_Microseconds();
	model = m;
	signature = Signature( m );
	verts.Clear();
	polys.Clear();
	clusters.Clear();

	struct occTri_t
	{
		int			v[3];
		idVec3		normal;		// drawn side
		float		dist;
		float		area;
		bool		twoSided;
		bool		used;
	};

	idList<idVec3> pos;
	idHashIndex posHash( 16384, 16384 );
	idList<occTri_t> tris;
	int numAgainstNormals = 0;

	auto weld = [&]( const idVec3 & p ) -> int
	{
		uint32 bits[3];
		memcpy( bits, p.ToFloatPtr(), sizeof( bits ) );
		const int key = ( int )( bits[0] * 73856093u ^ bits[1] * 19349663u ^ bits[2] * 83492791u );
		for( int i = posHash.First( key ); i != -1; i = posHash.Next( i ) )
		{
			if( pos[i] == p )
			{
				return i;
			}
		}
		const int index = pos.Append( p );
		posHash.Add( key, index );
		return index;
	};

	for( int s = 0; s < m->NumSurfaces(); s++ )
	{
		const modelSurface_t* surf = m->Surface( s );
		const srfTriangles_t* tri = surf->geometry;
		if( surf->shader == NULL || !surf->shader->IsStaticOccluder() || tri == NULL || tri->verts == NULL || tri->indexes == NULL )
		{
			continue;
		}
		const bool twoSided = ( surf->shader->GetCullType() == CT_TWO_SIDED );
		for( int j = 0; j + 2 < tri->numIndexes; j += 3 )
		{
			const idDrawVert& va = tri->verts[tri->indexes[j + 0]];
			const idDrawVert& vb = tri->verts[tri->indexes[j + 1]];
			const idDrawVert& vc = tri->verts[tri->indexes[j + 2]];
			idVec3 normal = ( vc.xyz - va.xyz ).Cross( vb.xyz - va.xyz );
			const float length = normal.Normalize();
			if( length < 0.1f )
			{
				continue;	// degenerate
			}
			if( !twoSided )
			{
				const idVec3 vertexNormals = va.GetNormal() + vb.GetNormal() + vc.GetNormal();
				if( vertexNormals * normal < 1.5f )
				{
					numAgainstNormals++;
					continue;	// the vertex normals don't say the same: leave it out
				}
			}
			occTri_t t;
			t.v[0] = weld( va.xyz );
			t.v[1] = weld( vb.xyz );
			t.v[2] = weld( vc.xyz );
			if( t.v[0] == t.v[1] || t.v[1] == t.v[2] || t.v[2] == t.v[0] )
			{
				continue;
			}
			t.normal = normal;
			t.dist = normal * va.xyz;
			t.area = length * 0.5f;
			t.twoSided = twoSided;
			t.used = false;
			tris.Append( t );
		}
	}
	if( tris.Num() == 0 )
	{
		return;
	}
	const int numTris = tris.Num();

	// directed edges: the triangle with the edge v0 -> v1 in its winding
	struct edge_t
	{
		int		v0, v1;
		int		tri;
	};
	idList<edge_t> edges;
	edges.SetNum( tris.Num() * 3 );
	idHashIndex edgeHash( 16384, tris.Num() * 3 );
	for( int i = 0; i < tris.Num(); i++ )
	{
		for( int k = 0; k < 3; k++ )
		{
			edge_t& e = edges[i * 3 + k];
			e.v0 = tris[i].v[k];
			e.v1 = tris[i].v[( k + 1 ) % 3];
			e.tri = i;
			edgeHash.Add( edgeHash.GenerateKey( e.v0, e.v1 ), i * 3 + k );
		}
	}

	// largest triangles first: they make the polygons
	idList<int> order;
	order.SetNum( tris.Num() );
	for( int i = 0; i < tris.Num(); i++ )
	{
		order[i] = i;
	}
	std::sort( order.Ptr(), order.Ptr() + order.Num(), [&]( int a, int b )
	{
		return tris[a].area > tris[b].area;
	} );

	int loop[OCC_MAX_POLY_VERTS];
	for( int oi = 0; oi < order.Num(); oi++ )
	{
		occTri_t& start = tris[order[oi]];
		if( start.used )
		{
			continue;
		}
		start.used = true;
		int numLoop = 3;
		loop[0] = start.v[0];
		loop[1] = start.v[1];
		loop[2] = start.v[2];
		// the loop's winding normal: (b - a) x (c - a), the opposite of the drawn side
		const idVec3 winding = -start.normal;

		bool grown = true;
		while( grown && numLoop < OCC_MAX_POLY_VERTS )
		{
			grown = false;
			for( int i = 0; i < numLoop && !grown; i++ )
			{
				const int a = loop[i];
				const int b = loop[( i + 1 ) % numLoop];
				// the neighbour has the edge b -> a
				for( int e = edgeHash.First( edgeHash.GenerateKey( b, a ) ); e != -1; e = edgeHash.Next( e ) )
				{
					if( edges[e].v0 != b || edges[e].v1 != a )
					{
						continue;
					}
					occTri_t& n = tris[edges[e].tri];
					if( n.used || n.twoSided != start.twoSided || n.normal * start.normal < OCC_PLANE_NORMAL_EPSILON
							|| idMath::Fabs( n.dist - start.dist ) > OCC_PLANE_DIST_EPSILON )
					{
						continue;
					}
					int q = -1;
					for( int k = 0; k < 3; k++ )
					{
						if( n.v[k] != a && n.v[k] != b )
						{
							q = n.v[k];
						}
					}
					bool inLoop = ( q == -1 );
					for( int k = 0; k < numLoop && !inLoop; k++ )
					{
						inLoop = ( loop[k] == q );
					}
					if( inLoop )
					{
						continue;
					}
					// convex at a, q and b with q between a and b
					const idVec3& pPrev = pos[loop[( i + numLoop - 1 ) % numLoop]];
					const idVec3& pA = pos[a];
					const idVec3& pQ = pos[q];
					const idVec3& pB = pos[b];
					const idVec3& pNext = pos[loop[( i + 2 ) % numLoop]];
					auto convex = [&]( const idVec3 & p0, const idVec3 & p1, const idVec3 & p2 )
					{
						const idVec3 e0 = p1 - p0;
						const idVec3 e1 = p2 - p1;
						return e0.Cross( e1 ) * winding >= -1e-4f * e0.Length() * e1.Length();
					};
					if( !convex( pPrev, pA, pQ ) || !convex( pA, pQ, pB ) || !convex( pQ, pB, pNext ) )
					{
						continue;
					}
					for( int k = numLoop; k > i + 1; k-- )
					{
						loop[k] = loop[k - 1];
					}
					loop[i + 1] = q;
					numLoop++;
					n.used = true;
					grown = true;
					break;
				}
			}
		}

		// area of the polygon
		idVec3 areaVec = vec3_zero;
		for( int k = 1; k + 1 < numLoop; k++ )
		{
			areaVec += ( pos[loop[k]] - pos[loop[0]] ).Cross( pos[loop[k + 1]] - pos[loop[0]] );
		}
		const float polyArea = areaVec.Length() * 0.5f;
		if( polyArea < OCC_MIN_POLY_AREA )
		{
			continue;
		}

		poly_t& p = polys.Alloc();
		p.firstVert = verts.Num();
		p.numVerts = numLoop;
		p.area = polyArea;
		p.plane.SetNormal( start.normal );
		p.plane.SetDist( start.dist );
		p.twoSided = start.twoSided;
		for( int k = 0; k < numLoop; k++ )
		{
			verts.Append( pos[loop[k]] );
		}
	}

	// clusters of nearby polygons (Morton order of the centers) for culling them together
	idBounds bounds;
	bounds.Clear();
	for( int i = 0; i < verts.Num(); i++ )
	{
		bounds.AddPoint( verts[i] );
	}
	const idVec3 size = bounds[1] - bounds[0];
	auto spread = []( uint32 x )
	{
		x &= 0x3ff;
		x = ( x | ( x << 16 ) ) & 0x030000ff;
		x = ( x | ( x << 8 ) ) & 0x0300f00f;
		x = ( x | ( x << 4 ) ) & 0x030c30c3;
		x = ( x | ( x << 2 ) ) & 0x09249249;
		return x;
	};
	idList<uint32> codes;
	codes.SetNum( polys.Num() );
	for( int i = 0; i < polys.Num(); i++ )
	{
		idVec3 center = vec3_zero;
		for( int k = 0; k < polys[i].numVerts; k++ )
		{
			center += verts[polys[i].firstVert + k];
		}
		center /= ( float )polys[i].numVerts;
		uint32 c[3];
		for( int k = 0; k < 3; k++ )
		{
			c[k] = ( size[k] > 0.0f ) ? ( uint32 )idMath::ClampFloat( 0.0f, 1023.0f, ( center[k] - bounds[0][k] ) / size[k] * 1023.0f ) : 0;
		}
		codes[i] = spread( c[0] ) | ( spread( c[1] ) << 1 ) | ( spread( c[2] ) << 2 );
	}
	idList<int> polyOrder;
	polyOrder.SetNum( polys.Num() );
	for( int i = 0; i < polys.Num(); i++ )
	{
		polyOrder[i] = i;
	}
	std::sort( polyOrder.Ptr(), polyOrder.Ptr() + polyOrder.Num(), [&]( int a, int b )
	{
		return codes[a] < codes[b];
	} );
	idList<poly_t> sorted;
	sorted.SetNum( polys.Num() );
	for( int i = 0; i < polys.Num(); i++ )
	{
		sorted[i] = polys[polyOrder[i]];
	}
	polys = sorted;

	for( int first = 0; first < polys.Num(); first += OCC_CLUSTER_POLYS )
	{
		cluster_t& c = clusters.Alloc();
		c.firstPoly = first;
		c.numPolys = Min( OCC_CLUSTER_POLYS, polys.Num() - first );
		// the largest first: a view stops at the first one too small for it (DrawOccluderModel)
		std::sort( polys.Ptr() + first, polys.Ptr() + first + c.numPolys, []( const poly_t & a, const poly_t & b )
		{
			return a.area > b.area;
		} );
		c.bounds.Clear();
		for( int i = first; i < first + c.numPolys; i++ )
		{
			for( int k = 0; k < polys[i].numVerts; k++ )
			{
				c.bounds.AddPoint( verts[polys[i].firstVert + k] );
			}
		}
	}

	verts.Condense();
	polys.Condense();
	clusters.Condense();

	if( r_showCulling.GetBool() )
	{
		common->Printf( "occluders of %s: %i triangles (%i left out against their vertex normals) -> %i polygons, %i clusters in %i us\n",
						m->Name(), numTris, numAgainstNormals, polys.Num(), clusters.Num(), Sys_Microseconds() - startTime );
	}
}

/*
===============================================================================

idOcclusionCulling

===============================================================================
*/

idOcclusionCulling::idOcclusionCulling() :
	activeView( NULL ),
	viewMicroSec( 0 ),
	tests( 0 ),
	idleViews( 0 ),
	sleepViews( 0 ),
	asleep( false ),
	lastCostMicroSec( 0 ),
	lastDrawsSaved( 0 ),
	nearW( 1.0f ),
	width( 0 ),
	height( 0 ),
	blocksWide( 0 ),
	blocksHigh( 0 ),
	modelHash( 256, 256 )
{
}

/*
==================
idOcclusionCulling::Clear
==================
*/
void idOcclusionCulling::Clear()
{
	activeView = NULL;
	models.DeleteContents( true );
	modelHash.Clear();
}

/*
==================
idOcclusionCulling::ForgetModel
==================
*/
void idOcclusionCulling::ForgetModel( const idRenderModel* model )
{
	const int key = modelHash.GenerateKey( ( int )( ( uintptr_t )model >> 4 ) );
	for( int i = modelHash.First( key ); i != -1; i = modelHash.Next( i ) )
	{
		if( models[i]->model == model )
		{
			// (the slot stays, a freed model never matches it again)
			models[i]->model = NULL;
			models[i]->verts.Clear();
			models[i]->polys.Clear();
			models[i]->clusters.Clear();
		}
	}
	activeView = NULL;
}

/*
==================
idOcclusionCulling::IsActive
==================
*/
bool idOcclusionCulling::IsActive() const
{
	return activeView != NULL && activeView == tr.viewDef;
}

/*
==================
idOcclusionCulling::OccluderModelFor
==================
*/
idOccluderModel* idOcclusionCulling::OccluderModelFor( const idRenderModel* model )
{
	const int key = modelHash.GenerateKey( ( int )( ( uintptr_t )model >> 4 ) );
	for( int i = modelHash.First( key ); i != -1; i = modelHash.Next( i ) )
	{
		if( models[i]->model == model )
		{
			if( models[i]->signature != idOccluderModel::Signature( model ) )
			{
				models[i]->Build( model );
			}
			return models[i];
		}
	}
	idOccluderModel* om = new( TAG_RENDER ) idOccluderModel;
	om->Build( model );
	modelHash.Add( key, models.Append( om ) );
	return om;
}

/*
==================
idOcclusionCulling::BeginView
==================
*/
void idOcclusionCulling::BeginView( const viewDef_t* viewDef )
{
	activeView = NULL;
	if( !viewDef->isSubview )
	{
		asleep = false;
	}
	if( r_useOcclusionCulling.GetInteger() == 0 || viewDef->isSubview || viewDef->isMirror || viewDef->isXraySubview
			|| viewDef->areaNum < 0 || viewDef->renderWorld == NULL || tr.primaryRenderView.globalMaterial != NULL )
	{
		return;
	}

	// r_useOcclusionCulling 1: the last views' buffers were not worth their time (EndView); set again, it asks again
	if( r_useOcclusionCulling.IsModified() )
	{
		r_useOcclusionCulling.ClearModified();
		idleViews = 0;
		sleepViews = 0;
	}
	if( r_useOcclusionCulling.GetInteger() == 1 && sleepViews > 0 )
	{
		sleepViews--;
		asleep = true;
		return;
	}

	const int startTime = Sys_Microseconds();

	// the GPU clips everything closer than the near plane: occluders there are no occluders (a camera against a
	// wall), a box reaching it counts as seen
	nearW = viewDef->renderView.cramZNear ? ( r_znear.GetFloat() * 0.25f ) : r_znear.GetFloat();
	nearW = Max( nearW, 0.01f );
	const float occluderNearW = nearW * OCC_NEAR_CLIP_SCALE;

	const float viewWidth = ( float )viewDef->viewport.x2 - ( float )viewDef->viewport.x1;
	const float viewHeight = ( float )viewDef->viewport.y2 - ( float )viewDef->viewport.y1;
	if( viewWidth < 1.0f || viewHeight < 1.0f )
	{
		return;
	}
	width = MAX_WIDTH;
	height = idMath::Ftoi( width * viewHeight / viewWidth );
	height = idMath::ClampInt( BLOCK_SIZE * 4, MAX_HEIGHT, ( height + BLOCK_SIZE - 1 ) & ~( BLOCK_SIZE - 1 ) );
	blocksWide = width >> BLOCK_SHIFT;
	blocksHigh = height >> BLOCK_SHIFT;
	memset( depth, 0, width * height * sizeof( depth[0] ) );

	const float toBufferX = ( float )width / viewWidth;
	const float toBufferY = ( float )height / viewHeight;

	// A polygon of the area A at the distance d covers at most A * focalX * focalY / d^2 pixels of the buffer (seen
	// straight on, in the middle of the view). The ones under r_occlusionMinPixels are left out: in the view it was
	// first counted in, 165 of 265 polygons drawn held 0.6 % of the pixels written (trims, bevels, the far end of a hall).
	const float focalX = idMath::Fabs( viewDef->projectionMatrix[0 * 4 + 0] ) * 0.5f * width;
	const float focalY = idMath::Fabs( viewDef->projectionMatrix[1 * 4 + 1] ) * 0.5f * height;
	const float minAreaScale = ( focalX * focalY > 0.0f ) ? ( Max( 0.0f, r_occlusionMinPixels.GetFloat() ) / ( focalX * focalY ) ) : 0.0f;

	for( const viewEntity_t* vEnt = viewDef->viewEntitys; vEnt != NULL; vEnt = vEnt->next )
	{
		if( vEnt->scissorRect.IsEmpty() )
		{
			continue;
		}
		const idRenderEntityLocal* def = vEnt->entityDef;
		const renderEntity_t& parms = def->parms;
		if( parms.hModel == NULL || !parms.hModel->IsStaticWorldModel() || parms.hModel->IsDynamicModel() != DM_STATIC
				|| parms.customShader != NULL || parms.customSkin != NULL || parms.weaponDepthHack || parms.modelDepthHack != 0.0f
				|| parms.suppressSurfaceInViewID != 0 || parms.allowSurfaceInViewID != 0 )
		{
			continue;
		}
		const idOccluderModel* om = OccluderModelFor( parms.hModel );
		if( om->polys.Num() == 0 )
		{
			continue;
		}

		idRenderMatrix mvp;
		idRenderMatrix::Multiply( viewDef->worldSpace.mvp, def->modelRenderMatrix, mvp );
		idVec3 localViewOrigin;
		R_GlobalPointToLocal( def->modelMatrix, viewDef->renderView.vieworg, localViewOrigin );

		// only where the model is seen through the portals (anything elsewhere is behind the walls around them)
		const int rx1 = Max( 0, idMath::Ftoi( idMath::Floor( vEnt->scissorRect.x1 * toBufferX ) ) - 1 );
		const int ry1 = Max( 0, idMath::Ftoi( idMath::Floor( vEnt->scissorRect.y1 * toBufferY ) ) - 1 );
		const int rx2 = Min( width - 1, idMath::Ftoi( idMath::Ceil( ( vEnt->scissorRect.x2 + 1 ) * toBufferX ) ) );
		const int ry2 = Min( height - 1, idMath::Ftoi( idMath::Ceil( ( vEnt->scissorRect.y2 + 1 ) * toBufferY ) ) );
		if( rx1 > rx2 || ry1 > ry2 )
		{
			continue;
		}
		DrawOccluderModel( om, mvp, localViewOrigin, occluderNearW, minAreaScale, rx1, ry1, rx2, ry2 );
	}

	BuildBlocks();
	activeView = viewDef;
	memset( hidden, 0, sizeof( hidden ) );
	tests = 0;

	viewMicroSec = Sys_Microseconds() - startTime;
	tr.pc.c_occlusionMicroSec += viewMicroSec;
}

/*
==================
idOcclusionCulling::NoteHidden
==================
*/
void idOcclusionCulling::NoteHidden( int entities, int surfaces, int interactions, int lights, int shadows, int numTests )
{
	if( !IsActive() )
	{
		return;
	}
	hidden[0] += entities;
	hidden[1] += surfaces;
	hidden[2] += interactions;
	hidden[3] += lights;
	hidden[4] += shadows;
	tests += numTests;
}

/*
==================
idOcclusionCulling::EndView
==================
*/
void idOcclusionCulling::EndView( const viewDef_t* viewDef )
{
	if( activeView == NULL || activeView != viewDef )
	{
		return;
	}
	const float drawsSaved = hidden[0] * OCC_DRAWS_ENTITY + hidden[1] * OCC_DRAWS_SURFACE + hidden[2] * OCC_DRAWS_INTERACTION
							 + hidden[3] * OCC_DRAWS_LIGHT + hidden[4] * OCC_DRAWS_SHADOW;
	const float cost = viewMicroSec + tests * OCC_TEST_MICROSEC;
	lastCostMicroSec = idMath::Ftoi( cost );
	lastDrawsSaved = idMath::Ftoi( drawsSaved );
	if( drawsSaved * OCC_DRAW_MICROSEC >= cost )
	{
		idleViews = 0;
	}
	else if( ++idleViews >= OCC_IDLE_VIEWS )
	{
		// (the view after the sleep asks again: worth it, and the buffer is back; not, and the sleep goes on)
		idleViews = OCC_IDLE_VIEWS;
		sleepViews = OCC_SLEEP_VIEWS;
	}
	activeView = NULL;
}

/*
==================
idOcclusionCulling::DrawOccluderModel
==================
*/
void idOcclusionCulling::DrawOccluderModel( const idOccluderModel* om, const idRenderMatrix& mvp, const idVec3& localViewOrigin, float clipW, float minAreaScale, int rx1, int ry1, int rx2, int ry2 )
{
	idVec4 clip[OCC_MAX_POLY_VERTS * 2];
	idVec4 clipped[OCC_MAX_POLY_VERTS * 2];
	screenVert_t screen[OCC_MAX_POLY_VERTS * 2];

	// the matrix by columns: a vertex is then three multiplications and additions of four numbers at a time
	float col[4][4];
	for( int r = 0; r < 4; r++ )
	{
		for( int j = 0; j < 4; j++ )
		{
			col[j][r] = mvp[r][j];
		}
	}

	for( int c = 0; c < om->clusters.Num(); c++ )
	{
		const idOccluderModel::cluster_t& cluster = om->clusters[c];
		if( idRenderMatrix::CullBoundsToMVP( mvp, cluster.bounds ) )
		{
			continue;
		}
		// the area under which a polygon of the cluster is too small in this view: by the nearest point of its bounds
		float minArea = 0.0f;
		if( minAreaScale > 0.0f )
		{
			float distSqr = 0.0f;
			for( int i = 0; i < 3; i++ )
			{
				const float d = Max( Max( cluster.bounds[0][i] - localViewOrigin[i], localViewOrigin[i] - cluster.bounds[1][i] ), 0.0f );
				distSqr += d * d;
			}
			minArea = minAreaScale * distSqr;
		}
		for( int pi = cluster.firstPoly; pi < cluster.firstPoly + cluster.numPolys; pi++ )
		{
			const idOccluderModel::poly_t& poly = om->polys[pi];
			if( poly.area < minArea )
			{
				break;	// and the rest of the cluster: they are sorted by area
			}
			if( !poly.twoSided && poly.plane.Distance( localViewOrigin ) <= 0.01f )
			{
				continue;	// seen from behind: the GPU culls it
			}
			const idVec3* v = &om->verts[poly.firstVert];
			int outside = 0x3f;
			bool behind = false;
			for( int k = 0; k < poly.numVerts; k++ )
			{
				idVec4& cv = clip[k];
				float* cvr = cv.ToFloatPtr();
				const float vx = v[k].x, vy = v[k].y, vz = v[k].z;
				for( int r = 0; r < 4; r++ )
				{
					cvr[r] = col[0][r] * vx + col[1][r] * vy + col[2][r] * vz + col[3][r];
				}
				int bits = 0;
				bits |= ( cv.x > -cv.w ) ? 0 : 1;
				bits |= ( cv.x < cv.w ) ? 0 : 2;
				bits |= ( cv.y > -cv.w ) ? 0 : 4;
				bits |= ( cv.y < cv.w ) ? 0 : 8;
				bits |= ( cv.w >= clipW ) ? 0 : 16;
				outside &= bits;
				behind |= ( cv.w < clipW );
			}
			if( outside != 0 )
			{
				continue;	// all corners outside one plane
			}

			// clip to w >= clipW
			const idVec4* in = clip;
			int numIn = poly.numVerts;
			if( behind )
			{
				int numOut = 0;
				for( int j = numIn - 1, k = 0; k < numIn; j = k++ )
				{
					const idVec4& a = in[j];
					const idVec4& b = in[k];
					const float da = a.w - clipW;
					const float db = b.w - clipW;
					if( da >= 0.0f )
					{
						clipped[numOut++] = a;
					}
					if( ( da >= 0.0f ) != ( db >= 0.0f ) )
					{
						const float f = da / ( da - db );
						clipped[numOut] = a + ( b - a ) * f;
						clipped[numOut].w = clipW;
						numOut++;
					}
				}
				if( numOut < 3 )
				{
					continue;
				}
				in = clipped;
				numIn = numOut;
			}

			for( int k = 0; k < numIn; k++ )
			{
				const float invW = 1.0f / in[k].w;
				screen[k].x = ( in[k].x * invW * 0.5f + 0.5f ) * width;
				screen[k].y = ( in[k].y * invW * 0.5f + 0.5f ) * height;
				screen[k].d = invW;
			}
			DrawPolygon( screen, numIn, rx1, ry1, rx2, ry2 );
		}
	}
}

/*
==================
idOcclusionCulling::DrawPolygon

Writes the pixels the convex polygon covers completely, each with the smallest 1/w the polygon has in it.
==================
*/
void idOcclusionCulling::DrawPolygon( const screenVert_t* v, int numVerts, int rx1, int ry1, int rx2, int ry2 )
{
	float minX = v[0].x, maxX = v[0].x, minY = v[0].y, maxY = v[0].y, maxD = v[0].d;
	double area2 = 0.0;
	for( int j = numVerts - 1, k = 0; k < numVerts; j = k++ )
	{
		const screenVert_t& a = v[j];
		const screenVert_t& b = v[k];
		minX = Min( minX, b.x );
		maxX = Max( maxX, b.x );
		minY = Min( minY, b.y );
		maxY = Max( maxY, b.y );
		maxD = Max( maxD, b.d );
		area2 += ( double )a.x * b.y - ( double )b.x * a.y;
	}
	// Covers no whole pixel: smaller than one, or thinner than one. (A convex polygon of the area A and the longest
	// chord D is nowhere wider than 2 A / D across, and one that holds a pixel is at least a pixel across; D is at
	// least the longer side of its bounds. A third of the polygons that got to their edges and rows wrote nothing.)
	if( maxX - minX < 1.0f || maxY - minY < 1.0f || idMath::Fabs( ( float )area2 ) < 2.0f
			|| idMath::Fabs( ( float )area2 ) < Max( maxX - minX, maxY - minY ) )
	{
		return;
	}
	const int y0 = Max( ry1, ( int )floorf( minY ) );
	const int y1 = Min( ry2, ( int )ceilf( maxY ) - 1 );
	const int x0 = Max( rx1, ( int )floorf( minX ) );
	const int x1 = Min( rx2, ( int )ceilf( maxX ) - 1 );
	if( y0 > y1 || x0 > x1 )
	{
		return;
	}

	// Edge functions, positive inside: a x + b y + c. A covered pixel has its worst corner, ( x + ( a < 0 ), y + ( b < 0 ) ),
	// inside each edge by OCC_EDGE_EPSILON pixels: that times the edge's length, here |dx| + |dy| (never less than the
	// length). Solved for x in a row, an edge is a line x = slope * y + icpt: a left edge (a > 0) is the least x of
	// the row, a right one is one past the greatest. So a row takes the largest of the left lines and the smallest of
	// the right ones and rounds twice. A horizontal edge bounds the rows instead.
	const double orientation = ( area2 > 0.0 ) ? 1.0 : -1.0;
	double leftSlope[OCC_MAX_POLY_VERTS * 2], leftIcpt[OCC_MAX_POLY_VERTS * 2];
	double rightSlope[OCC_MAX_POLY_VERTS * 2], rightIcpt[OCC_MAX_POLY_VERTS * 2];
	int numLeft = 0, numRight = 0;
	int yFirst = y0, yLast = y1;
	for( int j = numVerts - 1, k = 0; k < numVerts; j = k++ )
	{
		const screenVert_t& a = v[j];
		const screenVert_t& b = v[k];
		const double dx = ( double )b.x - a.x;
		const double dy = ( double )b.y - a.y;
		const double length = fabs( dx ) + fabs( dy );
		if( length < 1e-6 )
		{
			continue;
		}
		const double ea = -dy * orientation;
		const double eb = dx * orientation;
		const double ec = -( ea * a.x + eb * a.y ) - OCC_EDGE_EPSILON * length + ( ( eb < 0.0 ) ? eb : 0.0 );
		if( fabs( ea ) > 1e-9 * length )
		{
			const double toX = -1.0 / ea;
			if( ea > 0.0 )
			{
				leftSlope[numLeft] = eb * toX;
				leftIcpt[numLeft++] = ec * toX;
			}
			else
			{
				rightSlope[numRight] = eb * toX;
				rightIcpt[numRight++] = ec * toX;
			}
		}
		else
		{
			// b y + c >= 0 (b is not zero: the edge has a length)
			const double yEdge = -ec / eb;
			if( eb > 0.0 )
			{
				if( yEdge > yFirst )
				{
					yFirst = ( yEdge > y1 ) ? ( y1 + 1 ) : ( int )ceil( yEdge );
				}
			}
			else if( yEdge < yLast )
			{
				yLast = ( yEdge < y0 ) ? ( y0 - 1 ) : ( int )floor( yEdge );
			}
		}
	}

	// 1/w over the screen: the plane through three vertices spanning a large triangle (the farthest vertex from the
	// first one, then the one farthest from the line between them)
	const int i0 = 0;
	int i1 = 1;
	double best = -1.0;
	for( int k = 1; k < numVerts; k++ )
	{
		const double dx = ( double )v[k].x - v[i0].x, dy = ( double )v[k].y - v[i0].y;
		if( dx * dx + dy * dy > best )
		{
			best = dx * dx + dy * dy;
			i1 = k;
		}
	}
	int i2 = ( i1 == 1 ) ? 2 : 1;
	best = -1.0;
	for( int k = 1; k < numVerts; k++ )
	{
		if( k == i1 )
		{
			continue;
		}
		const double t = fabs( ( ( double )v[i1].x - v[i0].x ) * ( ( double )v[k].y - v[i0].y ) - ( ( double )v[k].x - v[i0].x ) * ( ( double )v[i1].y - v[i0].y ) );
		if( t > best )
		{
			best = t;
			i2 = k;
		}
	}
	const double ax = v[i1].x - v[i0].x, ay = v[i1].y - v[i0].y, ad = v[i1].d - v[i0].d;
	const double bx = v[i2].x - v[i0].x, by = v[i2].y - v[i0].y, bd = v[i2].d - v[i0].d;
	const double det = ax * by - bx * ay;
	if( idMath::Fabs( ( float )det ) < 0.5f )
	{
		return;
	}
	const double planeA = ( ad * by - bd * ay ) / det;
	const double planeB = ( ax * bd - bx * ad ) / det;
	const double planeC = v[i0].d - planeA * v[i0].x - planeB * v[i0].y;
	// the corner of a pixel with the smallest 1/w
	const double cornerX = ( planeA < 0.0 ) ? 1.0 : 0.0;
	const double cornerY = ( planeB < 0.0 ) ? 1.0 : 0.0;
	const float rowA = ( float )planeA;

	for( int y = yFirst; y <= yLast; y++ )
	{
		// the pixels x with lo <= x and x + 1 <= hi
		const double yd = y;
		double lo = x0, hi = x1 + 1;
		for( int e = 0; e < numLeft; e++ )
		{
			lo = Max( lo, leftSlope[e] * yd + leftIcpt[e] );
		}
		for( int e = 0; e < numRight; e++ )
		{
			hi = Min( hi, rightSlope[e] * yd + rightIcpt[e] );
		}
		if( !( hi >= lo ) )
		{
			continue;
		}
		// (neither is negative here, so the casts round down)
		int xLo = ( int )lo;
		xLo += ( ( double )xLo < lo ) ? 1 : 0;
		const int xHi = ( int )hi - 1;
		if( xLo > xHi )
		{
			continue;
		}
		// (single precision from here: a part in ten million of 1/w, the hidden test's margin is two in a thousand)
		float* row = &depth[y * width];
		const float rowD = ( float )( planeA * cornerX + planeB * ( y + cornerY ) + planeC );
		if( xHi - xLo >= 3 )
		{
			// Four pixels a step, and the last four of the row again where its length is not a multiple of four:
			// a pixel written twice gets the same number. (A loop a pixel long ended every row otherwise.)
			int x = xLo;
			for( ; x + 3 <= xHi; x += 4 )
			{
				for( int i = 0; i < 4; i++ )
				{
					float d = rowA * ( float )( x + i ) + rowD;
					d = ( d < maxD ) ? d : maxD;
					row[x + i] = ( row[x + i] > d ) ? row[x + i] : d;
				}
			}
			if( x <= xHi )
			{
				x = xHi - 3;
				for( int i = 0; i < 4; i++ )
				{
					float d = rowA * ( float )( x + i ) + rowD;
					d = ( d < maxD ) ? d : maxD;
					row[x + i] = ( row[x + i] > d ) ? row[x + i] : d;
				}
			}
		}
		else
		{
			for( int x = xLo; x <= xHi; x++ )
			{
				float d = rowA * ( float )x + rowD;
				d = ( d < maxD ) ? d : maxD;
				row[x] = ( row[x] > d ) ? row[x] : d;
			}
		}
	}
	tr.pc.c_occluderPolys++;
}

/*
==================
idOcclusionCulling::BuildBlocks
==================
*/
void idOcclusionCulling::BuildBlocks()
{
	assert( BLOCK_SIZE == 8 );
	for( int by = 0; by < blocksHigh; by++ )
	{
		for( int bx = 0; bx < blocksWide; bx++ )
		{
			// (a column at a time first: eight numbers a step, then the eight of them)
			const float* row = &depth[( by * BLOCK_SIZE ) * width + bx * BLOCK_SIZE];
			float m[8];
			for( int x = 0; x < 8; x++ )
			{
				m[x] = row[x];
			}
			for( int y = 1; y < 8; y++ )
			{
				row += width;
				for( int x = 0; x < 8; x++ )
				{
					m[x] = ( row[x] < m[x] ) ? row[x] : m[x];
				}
			}
			const float m0 = Min( Min( m[0], m[1] ), Min( m[2], m[3] ) );
			const float m1 = Min( Min( m[4], m[5] ), Min( m[6], m[7] ) );
			blockDepth[by * blocksWide + bx] = Min( m0, m1 );
		}
	}
}

/*
==================
idOcclusionCulling::RectHidden

Every pixel of the rect holds an occluder nearer than nearestW (with the margin).
==================
*/
bool idOcclusionCulling::RectHidden( int x1, int y1, int x2, int y2, float nearestW ) const
{
	const float limitW = nearestW - ( OCC_DEPTH_MARGIN + OCC_DEPTH_SCALE * nearestW );
	if( limitW < nearW )
	{
		return false;
	}
	const float limitD = 1.0f / limitW;
	for( int by = y1 >> BLOCK_SHIFT; by <= ( y2 >> BLOCK_SHIFT ); by++ )
	{
		for( int bx = x1 >> BLOCK_SHIFT; bx <= ( x2 >> BLOCK_SHIFT ); bx++ )
		{
			if( blockDepth[by * blocksWide + bx] > limitD )
			{
				continue;	// all of the block is nearer
			}
			const int px1 = Max( x1, bx << BLOCK_SHIFT );
			const int px2 = Min( x2, ( bx << BLOCK_SHIFT ) + BLOCK_SIZE - 1 );
			const int py1 = Max( y1, by << BLOCK_SHIFT );
			const int py2 = Min( y2, ( by << BLOCK_SHIFT ) + BLOCK_SIZE - 1 );
			for( int y = py1; y <= py2; y++ )
			{
				const float* row = &depth[y * width];
				for( int x = px1; x <= px2; x++ )
				{
					if( row[x] <= limitD )
					{
						return false;
					}
				}
			}
		}
	}
	return true;
}

/*
==================
idOcclusionCulling::BoxHidden
==================
*/
bool idOcclusionCulling::BoxHidden( const idRenderMatrix& mvp, const idBounds& bounds ) const
{
	if( !IsActive() || bounds.IsCleared() )
	{
		return false;
	}
	idVec3 corners[8];
	bounds.ToPoints( corners );
	idVec4 clip[8];
	bool crossesNear = false;
	for( int k = 0; k < 8; k++ )
	{
		clip[k] = R_OccClip( mvp, corners[k] );
		crossesNear |= ( clip[k].w < nearW );
	}
	occClipExtent_t extent;
	if( !crossesNear )
	{
		for( int k = 0; k < 8; k++ )
		{
			const float invW = 1.0f / clip[k].w;
			extent.minX = Min( extent.minX, clip[k].x * invW );
			extent.maxX = Max( extent.maxX, clip[k].x * invW );
			extent.minY = Min( extent.minY, clip[k].y * invW );
			extent.maxY = Max( extent.maxY, clip[k].y * invW );
			extent.nearestW = Min( extent.nearestW, clip[k].w );
		}
		return ExtentHidden( extent.minX, extent.maxX, extent.minY, extent.maxY, extent.nearestW );
	}

	// the part of it in the frustum
	idVec3 nearCorners[4];
	if( !R_OccNearCorners( mvp, nearW, nearCorners ) )
	{
		return false;
	}
	const idVec3 size = bounds[1] - bounds[0];
	idBounds grown = bounds;
	grown.ExpandSelf( 0.001f * Max( size.x, Max( size.y, size.z ) ) + 0.01f );
	for( int corner = 0; corner < 4; corner++ )
	{
		if( grown.ContainsPoint( nearCorners[corner] ) )
		{
			return false;	// the eye's pixels
		}
	}
	// the corner order of idBounds::ToPoints: bit 0 ^ bit 1 picks x, bit 1 y, bit 2 z
	static const int faces[6][4] = { { 0, 1, 2, 3 }, { 4, 5, 6, 7 }, { 0, 1, 5, 4 }, { 1, 2, 6, 5 }, { 2, 3, 7, 6 }, { 3, 0, 4, 7 } };
	for( int f = 0; f < 6; f++ )
	{
		const idVec4 face[4] = { clip[ faces[f][0] ], clip[ faces[f][1] ], clip[ faces[f][2] ], clip[ faces[f][3] ] };
		R_OccClipFace( face, 4, nearW, extent );
	}
	if( !extent.inside )
	{
		return false;	// outside the frustum: not this test's business
	}
	return ExtentHidden( extent.minX, extent.maxX, extent.minY, extent.maxY, extent.nearestW );
}

// an NDC extent no nearer than nearestW: every pixel it touches holds a nearer occluder
bool idOcclusionCulling::ExtentHidden( float minX, float maxX, float minY, float maxY, float nearestW ) const
{
	const int x1 = Max( 0, ( int )floorf( ( minX * 0.5f + 0.5f ) * width ) );
	const int x2 = Min( width - 1, ( int )ceilf( ( maxX * 0.5f + 0.5f ) * width ) - 1 );
	const int y1 = Max( 0, ( int )floorf( ( minY * 0.5f + 0.5f ) * height ) );
	const int y2 = Min( height - 1, ( int )ceilf( ( maxY * 0.5f + 0.5f ) * height ) - 1 );
	if( x1 > x2 || y1 > y2 )
	{
		return false;	// off the view: not this test's business
	}
	return RectHidden( x1, y1, x2, y2, nearestW );
}

/*
==================
idOcclusionCulling::LightVolumeHidden
==================
*/
bool idOcclusionCulling::LightVolumeHidden( const idVec3 corners[8], const idRenderMatrix& baseLightProject ) const
{
	if( !IsActive() )
	{
		return false;
	}
	const idRenderMatrix& mvp = activeView->worldSpace.mvp;
	idVec4 clip[8];
	bool crossesNear = false;
	for( int k = 0; k < 8; k++ )
	{
		clip[k] = R_OccClip( mvp, corners[k] );
		crossesNear |= ( clip[k].w < nearW );
	}
	if( !crossesNear )
	{
		return PointsHidden( corners, 8 );
	}
	idVec3 nearCorners[4];
	if( !R_OccNearCorners( mvp, nearW, nearCorners ) )
	{
		return false;
	}
	for( int corner = 0; corner < 4; corner++ )
	{
		// inside the light: in its zero to one cube (a hair larger)
		const idVec4 l = R_OccClip( baseLightProject, nearCorners[corner] );
		const float slack = 0.01f * fabsf( l.w );
		if( l.w > 0.0f && l.x >= -slack && l.x <= l.w + slack && l.y >= -slack && l.y <= l.w + slack && l.z >= -slack && l.z <= l.w + slack )
		{
			return false;	// the eye's pixels
		}
	}
	// the corner order of idRenderMatrix::GetFrustumCorners: bit 0 picks x, bit 1 y, bit 2 z
	static const int faces[6][4] = { { 0, 1, 3, 2 }, { 4, 5, 7, 6 }, { 0, 1, 5, 4 }, { 2, 3, 7, 6 }, { 0, 2, 6, 4 }, { 1, 3, 7, 5 } };
	occClipExtent_t extent;
	for( int f = 0; f < 6; f++ )
	{
		const idVec4 face[4] = { clip[ faces[f][0] ], clip[ faces[f][1] ], clip[ faces[f][2] ], clip[ faces[f][3] ] };
		R_OccClipFace( face, 4, nearW, extent );
	}
	if( !extent.inside )
	{
		return false;
	}
	return ExtentHidden( extent.minX, extent.maxX, extent.minY, extent.maxY, extent.nearestW );
}

/*
==================
idOcclusionCulling::PointsHidden
==================
*/
bool idOcclusionCulling::PointsHidden( const idVec3* points, int numPoints ) const
{
	if( !IsActive() || numPoints <= 0 )
	{
		return false;
	}
	const idRenderMatrix& mvp = activeView->worldSpace.mvp;
	float minX = 1e30f, maxX = -1e30f, minY = 1e30f, maxY = -1e30f;
	float nearestW = 1e30f;
	for( int k = 0; k < numPoints; k++ )
	{
		const idVec3& p = points[k];
		const float cx = mvp[0][0] * p.x + mvp[0][1] * p.y + mvp[0][2] * p.z + mvp[0][3];
		const float cy = mvp[1][0] * p.x + mvp[1][1] * p.y + mvp[1][2] * p.z + mvp[1][3];
		const float cw = mvp[3][0] * p.x + mvp[3][1] * p.y + mvp[3][2] * p.z + mvp[3][3];
		if( cw < nearW )
		{
			return false;
		}
		const float invW = 1.0f / cw;
		const float x = ( cx * invW * 0.5f + 0.5f ) * width;
		const float y = ( cy * invW * 0.5f + 0.5f ) * height;
		minX = Min( minX, x );
		maxX = Max( maxX, x );
		minY = Min( minY, y );
		maxY = Max( maxY, y );
		nearestW = Min( nearestW, cw );
	}
	const int x1 = Max( 0, ( int )floorf( minX ) );
	const int x2 = Min( width - 1, ( int )ceilf( maxX ) - 1 );
	const int y1 = Max( 0, ( int )floorf( minY ) );
	const int y2 = Min( height - 1, ( int )ceilf( maxY ) - 1 );
	if( x1 > x2 || y1 > y2 )
	{
		return false;
	}
	return RectHidden( x1, y1, x2, y2, nearestW );
}

/*
===============================================================================

Front end culling

===============================================================================
*/

/*
==================
R_ScreenRectForBounds
==================
*/
bool R_ScreenRectForBounds( const idRenderMatrix& mvp, const idBounds& bounds, idScreenRect& rect )
{
	const viewDef_t* viewDef = tr.viewDef;
	const float screenWidth = ( float )viewDef->viewport.x2 - ( float )viewDef->viewport.x1;
	const float screenHeight = ( float )viewDef->viewport.y2 - ( float )viewDef->viewport.y1;

	// all corners in front of the eye: the projection is the hull of the projected corners, clamped to the view (it
	// may be a little larger than the fully clipped bounds, never smaller)
	idVec3 corners[8];
	bounds.ToPoints( corners );
	float minX = 1e30f, maxX = -1e30f, minY = 1e30f, maxY = -1e30f;
	bool inFront = true;
	for( int k = 0; k < 8 && inFront; k++ )
	{
		const idVec3& p = corners[k];
		const float cx = mvp[0][0] * p.x + mvp[0][1] * p.y + mvp[0][2] * p.z + mvp[0][3];
		const float cy = mvp[1][0] * p.x + mvp[1][1] * p.y + mvp[1][2] * p.z + mvp[1][3];
		const float cw = mvp[3][0] * p.x + mvp[3][1] * p.y + mvp[3][2] * p.z + mvp[3][3];
		if( cw < 0.1f )
		{
			inFront = false;
			break;
		}
		const float invW = 1.0f / cw;
		minX = Min( minX, cx * invW );
		maxX = Max( maxX, cx * invW );
		minY = Min( minY, cy * invW );
		maxY = Max( maxY, cy * invW );
	}
	if( inFront )
	{
		if( minX >= 1.0f || maxX <= -1.0f || minY >= 1.0f || maxY <= -1.0f )
		{
			return false;	// outside a side of the frustum
		}
		minX = Max( minX, -1.0f );
		maxX = Min( maxX, 1.0f );
		minY = Max( minY, -1.0f );
		maxY = Min( maxY, 1.0f );
		rect.x1 = idMath::Ftoi( ( minX * 0.5f + 0.5f ) * screenWidth );
		rect.x2 = idMath::Ftoi( ( maxX * 0.5f + 0.5f ) * screenWidth );
		rect.y1 = idMath::Ftoi( ( minY * 0.5f + 0.5f ) * screenHeight );
		rect.y2 = idMath::Ftoi( ( maxY * 0.5f + 0.5f ) * screenHeight );
		rect.zmin = 0.0f;
		rect.zmax = 1.0f;
		rect.Expand();
		return true;
	}

	idBounds projected;
	idRenderMatrix::ProjectedFullyClippedBounds( projected, mvp, bounds );
	if( projected[0][2] >= projected[1][2] )
	{
		return false;
	}
	rect.x1 = idMath::Ftoi( projected[0][0] * screenWidth );
	rect.x2 = idMath::Ftoi( projected[1][0] * screenWidth );
	rect.y1 = idMath::Ftoi( projected[0][1] * screenHeight );
	rect.y2 = idMath::Ftoi( projected[1][1] * screenHeight );
	rect.zmin = projected[0][2];
	rect.zmax = projected[1][2];
	rect.Expand();
	return true;
}

/*
==================
R_BoundsInsideFrustum

All corners inside the clip volume (the planes CullBoundsToMVP tests).
==================
*/
static bool R_BoundsInsideFrustum( const idRenderMatrix& mvp, const idBounds& bounds )
{
	idVec3 corners[8];
	bounds.ToPoints( corners );
	for( int k = 0; k < 8; k++ )
	{
		const idVec3& p = corners[k];
		idVec4 c;
		for( int r = 0; r < 4; r++ )
		{
			c[r] = mvp[r][0] * p.x + mvp[r][1] * p.y + mvp[r][2] * p.z + mvp[r][3];
		}
#if defined( CLIP_SPACE_D3D )
		const float minZ = 0.0f;
#else
		const float minZ = -c.w;
#endif
		if( !( c.x > -c.w && c.x < c.w && c.y > -c.w && c.y < c.w && c.z > minZ && c.z < c.w ) )
		{
			return false;
		}
	}
	return true;
}

/*
==================
R_PortalVolumeBox

A box around local bounds in world space (center, half extents) for the plane tests of the portal chains.
==================
*/
static void R_PortalVolumeBox( const float modelMatrix[16], bool identity, const idBounds& localBounds, idVec3& center, idVec3& extents )
{
	const idVec3 c = localBounds.GetCenter();
	const idVec3 e = ( localBounds[1] - localBounds[0] ) * 0.5f;
	if( identity )
	{
		center = c;
		extents = e;
		return;
	}
	const float* m = modelMatrix;
	center.x = c.x * m[0] + c.y * m[4] + c.z * m[8] + m[12];
	center.y = c.x * m[1] + c.y * m[5] + c.z * m[9] + m[13];
	center.z = c.x * m[2] + c.y * m[6] + c.z * m[10] + m[14];
	extents.x = e.x * idMath::Fabs( m[0] ) + e.y * idMath::Fabs( m[4] ) + e.z * idMath::Fabs( m[8] );
	extents.y = e.x * idMath::Fabs( m[1] ) + e.y * idMath::Fabs( m[5] ) + e.z * idMath::Fabs( m[9] );
	extents.z = e.x * idMath::Fabs( m[2] ) + e.y * idMath::Fabs( m[6] ) + e.z * idMath::Fabs( m[10] );
}

// a world unit of slack: geometry in a portal's plane (door frames, decals on it) stays
static const float PORTAL_VOLUME_EPSILON = 1.0f;

// -1 the box is outside a plane of the chain, 1 inside all of them, 0 crossing
static int R_BoxToPortalVolume( const portalVolume_t* volume, const idVec3& center, const idVec3& extents )
{
	int inside = 1;
	for( int i = 0; i < volume->numPlanes; i++ )
	{
		const idPlane& plane = volume->planes[i];
		const float d = plane.Normal() * center + plane[3];
		const float r = idMath::Fabs( plane[0] ) * extents.x + idMath::Fabs( plane[1] ) * extents.y + idMath::Fabs( plane[2] ) * extents.z;
		if( d - r > PORTAL_VOLUME_EPSILON )
		{
			return -1;
		}
		if( d + r > -PORTAL_VOLUME_EPSILON )
		{
			inside = 0;
		}
	}
	return inside;
}

/*
==================
R_BoundsInPortalVolumes
==================
*/
bool R_BoundsInPortalVolumes( const viewEntity_t* vEnt, const idBounds& localBounds, idScreenRect& rect )
{
	idVec3 center, extents;
	R_PortalVolumeBox( vEnt->modelMatrix, vEnt->staticWorldArea, localBounds, center, extents );
	idScreenRect seen;
	seen.Clear();
	for( int i = 0; i < vEnt->numPortalVolumes; i++ )
	{
		const portalVolume_t* volume = vEnt->portalVolumes[i];
		if( R_BoxToPortalVolume( volume, center, extents ) >= 0 )
		{
			seen.Union( volume->rect );
		}
	}
	if( seen.IsEmpty() )
	{
		return false;
	}
	const float zmin = rect.zmin;
	const float zmax = rect.zmax;
	rect.Intersect( seen );
	rect.zmin = zmin;
	rect.zmax = zmax;
	return !rect.IsEmpty();
}

/*
==================
R_CullViewEntities
==================
*/
void R_CullViewEntities()
{
	viewDef_t* viewDef = tr.viewDef;

	// the occluders: the static world models seen through the portals
	occlusionCulling.BeginView( viewDef );

	const bool rectCulling = r_useScreenRectCulling.GetBool();
	const bool occlusion = occlusionCulling.IsActive();
	const bool portalCulling = r_usePortalVolumeCulling.GetBool();
	if( !rectCulling && !occlusion && !portalCulling )
	{
		return;
	}
	int entitiesHidden = 0;
	int occlusionTests = 0;

	for( viewEntity_t* vEnt = viewDef->viewEntitys; vEnt != NULL; vEnt = vEnt->next )
	{
		if( vEnt->scissorRect.IsEmpty() )
		{
			continue;
		}
		const idRenderEntityLocal* def = vEnt->entityDef;
		const renderEntity_t& parms = def->parms;
		if( parms.hModel == NULL || parms.weaponDepthHack || parms.modelDepthHack != 0.0f )
		{
			continue;
		}
		// sprites, particles, expand...: the surfaces can leave the bounds
		if( ( parms.customShader != NULL && parms.customShader->Deform() != DFRM_NONE ) || parms.hModel->HasUnboundedDeforms( parms.customSkin ) )
		{
			continue;
		}

		idRenderMatrix mvp;
		idRenderMatrix::Multiply( viewDef->worldSpace.mvp, def->modelRenderMatrix, mvp );
		const idBounds& bounds = def->localReferenceBounds;

		vEnt->boundsRect = vEnt->scissorRect;
		if( rectCulling )
		{
			idScreenRect rect;
			if( !R_ScreenRectForBounds( mvp, bounds, rect ) )
			{
				vEnt->scissorRect.Clear();
				tr.pc.c_cullEntitiesRect++;
				continue;
			}
			vEnt->boundsRect.Intersect( rect );
			if( vEnt->boundsRect.IsEmpty() )
			{
				vEnt->scissorRect.Clear();
				tr.pc.c_cullEntitiesRect++;
				continue;
			}
			// the whole model inside the frustum and the portals: its surfaces need neither test
			const idScreenRect& portalRect = vEnt->scissorRect;
			vEnt->surfacesInside = ( rect.x1 >= portalRect.x1 && rect.x2 <= portalRect.x2 && rect.y1 >= portalRect.y1 && rect.y2 <= portalRect.y2 )
								   && R_BoundsInsideFrustum( mvp, bounds );
		}

		if( occlusion )
		{
			occlusionTests++;
			if( occlusionCulling.BoxHidden( mvp, bounds ) )
			{
				vEnt->scissorRect.Clear();
				vEnt->surfacesInside = false;
				tr.pc.c_cullEntitiesHidden++;
				entitiesHidden++;
				continue;
			}
		}

		vEnt->surfaceCulling = true;

		// the surfaces are culled by the planes of the portal chains unless the whole model is inside one of them
		vEnt->portalVolumeCulling = false;
		if( portalCulling && vEnt->numPortalVolumes > 0 )
		{
			idVec3 center, extents;
			R_PortalVolumeBox( def->modelMatrix, false, bounds, center, extents );
			vEnt->portalVolumeCulling = true;
			for( int i = 0; i < vEnt->numPortalVolumes; i++ )
			{
				if( R_BoxToPortalVolume( vEnt->portalVolumes[i], center, extents ) > 0 )
				{
					vEnt->portalVolumeCulling = false;
					break;
				}
			}
		}
	}
	tr.pc.c_occlusionTests += occlusionTests;
	occlusionCulling.NoteHidden( entitiesHidden, 0, 0, 0, 0, occlusionTests );
}

/*
==================
R_CullShadowBoundsToView
==================
*/
bool R_CullShadowBoundsToView( const idBounds& geometricShadowBounds, viewLight_t* vLight, cullCounts_t& counts )
{
	const idRenderMatrix& mvp = tr.viewDef->worldSpace.mvp;

	// A shadow map lookup filters (r_shadowMapJitterScale texels of PCF taps and the compare's texel) and moves off the
	// surface (r_shadowMapNormalOffset texels): the shadow reaches that far past the shadow volume. In world units at
	// the far end of the light, on its smallest tile (the atlas may give a side SHADOW_ATLAS_MIN_TILE, less its
	// border), for a light as wide as its bounds.
	idBounds shadowBounds = geometricShadowBounds;
	if( r_useShadowMapping.GetBool() )
	{
		const idBounds& lightBounds = vLight->lightDef->globalLightBounds;
		const float lightSize = Max( lightBounds[1].x - lightBounds[0].x, Max( lightBounds[1].y - lightBounds[0].y, lightBounds[1].z - lightBounds[0].z ) );
		const float minInnerTile = ( float )Max( 8, Min( SHADOW_ATLAS_MIN_TILE, shadowMapResolutions[MAX_SHADOWMAP_RESOLUTIONS - 1] ) - 8 );
		const float filterTexels = r_shadowMapJitterScale.GetFloat() + 1.0f + r_shadowMapNormalOffset.GetFloat();
		shadowBounds.ExpandSelf( filterTexels * 2.0f * lightSize / minInnerTile );
	}
	idScreenRect rect;
	bool culled = false;
	if( !R_ScreenRectForBounds( mvp, shadowBounds, rect ) )
	{
		counts.shadowsRect++;
		culled = true;
	}
	else
	{
		rect.Intersect( vLight->scissorRect );
		if( rect.IsEmpty() )
		{
			counts.shadowsRect++;
			culled = true;
		}
		else if( occlusionCulling.IsActive() )
		{
			counts.occlusionTests++;
			if( occlusionCulling.BoxHidden( mvp, shadowBounds ) )
			{
				counts.shadowsHidden++;
				culled = true;
			}
		}
	}
	if( culled )
	{
		// (the jobs of several entities may count into it together)
		Sys_InterlockedIncrement( vLight->shadowCastersCulled );
	}
	return culled;
}

/*
==================
R_ShadowReachRect

A shadow volume changes the stencil of the pixels whose surface is inside it: drawn with any scissor that holds the
pixels of the light's rect inside its shadow region (the light's volume and the volume behind the caster), it counts
the same for every lit pixel. Elsewhere the volumes cross a pixel as many times in as out (z-pass and z-fail alike),
skipping all of them there changes nothing. On a tile GPU the scissor also keeps the long sides that run to infinity
out of the tiles they would be binned into.
==================
*/
void R_ShadowReachRect( const idBounds& shadowBounds, const viewLight_t* vLight, idScreenRect& rect )
{
	idScreenRect reach;
	if( !R_ScreenRectForBounds( tr.viewDef->worldSpace.mvp, shadowBounds, reach ) )
	{
		rect.x1 = rect.y1 = 32000;
		rect.x2 = rect.y2 = -32000;
		return;
	}
	reach.Intersect( vLight->scissorRect );
	rect.x1 = reach.x1;
	rect.y1 = reach.y1;
	rect.x2 = reach.x2;
	rect.y2 = reach.y2;
}

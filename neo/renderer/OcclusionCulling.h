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

#ifndef __OCCLUSIONCULLING_H__
#define __OCCLUSIONCULLING_H__

/*
===============================================================================

CPU occlusion culling

The portal flood only knows areas: everything in a visible area is drawn, lit and shadowed, even behind a column, a
machine or the corner of an L shaped room. R_CullViewEntities rasterizes the opaque static world (the _area and
_staticbatch_ models of the view) into a small depth buffer: per static world model the coplanar triangles are merged
into convex polygons once, a view draws those of its visible world models, clustered, frustum and back face culled,
each one limited to the scissor rect its model is seen through.

The coverage is conservative: a pixel is written only where an occluder covers all of it, with the farthest depth the
occluder has in it, so cracks between polygons only lose culling. A box is hidden when every pixel it touches holds a
depth nearer than the nearest corner of the box (with a margin): nothing that could show a pixel is ever culled.

Tested: entities, world and model surfaces, lights (the whole light volume behind the world: no interactions and no
shadows), shadow casters (the region the shadow can fall into hidden: no shadow volume, no shadow map draw).

Only the primary view uses it: subviews (mirrors, cameras, xray) keep the portal and screen rect culling.
Read only after BeginView, so the parallel R_AddSingleLight / R_AddSingleModel jobs may test.

===============================================================================
*/

class idRenderModel;
class idRenderWorldLocal;
class idOccluderModel;
struct viewDef_t;
struct cullCounts_t;

class idOcclusionCulling
{
public:
	static const int	MAX_WIDTH = 256;
	static const int	MAX_HEIGHT = 192;
	static const int	BLOCK_SHIFT = 3;					// the hidden test skips 8x8 blocks by their nearest depth
	static const int	BLOCK_SIZE = 1 << BLOCK_SHIFT;

	idOcclusionCulling();

	// drops the occluder polygons (renderer shutdown)
	void				Clear();
	
	// drops the occluder polygons of a model that is freed (idRenderWorldLocal::FreeWorld)
	void				ForgetModel( const idRenderModel* model );

	// serial, after the portal flood: rasterizes the occluders of the view's visible static world models,
	// does nothing (and IsActive() stays false) when the view can't use it
	void				BeginView( const viewDef_t* viewDef );

	bool				IsActive() const;

	// Serial code only, for the view the buffer was drawn for: what the buffer hid (the things drawn without it) and
	// how many boxes were asked of it.
	void				NoteHidden( int entities, int surfaces, int interactions, int lights, int shadows, int tests );

	// R_RenderView, when the view is built: was the buffer worth the processor's time. With r_useOcclusionCulling 1 it
	// is not drawn for the next views after a few that were not, but for one in OCC_SLEEP_VIEWS to ask again.
	void				EndView( const viewDef_t* viewDef );

	// the last view with a buffer: what it took (microseconds, the tests included), the draws it saved by estimate
	int					LastCostMicroSec() const
	{
		return lastCostMicroSec;
	}
	int					LastDrawsSaved() const
	{
		return lastDrawsSaved;
	}
	bool				IsAsleep() const
	{
		return asleep;
	}

	// a box through a model-view-projection matrix (world or model space): true if no pixel of it can be seen
	bool				BoxHidden( const idRenderMatrix& mvp, const idBounds& bounds ) const;

	// world space points (a light's frustum corners) with the view's matrix: true if their hull can't be seen
	bool				PointsHidden( const idVec3* points, int numPoints ) const;

	// a light's volume: its 8 corners (idRenderMatrix::GetFrustumCorners of the zero to one cube) and the matrix that
	// maps world space into that cube (baseLightProject): true if no pixel of it can be seen
	bool				LightVolumeHidden( const idVec3 corners[8], const idRenderMatrix& baseLightProject ) const;

private:
	struct screenVert_t
	{
		float			x, y;		// buffer pixels
		float			d;			// 1/w
	};

	idOccluderModel*	OccluderModelFor( const idRenderModel* model );
	void				DrawOccluderModel( const idOccluderModel* om, const idRenderMatrix& mvp, const idVec3& localViewOrigin, float clipW, float minAreaScale, int rx1, int ry1, int rx2, int ry2 );
	void				DrawPolygon( const screenVert_t* verts, int numVerts, int rx1, int ry1, int rx2, int ry2 );
	bool				RectHidden( int x1, int y1, int x2, int y2, float nearestW ) const;
	bool				ExtentHidden( float minX, float maxX, float minY, float maxY, float nearestW ) const;
	void				BuildBlocks();

	const viewDef_t*	activeView;			// the view the buffer was drawn for
	int					viewMicroSec;		// what drawing it took
	int					hidden[5];			// entities, surfaces, interactions, lights, shadows it hid in that view
	int					tests;				// boxes asked of it in that view
	int					idleViews;			// views in a row whose buffer was not worth its time
	int					sleepViews;			// views to go without a buffer
	bool				asleep;				// the last primary view went without one for that
	int					lastCostMicroSec;
	int					lastDrawsSaved;
	float				nearW;				// the view's near plane (clip w): nothing closer is drawn
	int					width;
	int					height;
	int					blocksWide;
	int					blocksHigh;
	float				depth[MAX_WIDTH * MAX_HEIGHT];		// 1/w of the farthest occluder point in the pixel, 0 = nothing
	float				blockDepth[( MAX_WIDTH >> BLOCK_SHIFT ) * ( MAX_HEIGHT >> BLOCK_SHIFT )];	// the smallest of the block

	idList<idOccluderModel*>	models;
	idHashIndex			modelHash;
};

extern idOcclusionCulling	occlusionCulling;

extern idCVar r_useOcclusionCulling;
extern idCVar r_useScreenRectCulling;
extern idCVar r_usePortalVolumeCulling;
extern idCVar r_useShadowCasterCulling;
extern idCVar r_showCulling;

// R_RenderView, after the portal flood: tightens the scissor rect of each visible entity to its projected bounds,
// culls the entities outside it or hidden behind the static world, prepares the per surface culling
void R_CullViewEntities();

// the surface bounds (local to vEnt) are seen through one of the portal chains its model is seen through
// (vEnt->portalVolumes): false if they are outside the planes of every one of them; else rect is cut to the union of the
// rects of the chains that see them
bool R_BoundsInPortalVolumes( const viewEntity_t* vEnt, const idBounds& localBounds, idScreenRect& rect );

// the screen rect of a box through mvp, inside the view frustum (fully clipped): false if the box is outside it
bool R_ScreenRectForBounds( const idRenderMatrix& mvp, const idBounds& bounds, idScreenRect& rect );

// a shadow region (R_ShadowBounds) can't change a pixel of the view: it is outside the light's scissor rect or hidden.
// counts: the caller's job's own (cullCounts_t)
bool R_CullShadowBoundsToView( const idBounds& shadowBounds, viewLight_t* vLight, cullCounts_t& counts );

// the part of the light's scissor rect a shadow region (R_ShadowBounds) projects to, empty if none: the scissor of a
// shadow volume (only x / y are set, zmin / zmax stay the light's)
void R_ShadowReachRect( const idBounds& shadowBounds, const viewLight_t* vLight, idScreenRect& rect );

#endif /* !__OCCLUSIONCULLING_H__ */

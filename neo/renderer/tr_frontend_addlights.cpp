/*
===========================================================================

Doom 3 BFG Edition GPL Source Code
Copyright (C) 1993-2012 id Software LLC, a ZeniMax Media company.
Copyright (C) 2013-2014 Robert Beckebans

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

extern idCVar r_useAreasConnectedForShadowCulling;
extern idCVar r_useParallelAddShadows;
extern idCVar r_forceShadowCaps;
extern idCVar r_useShadowPreciseInsideTest;

idCVar r_useAreasConnectedForShadowCulling( "r_useAreasConnectedForShadowCulling", "2", CVAR_RENDERER | CVAR_INTEGER, "cull entities cut off by doors" );
idCVar r_useParallelAddLights( "r_useParallelAddLights", "1", CVAR_RENDERER | CVAR_BOOL, "aadd all lights in parallel with jobs" );

/*
============================
R_ShadowBounds

Even though the extruded shadows are drawn projected to infinity, their effects are limited
to a fraction of the light's volume.  An extruded box would require 12 faces to specify and
be a lot of trouble, but an axial bounding box is quick and easy to determine.

If the light is completely contained in the view, there is no value in trying to cull the
shadows, as they will all pass.

Pure function.
============================
*/
void R_ShadowBounds( const idBounds& modelBounds, const idBounds& lightBounds, const idVec3& lightOrigin, idBounds& shadowBounds )
{
	for( int i = 0; i < 3; i++ )
	{
		shadowBounds[0][i] = __fsels( modelBounds[0][i] - lightOrigin[i], modelBounds[0][i], lightBounds[0][i] );
		shadowBounds[1][i] = __fsels( lightOrigin[i] - modelBounds[1][i], modelBounds[1][i], lightBounds[1][i] );
	}
}

/*
============================
idRenderEntityLocal::IsDirectlyVisible()
============================
*/
bool idRenderEntityLocal::IsDirectlyVisible() const
{
	if( viewCount != tr.viewCount )
	{
		return false;
	}
	if( viewEntity->scissorRect.IsEmpty() )
	{
		// a viewEntity was created for shadow generation, but the
		// model global reference bounds isn't directly visible
		return false;
	}
	return true;
}

/*
=================
r_shadowLodDistance, r_shadowLodDynamicDistance

Shadows hidden by the distance from the eye of the view (the camera of a mirror or a screen in its view). Two kinds of
shadow, a distance each (0 = that distance hides nothing):

r_shadowLodDynamicDistance: the shadows of animated models (R_ShadowCasterAnimated: a model that is not static, a
skinned surface), the ones made again every frame: a skin, a silhouette and a volume, or a draw into the map of each
light, the same far and near, for a shadow of a few pixels there.

r_shadowLodDistance: every shadow, so those that are built once and kept as well: the world's and a still model's (the
prelight volumes, the static volumes of the interactions, the static part of a shadow map). They cost a far light
little, and without them it shines through its walls.

The kind is the model's, not what happens to it: a door that has opened, a thing that was pushed, a light that has
changed are static geometry for the player, though their interactions became dynamic ones (R_SkipDynamicShadowVolume
tells why: hidden with the animated, the lights shone through the doors). A monster asleep is animated.

A light whose volume is all farther than r_shadowLodDistance lights the view without shadows, as a light over
r_shadowedLightBudget: no volumes, no prelight volume, no casters for its map, no entity outside the view taken for
its shadow. An entity that is all farther than the distance of its kind casts no shadow in any light. An animated
model casts none in a light that is all farther than r_shadowLodDynamicDistance. All by the nearest point of the
bounds, so nothing near the eye loses a shadow. Parallel lights are never too far, the entities in them can be.
=================
*/
static const byte SHADOW_LOD_STILL_KNOWN = 1;
static const byte SHADOW_LOD_STILL_FAR = 2;
static const byte SHADOW_LOD_ANIMATED_KNOWN = 4;
static const byte SHADOW_LOD_ANIMATED_FAR = 8;

static bool R_ShadowLodOn()
{
	return r_shadowLodDistance.GetFloat() > 0.0f || r_shadowLodDynamicDistance.GetFloat() > 0.0f;
}

// the distance past which a shadow of the kind is hidden, 0 = never: an animated model's by the nearer of the two
static float R_ShadowLodLimit( const bool animated )
{
	const float every = r_shadowLodDistance.GetFloat();
	const float dynamic = animated ? r_shadowLodDynamicDistance.GetFloat() : 0.0f;
	if( dynamic <= 0.0f )
	{
		return every;
	}
	return ( every > 0.0f && every < dynamic ) ? every : dynamic;
}

static bool R_ShadowLodBoundsFar( const idBounds& globalBounds, const float limit )
{
	if( limit <= 0.0f || tr.viewDef == NULL || globalBounds.IsCleared() )
	{
		return false;
	}
	const idVec3& eye = tr.viewDef->renderView.vieworg;
	float distSqr = 0.0f;
	for( int i = 0; i < 3; i++ )
	{
		const float d = Max( Max( globalBounds[0][i] - eye[i], eye[i] - globalBounds[1][i] ), 0.0f );
		distSqr += d * d;
	}
	return distSqr > limit * limit;
}

// an animated model: its shadow is made again every frame. tri: the surface, NULL for the entity as a whole
bool R_ShadowCasterAnimated( const idRenderEntityLocal* entityDef, const srfTriangles_t* tri )
{
	if( entityDef->parms.hModel != NULL && entityDef->parms.hModel->IsDynamicModel() != DM_STATIC )
	{
		return true;
	}
	return tri != NULL && tri->staticModelWithJoints != NULL;
}

// The view's light, in its job: too far for shadows (true: it lights the view without them), or for those of the
// animated models.
static bool R_ShadowLodLight( const idRenderLightLocal* light, viewLight_t* vLight )
{
	if( !R_ShadowLodOn() || light->parms.parallel )
	{
		return false;
	}
	if( R_ShadowLodBoundsFar( light->globalLightBounds, R_ShadowLodLimit( false ) ) )
	{
		vLight->shadowBudgetRejected = true;
		vLight->cull.shadowLodLights++;
		return true;
	}
	vLight->shadowLodDynamicFar = R_ShadowLodBoundsFar( light->globalLightBounds, R_ShadowLodLimit( true ) );
	return false;
}

// An entity outside the view that is in the light, in the light's job: its shadow is hidden, so the view needs
// nothing of it (an animated one is not even skinned then).
static bool R_ShadowLodHidesEntity( const viewLight_t* vLight, const idRenderEntityLocal* entityDef )
{
	if( !R_ShadowLodOn() )
	{
		return false;
	}
	const bool animated = R_ShadowCasterAnimated( entityDef, NULL );
	if( animated && vLight->shadowLodDynamicFar )
	{
		return true;
	}
	return R_ShadowLodBoundsFar( entityDef->globalReferenceBounds, R_ShadowLodLimit( animated ) );
}

// A surface of a view entity in a light, in the entity's job (it alone writes the entity's shadowLodState): the
// surface casts no shadow in the light. A light that is too far as a whole is shadowBudgetRejected.
bool R_ShadowLodHidesShadow( const viewLight_t* vLight, viewEntity_t* vEntity, const idRenderEntityLocal* entityDef, const srfTriangles_t* tri )
{
	if( !R_ShadowLodOn() )
	{
		return false;
	}
	const bool animated = R_ShadowCasterAnimated( entityDef, tri );
	if( animated && vLight->shadowLodDynamicFar )
	{
		return true;
	}
	const byte known = animated ? SHADOW_LOD_ANIMATED_KNOWN : SHADOW_LOD_STILL_KNOWN;
	const byte isFar = animated ? SHADOW_LOD_ANIMATED_FAR : SHADOW_LOD_STILL_FAR;
	if( ( vEntity->shadowLodState & known ) == 0 )
	{
		vEntity->shadowLodState |= known;
		if( R_ShadowLodBoundsFar( entityDef->globalReferenceBounds, R_ShadowLodLimit( animated ) ) )
		{
			vEntity->shadowLodState |= isFar;
		}
	}
	return ( vEntity->shadowLodState & isFar ) != 0;
}

/*
===================
R_AddSingleLight

May be run in parallel.

Sets vLight->removeFromList to true if the light should be removed from the list.
Builds a chain of entities that need to be added for shadows only off vLight->shadowOnlyViewEntities.
Allocates and fills in vLight->entityInteractionState.

Calc the light shader values, removing any light from the viewLight list
if it is determined to not have any visible effect due to being flashed off or turned off.

Add any precomputed shadow volumes.
===================
*/
static void R_AddSingleLight( viewLight_t* vLight )
{
	// until proven otherwise
	vLight->removeFromList = true;
	vLight->shadowOnlyViewEntities = NULL;
	vLight->preLightShadowVolumes = NULL;
	vLight->shadowBudgetRejected = false;
	vLight->shadowLodDynamicFar = false;
	vLight->shadowPriority = 0.0f;
	vLight->shadowCacheGeneration = vLight->lightDef->shadowCacheGeneration;
	
	// globals we really should pass in...
	const viewDef_t* viewDef = tr.viewDef;
	
	const idRenderLightLocal* light = vLight->lightDef;
	const idMaterial* lightShader = light->lightShader;
	if( lightShader == NULL )
	{
		common->Error( "R_AddSingleLight: NULL lightShader" );
		return;
	}
	
	SCOPED_PROFILE_EVENT( lightShader->GetName() );
	
	// see if we are suppressing the light in this view
	if( !r_skipSuppress.GetBool() )
	{
		if( light->parms.suppressLightInViewID && light->parms.suppressLightInViewID == viewDef->renderView.viewID )
		{
			return;
		}
		if( light->parms.allowLightInViewID && light->parms.allowLightInViewID != viewDef->renderView.viewID )
		{
			return;
		}
	}
	
	// evaluate the light shader registers
	float* lightRegs = ( float* )R_FrameAlloc( lightShader->GetNumRegisters() * sizeof( float ), FRAME_ALLOC_SHADER_REGISTER );
	lightShader->EvaluateRegisters( lightRegs, light->parms.shaderParms, viewDef->renderView.shaderParms,
									tr.viewDef->renderView.time[0] * 0.001f, light->parms.referenceSound );
									
	// if this is a purely additive light and no stage in the light shader evaluates
	// to a positive light value, we can completely skip the light
	if( !lightShader->IsFogLight() && !lightShader->IsBlendLight() )
	{
		int lightStageNum;
		for( lightStageNum = 0; lightStageNum < lightShader->GetNumStages(); lightStageNum++ )
		{
			const shaderStage_t*	lightStage = lightShader->GetStage( lightStageNum );
			
			// ignore stages that fail the condition
			if( !lightRegs[ lightStage->conditionRegister ] )
			{
				continue;
			}
			
			const int* registers = lightStage->color.registers;
			
			// snap tiny values to zero
			if( lightRegs[ registers[0] ] < 0.001f )
			{
				lightRegs[ registers[0] ] = 0.0f;
			}
			if( lightRegs[ registers[1] ] < 0.001f )
			{
				lightRegs[ registers[1] ] = 0.0f;
			}
			if( lightRegs[ registers[2] ] < 0.001f )
			{
				lightRegs[ registers[2] ] = 0.0f;
			}
			
			if( lightRegs[ registers[0] ] > 0.0f ||
					lightRegs[ registers[1] ] > 0.0f ||
					lightRegs[ registers[2] ] > 0.0f )
			{
				break;
			}
		}
		
		if( lightStageNum == lightShader->GetNumStages() )
		{
			// we went through all the stages and didn't find one that adds anything
			// remove the light from the viewLights list, and change its frame marker
			// so interaction generation doesn't think the light is visible and
			// create a shadow for it
			return;
		}
	}
	
	
	//--------------------------------------------
	// copy data used by backend
	//--------------------------------------------
	vLight->globalLightOrigin = light->globalLightOrigin;
	vLight->lightProject[0] = light->lightProject[0];
	vLight->lightProject[1] = light->lightProject[1];
	vLight->lightProject[2] = light->lightProject[2];
	vLight->lightProject[3] = light->lightProject[3];
	
	// the fog plane is the light far clip plane
	idPlane fogPlane(	light->baseLightProject[2][0] - light->baseLightProject[3][0],
						light->baseLightProject[2][1] - light->baseLightProject[3][1],
						light->baseLightProject[2][2] - light->baseLightProject[3][2],
						light->baseLightProject[2][3] - light->baseLightProject[3][3] );
	const float planeScale = idMath::InvSqrt( fogPlane.Normal().LengthSqr() );
	vLight->fogPlane[0] = fogPlane[0] * planeScale;
	vLight->fogPlane[1] = fogPlane[1] * planeScale;
	vLight->fogPlane[2] = fogPlane[2] * planeScale;
	vLight->fogPlane[3] = fogPlane[3] * planeScale;
	
	// copy the matrix for deforming the 'zeroOneCubeModel' to exactly cover the light volume in world space
	vLight->inverseBaseLightProject = light->inverseBaseLightProject;
	
	// RB begin
	vLight->baseLightProject = light->baseLightProject;
	vLight->pointLight = light->parms.pointLight;
	vLight->parallel = light->parms.parallel;
	vLight->lightCenter = light->parms.lightCenter;
	// RB end
	
	vLight->falloffImage = light->falloffImage;
	vLight->lightShader = light->lightShader;
	vLight->shaderRegisters = lightRegs;
	
	// (r_shadowLodDistance: not in this view when all of it is too far from the eye)
	const bool lightCastsShadows = light->LightCastsShadows() && !R_ShadowLodLight( light, vLight );
	
	if( r_useLightScissors.GetInteger() != 0 )
	{
		// Calculate the matrix that projects the zero-to-one cube to exactly cover the
		// light frustum in clip space.
		idRenderMatrix invProjectMVPMatrix;
		idRenderMatrix::Multiply( viewDef->worldSpace.mvp, light->inverseBaseLightProject, invProjectMVPMatrix );
		
		// Calculate the projected bounds, either not clipped at all, near clipped, or fully clipped.
		idBounds projected;
		if( r_useLightScissors.GetInteger() == 1 )
		{
			idRenderMatrix::ProjectedBounds( projected, invProjectMVPMatrix, bounds_zeroOneCube );
		}
		else if( r_useLightScissors.GetInteger() == 2 )
		{
			idRenderMatrix::ProjectedNearClippedBounds( projected, invProjectMVPMatrix, bounds_zeroOneCube );
		}
		else
		{
			idRenderMatrix::ProjectedFullyClippedBounds( projected, invProjectMVPMatrix, bounds_zeroOneCube );
		}
		
		if( projected[0][2] >= projected[1][2] )
		{
			// the light was culled to the view frustum
			return;
		}
		
		float screenWidth = ( float )viewDef->viewport.x2 - ( float )viewDef->viewport.x1;
		float screenHeight = ( float )viewDef->viewport.y2 - ( float )viewDef->viewport.y1;
		
		idScreenRect lightScissorRect;
		lightScissorRect.x1 = idMath::Ftoi( projected[0][0] * screenWidth );
		lightScissorRect.x2 = idMath::Ftoi( projected[1][0] * screenWidth );
		lightScissorRect.y1 = idMath::Ftoi( projected[0][1] * screenHeight );
		lightScissorRect.y2 = idMath::Ftoi( projected[1][1] * screenHeight );
		lightScissorRect.Expand();
		
		vLight->scissorRect.Intersect( lightScissorRect );
		vLight->scissorRect.zmin = projected[0][2];
		vLight->scissorRect.zmax = projected[1][2];
		
		// its projected bounds are seen through none of the portals of its areas
		if( r_useScreenRectCulling.GetBool() && vLight->scissorRect.IsEmpty() )
		{
			vLight->cull.lightsRect++;
			return;
		}
		
		// all of the light volume is behind the static world: it can't light (or shadow) a visible pixel
		if( occlusionCulling.IsActive() && !lightShader->IsFogLight() && !lightShader->IsBlendLight() )
		{
			ALIGNTYPE16 frustumCorners_t corners;
			idRenderMatrix::GetFrustumCorners( corners, light->inverseBaseLightProject, bounds_zeroOneCube );
			idVec3 points[NUM_FRUSTUM_CORNERS];
			for( int i = 0; i < NUM_FRUSTUM_CORNERS; i++ )
			{
				points[i].Set( corners.x[i], corners.y[i], corners.z[i] );
			}
			vLight->cull.occlusionTests++;
			if( occlusionCulling.LightVolumeHidden( points, light->baseLightProject ) )
			{
				vLight->cull.lightsHidden++;
				return;
			}
		}
		
		// RB: calculate shadow LOD similar to Q3A .md3 LOD code
		vLight->shadowLOD = 0;
		
		if( r_useShadowMapping.GetBool() && lightCastsShadows )
		{
			float           flod, lodscale;
			float           projectedRadius;
			int             lod;
			int             numLods;
			
			numLods = MAX_SHADOWMAP_RESOLUTIONS;
			
			// compute projected bounding sphere
			// and use that as a criteria for selecting LOD
			idVec3 center = projected.GetCenter();
			projectedRadius = projected.GetRadius( center );
			if( projectedRadius > 1.0f )
			{
				projectedRadius = 1.0f;
			}
			
			if( projectedRadius != 0 )
			{
				lodscale = r_shadowMapLodScale.GetFloat();
				
				if( lodscale > 2.0f )
					lodscale = 2.0f;
					
				flod = 1.0f - projectedRadius * lodscale;
			}
			else
			{
				// object intersects near view plane, e.g. view weapon
				flod = 0;
			}
			
			flod *= numLods;
			
			if( flod < 0 )
			{
				flod = 0;
			}
			
			lod = idMath::Ftoi( flod );
			
			if( lod >= numLods )
			{
				//lod = numLods - 1;
			}
			
			lod += r_shadowMapLodBias.GetInteger();
			
			if( lod < 0 )
			{
				lod = 0;
			}
			
			if( lod >= numLods )
			{
				// don't draw any shadow
				//lod = -1;
				
				lod = numLods - 1;
			}
			
			// 2048^2 ultra quality is only for cascaded shadow mapping with sun lights
			if( lod == 0 && !light->parms.parallel )
			{
				lod = 1;
			}
			
			vLight->shadowLOD = lod;
		}
		// RB end
	}
	
	// this one stays on the list
	vLight->removeFromList = false;

	//--------------------------------------------
	// create interactions with all entities the light may touch, and add viewEntities
	// that may cast shadows, even if they aren't directly visible.  Any real work
	// will be deferred until we walk through the viewEntities
	//--------------------------------------------
	const int renderViewID = viewDef->renderView.viewID;
	
	// this bool array will be set true whenever the entity will visibly interact with the light
	vLight->entityInteractionState = ( byte* )R_ClearedFrameAlloc( light->world->entityDefs.Num() * sizeof( vLight->entityInteractionState[0] ), FRAME_ALLOC_INTERACTION_STATE );
	
	idInteraction** const interactionTableRow = light->world->interactionTable + light->index * light->world->interactionTableWidth;
	
	for( areaReference_t* lref = light->references; lref != NULL; lref = lref->ownerNext )
	{
		portalArea_t* area = lref->area;
		
		// some lights have their center of projection outside the world, but otherwise
		// we want to ignore areas that are not connected to the light center due to a closed door
		if( light->areaNum != -1 && r_useAreasConnectedForShadowCulling.GetInteger() == 2 )
		{
			if( !light->world->AreasAreConnected( light->areaNum, area->areaNum, PS_BLOCK_VIEW ) )
			{
				// can't possibly be seen or shadowed
				continue;
			}
		}
		
		// check all the models in this area
		for( areaReference_t* eref = area->entityRefs.areaNext; eref != &area->entityRefs; eref = eref->areaNext )
		{
			idRenderEntityLocal* edef = eref->entity;
			
			if( vLight->entityInteractionState[ edef->index ] != viewLight_t::INTERACTION_UNCHECKED )
			{
				continue;
			}
			// until proven otherwise
			vLight->entityInteractionState[ edef->index ] = viewLight_t::INTERACTION_NO;
			
			// The table is updated at interaction::AllocAndLink() and interaction::UnlinkAndFree()
			const idInteraction* inter = interactionTableRow[ edef->index ];
			
			const renderEntity_t& eParms = edef->parms;
			const idRenderModel* eModel = eParms.hModel;
			
			// a large fraction of static entity / light pairs will still have no interactions even though
			// they are both present in the same area(s)
			if( eModel != NULL && !eModel->IsDynamicModel() && inter == INTERACTION_EMPTY )
			{
				// the interaction was statically checked, and it didn't generate any surfaces,
				// so there is no need to force the entity onto the view list if it isn't
				// already there
				continue;
			}
			
			// We don't want the lights on weapons to illuminate anything else.
			// There are two assumptions here -- that allowLightInViewID is only
			// used for weapon lights, and that all weapons will have weaponDepthHack.
			// A more general solution would be to have an allowLightOnEntityID field.
			// HACK: the armor-mounted flashlight is a private spot light, which is probably
			// wrong -- you would expect to see them in multiplayer.
			//	if( light->parms.allowLightInViewID && light->parms.pointLight && !eParms.weaponDepthHack )
			//	{
			//		continue;
			//	}
			
			// non-shadow casting entities don't need to be added if they aren't
			// directly visible
			if( ( eParms.noShadow || ( eModel && !eModel->ModelHasShadowCastingSurfaces() ) ) && !edef->IsDirectlyVisible() )
			{
				continue;
			}
			
			// if the model doesn't accept lighting or cast shadows, it doesn't need to be added
			if( eModel && !eModel->ModelHasInteractingSurfaces() && !eModel->ModelHasShadowCastingSurfaces() )
			{
				continue;
			}
			
			// no interaction present, so either the light or entity has moved
			// assert( lightHasMoved || edef->entityHasMoved );
			if( inter == NULL )
			{
				// some big outdoor meshes are flagged to not create any dynamic interactions
				// when the level designer knows that nearby moving lights shouldn't actually hit them
				if( eParms.noDynamicInteractions )
				{
					continue;
				}
				
				// do a check of the entity reference bounds against the light frustum to see if they can't
				// possibly interact, despite sharing one or more world areas
				if( R_CullModelBoundsToLight( light, edef->localReferenceBounds, edef->modelRenderMatrix ) )
				{
					continue;
				}
			}
			
			// we now know that the entity and light do overlap
			
			if( edef->IsDirectlyVisible() )
			{
				// entity is directly visible, so the interaction is definitely needed
				vLight->entityInteractionState[ edef->index ] = viewLight_t::INTERACTION_YES;
				continue;
			}
			
			// the entity is not directly visible, but if we can tell that it may cast
			// shadows onto visible surfaces, we must make a viewEntity for it
			if( !lightCastsShadows )
			{
				// surfaces are never shadowed in this light
				continue;
			}
			// r_shadowLodDistance, r_shadowLodDynamicDistance: its shadow is hidden by the distance from the eye
			if( R_ShadowLodHidesEntity( vLight, edef ) )
			{
				vLight->cull.shadowLodCasters++;
				continue;
			}
			// if we are suppressing its shadow in this view (player shadows, etc), skip
			if( !r_skipSuppress.GetBool() )
			{
				if( eParms.suppressShadowInViewID && eParms.suppressShadowInViewID == renderViewID )
				{
					continue;
				}
				if( eParms.suppressShadowInLightID && eParms.suppressShadowInLightID == light->parms.lightId )
				{
					continue;
				}
			}
			
			// should we use the shadow bounds from pre-calculated interactions?
			idBounds shadowBounds;
			R_ShadowBounds( edef->globalReferenceBounds, light->globalLightBounds, light->globalLightOrigin, shadowBounds );
			
			// this test is pointless if we knew the light was completely contained
			// in the view frustum, but the entity would also be directly visible in most
			// of those cases.
			
			// this doesn't say that the shadow can't effect anything, only that it can't
			// effect anything in the view, so we shouldn't set up a view entity
			if( idRenderMatrix::CullBoundsToMVP( viewDef->worldSpace.mvp, shadowBounds ) )
			{
				continue;
			}
			
			// nor if it can't reach a visible pixel of the light (outside its scissor rect, behind the static world)
			if( r_useShadowCasterCulling.GetBool() && !vLight->parallel && R_CullShadowBoundsToView( shadowBounds, vLight, vLight->cull ) )
			{
				continue;
			}
			
			// debug tool to allow viewing of only one entity at a time
			if( r_singleEntity.GetInteger() >= 0 && r_singleEntity.GetInteger() != edef->index )
			{
				continue;
			}
			
			// we do need it for shadows
			vLight->entityInteractionState[ edef->index ] = viewLight_t::INTERACTION_YES;
			
			// we will need to create a viewEntity_t for it in the serial code section
			shadowOnlyEntity_t* shadEnt = ( shadowOnlyEntity_t* )R_FrameAlloc( sizeof( shadowOnlyEntity_t ), FRAME_ALLOC_SHADOW_ONLY_ENTITY );
			shadEnt->next = vLight->shadowOnlyViewEntities;
			shadEnt->edef = edef;
			vLight->shadowOnlyViewEntities = shadEnt;
		}
	}
	
	//--------------------------------------------
	// add the prelight shadows for the static world geometry
	//--------------------------------------------
	if( light->parms.prelightModel != NULL && !r_useShadowMapping.GetBool() && !vLight->shadowBudgetRejected )
	{
		srfTriangles_t* tri = light->parms.prelightModel->Surface( 0 )->geometry;
		
		// these shadows will have valid bounds, and can be culled normally,
		// but they will typically cover most of the light's bounds
		if( idRenderMatrix::CullBoundsToMVP( viewDef->worldSpace.mvp, tri->bounds ) )
		{
			return;
		}
		
		// prelight models should always have static data that never gets purged
		assert( vertexCache.CacheIsCurrent( tri->shadowCache ) );
		assert( vertexCache.CacheIsCurrent( tri->indexCache ) );
		
		drawSurf_t* shadowDrawSurf = ( drawSurf_t* )R_FrameAlloc( sizeof( *shadowDrawSurf ), FRAME_ALLOC_DRAW_SURFACE );
		
		shadowDrawSurf->frontEndGeo = tri;
		shadowDrawSurf->ambientCache = 0;
		shadowDrawSurf->indexCache = tri->indexCache;
		shadowDrawSurf->shadowCache = tri->shadowCache;
		shadowDrawSurf->jointCache = 0;
		shadowDrawSurf->numIndexes = 0;
		shadowDrawSurf->space = &viewDef->worldSpace;
		shadowDrawSurf->material = NULL;
		shadowDrawSurf->extraGLState = 0;
		shadowDrawSurf->shaderRegisters = NULL;
		shadowDrawSurf->scissorRect = vLight->scissorRect;		// default to the light scissor and light depth bounds
		shadowDrawSurf->shadowVolumeState = SHADOWVOLUME_DONE;	// assume the shadow volume is done in case r_skipPrelightShadows is set
		
		// the rect the shadows of the world's occluders can reach (R_ShadowReachRect, as the entities' volumes get)
		if( r_useShadowSurfaceScissor.GetBool() && !vLight->parallel )
		{
			idBounds shadowBounds;
			R_ShadowBounds( tri->bounds, light->globalLightBounds, light->globalLightOrigin, shadowBounds );
			R_ShadowReachRect( shadowBounds, vLight, shadowDrawSurf->scissorRect );
		}
		
		if( !r_skipPrelightShadows.GetBool() )
		{
			preLightShadowVolumeParms_t* shadowParms = ( preLightShadowVolumeParms_t* )R_FrameAlloc( sizeof( shadowParms[0] ), FRAME_ALLOC_SHADOW_VOLUME_PARMS );
			
			shadowParms->verts = tri->preLightShadowVertexes;
			shadowParms->numVerts = tri->numVerts * 2;
			shadowParms->indexes = tri->indexes;
			shadowParms->numIndexes = tri->numIndexes;
			shadowParms->triangleBounds = tri->bounds;
			shadowParms->triangleMVP = viewDef->worldSpace.mvp;
			shadowParms->localLightOrigin = vLight->globalLightOrigin;
			shadowParms->localViewOrigin = viewDef->renderView.vieworg;
			shadowParms->zNear = r_znear.GetFloat();
			shadowParms->lightZMin = vLight->scissorRect.zmin;
			shadowParms->lightZMax = vLight->scissorRect.zmax;
			shadowParms->forceShadowCaps = r_forceShadowCaps.GetBool();
			shadowParms->useShadowPreciseInsideTest = r_useShadowPreciseInsideTest.GetBool();
			shadowParms->useShadowDepthBounds = r_useShadowDepthBounds.GetBool();
			shadowParms->numShadowIndices = & shadowDrawSurf->numIndexes;
			shadowParms->renderZFail = & shadowDrawSurf->renderZFail;
			shadowParms->shadowZMin = & shadowDrawSurf->scissorRect.zmin;
			shadowParms->shadowZMax = & shadowDrawSurf->scissorRect.zmax;
			shadowParms->shadowVolumeState = & shadowDrawSurf->shadowVolumeState;
			
			// the pre-light shadow volume "_prelight_light_3297" in "d3xpdm2" is malformed in that it contains the light origin so the precise inside test always fails
			if( tr.primaryWorld->mapName.IcmpPath( "maps/game/mp/d3xpdm2.map" ) == 0 && idStr::Icmp( light->parms.prelightModel->Name(), "_prelight_light_3297" ) == 0 )
			{
				shadowParms->useShadowPreciseInsideTest = false;
			}
			
			shadowDrawSurf->shadowVolumeState = SHADOWVOLUME_UNFINISHED;
			
			shadowParms->next = vLight->preLightShadowVolumes;
			vLight->preLightShadowVolumes = shadowParms;
		}
		
		// actually link it in
		shadowDrawSurf->nextOnLight = vLight->globalShadows;
		vLight->globalShadows = shadowDrawSurf;
	}
}

REGISTER_PARALLEL_JOB( R_AddSingleLight, "R_AddSingleLight" );

/*
=================
R_SelectShadowedLights

r_shadowedLightBudget (off by default): only the most important shadow casting lights of the view
render shadows. Runs after R_AddSingleLight and before the models are added, so a light over the
budget gets no caster surfaces, no shadow volume jobs and no shadow only entities at all. Every
light keeps lighting the view, only its shadows go: the importance follows the screen coverage,
so walking away from a light takes its shadows off the walls. That's why it is off.

Importance: the share of the view the light's scissor covers (projected influence), times the
brightness of its brightest stage, times 1 + the share of the view it reaches up close (the
camera inside the light volume), and a cost factor that prefers a projected light (one shadow
side) over a point light (up to six). A light that was shadowed in the previous frames gets a
bonus, so two lights of about the same importance don't swap their shadows every frame.
Parallel lights have their own priority: they are always shadowed and don't use the budget.
=================
*/
static void R_SelectShadowedLights()
{
	const int maxShadowedLights = r_shadowedLightBudget.GetInteger();
	if( maxShadowedLights <= 0 || tr.viewDef == NULL )
	{
		return;
	}

	const idScreenRect& viewport = tr.viewDef->viewport;
	const float viewArea = Max( 1.0f, ( float )( viewport.x2 - viewport.x1 + 1 ) * ( float )( viewport.y2 - viewport.y1 + 1 ) );
	const bool updateHysteresis = !tr.viewDef->isSubview;
	const float lightScale = r_lightScale.GetFloat();

	int numCandidates = 0;
	for( viewLight_t* vLight = tr.viewDef->viewLights; vLight != NULL; vLight = vLight->next )
	{
		// (shadowBudgetRejected here: r_shadowLodDistance took its shadows, it needs no place in the budget)
		if( vLight->removeFromList || vLight->parallel || vLight->shadowBudgetRejected || !vLight->lightDef->LightCastsShadows()
				|| vLight->lightShader->IsFogLight() || vLight->lightShader->IsBlendLight() || vLight->lightShader->IsAmbientLight() )
		{
			continue;
		}

		// the brightest enabled stage
		float brightness = 0.0f;
		const float* regs = vLight->shaderRegisters;
		for( int i = 0; i < vLight->lightShader->GetNumStages(); i++ )
		{
			const shaderStage_t* stage = vLight->lightShader->GetStage( i );
			if( regs[ stage->conditionRegister ] == 0.0f )
			{
				continue;
			}
			const int* color = stage->color.registers;
			brightness = Max( brightness, Max( regs[ color[0] ], Max( regs[ color[1] ], regs[ color[2] ] ) ) * lightScale );
		}

		const float coverage = idMath::ClampFloat( 0.0f, 1.0f, ( float )vLight->scissorRect.GetArea() / viewArea );
		const bool viewInside = vLight->lightDef->globalLightBounds.ContainsPoint( tr.viewDef->renderView.vieworg );
		const float sidesCost = vLight->pointLight ? 0.8f : 1.0f;

		float priority = ( coverage + 0.001f ) * ( brightness + 0.01f ) * ( viewInside ? 2.0f : 1.0f ) * sidesCost;

		// hysteresis: the lights shadowed in the last frames keep them against slightly more important ones
		if( tr.frameCount - vLight->lightDef->shadowSelectedFrame <= 2 )
		{
			priority *= 1.5f;
		}
		vLight->shadowPriority = priority;
		numCandidates++;
	}

	if( numCandidates <= maxShadowedLights )
	{
		if( updateHysteresis )
		{
			for( viewLight_t* vLight = tr.viewDef->viewLights; vLight != NULL; vLight = vLight->next )
			{
				if( vLight->shadowPriority > 0.0f )
				{
					vLight->lightDef->shadowSelectedFrame = tr.frameCount;
				}
			}
		}
		return;
	}

	// the budget goes to the highest priorities
	viewLight_t** candidates = ( viewLight_t** )_alloca( numCandidates * sizeof( viewLight_t* ) );
	int num = 0;
	for( viewLight_t* vLight = tr.viewDef->viewLights; vLight != NULL; vLight = vLight->next )
	{
		if( vLight->shadowPriority > 0.0f )
		{
			candidates[num++] = vLight;
		}
	}
	struct sortShadowLight_t
	{
		static int sort( const void* a, const void* b )
		{
			const float pa = ( *( viewLight_t* const* )a )->shadowPriority;
			const float pb = ( *( viewLight_t* const* )b )->shadowPriority;
			return ( pa > pb ) ? -1 : ( ( pa < pb ) ? 1 : 0 );
		}
	};
	qsort( candidates, num, sizeof( candidates[0] ), sortShadowLight_t::sort );

	for( int i = 0; i < num; i++ )
	{
		viewLight_t* vLight = candidates[i];
		if( i < maxShadowedLights )
		{
			if( updateHysteresis )
			{
				vLight->lightDef->shadowSelectedFrame = tr.frameCount;
			}
			continue;
		}

		// lights the view without shadows: nothing casts into it
		vLight->shadowBudgetRejected = true;
		vLight->globalShadows = NULL;
		vLight->localShadows = NULL;
		vLight->preLightShadowVolumes = NULL;
		vLight->shadowOnlyViewEntities = NULL;
	}
}

/*
=================
R_AddLights
=================
*/
void R_AddLights()
{
	SCOPED_PROFILE_EVENT( "R_AddLights" );
	
	//-------------------------------------------------
	// check each light individually, possibly in parallel
	//-------------------------------------------------
	
	if( r_useParallelAddLights.GetBool() )
	{
		for( viewLight_t* vLight = tr.viewDef->viewLights; vLight != NULL; vLight = vLight->next )
		{
			tr.frontEndJobList->AddJob( ( jobRun_t )R_AddSingleLight, vLight );
		}
		tr.frontEndJobList->Submit();
		tr.frontEndJobList->Wait();
	}
	else
	{
		for( viewLight_t* vLight = tr.viewDef->viewLights; vLight != NULL; vLight = vLight->next )
		{
			R_AddSingleLight( vLight );
		}
	}
	
	//-------------------------------------------------
	// what the culling did, counted by each light's job for itself
	//-------------------------------------------------
	{
		cullCounts_t sum = {};
		for( const viewLight_t* vLight = tr.viewDef->viewLights; vLight != NULL; vLight = vLight->next )
		{
			sum.lightsRect += vLight->cull.lightsRect;
			sum.lightsHidden += vLight->cull.lightsHidden;
			sum.shadowsRect += vLight->cull.shadowsRect;
			sum.shadowsHidden += vLight->cull.shadowsHidden;
			sum.occlusionTests += vLight->cull.occlusionTests;
			if( !vLight->removeFromList )
			{
				sum.shadowLodLights += vLight->cull.shadowLodLights;
				sum.shadowLodCasters += vLight->cull.shadowLodCasters;
			}
		}
		tr.pc.c_shadowLodLights += sum.shadowLodLights;
		tr.pc.c_shadowLodCasters += sum.shadowLodCasters;
		tr.pc.c_cullLightsRect += sum.lightsRect;
		tr.pc.c_cullLightsHidden += sum.lightsHidden;
		tr.pc.c_cullShadowsRect += sum.shadowsRect;
		tr.pc.c_cullShadowsHidden += sum.shadowsHidden;
		tr.pc.c_occlusionTests += sum.occlusionTests;
		occlusionCulling.NoteHidden( 0, 0, 0, sum.lightsHidden, sum.shadowsHidden, sum.occlusionTests );
	}

	//-------------------------------------------------
	// r_shadowedLightBudget, before anything is added for the shadows of the lights
	//-------------------------------------------------
	R_SelectShadowedLights();

	//-------------------------------------------------
	// cull lights from the list if they turned out to not be needed
	//-------------------------------------------------

	tr.pc.c_viewLights = 0;
	viewLight_t** ptr = &tr.viewDef->viewLights;
	while( *ptr != NULL )
	{
		viewLight_t* vLight = *ptr;
		
		if( vLight->removeFromList )
		{
			vLight->lightDef->viewCount = -1;	// this probably doesn't matter with current code
			*ptr = vLight->next;
			continue;
		}
		
		ptr = &vLight->next;
		
		// serial work
		tr.pc.c_viewLights++;
		
		for( shadowOnlyEntity_t* shadEnt = vLight->shadowOnlyViewEntities; shadEnt != NULL; shadEnt = shadEnt->next )
		{
			// this will add it to the viewEntities list, but with an empty scissor rect
			R_SetEntityDefViewEntity( shadEnt->edef );
		}
		
		if( r_showLightScissors.GetBool() )
		{
			R_ShowColoredScreenRect( vLight->scissorRect, vLight->lightDef->index );
		}
	}
	
	//-------------------------------------------------
	// Add jobs to setup pre-light shadow volumes.
	//-------------------------------------------------
	
	if( r_useParallelAddShadows.GetInteger() == 1 )
	{
		for( viewLight_t* vLight = tr.viewDef->viewLights; vLight != NULL; vLight = vLight->next )
		{
			for( preLightShadowVolumeParms_t* shadowParms = vLight->preLightShadowVolumes; shadowParms != NULL; shadowParms = shadowParms->next )
			{
				tr.frontEndJobList->AddJob( ( jobRun_t )PreLightShadowVolumeJob, shadowParms );
			}
			vLight->preLightShadowVolumes = NULL;
		}
	}
	else
	{
		int start = Sys_Microseconds();
		
		for( viewLight_t* vLight = tr.viewDef->viewLights; vLight != NULL; vLight = vLight->next )
		{
			for( preLightShadowVolumeParms_t* shadowParms = vLight->preLightShadowVolumes; shadowParms != NULL; shadowParms = shadowParms->next )
			{
				PreLightShadowVolumeJob( shadowParms );
			}
			vLight->preLightShadowVolumes = NULL;
		}
		
		int end = Sys_Microseconds();
		tr.backend.pc.shadowMicroSec += end - start;
	}
}

/*
=====================
R_ShareShadowVolumeRect

A shadow volume scissored to the rect its shadow can reach (R_ShadowReachRect) is its own draw: the volumes of a light
that keep the light's rect go out together (instanced, multi draw indirect, without a scissor change between them).
Its own rect only where that leaves out a quarter of the light's.
=====================
*/
static void R_ShareShadowVolumeRect( drawSurf_t* shadowSurf, const idScreenRect& lightRect, const idScreenRect& surfRect )
{
	if( shadowSurf->scissorRect.IsEmpty() )
	{
		return;
	}
	idScreenRect shared = lightRect;
	shared.Intersect( surfRect );
	if( shadowSurf->scissorRect.GetArea() * 4 > shared.GetArea() * 3 )
	{
		// (only x / y: the shadow volume jobs may still write zmin / zmax)
		shadowSurf->scissorRect.x1 = shared.x1;
		shadowSurf->scissorRect.y1 = shared.y1;
		shadowSurf->scissorRect.x2 = shared.x2;
		shadowSurf->scissorRect.y2 = shared.y2;
	}
}

/*
=====================
R_OptimizeViewLightsList
=====================
*/
void R_OptimizeViewLightsList()
{
	// go through each visible light
	int numViewLights = 0;
	for( viewLight_t* vLight = tr.viewDef->viewLights; vLight != NULL; vLight = vLight->next )
	{
		numViewLights++;
		// the order of the lights below: the rect before the surfaces shrink it, the order of their additive passes
		// stays the one of the light volumes
		vLight->sortArea = vLight->scissorRect.GetArea();
		// If the light didn't have any lit surfaces visible, there is no need to
		// draw any of the shadows.  We still keep the vLight for debugging draws.
		if( !vLight->localInteractions && !vLight->globalInteractions && !vLight->translucentInteractions )
		{
			vLight->localShadows = NULL;
			vLight->globalShadows = NULL;
		}
	}
	
	if( r_useShadowSurfaceScissor.GetBool() )
	{
		// shrink the light scissor rect to only intersect the surfaces that will actually be drawn.
		// This doesn't seem to actually help, perhaps because the surface scissor
		// rects aren't actually the surface, but only the portal clippings.
		for( viewLight_t* vLight = tr.viewDef->viewLights; vLight; vLight = vLight->next )
		{
			drawSurf_t* surf;
			idScreenRect surfRect;
			
			if( !vLight->lightShader->LightCastsShadows() )
			{
				continue;
			}
			
			surfRect.Clear();
			
			for( surf = vLight->globalInteractions; surf != NULL; surf = surf->nextOnLight )
			{
				surfRect.Union( surf->scissorRect );
			}
			for( surf = vLight->localShadows; surf != NULL; surf = surf->nextOnLight )
			{
				surf->scissorRect.Intersect( surfRect );
				R_ShareShadowVolumeRect( surf, vLight->scissorRect, surfRect );
			}
			
			for( surf = vLight->localInteractions; surf != NULL; surf = surf->nextOnLight )
			{
				surfRect.Union( surf->scissorRect );
			}
			for( surf = vLight->globalShadows; surf != NULL; surf = surf->nextOnLight )
			{
				surf->scissorRect.Intersect( surfRect );
				R_ShareShadowVolumeRect( surf, vLight->scissorRect, surfRect );
			}
			
			for( surf = vLight->translucentInteractions; surf != NULL; surf = surf->nextOnLight )
			{
				surfRect.Union( surf->scissorRect );
			}
			
			vLight->scissorRect.Intersect( surfRect );
		}
	}
	
	// The interactions got the rect their surface is seen in (R_AddSingleModel, r_useScreenRectCulling) for the
	// unions above. The back end draws the surfaces of a light together: all of them get the light's rect again,
	// which holds each of them. Shadows left without a rect can't touch a lit pixel.
	for( viewLight_t* vLight = tr.viewDef->viewLights; vLight != NULL; vLight = vLight->next )
	{
		// a point light's shadow map sides a visible lit surface is in (each interaction has the sides it is outside of)
		int receiverSides = 0;
		drawSurf_t* const chains[3] = { vLight->globalInteractions, vLight->localInteractions, vLight->translucentInteractions };
		for( int i = 0; i < 3; i++ )
		{
			for( drawSurf_t* surf = chains[i]; surf != NULL; surf = surf->nextOnLight )
			{
				// (only x / y: zmin / zmax stay the light's)
				surf->scissorRect.x1 = vLight->scissorRect.x1;
				surf->scissorRect.y1 = vLight->scissorRect.y1;
				surf->scissorRect.x2 = vLight->scissorRect.x2;
				surf->scissorRect.y2 = vLight->scissorRect.y2;
				receiverSides |= ~surf->shadowMapCulledSides & 63;
			}
		}
		vLight->shadowReceiverSides = ( vLight->pointLight && !vLight->parallel && receiverSides != 0 ) ? receiverSides : 0;
		// (the shadow volume jobs may still write zmin / zmax of these, never x / y or the chain)
		drawSurf_t** const shadowChains[2] = { &vLight->localShadows, &vLight->globalShadows };
		for( int i = 0; i < 2; i++ )
		{
			for( drawSurf_t** link = shadowChains[i]; *link != NULL; )
			{
				if( ( *link )->scissorRect.IsEmpty() )
				{
					*link = ( *link )->nextOnLight;
					continue;
				}
				link = &( *link )->nextOnLight;
			}
		}
	}
	
	// sort the viewLights list so the largest lights come first, which will reduce
	// the chance of GPU pipeline bubbles
	struct sortLight_t
	{
		viewLight_t* 	vLight;
		int				screenArea;
		static int sort( const void* a, const void* b )
		{
			return ( ( sortLight_t* )a )->screenArea - ( ( sortLight_t* )b )->screenArea;
		}
	};
	sortLight_t* sortLights = ( sortLight_t* )_alloca( sizeof( sortLight_t ) * numViewLights );
	int	numSortLightsFilled = 0;
	for( viewLight_t* vLight = tr.viewDef->viewLights; vLight != NULL; vLight = vLight->next )
	{
		sortLights[ numSortLightsFilled ].vLight = vLight;
		sortLights[ numSortLightsFilled ].screenArea = vLight->sortArea;
		numSortLightsFilled++;
	}
	
	qsort( sortLights, numSortLightsFilled, sizeof( sortLights[0] ), sortLight_t::sort );
	
	// rebuild the linked list in order
	tr.viewDef->viewLights = NULL;
	for( int i = 0; i < numSortLightsFilled; i++ )
	{
		sortLights[i].vLight->next = tr.viewDef->viewLights;
		tr.viewDef->viewLights = sortLights[i].vLight;
	}
}

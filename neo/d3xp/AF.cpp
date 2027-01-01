/*
===========================================================================

Doom 3 GPL Source Code
Copyright (C) 1999-2011 id Software LLC, a ZeniMax Media company.

This file is part of the Doom 3 GPL Source Code ("Doom 3 Source Code").

Doom 3 Source Code is free software: you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation, either version 3 of the License, or
(at your option) any later version.

Doom 3 Source Code is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with Doom 3 Source Code.  If not, see <http://www.gnu.org/licenses/>.

In addition, the Doom 3 Source Code is also subject to certain additional terms. You should have received a copy of these additional terms immediately following the terms and conditions of the GNU General Public License which accompanied the Doom 3 Source Code.  If not, please request a copy in writing from id Software at the address below.

If you have questions concerning this license or the applicable additional terms, you may contact in writing id Software LLC, c/o ZeniMax Media Inc., Suite 120, Rockville, Maryland 20850 USA.

===========================================================================
*/

#include "sys/platform.h"
#include "idlib/geometry/JointTransform.h"

#include "gamesys/SysCvar.h"
#include "framework/DeclManager.h"
#include "framework/DeclSkin.h"

#include "AF.h"

/*
===============================================================================

  Articulated figure controller.

===============================================================================
*/
#define ARTICULATED_FIGURE_ANIM		"af_pose"
#define POSE_BOUNDS_EXPANSION		5.0f

/*
================
idAF::idAF
================
*/
idAF::idAF( void ) {
	self = NULL;
	animator = NULL;
	modifiedAnim = 0;
	baseOrigin.Zero();
	baseAxis.Identity();
	poseTime = -1;
	restStartTime = -1;
	isLoaded = false;
	isActive = false;
	hasBindConstraints = false;

	qrayActive = false;
	qrayFullDismembered = false;
	qrayEntnum = -1;
	qrayHasImpulse = false;
	qrayImpulseDir.Zero();
	qrayImpulseDamage = 0.0f;
	qrayAllowGib = false;
	qrayAllowDismember = false;
	qrayScenario = QRAY_KILL_RAGDOLL;
	qraySeverCount = 0;
	qrayWeaponClass = QRAY_WPN_UNKNOWN;
	qrayDismemberZone = 0;
	qrayIsExplosion = false;
	qrayHasQuad = false;
	qrayIsDirectHit = false;
	qrayHasHitPoint = false;
	qrayHitPoint.Zero();
	qrayLastHitTime = -1;
	qrayPoseValid = false;
	qrayPoseNumJoints = 0;
	qrayPoseTime = -1;
	qrayHeadOffsetValid = false;
	qrayHeadLocalOrigin.Zero();
	qrayHeadLocalAxis.Identity();
	qrayPoseOrigin.Zero();
	qrayPoseAxis.Identity();
	qrayPoseVelocity.Zero();
	qrayPrevValid = false;
	qrayPrevTime = -1;
	qrayPrevOrigin.Zero();
	qrayPrevAxis.Identity();
}

/*
================
idAF::~idAF
================
*/
idAF::~idAF( void ) {
	StopQrayRagdoll();
}

/*
================
idAF::Save
================
*/
void idAF::Save( idSaveGame *savefile ) const {
	savefile->WriteObject( self );
	savefile->WriteString( GetName() );
	savefile->WriteBool( hasBindConstraints );
	savefile->WriteVec3( baseOrigin );
	savefile->WriteMat3( baseAxis );
	savefile->WriteInt( poseTime );
	savefile->WriteInt( restStartTime );
	savefile->WriteBool( isLoaded );
	savefile->WriteBool( isActive );
	savefile->WriteStaticObject( physicsObj );
	savefile->WriteBool( qrayActive );
	savefile->WriteBool( qrayFullDismembered );
	savefile->WriteInt( qrayEntnum );
	savefile->WriteBool( qrayAllowGib );
	savefile->WriteBool( qrayAllowDismember );
	savefile->WriteBool( qrayHeadOffsetValid );
	savefile->WriteVec3( qrayHeadLocalOrigin );
	savefile->WriteMat3( qrayHeadLocalAxis );
}

/*
================
idAF::Restore
================
*/
void idAF::Restore( idRestoreGame *savefile ) {
	StopQrayRagdoll();

	qrayActive = false;
	qrayFullDismembered = false;
	qrayEntnum = -1;
	qrayHasImpulse = false;
	qrayImpulseDir.Zero();
	qrayImpulseDamage = 0.0f;
	qrayAllowGib = false;
	qrayAllowDismember = false;
	qrayScenario = QRAY_KILL_RAGDOLL;
	qraySeverCount = 0;
	qrayWeaponClass = QRAY_WPN_UNKNOWN;
	qrayDismemberZone = 0;
	qrayIsExplosion = false;
	qrayHasQuad = false;
	qrayIsDirectHit = false;
	qrayHasHitPoint = false;
	qrayHitPoint.Zero();
	qrayLastHitTime = -1;
	qrayPoseValid = false;
	qrayPoseNumJoints = 0;
	qrayPoseTime = -1;
	qrayPoseMats.Clear();
	qrayPoseOrigin.Zero();
	qrayPoseAxis.Identity();
	qrayPoseVelocity.Zero();
	qrayPrevValid = false;
	qrayPrevTime = -1;
	qrayPrevOrigin.Zero();
	qrayPrevAxis.Identity();
	qrayHeadOffsetValid = false;
	qrayHeadLocalOrigin.Zero();
	qrayHeadLocalAxis.Identity();

	savefile->ReadObject( reinterpret_cast<idClass *&>( self ) );
	savefile->ReadString( name );
	savefile->ReadBool( hasBindConstraints );
	savefile->ReadVec3( baseOrigin );
	savefile->ReadMat3( baseAxis );
	savefile->ReadInt( poseTime );
	savefile->ReadInt( restStartTime );
	savefile->ReadBool( isLoaded );
	savefile->ReadBool( isActive );

	animator = NULL;
	modifiedAnim = 0;

	if ( self ) {
		SetAnimator( self->GetAnimator() );
		Load( self, name );
		if ( hasBindConstraints ) {
			AddBindConstraints();
		}
	}

	savefile->ReadStaticObject( physicsObj );

	if ( savefile->GetInternalSavegameVersion() >= 2 ) {
		savefile->ReadBool( qrayActive );
		savefile->ReadBool( qrayFullDismembered );
		savefile->ReadInt( qrayEntnum );
		savefile->ReadBool( qrayAllowGib );
		savefile->ReadBool( qrayAllowDismember );
		savefile->ReadBool( qrayHeadOffsetValid );
		savefile->ReadVec3( qrayHeadLocalOrigin );
		savefile->ReadMat3( qrayHeadLocalAxis );
		if ( qrayActive && self && qrayEntnum < 0 ) {
			qrayEntnum = self->entityNumber;
		}
	}

	if ( self ) {
		if ( qrayActive ) {
			if ( animator ) {
				animator->ClearAllAnims( gameLocal.time, 0 );
				animator->ClearAllJoints();
			}
			if ( isActive ) {
				self->RestorePhysics( &physicsObj );
			}
			physicsObj.PutToRest();
			physicsObj.DisableClip();
			physicsObj.UnlinkClip();
			self->BecomeInactive( TH_PHYSICS );
			// Invariant: idRestoreGame::CallRestore_r restores base-to-derived, so idAF::Restore()
			// runs inside idAFEntity_Base::Restore() before idActor::Restore() (head) and
			// idAI::Restore() (idAI::physicsObj.clipModel). Never invoke virtual Hide() or
			// ClearQrayCorpseOverlays() here; SyncQrayPostRestore() runs after RestoreObjects().
			if ( !qrayFullDismembered && !IsQrayRagdollAlive() ) {
				qrayFullDismembered = true;
			}
			if ( !qrayFullDismembered ) {
				self->BecomeActive( TH_UPDATEVISUALS );
			}
		} else {
			if ( isActive ) {
				// clear all animations
				animator->ClearAllAnims( gameLocal.time, 0 );
				animator->ClearAllJoints();

				// switch to articulated figure physics
				self->RestorePhysics( &physicsObj );
				physicsObj.EnableClip();
			}
			UpdateAnimation();
		}
	}
}

/*
================
idAF::UpdateAnimation
================
*/
bool idAF::UpdateAnimation( void ) {
	int i;
	idVec3 origin, renderOrigin, bodyOrigin;
	idMat3 axis, renderAxis, bodyAxis;
	renderEntity_t *renderEntity;

	if ( !IsLoaded() ) {
		return false;
	}

	if ( !IsActive() ) {
		return false;
	}

	// Jolt ragdoll owns the pose and rendering; keep the old AF physics untouched.
	if ( qrayActive ) {
		return false;
	}

	renderEntity = self->GetRenderEntity();
	if ( !renderEntity ) {
		return false;
	}

	if ( physicsObj.IsAtRest() ) {
		if ( restStartTime == physicsObj.GetRestStartTime() ) {
			return false;
		}
		restStartTime = physicsObj.GetRestStartTime();
	}

	// get the render position
	origin = physicsObj.GetOrigin( 0 );
	axis = physicsObj.GetAxis( 0 );
	renderAxis = baseAxis.Transpose() * axis;
	renderOrigin = origin - baseOrigin * renderAxis;

	// create an animation frame which reflects the current pose of the articulated figure
	animator->InitAFPose();
	for ( i = 0; i < jointMods.Num(); i++ ) {
		// check for the origin joint
		if ( jointMods[i].jointHandle == 0 ) {
			continue;
		}
		bodyOrigin = physicsObj.GetOrigin( jointMods[i].bodyId );
		bodyAxis = physicsObj.GetAxis( jointMods[i].bodyId );
		axis = jointMods[i].jointBodyAxis.Transpose() * ( bodyAxis * renderAxis.Transpose() );
		origin = ( bodyOrigin - jointMods[i].jointBodyOrigin * axis - renderOrigin ) * renderAxis.Transpose();
		animator->SetAFPoseJointMod( jointMods[i].jointHandle, jointMods[i].jointMod, axis, origin );
	}
	animator->FinishAFPose( modifiedAnim, GetBounds().Expand( POSE_BOUNDS_EXPANSION ), gameLocal.time );
	animator->SetAFPoseBlendWeight( 1.0f );

	return true;
}

/*
================
idAF::GetBounds

  returns bounds for the current pose
================
*/
idBounds idAF::GetBounds( void ) const {
	int i;
	idAFBody *body;
	idVec3 origin, entityOrigin;
	idMat3 axis, entityAxis;
	idBounds bounds, b;

	bounds.Clear();

	// get model base transform
	origin = physicsObj.GetOrigin( 0 );
	axis = physicsObj.GetAxis( 0 );

	entityAxis = baseAxis.Transpose() * axis;
	entityOrigin = origin - baseOrigin * entityAxis;

	// get bounds relative to base
	for ( i = 0; i < jointMods.Num(); i++ ) {
		body = physicsObj.GetBody( jointMods[i].bodyId );
		origin = ( body->GetWorldOrigin() - entityOrigin ) * entityAxis.Transpose();
		axis = body->GetWorldAxis() * entityAxis.Transpose();
		b.FromTransformedBounds( body->GetClipModel()->GetBounds(), origin, axis );

		bounds += b;
	}

	return bounds;
}

/*
================
idAF::SetupPose

  Transforms the articulated figure to match the current animation pose of the given entity.
================
*/
void idAF::SetupPose( idEntity *ent, int time ) {
	int i;
	idAFBody *body;
	idVec3 origin;
	idMat3 axis;
	idAnimator *animatorPtr;
	renderEntity_t *renderEntity;

	if ( !IsLoaded() || !ent || qrayActive ) {
		return;
	}

	animatorPtr = ent->GetAnimator();
	if ( !animatorPtr ) {
		return;
	}

	renderEntity = ent->GetRenderEntity();
	if ( !renderEntity ) {
		return;
	}

	// if the animation is driven by the physics
	if ( self->GetPhysics() == &physicsObj ) {
		return;
	}

	// if the pose was already updated this frame
	if ( poseTime == time ) {
		return;
	}
	poseTime = time;

	for ( i = 0; i < jointMods.Num(); i++ ) {
		body = physicsObj.GetBody( jointMods[i].bodyId );
		animatorPtr->GetJointTransform( jointMods[i].jointHandle, time, origin, axis );
		body->SetWorldOrigin( renderEntity->origin + ( origin + jointMods[i].jointBodyOrigin * axis ) * renderEntity->axis );
		body->SetWorldAxis( jointMods[i].jointBodyAxis * axis * renderEntity->axis );
	}

	if ( isActive ) {
		physicsObj.UpdateClipModels();
	}
}

/*
================
idAF::ChangePose

   Change the articulated figure to match the current animation pose of the given entity
   and set the velocity relative to the previous pose.
================
*/
void idAF::ChangePose( idEntity *ent, int time ) {
	int i;
	float invDelta;
	idAFBody *body;
	idVec3 origin, lastOrigin;
	idMat3 axis;
	idAnimator *animatorPtr;
	renderEntity_t *renderEntity;

	if ( !IsLoaded() || !ent || qrayActive ) {
		return;
	}

	animatorPtr = ent->GetAnimator();
	if ( !animatorPtr ) {
		return;
	}

	renderEntity = ent->GetRenderEntity();
	if ( !renderEntity ) {
		return;
	}

	// if the animation is driven by the physics
	if ( self->GetPhysics() == &physicsObj ) {
		return;
	}

	// if the pose was already updated this frame
	if ( poseTime == time ) {
		return;
	}
	invDelta = 1.0f / MS2SEC( time - poseTime );
	poseTime = time;

	for ( i = 0; i < jointMods.Num(); i++ ) {
		body = physicsObj.GetBody( jointMods[i].bodyId );
		animatorPtr->GetJointTransform( jointMods[i].jointHandle, time, origin, axis );
		lastOrigin = body->GetWorldOrigin();
		body->SetWorldOrigin( renderEntity->origin + ( origin + jointMods[i].jointBodyOrigin * axis ) * renderEntity->axis );
		body->SetWorldAxis( jointMods[i].jointBodyAxis * axis * renderEntity->axis );
		body->SetLinearVelocity( ( body->GetWorldOrigin() - lastOrigin ) * invDelta );
	}

	physicsObj.UpdateClipModels();
}

/*
================
idAF::EntitiesTouchingAF
================
*/
int idAF::EntitiesTouchingAF( afTouch_t touchList[ MAX_GENTITIES ] ) const {
	int i, j, numClipModels;
	idAFBody *body;
	idClipModel *cm;
	idClipModel *clipModels[ MAX_GENTITIES ];
	int numTouching;

	if ( !IsLoaded() ) {
		return 0;
	}

	numTouching = 0;
	numClipModels = gameLocal.clip.ClipModelsTouchingBounds( physicsObj.GetAbsBounds(), -1, clipModels, MAX_GENTITIES );

	for ( i = 0; i < jointMods.Num(); i++ ) {
		body = physicsObj.GetBody( jointMods[i].bodyId );

		for ( j = 0; j < numClipModels; j++ ) {
			cm = clipModels[j];

			if ( !cm || cm->GetEntity() == self ) {
				continue;
			}

			if ( !cm->IsTraceModel() ) {
				continue;
			}

			if ( !body->GetClipModel()->GetAbsBounds().IntersectsBounds( cm->GetAbsBounds() ) ) {
				continue;
			}

			if ( gameLocal.clip.ContentsModel( body->GetWorldOrigin(), body->GetClipModel(), body->GetWorldAxis(), -1, cm->Handle(), cm->GetOrigin(), cm->GetAxis() ) ) {
				touchList[ numTouching ].touchedByBody = body;
				touchList[ numTouching ].touchedClipModel = cm;
				touchList[ numTouching ].touchedEnt  = cm->GetEntity();
				numTouching++;
				clipModels[j] = NULL;
			}
		}
	}

	return numTouching;
}

/*
================
idAF::BodyForClipModelId
================
*/
int idAF::BodyForClipModelId( int id ) const {
	if ( id >= 0 ) {
		return id;
	} else {
		id = CLIPMODEL_ID_TO_JOINT_HANDLE( id );
		if ( id < jointBody.Num() ) {
			return jointBody[id];
		} else {
			return 0;
		}
	}
}

/*
================
idAF::GetPhysicsToVisualTransform
================
*/
void idAF::GetPhysicsToVisualTransform( idVec3 &origin, idMat3 &axis ) const {
	if ( qrayActive ) {
		origin.Zero();
		axis.Identity();
		return;
	}
	origin = - baseOrigin;
	axis = baseAxis.Transpose();
}

/*
================
idAF::GetImpactInfo
================
*/
void idAF::GetImpactInfo( idEntity *ent, int id, const idVec3 &point, impactInfo_t *info ) {
	if ( qrayActive ) {
		if ( info ) {
			info->invMass = 1.0f / 75.0f;
			info->invInertiaTensor.Zero();
			info->position.Zero();
			info->velocity.Zero();
		}
		return;
	}
	SetupPose( self, gameLocal.time );
	physicsObj.GetImpactInfo( BodyForClipModelId( id ), point, info );
}

/*
================
idAF::ApplyImpulse
================
*/
void idAF::ApplyImpulse( idEntity *ent, int id, const idVec3 &point, const idVec3 &impulse ) {
	if ( !qrayActive ) {
		SetupPose( self, gameLocal.time );
		physicsObj.ApplyImpulse( BodyForClipModelId( id ), point, impulse );
		return;
	}
	if ( qrayFullDismembered ) {
		return;
	}
	// damage hits already went through ApplyQrayPostDeathHit this frame
	if ( qrayGamePhysics && qrayGamePhysics->version == QRAY_GAME_PHYSICS_API_VERSION &&
		 qrayGamePhysics->ApplyHitRay && self && qrayLastHitTime != gameLocal.time ) {
		idVec3 dir = impulse;
		const float mag = dir.Normalize();
		if ( mag > 0.0f ) {
			const float start[3] = { point.x - dir.x * 8.0f, point.y - dir.y * 8.0f,
			                         point.z - dir.z * 8.0f };
			const float end[3] = { point.x + dir.x * 16.0f, point.y + dir.y * 16.0f,
			                       point.z + dir.z * 16.0f };
			bool isExp = false;
			int wc = ent ? QrayClassifyDamage( ent->spawnArgs.GetString( "def_damage", "" ), ent, isExp )
						 : QRAY_WPN_UNKNOWN;
			if ( wc == QRAY_WPN_UNKNOWN ) {
				wc = QRAY_WPN_MELEE;
			}
			const float hitDmg = idMath::ClampFloat( 4.0f, 45.0f, mag * 0.01f );
			const uint32_t seed = static_cast<uint32_t>( self->entityNumber ) * 747796405u +
								  static_cast<uint32_t>( gameLocal.time ) * 277803737u + 1u;
			qrayLastHitTime = gameLocal.time;
			qrayGameHitRayResult_t res;
			memset( &res, 0, sizeof( res ) );
			qrayGamePhysics->ApplyHitRay( start, end, 4.0f, hitDmg, -1, wc, 0, seed,
										  ( qrayAllowDismember && QrayIsDismemberWeaponClass( wc ) ) ? 1 : 0, &res );
			if ( res.retiredCount > 0 ) {
				Game_HideQrayRetiredEntities( res.retiredEnts, res.retiredCount );
			}
		}
	}
}

/*
================
idAF::AddForce
================
*/
void idAF::AddForce( idEntity *ent, int id, const idVec3 &point, const idVec3 &force ) {
	if ( qrayActive ) {
		return;
	}
	SetupPose( self, gameLocal.time );
	physicsObj.AddForce( BodyForClipModelId( id ), point, force );
}

/*
================
idAF::AddBody

  Adds a body.
================
*/
void idAF::AddBody( idAFBody *body, const idJointMat *joints, const char *jointName, const AFJointModType_t mod ) {
	int index;
	jointHandle_t handle;
	idVec3 origin;
	idMat3 axis;

	handle = animator->GetJointHandle( jointName );
	if ( handle == INVALID_JOINT ) {
		gameLocal.Error( "idAF for entity '%s' at (%s) modifies unknown joint '%s'", self->name.c_str(), self->GetPhysics()->GetOrigin().ToString(0), jointName );
	}

	assert( handle < animator->NumJoints() );
	origin = joints[ handle ].ToVec3();
	axis = joints[ handle ].ToMat3();

	index = jointMods.Num();
	jointMods.SetNum( index + 1, false );
	jointMods[index].bodyId = physicsObj.GetBodyId( body );
	jointMods[index].jointHandle = handle;
	jointMods[index].jointMod = mod;
	jointMods[index].jointBodyOrigin = ( body->GetWorldOrigin() - origin ) * axis.Transpose();
	jointMods[index].jointBodyAxis = body->GetWorldAxis() * axis.Transpose();
}

/*
================
idAF::SetBase

  Sets the base body.
================
*/
void idAF::SetBase( idAFBody *body, const idJointMat *joints ) {
	physicsObj.ForceBodyId( body, 0 );
	baseOrigin = body->GetWorldOrigin();
	baseAxis = body->GetWorldAxis();
	AddBody( body, joints, animator->GetJointName( animator->GetFirstChild( "origin" ) ), AF_JOINTMOD_AXIS );
}

/*
================
idAF::LoadBody
================
*/
bool idAF::LoadBody( const idDeclAF_Body *fb, const idJointMat *joints ) {
	int id, i;
	float length, mass;
	idTraceModel trm;
	idClipModel *clip;
	idAFBody *body;
	idMat3 axis, inertiaTensor;
	idVec3 centerOfMass, origin;
	idBounds bounds;
	idList<jointHandle_t> jointList;

	origin = fb->origin.ToVec3();
	axis = fb->angles.ToMat3();
	bounds[0] = fb->v1.ToVec3();
	bounds[1] = fb->v2.ToVec3();

	switch( fb->modelType ) {
		case TRM_BOX: {
			trm.SetupBox( bounds );
			break;
		}
		case TRM_OCTAHEDRON: {
			trm.SetupOctahedron( bounds );
			break;
		}
		case TRM_DODECAHEDRON: {
			trm.SetupDodecahedron( bounds );
			break;
		}
		case TRM_CYLINDER: {
			trm.SetupCylinder( bounds, fb->numSides );
			break;
		}
		case TRM_CONE: {
			// place the apex at the origin
			bounds[0].z -= bounds[1].z;
			bounds[1].z = 0.0f;
			trm.SetupCone( bounds, fb->numSides );
			break;
		}
		case TRM_BONE: {
			// direction of bone
			axis[2] = fb->v2.ToVec3() - fb->v1.ToVec3();
			length = axis[2].Normalize();
			// axis of bone trace model
			axis[2].NormalVectors( axis[0], axis[1] );
			axis[1] = -axis[1];
			// create bone trace model
			trm.SetupBone( length, fb->width );
			break;
		}
		default:
			assert( 0 );
			break;
	}
	trm.GetMassProperties( 1.0f, mass, centerOfMass, inertiaTensor );
	trm.Translate( -centerOfMass );
	origin += centerOfMass * axis;

	body = physicsObj.GetBody( fb->name );
	if ( body ) {
		clip = body->GetClipModel();
		if ( !clip->IsEqual( trm ) ) {
			clip = new idClipModel( trm );
			clip->SetContents( fb->contents );
			clip->Link( gameLocal.clip, self, 0, origin, axis );
			body->SetClipModel( clip );
		}
		clip->SetContents( fb->contents );
		body->SetDensity( fb->density, fb->inertiaScale );
		body->SetWorldOrigin( origin );
		body->SetWorldAxis( axis );
		id = physicsObj.GetBodyId( body );
	}
	else {
		clip = new idClipModel( trm );
		clip->SetContents( fb->contents );
		clip->Link( gameLocal.clip, self, 0, origin, axis );
		body = new idAFBody( fb->name, clip, fb->density );
		if ( fb->inertiaScale != mat3_identity ) {
			body->SetDensity( fb->density, fb->inertiaScale );
		}
		id = physicsObj.AddBody( body );
	}
	if ( fb->linearFriction != -1.0f ) {
		body->SetFriction( fb->linearFriction, fb->angularFriction, fb->contactFriction );
	}
	body->SetClipMask( fb->clipMask );
	body->SetSelfCollision( fb->selfCollision );

	if ( fb->jointName == "origin" ) {
		SetBase( body, joints );
	} else {
		AFJointModType_t mod;
		if ( fb->jointMod == DECLAF_JOINTMOD_AXIS ) {
			mod = AF_JOINTMOD_AXIS;
		} else if ( fb->jointMod == DECLAF_JOINTMOD_ORIGIN ) {
			mod = AF_JOINTMOD_ORIGIN;
		} else if ( fb->jointMod == DECLAF_JOINTMOD_BOTH ) {
			mod = AF_JOINTMOD_BOTH;
		} else {
			mod = AF_JOINTMOD_AXIS;
		}
		AddBody( body, joints, fb->jointName, mod );
	}

	if ( fb->frictionDirection.ToVec3() != vec3_origin ) {
		body->SetFrictionDirection( fb->frictionDirection.ToVec3() );
	}
	if ( fb->contactMotorDirection.ToVec3() != vec3_origin ) {
		body->SetContactMotorDirection( fb->contactMotorDirection.ToVec3() );
	}

	// update table to find the nearest articulated figure body for a joint of the skeletal model
	animator->GetJointList( fb->containedJoints, jointList );
	for( i = 0; i < jointList.Num(); i++ ) {
		if ( jointBody[ jointList[ i ] ] != -1 ) {
			gameLocal.Warning( "%s: joint '%s' is already contained by body '%s'",
						name.c_str(), animator->GetJointName( (jointHandle_t)jointList[i] ),
							physicsObj.GetBody( jointBody[ jointList[ i ] ] )->GetName().c_str() );
		}
		jointBody[ jointList[ i ] ] = id;
	}

	return true;
}

/*
================
idAF::LoadConstraint
================
*/
bool idAF::LoadConstraint( const idDeclAF_Constraint *fc ) {
	idAFBody *body1, *body2;
	idAngles angles;
	idMat3 axis;

	body1 = physicsObj.GetBody( fc->body1 );
	body2 = physicsObj.GetBody( fc->body2 );

	switch( fc->type ) {
		case DECLAF_CONSTRAINT_FIXED: {
			idAFConstraint_Fixed *c;
			c = static_cast<idAFConstraint_Fixed *>(physicsObj.GetConstraint( fc->name ));
			if ( c ) {
				c->SetBody1( body1 );
				c->SetBody2( body2 );
			}
			else {
				c = new idAFConstraint_Fixed( fc->name, body1, body2 );
				physicsObj.AddConstraint( c );
			}
			break;
		}
		case DECLAF_CONSTRAINT_BALLANDSOCKETJOINT: {
			idAFConstraint_BallAndSocketJoint *c;
			c = static_cast<idAFConstraint_BallAndSocketJoint *>(physicsObj.GetConstraint( fc->name ));
			if ( c ) {
				c->SetBody1( body1 );
				c->SetBody2( body2 );
			}
			else {
				c = new idAFConstraint_BallAndSocketJoint( fc->name, body1, body2 );
				physicsObj.AddConstraint( c );
			}
			c->SetAnchor( fc->anchor.ToVec3() );
			c->SetFriction( fc->friction );
			switch( fc->limit ) {
				case idDeclAF_Constraint::LIMIT_CONE: {
					c->SetConeLimit( fc->limitAxis.ToVec3(), fc->limitAngles[0], fc->shaft[0].ToVec3() );
					break;
				}
				case idDeclAF_Constraint::LIMIT_PYRAMID: {
					angles = fc->limitAxis.ToVec3().ToAngles();
					angles.roll = fc->limitAngles[2];
					axis = angles.ToMat3();
					c->SetPyramidLimit( axis[0], axis[1], fc->limitAngles[0], fc->limitAngles[1], fc->shaft[0].ToVec3() );
					break;
				}
				default: {
					c->SetNoLimit();
					break;
				}
			}
			break;
		}
		case DECLAF_CONSTRAINT_UNIVERSALJOINT: {
			idAFConstraint_UniversalJoint *c;
			c = static_cast<idAFConstraint_UniversalJoint *>(physicsObj.GetConstraint( fc->name ));
			if ( c ) {
				c->SetBody1( body1 );
				c->SetBody2( body2 );
			}
			else {
				c = new idAFConstraint_UniversalJoint( fc->name, body1, body2 );
				physicsObj.AddConstraint( c );
			}
			c->SetAnchor( fc->anchor.ToVec3() );
			c->SetShafts( fc->shaft[0].ToVec3(), fc->shaft[1].ToVec3() );
			c->SetFriction( fc->friction );
			switch( fc->limit ) {
				case idDeclAF_Constraint::LIMIT_CONE: {
					c->SetConeLimit( fc->limitAxis.ToVec3(), fc->limitAngles[0] );
					break;
				}
				case idDeclAF_Constraint::LIMIT_PYRAMID: {
					angles = fc->limitAxis.ToVec3().ToAngles();
					angles.roll = fc->limitAngles[2];
					axis = angles.ToMat3();
					c->SetPyramidLimit( axis[0], axis[1], fc->limitAngles[0], fc->limitAngles[1] );
					break;
				}
				default: {
					c->SetNoLimit();
					break;
				}
			}
			break;
		}
		case DECLAF_CONSTRAINT_HINGE: {
			idAFConstraint_Hinge *c;
			c = static_cast<idAFConstraint_Hinge *>(physicsObj.GetConstraint( fc->name ));
			if ( c ) {
				c->SetBody1( body1 );
				c->SetBody2( body2 );
			}
			else {
				c = new idAFConstraint_Hinge( fc->name, body1, body2 );
				physicsObj.AddConstraint( c );
			}
			c->SetAnchor( fc->anchor.ToVec3() );
			c->SetAxis( fc->axis.ToVec3() );
			c->SetFriction( fc->friction );
			switch( fc->limit ) {
				case idDeclAF_Constraint::LIMIT_CONE: {
					idVec3 left, up, axis, shaft;
					fc->axis.ToVec3().OrthogonalBasis( left, up );
					axis = left * idRotation( vec3_origin, fc->axis.ToVec3(), fc->limitAngles[0] );
					shaft = left * idRotation( vec3_origin, fc->axis.ToVec3(), fc->limitAngles[2] );
					c->SetLimit( axis, fc->limitAngles[1], shaft );
					break;
				}
				default: {
					c->SetNoLimit();
					break;
				}
			}
			break;
		}
		case DECLAF_CONSTRAINT_SLIDER: {
			idAFConstraint_Slider *c;
			c = static_cast<idAFConstraint_Slider *>(physicsObj.GetConstraint( fc->name ));
			if ( c ) {
				c->SetBody1( body1 );
				c->SetBody2( body2 );
			}
			else {
				c = new idAFConstraint_Slider( fc->name, body1, body2 );
				physicsObj.AddConstraint( c );
			}
			c->SetAxis( fc->axis.ToVec3() );
			break;
		}
		case DECLAF_CONSTRAINT_SPRING: {
			idAFConstraint_Spring *c;
			c = static_cast<idAFConstraint_Spring *>(physicsObj.GetConstraint( fc->name ));
			if ( c ) {
				c->SetBody1( body1 );
				c->SetBody2( body2 );
			}
			else {
				c = new idAFConstraint_Spring( fc->name, body1, body2 );
				physicsObj.AddConstraint( c );
			}
			c->SetAnchor( fc->anchor.ToVec3(), fc->anchor2.ToVec3() );
			c->SetSpring( fc->stretch, fc->compress, fc->damping, fc->restLength );
			c->SetLimit( fc->minLength, fc->maxLength );
			break;
		}
	}
	return true;
}

/*
================
GetJointTransform
================
*/
static bool GetJointTransform( void *model, const idJointMat *frame, const char *jointName, idVec3 &origin, idMat3 &axis ) {
	jointHandle_t	joint;

	joint = reinterpret_cast<idAnimator *>(model)->GetJointHandle( jointName );
	if ( ( joint >= 0 ) && ( joint < reinterpret_cast<idAnimator *>(model)->NumJoints() ) ) {
		origin = frame[ joint ].ToVec3();
		axis = frame[ joint ].ToMat3();
		return true;
	} else {
		return false;
	}
}

/*
================
idAF::Load
================
*/
bool idAF::Load( idEntity *ent, const char *fileName ) {
	int i, j;
	const idDeclAF *file;
	const idDeclModelDef *modelDef;
	idRenderModel *model;
	int numJoints;
	idJointMat *joints;

	assert( ent );

	StopQrayRagdoll();

	self = ent;
	physicsObj.SetSelf( self );

	if ( animator == NULL ) {
		gameLocal.Warning( "Couldn't load af '%s' for entity '%s' at (%s): NULL animator\n", name.c_str(), ent->name.c_str(), ent->GetPhysics()->GetOrigin().ToString(0) );
		return false;
	}

	name = fileName;
	name.StripFileExtension();

	file = static_cast<const idDeclAF *>( declManager->FindType( DECL_AF, name ) );
	if ( !file ) {
		gameLocal.Warning( "Couldn't load af '%s' for entity '%s' at (%s)\n", name.c_str(), ent->name.c_str(), ent->GetPhysics()->GetOrigin().ToString(0) );
		return false;
	}

	if ( file->bodies.Num() == 0 || file->bodies[0]->jointName != "origin" ) {
		gameLocal.Warning( "idAF::Load: articulated figure '%s' for entity '%s' at (%s) has no body which modifies the origin joint.",
							name.c_str(), ent->name.c_str(), ent->GetPhysics()->GetOrigin().ToString(0) );
		return false;
	}

	modelDef = animator->ModelDef();
	if ( modelDef == NULL || modelDef->GetState() == DS_DEFAULTED ) {
		gameLocal.Warning( "idAF::Load: articulated figure '%s' for entity '%s' at (%s) has no or defaulted modelDef '%s'",
							name.c_str(), ent->name.c_str(), ent->GetPhysics()->GetOrigin().ToString(0), modelDef ? modelDef->GetName() : "" );
		return false;
	}

	model = animator->ModelHandle();
	if ( model == NULL || model->IsDefaultModel() ) {
		gameLocal.Warning( "idAF::Load: articulated figure '%s' for entity '%s' at (%s) has no or defaulted model '%s'",
							name.c_str(), ent->name.c_str(), ent->GetPhysics()->GetOrigin().ToString(0), model ? model->Name() : "" );
		return false;
	}

	// get the modified animation
	modifiedAnim = animator->GetAnim( ARTICULATED_FIGURE_ANIM );
	if ( !modifiedAnim ) {
		gameLocal.Warning( "idAF::Load: articulated figure '%s' for entity '%s' at (%s) has no modified animation '%s'",
							name.c_str(), ent->name.c_str(), ent->GetPhysics()->GetOrigin().ToString(0), ARTICULATED_FIGURE_ANIM );
		return false;
	}

	// create the animation frame used to setup the articulated figure
	numJoints = animator->NumJoints();
	joints = ( idJointMat * )_alloca16( numJoints * sizeof( joints[0] ) );
	gameEdit->ANIM_CreateAnimFrame( model, animator->GetAnim( modifiedAnim )->MD5Anim( 0 ), numJoints, joints, 1, animator->ModelDef()->GetVisualOffset(), animator->RemoveOrigin() );

	// set all vector positions from model joints
	file->Finish( GetJointTransform, joints, animator );

	// initialize articulated figure physics
	physicsObj.SetGravity( gameLocal.GetGravity() );
	physicsObj.SetClipMask( file->clipMask );
	physicsObj.SetDefaultFriction( file->defaultLinearFriction, file->defaultAngularFriction, file->defaultContactFriction );
	physicsObj.SetSuspendSpeed( file->suspendVelocity, file->suspendAcceleration );
	physicsObj.SetSuspendTolerance( file->noMoveTime, file->noMoveTranslation, file->noMoveRotation );
	physicsObj.SetSuspendTime( file->minMoveTime, file->maxMoveTime );
	physicsObj.SetSelfCollision( file->selfCollision );

	// clear the list with transforms from joints to bodies
	jointMods.SetNum( 0, false );

	// clear the joint to body conversion list
	jointBody.AssureSize( animator->NumJoints() );
	for ( i = 0; i < jointBody.Num(); i++ ) {
		jointBody[i] = -1;
	}

	// delete any bodies in the physicsObj that are no longer in the idDeclAF
	for ( i = 0; i < physicsObj.GetNumBodies(); i++ ) {
		idAFBody *body = physicsObj.GetBody( i );
		for ( j = 0; j < file->bodies.Num(); j++ ) {
			if ( file->bodies[j]->name.Icmp( body->GetName() ) == 0 ) {
				break;
			}
		}
		if ( j >= file->bodies.Num() ) {
			physicsObj.DeleteBody( i );
			i--;
		}
	}

	// delete any constraints in the physicsObj that are no longer in the idDeclAF
	for ( i = 0; i < physicsObj.GetNumConstraints(); i++ ) {
		idAFConstraint *constraint = physicsObj.GetConstraint( i );
		for ( j = 0; j < file->constraints.Num(); j++ ) {
			// DG: FIXME: GCC rightfully complains that file->constraints[j]->type and constraint->GetType()
			//  are of different enum types, and their values are different in some cases:
			//  CONSTRAINT_HINGESTEERING has no DECLAF_CONSTRAINT_ equivalent,
			//  and thus DECLAF_CONSTRAINT_SLIDER != CONSTRAINT_SLIDER (5 != 6)
			//  and DECLAF_CONSTRAINT_SPRING != CONSTRAINT_SPRING (6 != 10)
			if ( file->constraints[j]->name.Icmp( constraint->GetName() ) == 0 &&
					file->constraints[j]->type == constraint->GetType() ) {
				break;
			}
		}
		if ( j >= file->constraints.Num() ) {
			physicsObj.DeleteConstraint( i );
			i--;
		}
	}

	// load bodies from the file
	for ( i = 0; i < file->bodies.Num(); i++ ) {
		LoadBody( file->bodies[i], joints );
	}

	// load constraints from the file
	for ( i = 0; i < file->constraints.Num(); i++ ) {
		LoadConstraint( file->constraints[i] );
	}

	physicsObj.UpdateClipModels();

	// check if each joint is contained by a body
	for( i = 0; i < animator->NumJoints(); i++ ) {
		if ( jointBody[i] == -1 ) {
			gameLocal.Warning( "idAF::Load: articulated figure '%s' for entity '%s' at (%s) joint '%s' is not contained by a body",
				name.c_str(), self->name.c_str(), self->GetPhysics()->GetOrigin().ToString(0), animator->GetJointName( (jointHandle_t)i ) );
		}
	}

	physicsObj.SetMass( file->totalMass );
	physicsObj.SetChanged();

	// disable the articulated figure for collision detection until activated
	physicsObj.DisableClip();

	isLoaded = true;

	return true;
}

/*
================
idAF::Start
================
*/
void idAF::Start( void ) {
	if ( !IsLoaded() ) {
		return;
	}
	// clear all animations
	animator->ClearAllAnims( gameLocal.time, 0 );
	animator->ClearAllJoints();
	// switch to articulated figure physics
	self->SetPhysics( &physicsObj );
	// start the articulated figure physics simulation
	physicsObj.EnableClip();
	physicsObj.Activate();
	isActive = true;
}

/*
================
idAF::TestSolid
================
*/
bool idAF::TestSolid( void ) const {
	int i;
	idAFBody *body;
	trace_t trace;
	idStr str;
	bool solid;

	if ( !IsLoaded() ) {
		return false;
	}

	if ( !af_testSolid.GetBool() ) {
		return false;
	}

	solid = false;

	for ( i = 0; i < physicsObj.GetNumBodies(); i++ ) {
		body = physicsObj.GetBody( i );
		if ( gameLocal.clip.Translation( trace, body->GetWorldOrigin(), body->GetWorldOrigin(), body->GetClipModel(), body->GetWorldAxis(), body->GetClipMask(), self ) ) {
			float depth = idMath::Fabs( trace.c.point * trace.c.normal - trace.c.dist );

			body->SetWorldOrigin( body->GetWorldOrigin() + trace.c.normal * ( depth + 8.0f ) );

			gameLocal.DWarning( "%s: body '%s' stuck in %d (normal = %.2f %.2f %.2f, depth = %.2f)", self->name.c_str(),
						body->GetName().c_str(), trace.c.contents, trace.c.normal.x, trace.c.normal.y, trace.c.normal.z, depth );
			solid = true;

		}
	}
	return solid;
}

/*
================
idAF::StartFromCurrentPose
================
*/
void idAF::StartFromCurrentPose( int inheritVelocityTime ) {

	if ( !IsLoaded() ) {
		return;
	}

	// if the ragdoll should inherit velocity from the animation
	if ( inheritVelocityTime > 0 ) {

		// make sure the ragdoll is at rest
		physicsObj.PutToRest();

		// set the pose for some time back
		SetupPose( self, gameLocal.time - inheritVelocityTime );

		// change the pose for the current time and set velocities
		ChangePose( self, gameLocal.time );
	}
	else {
		// transform the articulated figure to reflect the current animation pose
		SetupPose( self, gameLocal.time );
	}

	physicsObj.UpdateClipModels();

	TestSolid();

	Start();

	UpdateAnimation();

	// update the render entity origin and axis
	self->UpdateModel();

	// make sure the renderer gets the updated origin and axis
	self->Present();
}

/*
================
idAF::SetQrayKillContext
================
*/
void idAF::SetQrayKillContext( const idVec3 &dir, float damage, bool allowGib, bool allowDismember,
							   int scenario, int severCount, int weaponClass, bool isExplosion,
							   bool hasQuad, bool isDirectHit, int dismemberZone ) {
	qrayHasImpulse = true;
	qrayImpulseDir = dir;
	qrayImpulseDamage = damage;
	qrayAllowGib = allowGib;
	qrayAllowDismember = allowDismember;
	qrayScenario = scenario;
	qraySeverCount = severCount;
	qrayWeaponClass = weaponClass;
	qrayDismemberZone = dismemberZone;
	qrayIsExplosion = isExplosion;
	qrayHasQuad = hasQuad;
	qrayIsDirectHit = isDirectHit;
	if ( !qrayPoseValid ) {
		CaptureQrayLivingPose();
	}
}

/*
================
idAF::SetQrayHitPoint
================
*/
void idAF::SetQrayHitPoint( const idVec3 &point ) {
	qrayHasHitPoint = true;
	qrayHitPoint = point;
}

/*
================
idAF::GetQrayLivingJointWorld

World transform of a joint in the pose captured at the killing blow.
================
*/
bool idAF::GetQrayLivingJointWorld( int joint, idVec3 &origin, idMat3 &axis ) const {
	if ( !qrayPoseValid || !self || joint < 0 || joint >= qrayPoseNumJoints ) {
		return false;
	}
	const renderEntity_t *re = self->GetRenderEntity();
	if ( !re ) {
		return false;
	}
	const idJointMat *jm = reinterpret_cast<const idJointMat *>( qrayPoseMats.Ptr() + joint * 12 );
	origin = qrayPoseOrigin + jm->ToVec3() * qrayPoseAxis;
	axis = jm->ToMat3() * qrayPoseAxis;
	return true;
}

/*
================
idAF::UpdateQrayLivingPose

Caches the last non-death pose and previous-tick root transform every living tick
so ragdolls inherit real MOVETYPE_ANIM velocity and never spawn in scripted death anims.
================
*/
void idAF::UpdateQrayLivingPose( void ) {
	if ( !self || !IsLoaded() || qrayActive ) {
		return;
	}
	idAnimator *anim = self->GetAnimator();
	if ( !anim ) {
		return;
	}
	if ( qrayGamePhysics && qrayGamePhysics->version == QRAY_GAME_PHYSICS_API_VERSION &&
		 qrayGamePhysics->IsDeathAnimName ) {
		const int channels[] = { ANIMCHANNEL_ALL, ANIMCHANNEL_TORSO, ANIMCHANNEL_LEGS };
		for ( int i = 0; i < static_cast<int>( sizeof( channels ) / sizeof( channels[0] ) ); i++ ) {
			idAnimBlend *cur = anim->CurrentAnim( channels[i] );
			if ( !cur ) {
				continue;
			}
			const int animNum = cur->AnimNum();
			if ( animNum > 0 ) {
				const char *name = anim->AnimName( animNum );
				if ( name && qrayGamePhysics->IsDeathAnimName( name ) ) {
					return;
				}
			}
		}
	}
	if ( qrayPoseValid && gameLocal.time > qrayPoseTime ) {
		qrayPrevOrigin = qrayPoseOrigin;
		qrayPrevAxis = qrayPoseAxis;
		qrayPrevTime = qrayPoseTime;
		qrayPrevValid = true;
	}
	CaptureQrayLivingPose();
}

/*
================
idAF::CaptureQrayLivingPose

Remembers the pose, transform and velocity of the monster at the moment of the killing
blow, so the Jolt ragdoll starts from the living pose instead of the scripted death anim.
================
*/
void idAF::CaptureQrayLivingPose( void ) {
	qrayPoseValid = false;
	if ( !self || !IsLoaded() ) {
		return;
	}
	idAnimator *anim = self->GetAnimator();
	renderEntity_t *re = self->GetRenderEntity();
	if ( !anim || !re || anim->NumJoints() <= 0 ) {
		return;
	}
	self->UpdateModelTransform();
	anim->CreateFrame( gameLocal.time, true );
	int numJoints = 0;
	idJointMat *joints = NULL;
	anim->GetJoints( &numJoints, &joints );
	if ( numJoints <= 0 || !joints ) {
		return;
	}
	qrayPoseMats.SetNum( numJoints * 12, false );
	memcpy( qrayPoseMats.Ptr(), joints[0].ToFloatPtr(), sizeof( float ) * numJoints * 12 );
	qrayPoseNumJoints = numJoints;
	qrayPoseTime = gameLocal.time;
	qrayPoseOrigin = re->origin;
	qrayPoseAxis = re->axis;
	qrayPoseVelocity = self->GetPhysics()->GetLinearVelocity();
	qrayPoseValid = true;
}

/*
================
idAF::ApplyQrayPostDeathHit

Shots and blasts against a corpse: pushes the hit part and can progressively sever limbs.
================
*/
void idAF::ApplyQrayPostDeathHit( const idVec3 &hitPos, const idVec3 &dir, float damage, int weaponClass, bool hasQuad ) {
	if ( !qrayActive || qrayFullDismembered || !self ) {
		return;
	}
	if ( !qrayGamePhysics || qrayGamePhysics->version != QRAY_GAME_PHYSICS_API_VERSION ||
		 !qrayGamePhysics->ApplyHitRay ) {
		return;
	}
	idVec3 d = dir;
	if ( d.Normalize() <= 0.0f ) {
		d.Set( 0.0f, 0.0f, 1.0f );
	}
	const float start[3] = { hitPos.x - d.x * 16.0f, hitPos.y - d.y * 16.0f, hitPos.z - d.z * 16.0f };
	const float end[3] = { hitPos.x + d.x * 32.0f, hitPos.y + d.y * 32.0f, hitPos.z + d.z * 32.0f };
	const uint32_t seed = static_cast<uint32_t>( self->entityNumber ) * 747796405u +
						  static_cast<uint32_t>( gameLocal.time ) * 277803737u + 1u;
	qrayLastHitTime = gameLocal.time;
	qrayGameHitRayResult_t res;
	memset( &res, 0, sizeof( res ) );
	qrayGamePhysics->ApplyHitRay( start, end, 4.0f, damage, -1, weaponClass, hasQuad ? 1 : 0, seed,
								  ( qrayAllowDismember && QrayIsDismemberWeaponClass( weaponClass ) ) ? 1 : 0, &res );
	if ( res.retiredCount > 0 ) {
		Game_HideQrayRetiredEntities( res.retiredEnts, res.retiredCount );
	}
}

/*
================
idAF::StartQrayRagdoll

Starts a Jolt ragdoll for the existing entity instead of simulating idPhysics_AF.
The game entity, its number, scripts and rendering ownership stay unchanged.
================
*/
bool idAF::StartQrayRagdoll( int inheritVelocityTime ) {
	(void)inheritVelocityTime;
	if ( !qrayGamePhysics || qrayGamePhysics->version != QRAY_GAME_PHYSICS_API_VERSION ||
		 !qrayGamePhysics->SpawnRagdoll ) {
		return false;
	}
	if ( !IsLoaded() || !self ) {
		return false;
	}
	if ( qrayActive ) {
		return true;
	}
	renderEntity_t *re = self->GetRenderEntity();
	if ( !re || !re->hModel ) {
		return false;
	}
	// Doom 3 burnaway/death shader must not leak into the Jolt ragdoll/chunk owner state.
	re->noShadow = self->spawnArgs.GetBool( "noshadows" );
	re->shaderParms[ SHADERPARM_TIME_OF_DEATH ] = 0.0f;
	const char *modelName = re->hModel->Name();
	if ( !modelName || !modelName[0] ) {
		return false;
	}
	idAnimator *anim = self->GetAnimator();
	if ( !anim || anim->NumJoints() <= 0 ) {
		return false;
	}

	self->UpdateModelTransform();
	anim->CreateFrame( gameLocal.time, true );
	int numJoints = 0;
	idJointMat *joints = NULL;
	anim->GetJoints( &numJoints, &joints );
	if ( numJoints <= 0 || !joints ) {
		return false;
	}
	// prefer the last living pose over the scripted death animation frame
	const bool useLivingPose = qrayPoseValid && qrayPoseNumJoints == numJoints;
	const float *poseMats = useLivingPose ? qrayPoseMats.Ptr() : joints[0].ToFloatPtr();

	qrayGameRagdollSpawn_t desc;
	memset( &desc, 0, sizeof( desc ) );
	desc.entnum = self->entityNumber;
	desc.modelPath = modelName;
	const idMat3 &axis = useLivingPose ? qrayPoseAxis : re->axis;
	const idVec3 &origin = useLivingPose ? qrayPoseOrigin : re->origin;
	desc.currEntityMat12[0]  = axis[0][0];
	desc.currEntityMat12[1]  = axis[1][0];
	desc.currEntityMat12[2]  = axis[2][0];
	desc.currEntityMat12[3]  = origin[0];
	desc.currEntityMat12[4]  = axis[0][1];
	desc.currEntityMat12[5]  = axis[1][1];
	desc.currEntityMat12[6]  = axis[2][1];
	desc.currEntityMat12[7]  = origin[1];
	desc.currEntityMat12[8]  = axis[0][2];
	desc.currEntityMat12[9]  = axis[1][2];
	desc.currEntityMat12[10] = axis[2][2];
	desc.currEntityMat12[11] = origin[2];
	memcpy( desc.prevEntityMat12, desc.currEntityMat12, sizeof( desc.prevEntityMat12 ) );
	desc.entityDt = 1.0f / 60.0f;
	if ( useLivingPose && qrayPrevValid && qrayPoseTime > qrayPrevTime ) {
		desc.prevEntityMat12[0]  = qrayPrevAxis[0][0];
		desc.prevEntityMat12[1]  = qrayPrevAxis[1][0];
		desc.prevEntityMat12[2]  = qrayPrevAxis[2][0];
		desc.prevEntityMat12[3]  = qrayPrevOrigin[0];
		desc.prevEntityMat12[4]  = qrayPrevAxis[0][1];
		desc.prevEntityMat12[5]  = qrayPrevAxis[1][1];
		desc.prevEntityMat12[6]  = qrayPrevAxis[2][1];
		desc.prevEntityMat12[7]  = qrayPrevOrigin[1];
		desc.prevEntityMat12[8]  = qrayPrevAxis[0][2];
		desc.prevEntityMat12[9]  = qrayPrevAxis[1][2];
		desc.prevEntityMat12[10] = qrayPrevAxis[2][2];
		desc.prevEntityMat12[11] = qrayPrevOrigin[2];
		desc.entityDt = idMath::ClampFloat( 0.004f, 0.1f, MS2SEC( qrayPoseTime - qrayPrevTime ) );
	} else if ( useLivingPose ) {
		// fallback when only one living sample exists
		desc.prevEntityMat12[3]  = origin[0] - qrayPoseVelocity.x * desc.entityDt;
		desc.prevEntityMat12[7]  = origin[1] - qrayPoseVelocity.y * desc.entityDt;
		desc.prevEntityMat12[11] = origin[2] - qrayPoseVelocity.z * desc.entityDt;
	}

	desc.numJoints = numJoints;
	desc.jointMats12 = poseMats;
	const float rawMass = physicsObj.GetMass();
	const bool isLargeBody = rawMass >= 350.0f || re->bounds.GetRadius() >= 115.0f;
	desc.totalMassKg = isLargeBody ? 150.0f : 75.0f;
	desc.tierHint = isLargeBody ? 2 : 1;
	desc.impulseScale = 1.0f;

	desc.hasImpulse = qrayHasImpulse ? 1 : 0;
	desc.isExplosion = qrayIsExplosion ? 1 : 0;
	desc.isDirectHit = qrayIsDirectHit ? 1 : 0;
	desc.damage = qrayImpulseDamage;
	desc.allowGib = qrayAllowGib ? 1 : 0;
	desc.allowDismember = qrayAllowDismember ? 1 : 0;
	desc.allowWallPin = 0;	// no nail/pin weapons in Doom 3
	desc.disablePostDeathDismember = qrayAllowDismember ? 0 : 1;
	desc.severCount = ( qrayScenario == QRAY_KILL_PARTIAL ) ? qraySeverCount : 0;
	desc.severLimb = ( desc.severCount > 0 ) ? 1 : 0;
	desc.dismemberZone = qrayDismemberZone;
	desc.weaponClass = qrayWeaponClass;
	desc.hasQuad = qrayHasQuad ? 1 : 0;
	desc.cutSeed = static_cast<uint32_t>( self->entityNumber ) * 747796405u +
				   static_cast<uint32_t>( gameLocal.time ) * 277803737u + 1u;
	desc.skinName = re->customSkin ? re->customSkin->GetName() : NULL;
	desc.customShaderName = re->customShader ? re->customShader->GetName() : NULL;
	desc.ownerOrigin[0] = re->origin.x;
	desc.ownerOrigin[1] = re->origin.y;
	desc.ownerOrigin[2] = re->origin.z;
	for ( int r = 0; r < 3; r++ ) {
		desc.ownerAxis[r * 3 + 0] = re->axis[r][0];
		desc.ownerAxis[r * 3 + 1] = re->axis[r][1];
		desc.ownerAxis[r * 3 + 2] = re->axis[r][2];
	}
	for ( int i = 0; i < MAX_ENTITY_SHADER_PARMS && i < 12; i++ ) {
		desc.ownerShaderParms[i] = re->shaderParms[i];
	}
	desc.ownerTimeGroup = re->timeGroup;
	desc.ownerAllowSurfaceInViewID = re->allowSurfaceInViewID;
	desc.ownerSuppressSurfaceInViewID = re->suppressSurfaceInViewID;
	desc.ownerWeaponDepthHack = re->weaponDepthHack ? 1 : 0;
	if ( qrayHasImpulse ) {
		idVec3 center = qrayHasHitPoint ? qrayHitPoint : ( origin + re->bounds.GetCenter() * axis );
		desc.hitPosQu[0] = center.x;
		desc.hitPosQu[1] = center.y;
		desc.hitPosQu[2] = center.z;
		idVec3 dir = qrayImpulseDir;
		if ( dir.Normalize() <= 0.0f ) {
			dir.Set( 0.0f, 0.0f, 1.0f );
		}
		desc.hitDir[0] = dir.x;
		desc.hitDir[1] = dir.y;
		desc.hitDir[2] = dir.z;
	}

	bool spawned = false;
	bool fullDismember = false;
	if ( qrayScenario == QRAY_KILL_FULL && qrayGamePhysics->SpawnDismemberedChunks ) {
		spawned = qrayGamePhysics->SpawnDismemberedChunks( &desc ) > 0;
		fullDismember = spawned;
		if ( !spawned ) {
			// If full slicing fails, fall back to an intact ragdoll instead of losing the body.
			desc.severCount = 0;
			desc.severLimb = 0;
		}
	}
	if ( !spawned ) {
		spawned = qrayGamePhysics->SpawnRagdoll( &desc ) != 0;
		fullDismember = false;
	}
	if ( !spawned ) {
		return false;
	}

	anim->ClearAllAnims( gameLocal.time, 0 );
	anim->ClearAllJoints();
	physicsObj.PutToRest();
	physicsObj.DisableClip();
	physicsObj.UnlinkClip();
	if ( self ) {
		self->BecomeInactive( TH_PHYSICS );
		if ( self->IsType( idAnimatedEntity::Type ) ) {
			static_cast<idAnimatedEntity *>( self )->ClearQrayCorpseOverlays();
		}
	}

	qrayActive = true;
	qrayFullDismembered = fullDismember;
	qrayEntnum = self->entityNumber;
	isActive = true;
	if ( fullDismember ) {
		// The original entity is replaced visually by the Jolt chunks; keep the entity
		// alive (only hidden from rendering), never schedule Doom 3's standard gib removal.
		self->Hide();
	}
	return true;
}

/*
================
idAF::IsQrayRagdollAlive

Returns false once Jolt has retired/converted the ragdoll slot (for example
when a crush converts it into chunks), so callers can hide stale body/head
render entities instead of freezing them at the pre-death pose.
================
*/
bool idAF::IsQrayRagdollAlive( void ) const {
	if ( !qrayActive || qrayFullDismembered ) {
		return false;
	}
	if ( !qrayGamePhysics || qrayGamePhysics->version != QRAY_GAME_PHYSICS_API_VERSION ||
		 !qrayGamePhysics->IsRagdollActive ) {
		return true;
	}
	return qrayGamePhysics->IsRagdollActive( qrayEntnum ) != 0;
}

/*
================
idAF::CaptureQrayHeadOffset

Records the head entity's rigid offset relative to head_joint while still bound so
UpdateQrayAttachedHead cancels out the joint's bind rotation (e.g. Shoulders' Maya axes)
instead of tilting the head into the chest on ragdoll entry.
================
*/
void idAF::CaptureQrayHeadOffset( idEntity *bodyEnt, idEntity *headEnt, const char *jointName ) {
	idEntity *owner = bodyEnt ? bodyEnt : self;
	if ( !headEnt || !jointName || !jointName[0] || !owner ) {
		return;
	}
	if ( headEnt->GetBindMaster() == owner ) {
		idPhysics *headPhys = headEnt->GetPhysics();
		if ( headPhys && headPhys->IsType( idPhysics_Static::Type ) ) {
			const idPhysics_Static *staticPhys = static_cast<const idPhysics_Static *>( headPhys );
			if ( staticPhys->HasMaster() ) {
				qrayHeadLocalOrigin = staticPhys->GetLocalOrigin();
				qrayHeadLocalAxis = staticPhys->GetLocalAxis();
				qrayHeadOffsetValid = true;
				return;
			}
		}
	}
	if ( qrayActive ) {
		// Animator was already cleared in StartQrayRagdoll(); never derive an offset from wiped joints.
		return;
	}
	idAnimator *anim = owner->GetAnimator() ? owner->GetAnimator() : animator;
	if ( !anim ) {
		return;
	}
	const jointHandle_t joint = anim->GetJointHandle( jointName );
	if ( joint == INVALID_JOINT ) {
		return;
	}
	idVec3 jointLocalOrigin;
	idMat3 jointLocalAxis;
	if ( !anim->GetJointTransform( joint, gameLocal.time, jointLocalOrigin, jointLocalAxis ) ) {
		return;
	}
	const renderEntity_t *re = owner->GetRenderEntity();
	if ( !re ) {
		return;
	}
	const idVec3 jointWorldOrigin = re->origin + jointLocalOrigin * re->axis;
	const idMat3 jointWorldAxis = jointLocalAxis * re->axis;
	const idMat3 invJointAxis = jointWorldAxis.Transpose();
	const idVec3 headWorldOrigin = headEnt->GetPhysics()->GetOrigin();
	const idMat3 headWorldAxis = headEnt->GetPhysics()->GetAxis();
	qrayHeadLocalOrigin = ( headWorldOrigin - jointWorldOrigin ) * invJointAxis;
	qrayHeadLocalAxis = headWorldAxis * invJointAxis;
	qrayHeadOffsetValid = true;
}

/*
================
idAF::UpdateQrayAttachedHead

Drives a separate attached head model (human/zombie heads are not part of the body mesh)
from the matching Jolt ragdoll bone instead of the frozen pre-death animator pose.
================
*/
void idAF::UpdateQrayAttachedHead( idEntity *headEnt, const char *jointName ) {
	if ( !qrayActive || qrayFullDismembered || !headEnt || !jointName || !jointName[0] || !self ) {
		return;
	}
	if ( !qrayGamePhysics || qrayGamePhysics->version != QRAY_GAME_PHYSICS_API_VERSION ||
		 !qrayGamePhysics->GetRagdollBoneTransform ) {
		return;
	}
	if ( qrayGamePhysics->IsRagdollPartSevered &&
		 qrayGamePhysics->IsRagdollPartSevered( self->entityNumber, jointName ) ) {
		headEnt->Hide();
		return;
	}
	float mat12[12];
	if ( !qrayGamePhysics->GetRagdollBoneTransform( self->entityNumber, jointName, mat12 ) ) {
		// Never leave an attached head frozen in mid-air if its ragdoll part is missing/severed.
		headEnt->Hide();
		return;
	}
	if ( !qrayHeadOffsetValid && headEnt->GetBindMaster() == self ) {
		CaptureQrayHeadOffset( self, headEnt, jointName );
	}
	if ( headEnt->GetBindMaster() ) {
		headEnt->Unbind();
	}
	idVec3 jointOrigin( mat12[3], mat12[7], mat12[11] );
	idMat3 jointAxis;
	jointAxis[0][0] = mat12[0];  jointAxis[1][0] = mat12[1];  jointAxis[2][0] = mat12[2];
	jointAxis[0][1] = mat12[4];  jointAxis[1][1] = mat12[5];  jointAxis[2][1] = mat12[6];
	jointAxis[0][2] = mat12[8];  jointAxis[1][2] = mat12[9];  jointAxis[2][2] = mat12[10];
	if ( qrayHeadOffsetValid ) {
		headEnt->SetOrigin( jointOrigin + qrayHeadLocalOrigin * jointAxis );
		headEnt->SetAxis( qrayHeadLocalAxis * jointAxis );
	} else {
		headEnt->SetOrigin( jointOrigin );
		headEnt->SetAxis( jointAxis );
	}
}

/*
================
idAF::StopQrayRagdoll
================
*/
void idAF::StopQrayRagdoll( void ) {
	if ( !qrayActive ) {
		return;
	}
	if ( qrayGamePhysics && qrayGamePhysics->RetireRagdoll && qrayEntnum >= 0 ) {
		qrayGamePhysics->RetireRagdoll( qrayEntnum );
	}
	qrayActive = false;
	qrayFullDismembered = false;
	qrayEntnum = -1;
	qrayPoseValid = false;
	qrayPrevValid = false;
}

/*
================
idAF::Stop
================
*/
void idAF::Stop( void ) {
	if ( qrayActive ) {
		StopQrayRagdoll();
		physicsObj.UnlinkClip();
		isActive = false;
		return;
	}
	// disable the articulated figure for collision detection
	physicsObj.UnlinkClip();
	isActive = false;
}

/*
================
idAF::Rest
================
*/
void idAF::Rest( void ) {
	if ( qrayActive ) {
		return;
	}
	physicsObj.PutToRest();
}

/*
================
idAF::SetConstraintPosition

  Only moves constraints that bind the entity to another entity.
================
*/
void idAF::SetConstraintPosition( const char *name, const idVec3 &pos ) {
	idAFConstraint *constraint;

	constraint = GetPhysics()->GetConstraint( name );

	if ( !constraint ) {
		gameLocal.Warning( "can't find a constraint with the name '%s'", name );
		return;
	}

	if ( constraint->GetBody2() != NULL ) {
		gameLocal.Warning( "constraint '%s' does not bind to another entity", name );
		return;
	}

	switch( constraint->GetType() ) {
		case CONSTRAINT_BALLANDSOCKETJOINT: {
			idAFConstraint_BallAndSocketJoint *bs = static_cast<idAFConstraint_BallAndSocketJoint *>(constraint);
			bs->Translate( pos - bs->GetAnchor() );
			break;
		}
		case CONSTRAINT_UNIVERSALJOINT: {
			idAFConstraint_UniversalJoint *uj = static_cast<idAFConstraint_UniversalJoint *>(constraint);
			uj->Translate( pos - uj->GetAnchor() );
			break;
		}
		case CONSTRAINT_HINGE: {
			idAFConstraint_Hinge *hinge = static_cast<idAFConstraint_Hinge *>(constraint);
			hinge->Translate( pos - hinge->GetAnchor() );
			break;
		}
		default: {
			gameLocal.Warning( "cannot set the constraint position for '%s'", name );
			break;
		}
	}
}

/*
================
idAF::SaveState
================
*/
void idAF::SaveState( idDict &args ) const {
	int i;
	idAFBody *body;
	idStr key, value;

	for ( i = 0; i < jointMods.Num(); i++ ) {
		body = physicsObj.GetBody( jointMods[i].bodyId );

		key = "body " + body->GetName();
		value = body->GetWorldOrigin().ToString( 8 );
		value += " ";
		value += body->GetWorldAxis().ToAngles().ToString( 8 );
		args.Set( key, value );
	}
}

/*
================
idAF::LoadState
================
*/
void idAF::LoadState( const idDict &args ) {
	const idKeyValue *kv;
	idStr name;
	idAFBody *body;
	idVec3 origin;
	idAngles angles;

	kv = args.MatchPrefix( "body ", NULL );
	while ( kv ) {

		name = kv->GetKey();
		name.Strip( "body " );
		body = physicsObj.GetBody( name );
		if ( body ) {
			sscanf( kv->GetValue(), "%f %f %f %f %f %f", &origin.x, &origin.y, &origin.z, &angles.pitch, &angles.yaw, &angles.roll );
			body->SetWorldOrigin( origin );
			body->SetWorldAxis( angles.ToMat3() );
		} else {
			gameLocal.Warning("Unknown body part %s in articulated figure %s", name.c_str(), this->name.c_str());
		}

		kv = args.MatchPrefix( "body ", kv );
	}

	physicsObj.UpdateClipModels();
}

/*
================
idAF::AddBindConstraints
================
*/
void idAF::AddBindConstraints( void ) {
	const idKeyValue *kv;
	idStr name;
	idAFBody *body;
	idLexer lexer;
	idToken type, bodyName, jointName;
	idVec3 origin, renderOrigin;
	idMat3 axis, renderAxis;

	if ( !IsLoaded() ) {
		return;
	}

	const idDict &args = self->spawnArgs;

	// get the render position
	origin = physicsObj.GetOrigin( 0 );
	axis = physicsObj.GetAxis( 0 );
	renderAxis = baseAxis.Transpose() * axis;
	renderOrigin = origin - baseOrigin * renderAxis;

	// parse all the bind constraints
	for ( kv = args.MatchPrefix( "bindConstraint ", NULL ); kv; kv = args.MatchPrefix( "bindConstraint ", kv ) ) {
		name = kv->GetKey();
		name.Strip( "bindConstraint " );

		lexer.LoadMemory( kv->GetValue(), kv->GetValue().Length(), kv->GetKey() );
		lexer.ReadToken( &type );

		lexer.ReadToken( &bodyName );
		body = physicsObj.GetBody( bodyName );
		if ( !body ) {
			gameLocal.Warning( "idAF::AddBindConstraints: body '%s' not found on entity '%s'", bodyName.c_str(), self->name.c_str() );
			lexer.FreeSource();
			continue;
		}

		if ( type.Icmp( "fixed" ) == 0 ) {
			idAFConstraint_Fixed *c;

			c = new idAFConstraint_Fixed( name, body, NULL );
			physicsObj.AddConstraint( c );
		}
		else if ( type.Icmp( "ballAndSocket" ) == 0 ) {
			idAFConstraint_BallAndSocketJoint *c;

			c = new idAFConstraint_BallAndSocketJoint( name, body, NULL );
			physicsObj.AddConstraint( c );
			lexer.ReadToken( &jointName );

			jointHandle_t joint = animator->GetJointHandle( jointName );
			if ( joint == INVALID_JOINT ) {
				gameLocal.Warning( "idAF::AddBindConstraints: joint '%s' not found", jointName.c_str() );
			}

			animator->GetJointTransform( joint, gameLocal.time, origin, axis );
			c->SetAnchor( renderOrigin + origin * renderAxis );
		}
		else if ( type.Icmp( "universal" ) == 0 ) {
			idAFConstraint_UniversalJoint *c;

			c = new idAFConstraint_UniversalJoint( name, body, NULL );
			physicsObj.AddConstraint( c );
			lexer.ReadToken( &jointName );

			jointHandle_t joint = animator->GetJointHandle( jointName );
			if ( joint == INVALID_JOINT ) {
				gameLocal.Warning( "idAF::AddBindConstraints: joint '%s' not found", jointName.c_str() );
			}
			animator->GetJointTransform( joint, gameLocal.time, origin, axis );
			c->SetAnchor( renderOrigin + origin * renderAxis );
			c->SetShafts( idVec3( 0, 0, 1 ), idVec3( 0, 0, -1 ) );
		}
		else {
			gameLocal.Warning( "idAF::AddBindConstraints: unknown constraint type '%s' on entity '%s'", type.c_str(), self->name.c_str() );
		}

		lexer.FreeSource();
	}

	hasBindConstraints = true;
}

/*
================
idAF::RemoveBindConstraints
================
*/
void idAF::RemoveBindConstraints( void ) {
	const idKeyValue *kv;

	if ( !IsLoaded() ) {
		return;
	}

	const idDict &args = self->spawnArgs;
	idStr name;

	kv = args.MatchPrefix( "bindConstraint ", NULL );
	while ( kv ) {
		name = kv->GetKey();
		name.Strip( "bindConstraint " );

		if ( physicsObj.GetConstraint( name ) ) {
			physicsObj.DeleteConstraint( name );
		}

		kv = args.MatchPrefix( "bindConstraint ", kv );
	}

	hasBindConstraints = false;
}

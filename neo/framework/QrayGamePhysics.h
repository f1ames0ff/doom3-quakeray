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

===========================================================================
*/

#ifndef __QRAY_GAME_PHYSICS_H__
#define __QRAY_GAME_PHYSICS_H__

#include <stdint.h>

/*
===============================================================================

	Engine-side QuakeRay Jolt physics bridge imported by the game module.

===============================================================================
*/

const int QRAY_GAME_PHYSICS_API_VERSION = 8;

const int QRAY_MAX_RETIRED_ENTS = 16;
const int QRAY_MAX_SEVER_POS = 16;

enum {
	QRAY_KILL_RAGDOLL = 0,		// intact Jolt ragdoll
	QRAY_KILL_PARTIAL = 1,		// ragdoll with severCount limbs cut at spawn
	QRAY_KILL_FULL = 2			// full dismemberment into Jolt chunks
};

enum {
	QRAY_WPN_UNKNOWN = 0,
	QRAY_WPN_BULLET = 1,
	QRAY_WPN_SHOTGUN = 2,
	QRAY_WPN_MELEE = 3,
	QRAY_WPN_EXPLOSIVE = 4,		// Rocket: dismemberment allowed
	QRAY_WPN_FULL = 5,			// BFG: severs every limb
	QRAY_WPN_PLASMA = 6,
	QRAY_WPN_SHOTGUN_DOUBLE = 7, // RoE Super Shotgun: severs 2-3 limbs
	QRAY_WPN_MACHINEGUN = 8,
	QRAY_WPN_CHAINGUN = 9,
	QRAY_WPN_GRENADE = 10
};

static inline int QrayIsDismemberWeaponClass( int weaponClass ) {
	return weaponClass == QRAY_WPN_SHOTGUN ||
		   weaponClass == QRAY_WPN_SHOTGUN_DOUBLE ||
		   weaponClass == QRAY_WPN_PLASMA ||
		   weaponClass == QRAY_WPN_EXPLOSIVE ||
		   weaponClass == QRAY_WPN_GRENADE ||
		   weaponClass == QRAY_WPN_FULL;
}

static inline float QrayDefaultWeaponImpulseScale( int weaponClass ) {
	switch ( weaponClass ) {
	case QRAY_WPN_BULLET:
		return 0.45f;
	case QRAY_WPN_MACHINEGUN:
		return 0.45f;
	case QRAY_WPN_CHAINGUN:
		return 0.50f;
	case QRAY_WPN_SHOTGUN:
		return 0.50f;
	case QRAY_WPN_SHOTGUN_DOUBLE:
		return 0.65f;
	case QRAY_WPN_PLASMA:
		return 0.65f;
	case QRAY_WPN_MELEE:
		return 0.55f;
	case QRAY_WPN_GRENADE:
		return 0.65f;
	case QRAY_WPN_EXPLOSIVE:
		return 0.75f;
	case QRAY_WPN_FULL:
		return 0.90f;
	default:
		return 0.55f;
	}
}

typedef struct qrayGameRagdollSpawn_s {
	int				entnum;
	const char *	modelPath;			// Doom 3 MD5 model path
	float			currEntityMat12[12]; // row-major 3x4 model -> world (Doom 3 units)
	float			prevEntityMat12[12]; // previous frame transform for velocity inheritance
	int				numJoints;
	const float *	jointMats12;		// [numJoints * 12] current model-space pose matrices
	float			entityDt;
	float			totalMassKg;
	float			impulseScale;
	int				hasImpulse;
	int				isExplosion;
	int				isDirectHit;
	int				allowGib;
	int				allowDismember;
	int				allowWallPin;
	int				disablePostDeathDismember;
	int				severLimb;
	int				dismemberZone;
	int				severCount;			// number of limbs to cut at spawn (0 = intact)
	int				weaponClass;
	int				hasQuad;
	float			damage;
	float			hitPosQu[3];
	float			hitDir[3];
	uint32_t		cutSeed;
	int				tierHint;
	const char *	skinName;			// optional custom skin decl name (for chunk material remap)
	const char *	customShaderName;	// optional custom shader decl name (for chunk material remap)
	float			ownerOrigin[3];		// render entity state snapshot for hidden/full-dismember chunks
	float			ownerAxis[9];		// row-major idMat3 axes
	float			ownerShaderParms[12]; // MAX_ENTITY_SHADER_PARMS
	int				ownerTimeGroup;
	int				ownerAllowSurfaceInViewID;
	int				ownerSuppressSurfaceInViewID;
	int				ownerWeaponDepthHack;
} qrayGameRagdollSpawn_t;

typedef struct qrayGameKillContext_s {
	int				entnum;
	const char *	modelPath;
	float			damage;
	float			healthAfter;
	float			totalMassKg;
	float			modelRadiusQu;
	int				monsterAllowsGib;
	int				damageAllowsGib;
	int				isExplosion;
	int				hasQuad;
	int				weaponClass;
	float			gibHealth;		// per-monster gib threshold (negative health); 0 = default
} qrayGameKillContext_t;

typedef struct qrayGameKillDecision_s {
	int				scenario;	// QRAY_KILL_*
	int				severCount;	// limbs to sever for partial / all limbs for full
} qrayGameKillDecision_t;

// Moving brush model (door, lift, platform) mirrored into Jolt as a kinematic body.
typedef struct qrayGameBrush_s {
	uint64_t		key;				// stable key (entity number based)
	const float *	verticesXyz;		// model-local vertices, Doom 3 units
	int				numVertices;
	const uint32_t *indices;
	int				numIndices;
	float			origin[3];
	float			anglesDeg[3];		// pitch, yaw, roll
} qrayGameBrush_t;

typedef struct qrayGameHitRayResult_s {
	int				hitEntnum;
	int				severed;
	float			hitPosQu[3];
	int				retiredCount;
	int				retiredEnts[QRAY_MAX_RETIRED_ENTS];
} qrayGameHitRayResult_t;

typedef struct qrayGameExplosionResult_s {
	int				retiredCount;
	int				retiredEnts[QRAY_MAX_RETIRED_ENTS];
	int				severCount;
	float			severPosQu[QRAY_MAX_SEVER_POS][3];
} qrayGameExplosionResult_t;

typedef struct qrayGameLiquidBox_s {
	float			minsQu[3];
	float			maxsQu[3];
} qrayGameLiquidBox_t;

typedef struct qrayGamePhysics_s {
	int		version;

	int		(*SpawnRagdoll)( const qrayGameRagdollSpawn_t *desc );
	int		(*SpawnDismemberedChunks)( const qrayGameRagdollSpawn_t *desc );
	void	(*RetireRagdoll)( int entnum );
	int		(*IsRagdollActive)( int entnum );
	int		(*ResolveKill)( const qrayGameKillContext_t *ctx, qrayGameKillDecision_t *out );
	int		(*GetRagdollBoneTransform)( int entnum, const char *boneName, float outMat12[12] );
	int		(*ApplyExplosion)( const float posQu[3], float radiusQu, float damage, int weaponClass,
							   int hasQuad, int allowDismember, qrayGameExplosionResult_t *out );
	int		(*ApplyHitRay)( const float startQu[3], const float endQu[3], float radiusQu, float damage,
							int ignoreEntnum, int weaponClass, int hasQuad, uint32_t cutSeed,
							int allowDismember, qrayGameHitRayResult_t *out );
	void	(*SyncKinematicBrushes)( const qrayGameBrush_t *brushes, int count, float dt );
	int		(*HasActiveBodies)( void );
	int		(*HasKinematicBrush)( uint64_t key );
	void	(*WakeRagdollsInBox)( const float minsQu[3], const float maxsQu[3] );
	int		(*PopCrushedRagdoll)( int *outEntnum, float outPosQu[3] );
	int		(*IsRagdollPartSevered)( int entnum, const char *boneName );
	int		(*IsDeathAnimName)( const char *animName );
	void	(*SyncLiquidVolumes)( const qrayGameLiquidBox_t *boxes, int count );
	void	(*ClearDynamic)( void );
	int		(*SaveState)( uint8_t **outData, int *outSize );
	void	(*FreeSavedState)( uint8_t *data );
	int		(*RestoreState)( const uint8_t *data, int size );
} qrayGamePhysics_t;

#endif /* !__QRAY_GAME_PHYSICS_H__ */

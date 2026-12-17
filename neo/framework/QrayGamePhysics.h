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

const int QRAY_GAME_PHYSICS_API_VERSION = 5;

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
	QRAY_WPN_EXPLOSIVE = 4,
	QRAY_WPN_FULL = 5			// BFG / SoulCube / lightning: severs every limb
};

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
} qrayGameKillContext_t;

typedef struct qrayGameKillDecision_s {
	int				scenario;	// QRAY_KILL_*
	int				severCount;	// limbs to sever for partial / all limbs for full
} qrayGameKillDecision_t;

typedef struct qrayGamePhysics_s {
	int		version;

	int		(*SpawnRagdoll)( const qrayGameRagdollSpawn_t *desc );
	int		(*SpawnDismemberedChunks)( const qrayGameRagdollSpawn_t *desc );
	void	(*RetireRagdoll)( int entnum );
	int		(*IsRagdollActive)( int entnum );
	int		(*ResolveKill)( const qrayGameKillContext_t *ctx, qrayGameKillDecision_t *out );
	int		(*GetRagdollBoneTransform)( int entnum, const char *boneName, float outMat12[12] );
	void	(*ApplyExplosion)( const float posQu[3], float radiusQu, float damage, int allowDismember );
	int		(*ApplyHitRay)( const float startQu[3], const float endQu[3], float radiusQu, float damage,
							int ignoreEntnum, int weaponClass, int hasQuad, uint32_t cutSeed, int allowDismember );
} qrayGamePhysics_t;

#endif /* !__QRAY_GAME_PHYSICS_H__ */

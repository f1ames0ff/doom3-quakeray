#include "sys/platform.h"

#include <cmath>
#include <cstring>

#include "renderer/qray/D3RenderInterpCore.h"

#include "framework/Common.h"
#include "framework/Session.h"
#include "framework/UsercmdGen.h"
#include "renderer/RenderInterpolation.h"
#include "renderer/RenderWorld_local.h"
#include "renderer/tr_local.h"

namespace {

int g_currentGameTic = 0;
int g_renderSceneCallIndex = 0;
bool g_activeForCurrentView = false;
idRenderWorldLocal *g_activeViewWorld = nullptr;

inline void Vec3ToArr( const idVec3 &v, float out[3] ) {
	out[0] = v.x;
	out[1] = v.y;
	out[2] = v.z;
}

inline idVec3 ArrToVec3( const float a[3] ) {
	return idVec3( a[0], a[1], a[2] );
}

inline void Mat3ToArr( const idMat3 &m, float out[9] ) {
	out[0] = m[0][0]; out[1] = m[0][1]; out[2] = m[0][2];
	out[3] = m[1][0]; out[4] = m[1][1]; out[5] = m[1][2];
	out[6] = m[2][0]; out[7] = m[2][1]; out[8] = m[2][2];
}

inline idMat3 ArrToMat3( const float a[9] ) {
	idMat3 m;
	m[0][0] = a[0]; m[0][1] = a[1]; m[0][2] = a[2];
	m[1][0] = a[3]; m[1][1] = a[4]; m[1][2] = a[5];
	m[2][0] = a[6]; m[2][1] = a[7]; m[2][2] = a[8];
	return m;
}

inline idVec3 LerpIdVec3( const idVec3 &a, const idVec3 &b, float t ) {
	return a + ( b - a ) * t;
}

inline bool LightPosesEqual( const idRenderLightLocal::InterpLightPose &a,
							 const idRenderLightLocal::InterpLightPose &b ) {
	return a.pointLight == b.pointLight &&
		   a.parallel == b.parallel &&
		   a.origin == b.origin &&
		   a.axis == b.axis &&
		   a.lightRadius == b.lightRadius &&
		   a.lightCenter == b.lightCenter &&
		   a.target == b.target &&
		   a.right == b.right &&
		   a.up == b.up &&
		   a.start == b.start &&
		   a.end == b.end;
}

inline idRenderLightLocal::InterpLightPose CaptureLightPose( const renderLight_t &parms ) {
	idRenderLightLocal::InterpLightPose p;
	p.origin = parms.origin;
	p.lightRadius = parms.lightRadius;
	p.lightCenter = parms.lightCenter;
	p.target = parms.target;
	p.right = parms.right;
	p.up = parms.up;
	p.start = parms.start;
	p.end = parms.end;
	p.axis = parms.axis;
	p.pointLight = parms.pointLight;
	p.parallel = parms.parallel;
	return p;
}

inline void ApplyLightPoseToParms( const idRenderLightLocal::InterpLightPose &p, renderLight_t &parms ) {
	parms.origin = p.origin;
	parms.lightRadius = p.lightRadius;
	parms.lightCenter = p.lightCenter;
	parms.target = p.target;
	parms.right = p.right;
	parms.up = p.up;
	parms.start = p.start;
	parms.end = p.end;
	parms.axis = p.axis;
}

void RestoreEntityToCurr( idRenderEntityLocal *def ) {
	if ( !def || !def->interpApplied ) {
		return;
	}
	def->parms.origin = def->interpCurrOrigin;
	def->parms.axis = def->interpCurrAxis;
	R_AxisToModelMatrix( def->parms.axis, def->parms.origin, def->modelMatrix );
	def->interpApplied = false;
}

void RestoreLightToCurr( idRenderLightLocal *ld ) {
	if ( !ld || !ld->interpApplied ) {
		return;
	}
	ApplyLightPoseToParms( ld->interpCurr, ld->parms );
	R_DeriveLightData( ld );
	ld->interpApplied = false;
}

void ShiftWorldForNewTic( idRenderWorldLocal *rw, int nextGameTic ) {
	if ( !rw ) {
		return;
	}
	R_InterpRestoreWorld( rw );

	const int prevTic = g_currentGameTic;
	const bool contiguousTic = ( prevTic > 0 && ( nextGameTic - prevTic ) == 1 );

	idRenderWorldLocal::InterpTicCameraState &ticCam = rw->interpTicCam;
	if ( ticCam.valid && ticCam.currTic == prevTic && contiguousTic ) {
		ticCam.prevOrg = ticCam.currOrg;
		ticCam.prevAxis = ticCam.currAxis;
		ticCam.prevFovX = ticCam.currFovX;
		ticCam.prevFovY = ticCam.currFovY;
		ticCam.prevTimeMs = ticCam.currTimeMs;
		ticCam.prevTic = prevTic;
		ticCam.hasPrev = true;
	} else {
		ticCam.prevTic = -1;
		ticCam.hasPrev = false;
	}

	for ( int i = 0; i < rw->entityDefs.Num(); ++i ) {
		idRenderEntityLocal *def = rw->entityDefs[i];
		if ( !def ) {
			continue;
		}
		if ( def->interpPoseValid ) {
			def->interpPrevOrigin = def->interpCurrOrigin;
			def->interpPrevAxis = def->interpCurrAxis;
			const bool wasAtPrev = ( def->interpCurrTic == prevTic || def->interpCurrTic >= 0 );
			if ( contiguousTic && wasAtPrev ) {
				def->interpPrevTic = prevTic;
				def->interpCurrTic = nextGameTic;
				def->interpHasPrev = true;
			} else {
				def->interpPrevTic = -1;
				def->interpCurrTic = nextGameTic;
				def->interpHasPrev = false;
			}
		}
		if ( contiguousTic && def->interpJointsTic == prevTic && def->interpCurrJoints.Num() > 0 ) {
			const int numJoints = def->interpCurrJoints.Num();
			def->interpPrevJoints.SetNum( numJoints, false );
			std::memcpy( def->interpPrevJoints.Ptr(), def->interpCurrJoints.Ptr(),
						 static_cast<size_t>( numJoints ) * sizeof( idJointMat ) );
			def->interpPrevJointsTic = prevTic;
		} else if ( def->interpJointsTic != nextGameTic ) {
			def->interpPrevJoints.SetNum( 0, false );
			def->interpPrevJointsTic = -1;
		}
		def->interpJointsDiffer = false;
	}

	for ( int i = 0; i < rw->lightDefs.Num(); ++i ) {
		idRenderLightLocal *ld = rw->lightDefs[i];
		if ( !ld ) {
			continue;
		}
		if ( ld->interpPoseValid ) {
			ld->interpPrev = ld->interpCurr;
			const bool wasAtPrev = ( ld->interpCurrTic == prevTic || ld->interpCurrTic >= 0 );
			if ( contiguousTic && wasAtPrev ) {
				ld->interpPrevTic = prevTic;
				ld->interpCurrTic = nextGameTic;
				ld->interpHasPrev = true;
			} else {
				ld->interpPrevTic = -1;
				ld->interpCurrTic = nextGameTic;
				ld->interpHasPrev = false;
			}
			ld->interpMoved = false;
		}
	}
}

void ApplyWorldPoseInterpolation( idRenderWorldLocal *rw,
								  float alpha,
								  const idRenderWorldLocal::InterpCameraSlot &camSlot,
								  const renderView_t &renderedView,
								  bool lockFpvToCamera ) {
	if ( !rw ) {
		return;
	}

	float prevCamOrg[3]{};
	float currCamOrg[3]{};
	float renCamOrg[3]{};
	float prevCamAxis[9]{};
	float currCamAxis[9]{};
	float renCamAxis[9]{};
	if ( lockFpvToCamera ) {
		Vec3ToArr( camSlot.prevOrg, prevCamOrg );
		Vec3ToArr( camSlot.currOrg, currCamOrg );
		Vec3ToArr( renderedView.vieworg, renCamOrg );
		Mat3ToArr( camSlot.prevAxis, prevCamAxis );
		Mat3ToArr( camSlot.currAxis, currCamAxis );
		Mat3ToArr( renderedView.viewaxis, renCamAxis );
	}

	const int viewId = renderedView.viewID;

	for ( int i = 0; i < rw->entityDefs.Num(); ++i ) {
		idRenderEntityLocal *def = rw->entityDefs[i];
		if ( !def || !def->interpPoseValid ) {
			continue;
		}
		if ( def->parms.hModel && def->parms.hModel->IsStaticWorldModel() ) {
			continue;
		}

		const bool isFpvEntity = def->parms.weaponDepthHack ||
								 ( viewId > 0 && def->parms.allowSurfaceInViewID == viewId );
		if ( isFpvEntity && lockFpvToCamera ) {
			float entPrevOrg[3]{}, entCurrOrg[3]{}, outOrg[3]{};
			float entPrevAxis[9]{}, entCurrAxis[9]{}, outAxis[9]{};
			Vec3ToArr( def->interpCurrOrigin, entCurrOrg );
			Mat3ToArr( def->interpCurrAxis, entCurrAxis );

			const bool canInterpFpv = D3CanInterpolateFpvLocalPose(
				camSlot.hasPrev && !com_renderPaused, camSlot.prevTic, camSlot.currTic,
				def->interpHasPrev, def->interpPrevTic, def->interpCurrTic,
				g_currentGameTic );
			if ( canInterpFpv ) {
				Vec3ToArr( def->interpPrevOrigin, entPrevOrg );
				Mat3ToArr( def->interpPrevAxis, entPrevAxis );
				D3InterpolateCameraRelativePose(
					prevCamOrg, prevCamAxis,
					currCamOrg, currCamAxis,
					renCamOrg, renCamAxis,
					entPrevOrg, entPrevAxis,
					entCurrOrg, entCurrAxis,
					alpha, outOrg, outAxis );
			} else {
				D3InterpolateCameraRelativePose(
					currCamOrg, currCamAxis,
					currCamOrg, currCamAxis,
					renCamOrg, renCamAxis,
					entCurrOrg, entCurrAxis,
					entCurrOrg, entCurrAxis,
					1.0f, outOrg, outAxis );
			}

			def->parms.origin = ArrToVec3( outOrg );
			def->parms.axis = ArrToMat3( outAxis );
			R_AxisToModelMatrix( def->parms.axis, def->parms.origin, def->modelMatrix );
			def->interpApplied = true;
			continue;
		}

		if ( D3CanInterpolateTicPair( def->interpHasPrev, def->interpPrevTic,
									  def->interpCurrTic, g_currentGameTic ) &&
			 !com_renderPaused && alpha < 0.9999f &&
			 ( def->interpPrevOrigin != def->interpCurrOrigin ||
			   def->interpPrevAxis != def->interpCurrAxis ) ) {
			float pOrg[3]{}, cOrg[3]{}, oOrg[3]{};
			float pAxis[9]{}, cAxis[9]{}, oAxis[9]{};
			Vec3ToArr( def->interpPrevOrigin, pOrg );
			Vec3ToArr( def->interpCurrOrigin, cOrg );
			Mat3ToArr( def->interpPrevAxis, pAxis );
			Mat3ToArr( def->interpCurrAxis, cAxis );

			D3LerpVec3( pOrg, cOrg, alpha, oOrg );
			D3SlerpMat3( pAxis, cAxis, alpha, oAxis );

			def->parms.origin = ArrToVec3( oOrg );
			def->parms.axis = ArrToMat3( oAxis );
			R_AxisToModelMatrix( def->parms.axis, def->parms.origin, def->modelMatrix );
			def->interpApplied = true;
		}
	}

	for ( int i = 0; i < rw->lightDefs.Num(); ++i ) {
		idRenderLightLocal *ld = rw->lightDefs[i];
		if ( !ld || !ld->interpPoseValid ) {
			continue;
		}

		const bool isFpvLight = ( viewId > 0 && ld->parms.allowLightInViewID == viewId );
		if ( isFpvLight && lockFpvToCamera ) {
			float lPrevOrg[3]{}, lCurrOrg[3]{}, outOrg[3]{};
			float lPrevAxis[9]{}, lCurrAxis[9]{}, outAxis[9]{};
			Vec3ToArr( ld->interpCurr.origin, lCurrOrg );
			Mat3ToArr( ld->interpCurr.axis, lCurrAxis );

			const bool canInterpFpvLight = D3CanInterpolateFpvLocalPose(
				camSlot.hasPrev && !com_renderPaused, camSlot.prevTic, camSlot.currTic,
				ld->interpHasPrev, ld->interpPrevTic, ld->interpCurrTic,
				g_currentGameTic );
			if ( canInterpFpvLight ) {
				Vec3ToArr( ld->interpPrev.origin, lPrevOrg );
				Mat3ToArr( ld->interpPrev.axis, lPrevAxis );
				D3InterpolateCameraRelativePose(
					prevCamOrg, prevCamAxis,
					currCamOrg, currCamAxis,
					renCamOrg, renCamAxis,
					lPrevOrg, lPrevAxis,
					lCurrOrg, lCurrAxis,
					alpha, outOrg, outAxis );
				ld->parms.lightRadius = LerpIdVec3( ld->interpPrev.lightRadius, ld->interpCurr.lightRadius, alpha );
				ld->parms.lightCenter = LerpIdVec3( ld->interpPrev.lightCenter, ld->interpCurr.lightCenter, alpha );
				ld->parms.target = LerpIdVec3( ld->interpPrev.target, ld->interpCurr.target, alpha );
				ld->parms.right = LerpIdVec3( ld->interpPrev.right, ld->interpCurr.right, alpha );
				ld->parms.up = LerpIdVec3( ld->interpPrev.up, ld->interpCurr.up, alpha );
				ld->parms.start = LerpIdVec3( ld->interpPrev.start, ld->interpCurr.start, alpha );
				ld->parms.end = LerpIdVec3( ld->interpPrev.end, ld->interpCurr.end, alpha );
			} else {
				D3InterpolateCameraRelativePose(
					currCamOrg, currCamAxis,
					currCamOrg, currCamAxis,
					renCamOrg, renCamAxis,
					lCurrOrg, lCurrAxis,
					lCurrOrg, lCurrAxis,
					1.0f, outOrg, outAxis );
			}

			ld->parms.origin = ArrToVec3( outOrg );
			ld->parms.axis = ArrToMat3( outAxis );
			R_DeriveLightData( ld );
			ld->interpApplied = true;
			continue;
		}

		if ( D3CanInterpolateTicPair( ld->interpHasPrev, ld->interpPrevTic,
									  ld->interpCurrTic, g_currentGameTic ) &&
			 !com_renderPaused && ld->interpMoved && alpha < 0.9999f ) {
			float pAxis[9]{}, cAxis[9]{}, oAxis[9]{};
			Mat3ToArr( ld->interpPrev.axis, pAxis );
			Mat3ToArr( ld->interpCurr.axis, cAxis );
			D3SlerpMat3( pAxis, cAxis, alpha, oAxis );

			ld->parms.origin = LerpIdVec3( ld->interpPrev.origin, ld->interpCurr.origin, alpha );
			ld->parms.axis = ArrToMat3( oAxis );
			ld->parms.lightRadius = LerpIdVec3( ld->interpPrev.lightRadius, ld->interpCurr.lightRadius, alpha );
			ld->parms.lightCenter = LerpIdVec3( ld->interpPrev.lightCenter, ld->interpCurr.lightCenter, alpha );
			ld->parms.target = LerpIdVec3( ld->interpPrev.target, ld->interpCurr.target, alpha );
			ld->parms.right = LerpIdVec3( ld->interpPrev.right, ld->interpCurr.right, alpha );
			ld->parms.up = LerpIdVec3( ld->interpPrev.up, ld->interpCurr.up, alpha );
			ld->parms.start = LerpIdVec3( ld->interpPrev.start, ld->interpCurr.start, alpha );
			ld->parms.end = LerpIdVec3( ld->interpPrev.end, ld->interpCurr.end, alpha );
			R_DeriveLightData( ld );
			ld->interpApplied = true;
		}
	}
}

} // namespace

void R_InterpBeginGameTic( int nextGameTic ) {
	for ( int i = 0; i < tr.worlds.Num(); ++i ) {
		ShiftWorldForNewTic( tr.worlds[i], nextGameTic );
	}
	g_currentGameTic = nextGameTic;
}

void R_InterpEndGameTic( int gameTic, bool isIntermediateTic ) {
	g_currentGameTic = gameTic;
	g_renderSceneCallIndex = 0;

	for ( int w = 0; w < tr.worlds.Num(); ++w ) {
		idRenderWorldLocal *rw = tr.worlds[w];
		if ( !rw ) {
			continue;
		}
		for ( int i = 0; i < rw->entityDefs.Num(); ++i ) {
			idRenderEntityLocal *def = rw->entityDefs[i];
			if ( !def || def->entityRefs == nullptr || !def->parms.hModel ) {
				continue;
			}
			if ( def->parms.hModel->IsDynamicModel() != DM_CACHED ||
				 def->parms.joints == nullptr ||
				 def->parms.numJoints <= 0 ) {
				continue;
			}
			const bool isFpv = def->parms.weaponDepthHack ||
							   ( def->parms.allowSurfaceInViewID > 0 );
			const bool recentlyAnimated = ( def->interpJointsTic >= gameTic - 2 );
			if ( isFpv || ( isIntermediateTic && recentlyAnimated ) ) {
				if ( def->parms.callback != nullptr && def->interpJointsTic != gameTic ) {
					def->parms.callback( &def->parms, nullptr );
				}
				R_InterpCaptureMd5CurrJoints( def );
			}
		}
	}
}

void R_InterpResetWorld( idRenderWorldLocal *rw ) {
	if ( !rw ) {
		return;
	}
	R_InterpRestoreWorld( rw );

	for ( int s = 0; s < idRenderWorldLocal::kMaxInterpViewSlots; ++s ) {
		idRenderWorldLocal::InterpCameraSlot &slot = rw->interpCamSlots[s];
		slot.prevOrg = vec3_zero;
		slot.prevAxis = mat3_identity;
		slot.prevFovX = 0.0f;
		slot.prevFovY = 0.0f;
		slot.prevTimeMs = 0;
		slot.currOrg = vec3_zero;
		slot.currAxis = mat3_identity;
		slot.currFovX = 0.0f;
		slot.currFovY = 0.0f;
		slot.currTimeMs = 0;
		slot.viewID = 0;
		slot.cramZNear = false;
		slot.prevTic = -1;
		slot.currTic = -1;
		slot.lastGameTic = -1;
		slot.valid = false;
		slot.hasPrev = false;
	}

	idRenderWorldLocal::InterpTicCameraState &ticCam = rw->interpTicCam;
	ticCam.prevOrg = vec3_zero;
	ticCam.prevAxis = mat3_identity;
	ticCam.prevFovX = 0.0f;
	ticCam.prevFovY = 0.0f;
	ticCam.prevTimeMs = 0;
	ticCam.currOrg = vec3_zero;
	ticCam.currAxis = mat3_identity;
	ticCam.currFovX = 0.0f;
	ticCam.currFovY = 0.0f;
	ticCam.currTimeMs = 0;
	ticCam.viewID = 0;
	ticCam.cramZNear = false;
	ticCam.prevTic = -1;
	ticCam.currTic = -1;
	ticCam.valid = false;
	ticCam.hasPrev = false;

	for ( int i = 0; i < rw->entityDefs.Num(); ++i ) {
		idRenderEntityLocal *def = rw->entityDefs[i];
		if ( !def ) {
			continue;
		}
		def->interpHasPrev = false;
		def->interpPoseValid = false;
		def->interpPrevTic = -1;
		def->interpCurrTic = -1;
		def->interpPrevJoints.Clear();
		def->interpCurrJoints.Clear();
		def->interpBlendedJoints.Clear();
		def->interpPrevJointsTic = -1;
		def->interpJointsTic = -1;
		def->interpJointsDiffer = false;
		def->interpDynamicModelIsBlended = false;
		def->interpDynamicModelDirty = false;
		def->interpBlendedFrameCount = -1;
		def->interpBlendedAlpha = -1.0f;
	}

	for ( int i = 0; i < rw->lightDefs.Num(); ++i ) {
		idRenderLightLocal *ld = rw->lightDefs[i];
		if ( !ld ) {
			continue;
		}
		ld->interpHasPrev = false;
		ld->interpPoseValid = false;
		ld->interpMoved = false;
		ld->interpPrevTic = -1;
		ld->interpCurrTic = -1;
	}
}

void R_InterpResetAll( void ) {
	g_activeForCurrentView = false;
	g_activeViewWorld = nullptr;
	g_renderSceneCallIndex = 0;
	Com_ResetRenderClock();
	for ( int i = 0; i < tr.worlds.Num(); ++i ) {
		R_InterpResetWorld( tr.worlds[i] );
	}
}

void R_InterpBeginFrame( void ) {
	g_renderSceneCallIndex = 0;
	g_activeForCurrentView = false;
	g_activeViewWorld = nullptr;
}

void R_InterpRestoreWorld( idRenderWorldLocal *rw ) {
	if ( !rw ) {
		return;
	}
	for ( int i = 0; i < rw->entityDefs.Num(); ++i ) {
		if ( rw->entityDefs[i] ) {
			RestoreEntityToCurr( rw->entityDefs[i] );
		}
	}
	for ( int i = 0; i < rw->lightDefs.Num(); ++i ) {
		if ( rw->lightDefs[i] ) {
			RestoreLightToCurr( rw->lightDefs[i] );
		}
	}
}

void R_InterpRestoreAllWorlds( void ) {
	g_activeForCurrentView = false;
	g_activeViewWorld = nullptr;
	for ( int i = 0; i < tr.worlds.Num(); ++i ) {
		R_InterpRestoreWorld( tr.worlds[i] );
	}
}

bool R_InterpIsActiveForView( void ) {
	return g_activeForCurrentView;
}

int R_InterpGetCurrentGameTic( void ) {
	return g_currentGameTic;
}

float R_InterpGetAlpha( void ) {
	return static_cast<float>( D3Clamp( com_renderInterpAlpha, 0.0, 1.0 ) );
}

void R_InterpOnUpdateEntityDef( idRenderEntityLocal *def, const renderEntity_s *re ) {
	if ( !def || !re ) {
		return;
	}

	float prevOrg[3]{};
	float currOrg[3]{};
	Vec3ToArr( def->interpPrevOrigin, prevOrg );
	Vec3ToArr( re->origin, currOrg );

	const bool modelChanged = ( def->interpLastModel != re->hModel );
	if ( !def->interpPoseValid || modelChanged || D3ShouldSnapPose( prevOrg, currOrg ) ) {
		def->interpPrevOrigin = re->origin;
		def->interpPrevAxis = re->axis;
		def->interpPrevTic = -1;
		def->interpHasPrev = false;
		if ( modelChanged ) {
			def->interpPrevJoints.SetNum( 0, false );
			def->interpCurrJoints.SetNum( 0, false );
			def->interpBlendedJoints.SetNum( 0, false );
			def->interpPrevJointsTic = -1;
			def->interpJointsTic = -1;
			def->interpJointsDiffer = false;
			def->interpDynamicModelIsBlended = false;
			def->interpDynamicModelDirty = true;
			def->interpBlendedFrameCount = -1;
		}
	}

	def->interpCurrOrigin = re->origin;
	def->interpCurrAxis = re->axis;
	def->interpCurrTic = g_currentGameTic;
	def->interpLastModel = re->hModel;
	def->interpPoseValid = true;
	def->interpApplied = false;
}

void R_InterpOnUpdateLightDef( idRenderLightLocal *ld, const renderLight_s *rlight ) {
	if ( !ld || !rlight ) {
		return;
	}

	const idRenderLightLocal::InterpLightPose curr = CaptureLightPose( *rlight );
	float prevOrg[3]{};
	float currOrg[3]{};
	Vec3ToArr( ld->interpPrev.origin, prevOrg );
	Vec3ToArr( curr.origin, currOrg );

	const bool typeChanged = ( ld->interpPrev.pointLight != curr.pointLight ) ||
							 ( ld->interpPrev.parallel != curr.parallel );
	if ( !ld->interpPoseValid || typeChanged || D3ShouldSnapPose( prevOrg, currOrg ) ) {
		ld->interpPrev = curr;
		ld->interpPrevTic = -1;
		ld->interpHasPrev = false;
		ld->interpMoved = false;
	} else {
		ld->interpMoved = !LightPosesEqual( ld->interpPrev, curr );
	}

	ld->interpCurr = curr;
	ld->interpCurrTic = g_currentGameTic;
	ld->interpPoseValid = true;
	ld->interpApplied = false;
}

void R_InterpOnSetRenderView( idRenderWorldLocal *rw, const renderView_s *rv ) {
	if ( !rw || !rv || g_currentGameTic <= 0 ) {
		return;
	}

	idRenderWorldLocal::InterpTicCameraState &ticCam = rw->interpTicCam;
	if ( ticCam.hasPrev && ticCam.prevTic == ( g_currentGameTic - 1 ) ) {
		float prevOrgArr[3]{};
		float currOrgArr[3]{};
		Vec3ToArr( ticCam.prevOrg, prevOrgArr );
		Vec3ToArr( rv->vieworg, currOrgArr );
		if ( ticCam.viewID != rv->viewID ||
			 ticCam.cramZNear != rv->cramZNear ||
			 D3ShouldSnapPose( prevOrgArr, currOrgArr ) ) {
			ticCam.hasPrev = false;
			ticCam.prevTic = -1;
		}
	} else {
		ticCam.hasPrev = false;
		ticCam.prevTic = -1;
	}

	ticCam.currOrg = rv->vieworg;
	ticCam.currAxis = rv->viewaxis;
	ticCam.currFovX = rv->fov_x;
	ticCam.currFovY = rv->fov_y;
	ticCam.currTimeMs = rv->time;
	ticCam.viewID = rv->viewID;
	ticCam.cramZNear = rv->cramZNear;
	ticCam.currTic = g_currentGameTic;
	ticCam.valid = true;
}

bool R_InterpPrepareRenderScene( idRenderWorldLocal *rw, const renderView_s *inView,
								 renderView_s &outView, float &outFloatTime ) {
	if ( !rw || !inView ) {
		return false;
	}
	outView = *inView;
	outFloatTime = inView->time * 0.001f;

	if ( !Com_IsUnlockedFPSActive() || tr.takingScreenshot || session->writeDemo || session->readDemo ) {
		g_activeForCurrentView = false;
		return false;
	}

	const int slotIdx = g_renderSceneCallIndex++;
	if ( slotIdx >= idRenderWorldLocal::kMaxInterpViewSlots ) {
		g_activeForCurrentView = false;
		return false;
	}

	idRenderWorldLocal::InterpCameraSlot &slot = rw->interpCamSlots[slotIdx];
	if ( slot.lastGameTic != g_currentGameTic ) {
		const idRenderWorldLocal::InterpTicCameraState &ticCam = rw->interpTicCam;
		const bool matchesTicCam =
			ticCam.valid &&
			ticCam.currTic == g_currentGameTic &&
			ticCam.viewID == inView->viewID &&
			ticCam.cramZNear == inView->cramZNear &&
			( inView->vieworg - ticCam.currOrg ).LengthSqr() <= 1.0f;

		if ( matchesTicCam ) {
			float prevOrgArr[3]{};
			float newCurrOrg[3]{};
			Vec3ToArr( ticCam.prevOrg, prevOrgArr );
			Vec3ToArr( inView->vieworg, newCurrOrg );

			const bool hasValidPrev =
				ticCam.hasPrev &&
				ticCam.prevTic == ( g_currentGameTic - 1 ) &&
				!D3ShouldSnapPose( prevOrgArr, newCurrOrg );
			if ( hasValidPrev ) {
				slot.prevOrg = ticCam.prevOrg;
				slot.prevAxis = ticCam.prevAxis;
				slot.prevFovX = ticCam.prevFovX;
				slot.prevFovY = ticCam.prevFovY;
				slot.prevTimeMs = ticCam.prevTimeMs;
				slot.prevTic = ticCam.prevTic;
				slot.hasPrev = true;
			} else {
				slot.prevOrg = inView->vieworg;
				slot.prevAxis = inView->viewaxis;
				slot.prevFovX = inView->fov_x;
				slot.prevFovY = inView->fov_y;
				slot.prevTimeMs = inView->time;
				slot.prevTic = -1;
				slot.hasPrev = false;
			}
		} else {
			float oldCurrOrg[3]{};
			float newCurrOrg[3]{};
			Vec3ToArr( slot.currOrg, oldCurrOrg );
			Vec3ToArr( inView->vieworg, newCurrOrg );

			const bool contiguous =
				slot.valid &&
				slot.viewID == inView->viewID &&
				slot.cramZNear == inView->cramZNear &&
				slot.currTic == ( g_currentGameTic - 1 ) &&
				!D3ShouldSnapPose( oldCurrOrg, newCurrOrg );

			if ( contiguous ) {
				slot.prevOrg = slot.currOrg;
				slot.prevAxis = slot.currAxis;
				slot.prevFovX = slot.currFovX;
				slot.prevFovY = slot.currFovY;
				slot.prevTimeMs = slot.currTimeMs;
				slot.prevTic = slot.currTic;
				slot.hasPrev = true;
			} else {
				slot.prevOrg = inView->vieworg;
				slot.prevAxis = inView->viewaxis;
				slot.prevFovX = inView->fov_x;
				slot.prevFovY = inView->fov_y;
				slot.prevTimeMs = inView->time;
				slot.prevTic = -1;
				slot.hasPrev = false;
			}
		}

		slot.currOrg = inView->vieworg;
		slot.currAxis = inView->viewaxis;
		slot.currFovX = inView->fov_x;
		slot.currFovY = inView->fov_y;
		slot.currTimeMs = inView->time;
		slot.viewID = inView->viewID;
		slot.cramZNear = inView->cramZNear;
		slot.currTic = g_currentGameTic;
		slot.lastGameTic = g_currentGameTic;
		slot.valid = true;
	}

	const float alpha = com_renderPaused ? 1.0f : R_InterpGetAlpha();

	float ticYaw = 0.0f;
	float ticPitch = 0.0f;
	float subYaw = 0.0f;
	float subPitch = 0.0f;
	bool lookInhibited = true;
	UsercmdGen_GetRenderMouseState( ticYaw, ticPitch, subYaw, subPitch, lookInhibited );

	float currAxisArr[9]{};
	Mat3ToArr( slot.currAxis, currAxisArr );
	const bool applyLiveMouse =
		( inView->viewID > 0 ) &&
		!lookInhibited &&
		!com_renderPaused &&
		D3IsUprightCameraAxis( currAxisArr );

	if ( slot.hasPrev && !com_renderPaused ) {
		float prevOrgArr[3]{}, currOrgArr[3]{}, outOrgArr[3]{};
		float prevAxisArr[9]{}, outAxisArr[9]{};
		Vec3ToArr( slot.prevOrg, prevOrgArr );
		Vec3ToArr( slot.currOrg, currOrgArr );
		Mat3ToArr( slot.prevAxis, prevAxisArr );

		D3ComputeInterpolatedFpvCamera(
			prevOrgArr, prevAxisArr,
			currOrgArr, currAxisArr,
			alpha, applyLiveMouse,
			ticYaw, ticPitch,
			subYaw, subPitch,
			outOrgArr, outAxisArr );

		outView.vieworg = ArrToVec3( outOrgArr );
		outView.viewaxis = ArrToMat3( outAxisArr );
		outView.fov_x = slot.prevFovX + ( slot.currFovX - slot.prevFovX ) * alpha;
		outView.fov_y = slot.prevFovY + ( slot.currFovY - slot.prevFovY ) * alpha;

		const double contTimeSec =
			D3FixedTicClock::ComputeContinuousGameTimeSec( slot.prevTimeMs, slot.currTimeMs, alpha );
		outFloatTime = static_cast<float>( contTimeSec );
		outView.time = idMath::Rint( contTimeSec * 1000.0 );
	} else if ( applyLiveMouse && ( std::fabs( subYaw ) > 1e-5f || std::fabs( subPitch ) > 1e-5f ) ) {
		float outAxisArr[9]{};
		D3ApplyAnglesDeltaMat3( currAxisArr, subYaw, subPitch, 89.0f, outAxisArr );
		outView.viewaxis = ArrToMat3( outAxisArr );
	}

	// Restore any previously applied world pose before applying for this view (handles multi-view frames).
	R_InterpRestoreWorld( rw );
	ApplyWorldPoseInterpolation( rw, alpha, slot, outView, applyLiveMouse || slot.hasPrev );

	g_activeForCurrentView = true;
	g_activeViewWorld = rw;
	return true;
}

void R_InterpEndRenderScene( void ) {
	g_activeForCurrentView = false;
	g_activeViewWorld = nullptr;
}

bool R_InterpTryPrepareMd5DynamicModel( idRenderEntityLocal *def, bool &outSkipCallback ) {
	outSkipCallback = false;

	if ( !g_activeForCurrentView || !def || !def->parms.hModel ) {
		return false;
	}
	if ( def->parms.hModel->IsDynamicModel() != DM_CACHED ||
		 def->parms.joints == nullptr ||
		 def->parms.numJoints <= 0 ) {
		return false;
	}

	outSkipCallback = ( def->parms.callback != nullptr && def->interpJointsTic == g_currentGameTic );
	return true;
}

void R_InterpCaptureMd5CurrJoints( idRenderEntityLocal *def ) {
	if ( !def || def->parms.joints == nullptr || def->parms.numJoints <= 0 ) {
		return;
	}
	const int numJoints = def->parms.numJoints;
	const size_t count = static_cast<size_t>( numJoints );
	if ( def->interpJointsTic != g_currentGameTic ) {
		def->interpCurrJoints.SetNum( numJoints, false );
		std::memcpy( def->interpCurrJoints.Ptr(), def->parms.joints, count * sizeof( idJointMat ) );
		def->interpJointsTic = g_currentGameTic;
		def->interpDynamicModelDirty = true;
		if ( def->interpPrevJointsTic == ( g_currentGameTic - 1 ) &&
			 def->interpPrevJoints.Num() == numJoints ) {
			def->interpJointsDiffer = D3JointMatsDiffer(
				def->interpPrevJoints.Ptr()->ToFloatPtr(),
				def->interpCurrJoints.Ptr()->ToFloatPtr(),
				count );
		} else {
			def->interpJointsDiffer = false;
		}
	}
}

void R_InterpSelectMd5JointsForRender( idRenderEntityLocal *def, bool &outForceRebuild,
									   idJointMat *&outSavedJoints, bool &outUsedBlendedJoints ) {
	outForceRebuild = false;
	outSavedJoints = nullptr;
	outUsedBlendedJoints = false;
	if ( !g_activeForCurrentView || !def || !def->parms.joints || def->parms.numJoints <= 0 ) {
		return;
	}
	const float alpha = com_renderPaused ? 1.0f : R_InterpGetAlpha();
	const int numJoints = def->parms.numJoints;
	const size_t count = static_cast<size_t>( numJoints );
	const bool wantBlend = def->interpJointsDiffer && ( alpha < 0.9995f ) &&
						   def->interpJointsTic == g_currentGameTic &&
						   def->interpPrevJointsTic == ( g_currentGameTic - 1 ) &&
						   def->interpPrevJoints.Num() == numJoints &&
						   def->interpCurrJoints.Num() == numJoints;
	if ( wantBlend ) {
		if ( def->interpDynamicModelIsBlended &&
			 def->interpBlendedFrameCount == tr.frameCount &&
			 std::fabs( def->interpBlendedAlpha - alpha ) < 1e-4f &&
			 def->dynamicModel != nullptr ) {
			return;
		}
		def->interpBlendedJoints.SetNum( numJoints, false );
		D3BlendJointMats(
			def->interpPrevJoints.Ptr()->ToFloatPtr(),
			def->interpCurrJoints.Ptr()->ToFloatPtr(),
			count, alpha,
			def->interpBlendedJoints.Ptr()->ToFloatPtr() );
		outSavedJoints = def->parms.joints;
		def->parms.joints = def->interpBlendedJoints.Ptr();
		def->interpDynamicModelIsBlended = true;
		def->interpDynamicModelDirty = false;
		def->interpBlendedFrameCount = tr.frameCount;
		def->interpBlendedAlpha = alpha;
		outForceRebuild = true;
		outUsedBlendedJoints = true;
		return;
	}
	if ( def->interpDynamicModelIsBlended || def->interpDynamicModelDirty ) {
		def->interpDynamicModelIsBlended = false;
		def->interpDynamicModelDirty = false;
		def->interpBlendedFrameCount = -1;
		def->interpBlendedAlpha = -1.0f;
		outForceRebuild = true;
	}
}

void R_InterpFinishMd5DynamicModel( idRenderEntityLocal *def, idJointMat *savedJoints,
								   bool usedBlendedJoints ) {
	if ( def && usedBlendedJoints ) {
		def->parms.joints = savedJoints;
	}
}

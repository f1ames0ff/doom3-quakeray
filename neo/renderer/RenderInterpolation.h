#ifndef __RENDER_INTERPOLATION_H__
#define __RENDER_INTERPOLATION_H__

class idJointMat;
class idRenderEntityLocal;
class idRenderLightLocal;
class idRenderWorldLocal;
struct renderEntity_s;
struct renderLight_s;
struct renderView_s;

// Engine-internal sub-tic interpolation hooks (no changes to idGame / idRenderSystem ABI).
void R_InterpBeginGameTic( int nextGameTic );
void R_InterpEndGameTic( int gameTic, bool isIntermediateTic = false );
void R_InterpResetAll( void );
void R_InterpResetWorld( idRenderWorldLocal *rw );
void R_InterpBeginFrame( void );
void R_InterpRestoreAllWorlds( void );
void R_InterpRestoreWorld( idRenderWorldLocal *rw );

bool R_InterpIsActiveForView( void );
int R_InterpGetCurrentGameTic( void );
float R_InterpGetAlpha( void );

void R_InterpOnUpdateEntityDef( idRenderEntityLocal *def, const renderEntity_s *re );
void R_InterpOnUpdateLightDef( idRenderLightLocal *ld, const renderLight_s *rlight );
void R_InterpOnSetRenderView( idRenderWorldLocal *rw, const renderView_s *rv );

bool R_InterpPrepareRenderScene( idRenderWorldLocal *rw, const renderView_s *inView,
								 renderView_s &outView, float &outFloatTime );
void R_InterpEndRenderScene( void );

// MD5 joint interpolation around R_EntityDefDynamicModel.
bool R_InterpTryPrepareMd5DynamicModel( idRenderEntityLocal *def, bool &outSkipCallback );
void R_InterpCaptureMd5CurrJoints( idRenderEntityLocal *def );
void R_InterpSelectMd5JointsForRender( idRenderEntityLocal *def, bool &outForceRebuild,
									   idJointMat *&outSavedJoints, bool &outUsedBlendedJoints );
void R_InterpFinishMd5DynamicModel( idRenderEntityLocal *def, idJointMat *savedJoints,
								   bool usedBlendedJoints );

#endif /* !__RENDER_INTERPOLATION_H__ */

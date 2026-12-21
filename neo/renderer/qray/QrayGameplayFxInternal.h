#ifndef __QRAY_GAMEPLAY_FX_INTERNAL_H__
#define __QRAY_GAMEPLAY_FX_INTERNAL_H__

#include <qray/qray.h>

class EditorSceneRuntime;
class EditorAssetSource;
struct viewDef_s;

void QrayGameplayFx_UploadAndStep(QrInstance instance, EditorSceneRuntime &runtime,
                                  EditorAssetSource &assets, const struct viewDef_s *vd,
                                  float frameDt, float timeSeconds);

#endif // __QRAY_GAMEPLAY_FX_INTERNAL_H__

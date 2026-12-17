#ifndef __QRAY_PHYSICS_H__
#define __QRAY_PHYSICS_H__

#include <stddef.h>

struct EditorScene;

void   QrayPhysics_Init(void);
void   QrayPhysics_Shutdown(void);
void   QrayPhysics_OnWorldLoaded(const EditorScene &scene);
void   QrayPhysics_OnWorldFreed(void);
void   QrayPhysics_StepAndUpload(float dtSec);
size_t QrayPhysics_GetWorldTriangleCount(void);
void   QrayPhysics_SetDrawCollisionBoxes(bool enabled);
bool   QrayPhysics_GetDrawCollisionBoxes(void);

#endif // __QRAY_PHYSICS_H__

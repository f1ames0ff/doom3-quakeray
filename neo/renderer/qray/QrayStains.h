#ifndef __QRAY_STAINS_H__
#define __QRAY_STAINS_H__

#include <qray/qray.h>

class idFixedWinding;
class idMaterial;
class idVec3;
class idFile;
class idRenderWorldLocal;

// Host bridge from Doom 3 combat decals to QuakeRaySDK persistent surface stains.
bool QrayStains_ShouldConvertMaterial(const char *materialName);

// Enqueues one or more persistent RT surface stains derived from a world decal
// projection (position/normal/extent). Inputs are in Quake units. Returns false
// when no static-world surface was hit so the caller can keep the classic decal.
bool QrayStains_StampDecal(const idRenderWorldLocal *world, const idFixedWinding &winding,
                           const idVec3 &projectionOrigin, bool parallel, float fadeDepth,
                           const idMaterial *material);

// Advances the host stain clock and submits queued stamps (at most 128/frame,
// matching SDK MAX_CPU_EVENTS) before the frame is drawn.
void QrayStains_Flush(QrInstance instance, float frameDtSeconds);

// Drops the current level's stains and requests a GPU tile clear.
void QrayStains_ResetForMap(void);

// Keeps the journal but resubmits it after backend destruction/recreation.
void QrayStains_OnBackendReset(void);

// Debug/console clear: removes journal and GPU tiles.
void QrayStains_ClearAll(void);

void QrayStains_GetCounts(uint32_t &outPending, uint32_t &outJournal);

// Savegame persistence: appends a trailing chunk after the game save state.
bool QrayStains_WriteSavegameState(idFile *file);
bool QrayStains_ReadSavegameState(idFile *file);

#endif // __QRAY_STAINS_H__

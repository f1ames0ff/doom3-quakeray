#ifndef __QRAY_CONSOLE_H__
#define __QRAY_CONSOLE_H__

#include <stdint.h>

class EditorSceneRuntime;
typedef struct QrInstance_T *QrInstance;

// Registers all ~225 qray_* CVars (CVAR_RENDERER | CVAR_NOCHEAT, never CVAR_ARCHIVE)
// and grouped QuakeRay console commands. Safe to call multiple times.
void QrayConsole_Init(void);

// Records any CLI `+set qray_*` / legacy overrides before first world config load.
void QrayConsole_CapturePreLoadOverrides(void);

// Snapshots the map baseline from loaded runtime settings and populates all qray_* CVars.
void QrayConsole_SyncCvarsFromRuntime(EditorSceneRuntime &runtime, bool applyPreLoadOverrides);

// Pushes user-modified qray_* or legacy r_qray*/s_qray* CVars into runtime settings,
// triggering static/DTAL rebuilds when required.
void QrayConsole_SyncModifiedCvarsToRuntime(EditorSceneRuntime &runtime, QrInstance inst);

// Active GI/denoiser/specular debug draw flags (QrDebugDrawFlagBits) and optional
// independent second-bounce override (-1 = auto from gi_level >= 1.5, 0 = off, 1 = on).
uint32_t QrayConsole_GetDebugDrawFlags(void);
int32_t QrayConsole_GetSecondBounceOverride(void);

#endif // __QRAY_CONSOLE_H__

#pragma once

#include <stdint.h>

class idCVar;
struct QrFrameStats;

extern idCVar r_qrayProfiler;
extern idCVar r_qrayProfilerTab;

enum class QrayHostProfileStage : uint8_t
{
    Scene = 0,
    Dynamics,
    Physics,
    Lights,
    Effects,
    Audio,
    Count
};

void QrayProfiler_Init(void);
void QrayProfiler_Shutdown(void);
void QrayProfiler_FrameBegin(void);
void QrayProfiler_FrameEnd(void);

bool QrayProfiler_IsFrameCaptured(void);
double QrayProfiler_BeginDrawFrame(void);
void QrayProfiler_EndDrawFrame(double token);
double QrayProfiler_BeginWait(void);
void QrayProfiler_EndWait(double token);
void QrayProfiler_RecordFrameStats(void);
void QrayProfiler_SampleHostStage(QrayHostProfileStage stage, double ms);

bool QrayProfiler_IsOverlayEnabled(void);
void QrayProfiler_SetOverlayEnabled(bool enabled);
void QrayProfiler_ToggleOverlay(void);
void QrayProfiler_SetTab(int tab);
int QrayProfiler_GetTab(void);
void QrayProfiler_CycleTab(int delta);
void QrayProfiler_DrawImGuiOverlay(void);

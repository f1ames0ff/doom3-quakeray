#ifndef __QRAY_AUDIO_H__
#define __QRAY_AUDIO_H__

#include <AL/al.h>
#include <AL/alc.h>

// Safe to include from C++11 OpenAL translation units (neo/sound/*) and C++20 runtime.

void QrayAudio_ConfigureLocalHrtfPath(void);
bool QrayAudio_IsEnabled(void);
bool QrayAudio_ShouldOverrideNativeEfx(void);
int  QrayAudio_BuildContextAttrs(ALCdevice *device, int hrtfCvar, int limiterCvar,
                                 ALCint *outAttrs, int maxAttrs);
void QrayAudio_InitContext(ALCdevice *device, int maxSources);
void QrayAudio_Shutdown(void);
void QrayAudio_OnMapUnload(void);
void QrayAudio_ConfigureSource(ALuint source);
void QrayAudio_DetachSource(ALuint source);
void QrayAudio_UpdateRoomProbeMainThread(const float listenerOriginQu[3], float floatTimeSec);
void QrayAudio_TickEfxAudioThread(float dtSec);
bool QrayAudio_ApplyVoiceAcoustic(ALuint source, int slotIndex, bool isGlobalOrOmni, bool isStereo,
                                  bool isUi, int sourceClass, bool mapHasNativeEfx, float distMeters,
                                  float maxDistMeters, bool enviroSuit, float baseGain,
                                  const float listenerPosQu[3], const float sourcePosQu[3]);
int  QrayAudio_ClassifyShaderName(const char *shaderName);
float QrayAudio_QueryWallOcclusion(const float listenerPosQu[3], const float sourcePosQu[3],
                                   int &outAcrossWater);
void QrayAudio_GetAudioTelemetry(float *outRoomSizeM, float *outDecayTime, float *outWetGain,
                                 float *outSkyFraction, int *outUnderwater, int *outAvailable,
                                 int *outActive);
bool QrayAudio_ShouldResetDevice(void);
void QrayAudio_ClearResetModified(void);

#endif // __QRAY_AUDIO_H__

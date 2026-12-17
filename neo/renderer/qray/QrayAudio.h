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
void QrayAudio_SetUnderwater(bool underwater);
bool QrayAudio_ShouldComputeOcclusion(bool mapHasNativeEfx);
float QrayAudio_ComputeOcclusion(const float listenerOriginQu[3], const float sourceOriginQu[3]);
void QrayAudio_UpdateRoomProbeMainThread(const float listenerOriginQu[3], float floatTimeSec);
void QrayAudio_TickEfxAudioThread(float dtSec);
// sourceClass matches QrAudioSourceClass: 0=default, 1=heavy_weapon, 2=explosion.
bool QrayAudio_ApplyVoiceAcoustic(ALuint source, int slotIndex, bool isGlobalOrOmni, bool isStereo,
                                  bool mapHasNativeEfx, float distMeters, float maxDistMeters,
                                  bool enviroSuit, float occlusion, int sourceClass);
bool QrayAudio_ShouldResetDevice(void);
void QrayAudio_ClearResetModified(void);

#endif // __QRAY_AUDIO_H__

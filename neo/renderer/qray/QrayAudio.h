#ifndef __QRAY_AUDIO_H__
#define __QRAY_AUDIO_H__

#include <AL/al.h>
#include <AL/alc.h>

struct QrAudioEfxStatus;

// Safe to include from C++11 OpenAL translation units (neo/sound/*) and C++20 runtime.

void QrayAudio_ConfigureLocalHrtfPath(void);
bool QrayAudio_IsEnabled(void);
bool QrayAudio_ShouldOverrideNativeEfx(void);
int  QrayAudio_BuildContextAttrs(ALCdevice *device, int hrtfCvar, int limiterCvar,
                                 ALCint *outAttrs, int maxAttrs);
void QrayAudio_InitContext(ALCdevice *device, int maxSources);
void QrayAudio_SyncDeviceState(ALCdevice *device, const ALuint *sources, int count);
void QrayAudio_Shutdown(void);
void QrayAudio_OnMapUnload(void);
void QrayAudio_ConfigureSource(ALuint source);
void QrayAudio_DetachSource(ALuint source);
void QrayAudio_BeginOcclusionFrame(const float listenerOriginQu[3]);
bool QrayAudio_ShouldComputeOcclusion(bool mapHasNativeEfx, bool enviroSuit);
bool QrayAudio_IsAcousticsActive(bool mapHasNativeEfx, bool enviroSuit);
float QrayAudio_ComputeOcclusion(const float listenerOriginQu[3], const float sourceOriginQu[3],
                                 int portalBlockers, bool forceEval);
bool QrayAudio_PointInLiquid(const float posQu[3]);
bool QrayAudio_IsListenerUnderwaterFrame(void);
void QrayAudio_UpdateRoomProbeMainThread(const float listenerOriginQu[3], float floatTimeSec);
void QrayAudio_TickEfxAudioThread(void);
void QrayAudio_GetStatus(struct QrAudioEfxStatus *out);
float QrayAudio_ComputeDryAttenuation(float distMeters, float minDistMeters, float maxDistMeters,
                                      int sourceClass);
float QrayAudio_ComputeExtendedMaxDistance(float minDistMeters, float maxDistMeters,
                                           int sourceClass);

struct QrayAudioVoiceParams
{
    ALuint source;
    int    slotIndex;
    bool   isUi;
    bool   isAmbient;
    bool   isFirstPerson;
    bool   isDirectRelative;
    bool   isStereo;
    bool   mapHasNativeEfx;
    bool   enviroSuit;
    float  baseGain;
    float  dryAtten;
    float  occlusion;
    int    acrossWater;
    int    sourceClass;
};

bool QrayAudio_ApplyVoiceAcoustic(const QrayAudioVoiceParams &params);
bool QrayAudio_ShouldResetDevice(void);
void QrayAudio_RequestDeviceReset(void);
void QrayAudio_ClearResetModified(void);
bool QrayAudio_IsLoudnessNormEnabled(void);
float QrayAudio_ComputeNormGainInt16(const short *samples, int numFrames, int numChannels, int sampleRate);
void *QrayAudio_CreateLoudnessMeter(int sampleRate, int numChannels);
void QrayAudio_FeedLoudnessFloat32768(void *meter, const float *samples, int numFrames);
float QrayAudio_FinishLoudnessMeter(void *meter);

#endif // __QRAY_AUDIO_H__

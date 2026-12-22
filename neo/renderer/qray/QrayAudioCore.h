#pragma once

#include "D3Proc.h"

#include <qray/audio_acoustics.h>

#include <vector>

namespace QrayAudioCore
{

constexpr float kDoomUnitsToMeters = 0.0254f;
constexpr float kMetersToDoomUnits = 1.0f / kDoomUnitsToMeters;
constexpr float kProbeMaxDistMeters = 48.0f;
constexpr float kProbeMinDistMeters = 0.5f;
constexpr float kProbeClampMaxMeters = 24.0f;
constexpr float kProbeRetraceIntervalSec = 1.0f / 12.0f;
constexpr float kProbeMoveThresholdUnits = 16.0f;
constexpr int   kOcclusionRayBudgetPerFrame = 16;
constexpr float kOcclusionSmoothTau = 0.08f;
constexpr float kOcclusionMaxThicknessMeters = 4.0f;
constexpr float kOcclusionThinMin = 0.35f;
constexpr float kOcclusionGrateCap = 0.35f;
constexpr float kOcclusionGlassCap = 0.55f;
constexpr float kPortalOcclusionExp = 0.85f;
constexpr float kDistanceNormCutoff = 2.208f;
constexpr float kNormTargetRms = 0.31622777f;   // -10.0 dBFS
constexpr float kNormSilenceGate = 0.0056234f; // -45.0 dBFS
constexpr float kNormMinGain = 0.25f;          // -12.0 dB
constexpr float kNormMaxGain = 4.0f;           // +12.0 dB

struct LoudnessMeter
{
    int    sampleRate = 44100;
    int    numChannels = 1;
    int    subBlockFrames = 441;
    float  hpfAlpha = 0.9887f;
    float  prevIn[2] = { 0.0f, 0.0f };
    float  prevOut[2] = { 0.0f, 0.0f };
    double blockMeanSq[10] = {};
    double curBlockSumSq = 0.0;
    int    curBlockFrames = 0;
    int    ringIdx = 0;
    int    ringCount = 0;
    double ringTotalMeanSq = 0.0;
    double maxWindowMeanSq = 0.0;
    double totalSumSq = 0.0;
    int    totalFrames = 0;

    void Init(int rate, int channels);
    void FeedInt16(const short *samples, int numFrames);
    void FeedFloat32768(const float *samples, int numFrames);
    float FinishNormGain() const;
};

float ComputeNormGainInt16(const short *samples, int numFrames, int numChannels, int sampleRate);

void EnsureSceneAccelerator(const EditorScene &scene, D3SceneRayAccelerator &accel);

QrAudioRoomProbe ProbeRoom(const EditorScene &scene, D3SceneRayAccelerator &accel,
                           const float listenerOriginQu[3], int underwater);

float TraceWallOcclusion(const EditorScene &scene, D3SceneRayAccelerator &accel,
                         const float listenerQu[3], const float sourceQu[3],
                         int portalBlockers);

float CombinePortalOcclusion(float wallOcc, int portalBlockers);

float SmoothOcclusion(float current, float target, float dtSec, bool snap);

float ComputeDryAttenuation(float distMeters, float minDistMeters, float maxDistMeters, int sourceClass);

float ComputeExtendedMaxDistance(float minDistMeters, float maxDistMeters, int sourceClass);

} // namespace QrayAudioCore

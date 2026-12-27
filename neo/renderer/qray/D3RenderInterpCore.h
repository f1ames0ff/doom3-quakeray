#ifndef __D3_RENDER_INTERP_CORE_H__
#define __D3_RENDER_INTERP_CORE_H__

#include <cmath>
#include <cstddef>
#include <cstdint>

template <typename T>
inline T D3Clamp(T v, T lo, T hi)
{
    return (v < lo) ? lo : ((v > hi) ? hi : v);
}

template <typename T>
inline T D3Min(T a, T b)
{
    return (a < b) ? a : b;
}

template <typename T>
inline T D3Max(T a, T b)
{
    return (a > b) ? a : b;
}

struct D3FixedTicClock
{
    static constexpr double kTicHz = 60.0;
    static constexpr double kTicLengthMs = 1000.0 / kTicHz;
    static constexpr int kMaxCatchupTics = 10;

    bool initialized = false;
    double lastWallMs = 0.0;
    double accumMs = 0.0;
    double alpha = 1.0;
    double renderDtSec = 1.0 / kTicHz;
    double monotonicRenderTimeSec = 0.0;
    int lastTicsRan = 0;

    void Reset(double nowMs)
    {
        initialized = true;
        lastWallMs = nowMs;
        accumMs = 0.0;
        alpha = 1.0;
        renderDtSec = 1.0 / kTicHz;
        lastTicsRan = 0;
    }

    void Step(double nowMs, float timescale, bool advanceSim, int &outTicsToRun)
    {
        if (!initialized)
        {
            Reset(nowMs);
            outTicsToRun = 1;
            monotonicRenderTimeSec += 1.0 / kTicHz;
            lastTicsRan = 1;
            return;
        }

        const double rawDtMs = D3Clamp(nowMs - lastWallMs, 0.0, 250.0);
        lastWallMs = nowMs;

        const double rawDtSec = rawDtMs * 0.001;
        renderDtSec = D3Clamp(rawDtSec, 0.0001, 0.05);
        monotonicRenderTimeSec += D3Max(rawDtSec, 0.0001);

        if (!advanceSim)
        {
            outTicsToRun = 0;
            lastTicsRan = 0;
            return;
        }

        const double clampedScale = D3Clamp(static_cast<double>(timescale), 0.1, 10.0);
        accumMs += rawDtMs * clampedScale;

        int tics = static_cast<int>(std::floor(accumMs / kTicLengthMs));
        if (tics > kMaxCatchupTics)
        {
            tics = kMaxCatchupTics;
            accumMs = 0.0;
        }
        else if (tics > 0)
        {
            accumMs -= static_cast<double>(tics) * kTicLengthMs;
        }

        alpha = D3Clamp(accumMs / kTicLengthMs, 0.0, 1.0);
        outTicsToRun = tics;
        lastTicsRan = tics;
    }

    void StepWallClockOnly(double nowMs)
    {
        if (!initialized)
        {
            initialized = true;
            lastWallMs = nowMs;
            renderDtSec = 1.0 / kTicHz;
            monotonicRenderTimeSec += 1.0 / kTicHz;
            alpha = 1.0;
            return;
        }
        const double rawDtMs = D3Clamp(nowMs - lastWallMs, 0.0, 250.0);
        lastWallMs = nowMs;
        const double rawDtSec = rawDtMs * 0.001;
        renderDtSec = D3Clamp(rawDtSec, 0.0001, 0.05);
        monotonicRenderTimeSec += D3Max(rawDtSec, 0.0001);
        alpha = 1.0;
    }

    static double ComputeContinuousGameTimeSec(int prevGameTimeMs, int currGameTimeMs, double interpAlpha)
    {
        const int deltaMs = currGameTimeMs - prevGameTimeMs;
        if (deltaMs >= 0 && deltaMs <= 200)
        {
            const double clampedAlpha = D3Clamp(interpAlpha, 0.0, 1.0);
            return static_cast<double>(prevGameTimeMs) * 0.001 +
                   clampedAlpha * static_cast<double>(deltaMs) * 0.001;
        }
        return static_cast<double>(currGameTimeMs) * 0.001;
    }
};

struct D3Quat
{
    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;
    float w = 1.0f;
};

constexpr float kD3InterpPi = 3.14159265358979323846f;
constexpr float kD3InterpDegToRad = kD3InterpPi / 180.0f;
constexpr float kD3InterpRadToDeg = 180.0f / kD3InterpPi;

inline float D3NormalizeAngle180(float angleDeg)
{
    float a = std::fmod(angleDeg, 360.0f);
    if (a > 180.0f)
    {
        a -= 360.0f;
    }
    else if (a <= -180.0f)
    {
        a += 360.0f;
    }
    return a;
}

inline float D3AngleDelta180(float fromDeg, float toDeg)
{
    return D3NormalizeAngle180(toDeg - fromDeg);
}

inline void D3LerpVec3(const float a[3], const float b[3], float alpha, float out[3])
{
    const float t = D3Clamp(alpha, 0.0f, 1.0f);
    out[0] = a[0] + (b[0] - a[0]) * t;
    out[1] = a[1] + (b[1] - a[1]) * t;
    out[2] = a[2] + (b[2] - a[2]) * t;
}

inline bool D3ShouldSnapPose(const float prevOrg[3], const float currOrg[3],
                             float maxDistSq = 128.0f * 128.0f)
{
    for (int i = 0; i < 3; ++i)
    {
        if (!std::isfinite(prevOrg[i]) || !std::isfinite(currOrg[i]))
        {
            return true;
        }
    }
    const float dx = currOrg[0] - prevOrg[0];
    const float dy = currOrg[1] - prevOrg[1];
    const float dz = currOrg[2] - prevOrg[2];
    return (dx * dx + dy * dy + dz * dz) > maxDistSq;
}

// Matches Doom 3 idMat3::ToQuat() (row-major 3x3: rows = forward, left, up).
inline D3Quat D3Mat3ToQuat(const float m[9])
{
    auto at = [m](int r, int c) -> float { return m[r * 3 + c]; };
    static constexpr int next[3] = { 1, 2, 0 };

    D3Quat q{};
    const float trace = at(0, 0) + at(1, 1) + at(2, 2);
    if (trace > 0.0f)
    {
        const float t = trace + 1.0f;
        const float s = 0.5f / std::sqrt(t);
        q.w = s * t;
        q.x = (at(2, 1) - at(1, 2)) * s;
        q.y = (at(0, 2) - at(2, 0)) * s;
        q.z = (at(1, 0) - at(0, 1)) * s;
    }
    else
    {
        int i = 0;
        if (at(1, 1) > at(0, 0))
        {
            i = 1;
        }
        if (at(2, 2) > at(i, i))
        {
            i = 2;
        }
        const int j = next[i];
        const int k = next[j];
        const float t = (at(i, i) - (at(j, j) + at(k, k))) + 1.0f;
        const float s = 0.5f / std::sqrt(D3Max(t, 1e-12f));
        float comp[4]{};
        comp[i] = s * t;
        comp[3] = (at(k, j) - at(j, k)) * s;
        comp[j] = (at(j, i) + at(i, j)) * s;
        comp[k] = (at(k, i) + at(i, k)) * s;
        q.x = comp[0];
        q.y = comp[1];
        q.z = comp[2];
        q.w = comp[3];
    }

    const float lenSq = q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w;
    if (lenSq > 1e-12f)
    {
        const float invLen = 1.0f / std::sqrt(lenSq);
        q.x *= invLen;
        q.y *= invLen;
        q.z *= invLen;
        q.w *= invLen;
    }
    else
    {
        q = D3Quat{};
    }
    return q;
}

// Matches Doom 3 idQuat::ToMat3().
inline void D3QuatToMat3(const D3Quat &q, float out[9])
{
    const float x2 = q.x + q.x;
    const float y2 = q.y + q.y;
    const float z2 = q.z + q.z;

    const float xx = q.x * x2;
    const float xy = q.x * y2;
    const float xz = q.x * z2;
    const float yy = q.y * y2;
    const float yz = q.y * z2;
    const float zz = q.z * z2;
    const float wx = q.w * x2;
    const float wy = q.w * y2;
    const float wz = q.w * z2;

    out[0] = 1.0f - (yy + zz);
    out[1] = xy - wz;
    out[2] = xz + wy;

    out[3] = xy + wz;
    out[4] = 1.0f - (xx + zz);
    out[5] = yz - wx;

    out[6] = xz - wy;
    out[7] = yz + wx;
    out[8] = 1.0f - (xx + yy);
}

inline D3Quat D3SlerpQuat(const D3Quat &a, const D3Quat &b, float alpha)
{
    const float t = D3Clamp(alpha, 0.0f, 1.0f);
    if (t <= 0.0f)
    {
        return a;
    }
    if (t >= 1.0f)
    {
        return b;
    }

    float dot = a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w;
    D3Quat to = b;
    if (dot < 0.0f)
    {
        to.x = -to.x;
        to.y = -to.y;
        to.z = -to.z;
        to.w = -to.w;
        dot = -dot;
    }
    dot = D3Min(dot, 1.0f);

    float scale0 = 1.0f - t;
    float scale1 = t;
    if (dot < 0.9995f)
    {
        const float omega = std::acos(dot);
        const float sinOmega = std::sin(omega);
        if (sinOmega > 1e-6f)
        {
            const float invSin = 1.0f / sinOmega;
            scale0 = std::sin((1.0f - t) * omega) * invSin;
            scale1 = std::sin(t * omega) * invSin;
        }
    }

    D3Quat res;
    res.x = scale0 * a.x + scale1 * to.x;
    res.y = scale0 * a.y + scale1 * to.y;
    res.z = scale0 * a.z + scale1 * to.z;
    res.w = scale0 * a.w + scale1 * to.w;
    const float lenSq = res.x * res.x + res.y * res.y + res.z * res.z + res.w * res.w;
    if (lenSq > 1e-12f)
    {
        const float invLen = 1.0f / std::sqrt(lenSq);
        res.x *= invLen;
        res.y *= invLen;
        res.z *= invLen;
        res.w *= invLen;
    }
    else
    {
        res = a;
    }
    return res;
}

inline void D3SlerpMat3(const float a[9], const float b[9], float alpha, float out[9])
{
    D3QuatToMat3(D3SlerpQuat(D3Mat3ToQuat(a), D3Mat3ToQuat(b), alpha), out);
}

// Matches Doom 3 idMat3::ToAngles().
inline void D3Mat3ToAngles(const float m[9], float &pitchDeg, float &yawDeg, float &rollDeg)
{
    const float sp = D3Clamp(m[2], -1.0f, 1.0f);
    const double theta = -std::asin(static_cast<double>(sp));
    const double cp = std::cos(theta);
    if (cp > 8192.0 * 1.192092896e-07)
    {
        pitchDeg = static_cast<float>(theta) * kD3InterpRadToDeg;
        yawDeg = std::atan2(m[1], m[0]) * kD3InterpRadToDeg;
        rollDeg = std::atan2(m[5], m[8]) * kD3InterpRadToDeg;
    }
    else
    {
        pitchDeg = static_cast<float>(theta) * kD3InterpRadToDeg;
        yawDeg = -std::atan2(m[3], m[4]) * kD3InterpRadToDeg;
        rollDeg = 0.0f;
    }
}

// Matches Doom 3 idAngles::ToMat3().
inline void D3AnglesToMat3(float pitchDeg, float yawDeg, float rollDeg, float out[9])
{
    const float yr = yawDeg * kD3InterpDegToRad;
    const float pr = pitchDeg * kD3InterpDegToRad;
    const float rr = rollDeg * kD3InterpDegToRad;

    const float sy = std::sin(yr);
    const float cy = std::cos(yr);
    const float sp = std::sin(pr);
    const float cp = std::cos(pr);
    const float sr = std::sin(rr);
    const float cr = std::cos(rr);

    out[0] = cp * cy;
    out[1] = cp * sy;
    out[2] = -sp;

    out[3] = sr * sp * cy - cr * sy;
    out[4] = sr * sp * sy + cr * cy;
    out[5] = sr * cp;

    out[6] = cr * sp * cy + sr * sy;
    out[7] = cr * sp * sy - sr * cy;
    out[8] = cr * cp;
}

inline void D3ApplyAnglesDeltaMat3(const float baseAxis[9], float deltaYawDeg, float deltaPitchDeg,
                                   float maxPitchDeg, float outAxis[9])
{
    float pitch = 0.0f;
    float yaw = 0.0f;
    float roll = 0.0f;
    D3Mat3ToAngles(baseAxis, pitch, yaw, roll);
    yaw = D3NormalizeAngle180(yaw + deltaYawDeg);
    pitch = D3Clamp(pitch + deltaPitchDeg, -maxPitchDeg, maxPitchDeg);
    D3AnglesToMat3(pitch, yaw, roll, outAxis);
}

inline bool D3IsUprightCameraAxis(const float axis[9])
{
    // viewaxis[1] (left) has z == 0 for upright cameras across all pitches in [-89, +89];
    // allow moderate viewBob/kick roll while rejecting death tilt or tilted gravity.
    return std::isfinite(axis[5]) && std::fabs(axis[5]) < 0.35f && axis[8] > 0.0f;
}

inline bool D3CanInterpolateTicPair(bool hasPrev, int prevTic, int currTic, int activeGameTic)
{
    return hasPrev && (currTic == activeGameTic) && ((currTic - prevTic) == 1);
}

inline bool D3CanInterpolateFpvLocalPose(bool camHasPrev, int camPrevTic, int camCurrTic,
                                         bool entHasPrev, int entPrevTic, int entCurrTic,
                                         int activeGameTic)
{
    return D3CanInterpolateTicPair(camHasPrev, camPrevTic, camCurrTic, activeGameTic) &&
           D3CanInterpolateTicPair(entHasPrev, entPrevTic, entCurrTic, activeGameTic);
}

// Interpolates an FPV camera between prev and curr tic poses while removing the mouse look
// component from the 1-tic lag and adding live sub-tic mouse deltas with zero backward snap.
inline void D3ComputeInterpolatedFpvCamera(const float prevOrg[3], const float prevAxis[9],
                                           const float currOrg[3], const float currAxis[9],
                                           float alpha, bool applyLiveMouse,
                                           float ticMouseYawDeg, float ticMousePitchDeg,
                                           float subTicYawDeg, float subTicPitchDeg,
                                           float outOrg[3], float outAxis[9],
                                           float maxPitchDeg = 89.0f)
{
    const float t = D3Clamp(alpha, 0.0f, 1.0f);
    D3LerpVec3(prevOrg, currOrg, t, outOrg);

    if (!applyLiveMouse)
    {
        D3SlerpMat3(prevAxis, currAxis, t, outAxis);
        return;
    }

    float prevPitch = 0.0f, prevYaw = 0.0f, prevRoll = 0.0f;
    float currPitch = 0.0f, currYaw = 0.0f, currRoll = 0.0f;
    D3Mat3ToAngles(prevAxis, prevPitch, prevYaw, prevRoll);
    D3Mat3ToAngles(currAxis, currPitch, currYaw, currRoll);

    const float minPrevPitch = D3Min(-maxPitchDeg, prevPitch);
    const float maxPrevPitch = D3Max(maxPitchDeg, prevPitch);
    const float prevMouseYaw = D3NormalizeAngle180(prevYaw + ticMouseYawDeg);
    const float prevMousePitch = D3Clamp(prevPitch + ticMousePitchDeg, minPrevPitch, maxPrevPitch);

    const float basePitch = prevMousePitch + t * (currPitch - prevMousePitch);
    const float baseYaw = D3NormalizeAngle180(prevMouseYaw + t * D3AngleDelta180(prevMouseYaw, currYaw));
    const float baseRoll = D3NormalizeAngle180(prevRoll + t * D3AngleDelta180(prevRoll, currRoll));

    const float minPitch = D3Min(-maxPitchDeg, basePitch);
    const float maxPitch = D3Max(maxPitchDeg, basePitch);
    const float finalYaw = D3NormalizeAngle180(baseYaw + subTicYawDeg);
    const float finalPitch = D3Clamp(basePitch + subTicPitchDeg, minPitch, maxPitch);
    D3AnglesToMat3(finalPitch, finalYaw, baseRoll, outAxis);
}

// Re-projects a camera-attached entity or light (e.g. FPV weapon, flashlight, muzzle flash)
// from prev/curr camera-local space into the live interpolated camera's world space.
inline void D3InterpolateCameraRelativePose(const float prevCamOrg[3], const float prevCamAxis[9],
                                            const float currCamOrg[3], const float currCamAxis[9],
                                            const float renderedCamOrg[3], const float renderedCamAxis[9],
                                            const float entPrevOrg[3], const float entPrevAxis[9],
                                            const float entCurrOrg[3], const float entCurrAxis[9],
                                            float alpha,
                                            float outOrg[3], float outAxis[9])
{
    auto worldToLocalOrg = [](const float camOrg[3], const float camAxis[9],
                              const float entOrg[3], float outLocal[3]) {
        const float d[3] = {
            entOrg[0] - camOrg[0],
            entOrg[1] - camOrg[1],
            entOrg[2] - camOrg[2],
        };
        for (int c = 0; c < 3; ++c)
        {
            const float *row = &camAxis[c * 3];
            outLocal[c] = d[0] * row[0] + d[1] * row[1] + d[2] * row[2];
        }
    };
    auto worldToLocalAxis = [](const float camAxis[9], const float entAxis[9], float outLocal[9]) {
        // Row-vector convention: local = ent * transpose(cam)
        for (int r = 0; r < 3; ++r)
        {
            const float *er = &entAxis[r * 3];
            for (int c = 0; c < 3; ++c)
            {
                const float *cr = &camAxis[c * 3];
                outLocal[r * 3 + c] = er[0] * cr[0] + er[1] * cr[1] + er[2] * cr[2];
            }
        }
    };

    float localPrevOrg[3]{};
    float localCurrOrg[3]{};
    float localOrg[3]{};
    worldToLocalOrg(prevCamOrg, prevCamAxis, entPrevOrg, localPrevOrg);
    worldToLocalOrg(currCamOrg, currCamAxis, entCurrOrg, localCurrOrg);
    D3LerpVec3(localPrevOrg, localCurrOrg, alpha, localOrg);

    for (int k = 0; k < 3; ++k)
    {
        outOrg[k] = renderedCamOrg[k] +
                    localOrg[0] * renderedCamAxis[0 * 3 + k] +
                    localOrg[1] * renderedCamAxis[1 * 3 + k] +
                    localOrg[2] * renderedCamAxis[2 * 3 + k];
    }

    float localPrevAxis[9]{};
    float localCurrAxis[9]{};
    float localAxis[9]{};
    worldToLocalAxis(prevCamAxis, entPrevAxis, localPrevAxis);
    worldToLocalAxis(currCamAxis, entCurrAxis, localCurrAxis);
    D3SlerpMat3(localPrevAxis, localCurrAxis, alpha, localAxis);

    // world = local * renderedCam
    for (int r = 0; r < 3; ++r)
    {
        for (int k = 0; k < 3; ++k)
        {
            outAxis[r * 3 + k] = localAxis[r * 3 + 0] * renderedCamAxis[0 * 3 + k] +
                                 localAxis[r * 3 + 1] * renderedCamAxis[1 * 3 + k] +
                                 localAxis[r * 3 + 2] * renderedCamAxis[2 * 3 + k];
        }
    }
}

// Blends two Doom 3 idJointMat (3x4 transposed rotation + translation:
// [m00, m10, m20, tx,  m01, m11, m21, ty,  m02, m12, m22, tz]).
inline void D3BlendJointMat(const float prevMat[12], const float currMat[12],
                            float alpha, float outMat[12])
{
    const float t = D3Clamp(alpha, 0.0f, 1.0f);
    if (t <= 0.0f)
    {
        for (int i = 0; i < 12; ++i)
        {
            outMat[i] = prevMat[i];
        }
        return;
    }
    if (t >= 1.0f)
    {
        for (int i = 0; i < 12; ++i)
        {
            outMat[i] = currMat[i];
        }
        return;
    }

    float prevRot[9]{};
    float currRot[9]{};
    float outRot[9]{};
    for (int r = 0; r < 3; ++r)
    {
        for (int c = 0; c < 3; ++c)
        {
            prevRot[r * 3 + c] = prevMat[c * 4 + r];
            currRot[r * 3 + c] = currMat[c * 4 + r];
        }
    }

    D3SlerpMat3(prevRot, currRot, t, outRot);

    for (int r = 0; r < 3; ++r)
    {
        for (int c = 0; c < 3; ++c)
        {
            outMat[c * 4 + r] = outRot[r * 3 + c];
        }
    }
    outMat[3] = prevMat[3] + (currMat[3] - prevMat[3]) * t;
    outMat[7] = prevMat[7] + (currMat[7] - prevMat[7]) * t;
    outMat[11] = prevMat[11] + (currMat[11] - prevMat[11]) * t;
}

inline void D3BlendJointMats(const float *prevMats, const float *currMats,
                             size_t jointCount, float alpha, float *outMats)
{
    for (size_t i = 0; i < jointCount; ++i)
    {
        D3BlendJointMat(prevMats + i * 12u, currMats + i * 12u, alpha, outMats + i * 12u);
    }
}

inline bool D3JointMatsDiffer(const float *a, const float *b, size_t jointCount, float eps = 1e-5f)
{
    const size_t total = jointCount * 12u;
    for (size_t i = 0; i < total; ++i)
    {
        if (std::fabs(a[i] - b[i]) > eps)
        {
            return true;
        }
    }
    return false;
}

// Preserves exact integer mouse counts for 60 Hz usercmd_t while exposing immediate
// sub-tic angular deltas for high-Hz camera rendering.
struct D3SubTicMouseState
{
    int pendingTicDx = 0;
    int pendingTicDy = 0;
    float subTicYawDeg = 0.0f;
    float subTicPitchDeg = 0.0f;
    float lastTicYawDeg = 0.0f;
    float lastTicPitchDeg = 0.0f;

    void AddRawMotion(int dx, int dy, float yawDegPerCount, float pitchDegPerCount,
                      bool accumulateYaw, bool accumulatePitch)
    {
        pendingTicDx += dx;
        pendingTicDy += dy;
        if (accumulateYaw)
        {
            subTicYawDeg += yawDegPerCount * static_cast<float>(dx);
        }
        if (accumulatePitch)
        {
            subTicPitchDeg += pitchDegPerCount * static_cast<float>(dy);
        }
    }

    void ConsumePendingCounts(int &outDx, int &outDy)
    {
        outDx = pendingTicDx;
        outDy = pendingTicDy;
        pendingTicDx = 0;
        pendingTicDy = 0;
    }

    void BeginTicConsume()
    {
        lastTicYawDeg = 0.0f;
        lastTicPitchDeg = 0.0f;
    }

    void RecordTicConsumedAngles(float deltaYawDeg, float deltaPitchDeg, bool clearSubTic)
    {
        lastTicYawDeg += deltaYawDeg;
        lastTicPitchDeg += deltaPitchDeg;
        if (clearSubTic)
        {
            subTicYawDeg = 0.0f;
            subTicPitchDeg = 0.0f;
        }
    }

    void ResetSubTicOnly()
    {
        subTicYawDeg = 0.0f;
        subTicPitchDeg = 0.0f;
        lastTicYawDeg = 0.0f;
        lastTicPitchDeg = 0.0f;
    }

    void Reset()
    {
        pendingTicDx = 0;
        pendingTicDy = 0;
        ResetSubTicOnly();
    }
};

template <size_t N>
struct D3SubTicButtonLatch
{
    uint8_t latchedDown[N]{};

    void OnKey(int action, bool down, bool inhibited)
    {
        if (down && !inhibited && action >= 0 && static_cast<size_t>(action) < N)
        {
            latchedDown[static_cast<size_t>(action)] = 1u;
        }
    }

    int EffectiveState(int action, int heldCount) const
    {
        if (heldCount > 0)
        {
            return heldCount;
        }
        if (action >= 0 && static_cast<size_t>(action) < N &&
            latchedDown[static_cast<size_t>(action)] != 0u)
        {
            return 1;
        }
        return 0;
    }

    void Clear()
    {
        for (size_t i = 0; i < N; ++i)
        {
            latchedDown[i] = 0u;
        }
    }
};

#endif // __D3_RENDER_INTERP_CORE_H__

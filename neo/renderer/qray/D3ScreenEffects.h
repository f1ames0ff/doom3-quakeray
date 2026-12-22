#pragma once

#include <qray/qray.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>

// Pure C++20 helpers for QuakeRay native screen-space feedback effects and legacy
// RC_COPY_RENDER scratch-buffer filtering. Shared between QrayBackend.cpp and D3ParityTests.cpp.

inline bool ShouldIgnoreQrayCopyRenderTarget(const char *imageName)
{
    if (!imageName || imageName[0] == '\0')
    {
        return true;
    }
    auto ieq = [](const char *a, const char *b) {
        while (*a && *b)
        {
            if (std::tolower(static_cast<unsigned char>(*a)) !=
                std::tolower(static_cast<unsigned char>(*b)))
            {
                return false;
            }
            ++a;
            ++b;
        }
        return *a == '\0' && *b == '\0';
    };
    return ieq(imageName, "_scratch") || ieq(imageName, "_scratch2") ||
           ieq(imageName, "_currentRender") || ieq(imageName, "_currentDepth") ||
           ieq(imageName, "_accum");
}

struct D3QrayScreenPostState
{
    float damageIntensity = 0.0f;
    float chromaticAberration = 0.0f;
    float tintIntensity = 0.0f;
    float tintColor[3] = { 1.0f, 1.0f, 1.0f };
    float suitIntensity = 0.0f;
    float waveIntensity = 0.0f;
};

inline float ClampFinite01(float v)
{
    return std::isfinite(v) ? std::clamp(v, 0.0f, 1.0f) : 0.0f;
}

inline void ApplyD3ScreenEffectsToPostParams(const D3QrayScreenPostState &fx,
                                             QrPostEffectsGameplayFeedback &outFeedback,
                                             QrPostEffectColorTint &outColorTint,
                                             QrPostEffectWaves &outWaves,
                                             QrPostEffectChromaticAberration *ioOpticalCa,
                                             QrDrawFramePostEffectsParams &ioPostEffects)
{
    const float dmg = ClampFinite01(fx.damageIntensity);
    const float ca = ClampFinite01(fx.chromaticAberration);
    const float suit = ClampFinite01(fx.suitIntensity);
    const float tint = std::isfinite(fx.tintIntensity) ? std::clamp(fx.tintIntensity, 0.0f, 0.6f) : 0.0f;
    const float wave = ClampFinite01(fx.waveIntensity);

    if (dmg > 0.001f || suit > 0.001f)
    {
        outFeedback = QrPostEffectsGameplayFeedback{};
        outFeedback.damage = dmg;
        outFeedback.aberration = ca;
        outFeedback.suit = suit;
        ioPostEffects.pGameplayFeedback = &outFeedback;
    }
    else
    {
        ioPostEffects.pGameplayFeedback = nullptr;
    }

    // Pure chromatic pulse without active damage (e.g. Berserk / InfluenceVision) drives
    // the SDK's radial optical CA pass without forcing a red damage vignette.
    if (ca > 0.001f && dmg <= 0.001f && ioOpticalCa != nullptr)
    {
        const float existing = (ioOpticalCa->isActive != QR_FALSE && std::isfinite(ioOpticalCa->intensity))
                                   ? std::max(0.0f, ioOpticalCa->intensity)
                                   : 0.0f;
        ioOpticalCa->isActive = QR_TRUE;
        ioOpticalCa->transitionDurationIn = 0.05f;
        ioOpticalCa->transitionDurationOut = 0.25f;
        ioOpticalCa->intensity = std::max(existing, ca);
        ioPostEffects.pChromaticAberration = ioOpticalCa;
    }

    if (tint > 0.001f)
    {
        outColorTint = QrPostEffectColorTint{};
        outColorTint.isActive = QR_TRUE;
        outColorTint.transitionDurationIn = 0.08f;
        outColorTint.transitionDurationOut = 0.25f;
        outColorTint.intensity = tint;
        outColorTint.color.data[0] = ClampFinite01(fx.tintColor[0]);
        outColorTint.color.data[1] = ClampFinite01(fx.tintColor[1]);
        outColorTint.color.data[2] = ClampFinite01(fx.tintColor[2]);
        ioPostEffects.pColorTint = &outColorTint;
    }
    else
    {
        ioPostEffects.pColorTint = nullptr;
    }

    if (wave > 0.001f)
    {
        outWaves = QrPostEffectWaves{};
        outWaves.isActive = QR_TRUE;
        outWaves.transitionDurationIn = 0.1f;
        outWaves.transitionDurationOut = 0.3f;
        outWaves.amplitude = 0.006f * wave;
        outWaves.speed = 4.0f;
        outWaves.xMultiplier = 2.5f;
        ioPostEffects.pWaves = &outWaves;
    }
    else
    {
        ioPostEffects.pWaves = nullptr;
    }
}

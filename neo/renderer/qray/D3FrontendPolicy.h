#ifndef __D3_FRONTEND_POLICY_H__
#define __D3_FRONTEND_POLICY_H__

// Pure policy helpers deciding which legacy OpenGL frontend stages are skipped
// when QuakeRay path tracing owns scene lighting, shadows, and reflections.
// Compiled by both C++11 core renderer translation units and C++20 Qray tests.

struct D3GlFrontendPolicy
{
    bool runLightScissorsAndInteractions;
    bool runModelInteractions;
    bool runRemoveUnnecessaryViewLights;
    bool runSubViews;
    bool runGenerateAllInteractions;
    bool uploadAmbientAndIndexCache;
};

static inline D3GlFrontendPolicy ResolveD3GlFrontendPolicy(bool useQuakeRay)
{
    const bool legacyGl = !useQuakeRay;
    D3GlFrontendPolicy policy;
    policy.runLightScissorsAndInteractions = legacyGl;
    policy.runModelInteractions = legacyGl;
    policy.runRemoveUnnecessaryViewLights = legacyGl;
    policy.runSubViews = legacyGl;
    policy.runGenerateAllInteractions = legacyGl;
    policy.uploadAmbientAndIndexCache = legacyGl;
    return policy;
}

struct D3QrayAmbientPrep
{
    bool deriveTangentsNoPlanes;
    bool touchFallbackAmbientCache;
};

// In QuakeRay mode R_CreateAmbientCache is skipped, so deform shaders that rely
// on source normals/tangents still get tangents derived (without shadow face planes),
// and fallback vertexCache-only surfaces keep their ambientCache alive.
static inline D3QrayAmbientPrep ResolveD3QrayAmbientPrep(bool hasDeform,
                                                         bool tangentsCalculated,
                                                         bool hasVerts,
                                                         bool hasAmbientCache)
{
    D3QrayAmbientPrep prep;
    prep.deriveTangentsNoPlanes = hasDeform && !tangentsCalculated && hasVerts;
    prep.touchFallbackAmbientCache = !hasVerts && hasAmbientCache;
    return prep;
}

#endif // __D3_FRONTEND_POLICY_H__

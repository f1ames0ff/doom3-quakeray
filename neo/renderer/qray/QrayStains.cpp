#include "sys/platform.h"
#include "framework/Common.h"
#include "framework/CVarSystem.h"
#include "framework/File.h"
#include "renderer/tr_local.h"
#include "renderer/qray/D3Proc.h"
#include "renderer/qray/QrayBackend.h"
#include "renderer/qray/QrayScene.h"
#include "renderer/qray/QrayStains.h"
#include "renderer/qray/QrayStainsCore.h"

#include <EditorSceneRuntime.h>
#include <EditorSpatial.h>
#include <qray/qray.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <vector>

idCVar r_qraySurfaceStains("r_qraySurfaceStains", "1", CVAR_RENDERER | CVAR_ARCHIVE | CVAR_BOOL,
                           "QuakeRay persistent RT surface stains for combat blood/scorch decals (0=classic decals)");

namespace
{

constexpr uint32_t kMaxStampsPerFlush = 128u;
constexpr float kMaxStampRadiusMeters = 0.40f;
constexpr float kEditorUnitsPerMeterF = 40.0f;
constexpr uint8_t kSavegameChunkMagic[8] = { 'Q', 'R', 'S', 'T', 'N', 'S', 'A', 'V' };
constexpr uint32_t kMaxSavegameChunkBytes = 32u * 1024u * 1024u;

std::mutex g_stainMutex;
std::mutex g_rayMutex;
D3SceneRayAccelerator g_rayAccel;
std::vector<qrayd3::StainRecord> g_journal;
size_t g_submittedCount = 0;
double g_simTimeSeconds = 0.0;
bool g_clearPending = false;
bool g_cvarDisabled = false;
std::atomic<uint32_t> g_serialCounter{ 1u };

struct KindParams
{
    QrSurfaceStainKind kind = QR_SURFACE_STAIN_NONE;
    float opacity = 0.0f;
    float wetness = 0.0f;
    float heat = 0.0f;
    float color[3] = { 0.0f, 0.0f, 0.0f };
};

KindParams ResolveKindParams(const char *materialName, QrSurfaceStainKind kind)
{
    KindParams p{};
    p.kind = kind;
    switch (kind)
    {
    case QR_SURFACE_STAIN_BLOOD:
        p.opacity = 0.68f;
        p.wetness = 0.92f;
        p.heat = 0.0f;
        p.color[0] = 0.068f;
        p.color[1] = 0.0f;
        p.color[2] = 0.0f;
        break;
    case QR_SURFACE_STAIN_SCORCH:
    {
        char lower[512];
        size_t n = 0;
        if (materialName)
        {
            for (const char *s = materialName; *s && n + 1u < sizeof(lower); ++s)
            {
                lower[n++] = static_cast<char>(std::tolower(static_cast<unsigned char>(*s)));
            }
        }
        lower[n] = '\0';
        p.opacity = 0.75f;
        p.wetness = 0.0f;
        p.heat = (std::strstr(lower, "plasma") != nullptr) ? 0.55f
                 : ((std::strstr(lower, "bfg") != nullptr) ? 0.40f : 0.32f);
        p.color[0] = 0.022f;
        p.color[1] = 0.020f;
        p.color[2] = 0.018f;
        break;
    }
    case QR_SURFACE_STAIN_ACID:
        p.opacity = 0.45f;
        p.wetness = 0.80f;
        p.heat = 0.0f;
        p.color[0] = 0.009f;
        p.color[1] = 0.0375f;
        p.color[2] = 0.0025f;
        break;
    case QR_SURFACE_STAIN_LAVA:
        p.opacity = 0.42f;
        p.wetness = 0.0f;
        p.heat = 0.95f;
        p.color[0] = 0.065f;
        p.color[1] = 0.058f;
        p.color[2] = 0.052f;
        break;
    case QR_SURFACE_STAIN_WATER:
        p.opacity = 0.0f;
        p.wetness = 0.85f;
        p.heat = 0.0f;
        p.color[0] = 0.0f;
        p.color[1] = 0.0f;
        p.color[2] = 0.0f;
        break;
    default:
        p.opacity = 0.65f;
        p.wetness = 0.35f;
        p.heat = 0.0f;
        p.color[0] = 0.03f;
        p.color[1] = 0.025f;
        p.color[2] = 0.02f;
        break;
    }
    return p;
}

uint32_t HashStainSeed(uint32_t x)
{
    x ^= x >> 16u;
    x *= 0x7FEB352Du;
    x ^= x >> 15u;
    x *= 0x846CA68Bu;
    x ^= x >> 16u;
    return x;
}

float Rand01(uint32_t x)
{
    return static_cast<float>(HashStainSeed(x) & 0xFFFFFFu) / static_cast<float>(0x1000000u);
}

void BakeRecordDecayLocked(qrayd3::StainRecord &rec, double nowSec)
{
    rec.info.wetness = qrayd3::StainEffectiveWetness(rec, nowSec);
    rec.info.heat = qrayd3::StainEffectiveHeat(rec, nowSec);
    rec.stampTimeSec = nowSec;
}

void EnqueueStainRecords(std::vector<qrayd3::StainRecord> &pending)
{
    if (pending.empty())
    {
        return;
    }
    std::lock_guard<std::mutex> lock(g_stainMutex);
    const double now = g_simTimeSeconds;
    for (qrayd3::StainRecord &rec : pending)
    {
        rec.stampTimeSec = now;
        g_journal.push_back(rec);
    }
    if (g_journal.size() > qrayd3::kMaxStainJournalRecords)
    {
        const size_t excess = g_journal.size() - qrayd3::kMaxStainJournalRecords;
        g_journal.erase(g_journal.begin(), g_journal.begin() + static_cast<std::ptrdiff_t>(excess));
        g_submittedCount = (g_submittedCount > excess) ? (g_submittedCount - excess) : 0u;
    }
}

void EnsureStainRayAccelLocked(const EditorScene &scene)
{
    if (g_rayAccel.surfacesPtr != scene.surfaces.data() ||
        g_rayAccel.surfaceCount != scene.surfaces.size() ||
        g_rayAccel.surfaceAabbs.size() != scene.surfaces.size())
    {
        BuildD3SceneRayAccelerator(scene, g_rayAccel);
    }
}

bool TraceStaticStainSurfaceLocked(const EditorScene &scene, const idVec3 &rayOriginUnits,
                                   const idVec3 &rayDirUnits, float maxDistUnits,
                                   bool requireFrontFace, idVec3 &outPointUnits,
                                   idVec3 &outNormal)
{
    if (maxDistUnits <= 0.01f)
    {
        return false;
    }
    const float origin[3] = { rayOriginUnits.x, rayOriginUnits.y, rayOriginUnits.z };
    const float dir[3] = { rayDirUnits.x, rayDirUnits.y, rayDirUnits.z };
    D3SceneProbeHit hit;
    if (!ProbeD3EditorSceneRayFast(scene, g_rayAccel, origin, dir, maxDistUnits, hit, true))
    {
        return false;
    }
    if (hit.isSky || hit.isWater || hit.isGlass)
    {
        return false;
    }
    if (requireFrontFace && !hit.frontFace)
    {
        return false;
    }
    outPointUnits.Set(hit.hitPoint[0], hit.hitPoint[1], hit.hitPoint[2]);
    if (requireFrontFace)
    {
        outNormal.Set(hit.surfaceNormal[0], hit.surfaceNormal[1], hit.surfaceNormal[2]);
    }
    else
    {
        outNormal.Set(hit.hitNormal[0], hit.hitNormal[1], hit.hitNormal[2]);
    }
    return true;
}

// Finds the actual static-world surface a decal projection lands on. This is
// required for projections whose origin is not a collision point (barrel
// burnmarks, func_splat, FX decals) and gives the exact geometric normal used
// by the surface-stain tile lookup.
bool TraceStaticStainSurface(const idVec3 &rayOriginUnits, const idVec3 &rayDirUnits,
                             float maxDistUnits, idVec3 &outPointUnits, idVec3 &outNormal)
{
    if (!QrayScene_HasLoadedWorld() || maxDistUnits <= 0.01f)
    {
        return false;
    }
    EditorSceneRuntime &runtime = QrayScene_GetRuntime();
    const EditorScene &scene = runtime.scene;
    if (scene.surfaces.empty())
    {
        return false;
    }

    std::lock_guard<std::mutex> rayLock(g_rayMutex);
    EnsureStainRayAccelLocked(scene);
    return TraceStaticStainSurfaceLocked(scene, rayOriginUnits, rayDirUnits, maxDistUnits, false,
                                         outPointUnits, outNormal);
}

// Jolt chunk impact events carry a contact position but no geometric normal.
// Probe a compact shell of rays around the contact point and keep the closest
// front-facing static surface triangle, using its CCW geometric (outward)
// normal rather than the ray-facing flip from the generic ray probe.
bool TraceStaticStainSurfaceNear(const idVec3 &pointUnits, idVec3 &outPointUnits,
                                 idVec3 &outNormal)
{
    if (!QrayScene_HasLoadedWorld() || !std::isfinite(pointUnits.x) ||
        !std::isfinite(pointUnits.y) || !std::isfinite(pointUnits.z))
    {
        return false;
    }
    EditorSceneRuntime &runtime = QrayScene_GetRuntime();
    const EditorScene &scene = runtime.scene;
    if (scene.surfaces.empty())
    {
        return false;
    }

    static const idVec3 kDirs[] = {
        idVec3(1, 0, 0), idVec3(-1, 0, 0),
        idVec3(0, 1, 0), idVec3(0, -1, 0),
        idVec3(0, 0, 1), idVec3(0, 0, -1),
        idVec3(1, 1, 1), idVec3(-1, 1, 1), idVec3(1, -1, 1), idVec3(-1, -1, 1),
        idVec3(1, 1, -1), idVec3(-1, 1, -1), idVec3(1, -1, -1), idVec3(-1, -1, -1),
    };

    std::lock_guard<std::mutex> rayLock(g_rayMutex);
    EnsureStainRayAccelLocked(scene);

    bool found = false;
    float bestDistSq = 1e30f;
    idVec3 bestPoint;
    idVec3 bestNormal;

    const float offsets[] = { 6.0f, 14.0f };
    for (float offset : offsets)
    {
        for (const idVec3 &rawDir : kDirs)
        {
            idVec3 dir = rawDir;
            if (dir.Normalize() < 1e-4f)
            {
                continue;
            }
            const idVec3 origin = pointUnits + dir * offset;
            idVec3 hitPoint;
            idVec3 hitNormal;
            if (!TraceStaticStainSurfaceLocked(scene, origin, -dir, offset * 2.0f, true,
                                               hitPoint, hitNormal))
            {
                continue;
            }
            const float nLen = hitNormal.Normalize();
            if (nLen < 1e-4f || hitNormal * dir < 0.25f)
            {
                continue;
            }
            const idVec3 delta = hitPoint - pointUnits;
            const float distSq = delta.LengthSqr();
            if (!std::isfinite(distSq))
            {
                continue;
            }
            if (!found || distSq < bestDistSq)
            {
                found = true;
                bestDistSq = distSq;
                bestPoint = hitPoint;
                bestNormal = hitNormal;
            }
            if (bestDistSq <= 4.0f)
            {
                break;
            }
        }
        if (found)
        {
            break;
        }
    }
    if (!found)
    {
        return false;
    }
    outPointUnits = bestPoint;
    outNormal = bestNormal;
    return true;
}

} // namespace

bool QrayStains_IsEnabled(void)
{
    return R_UseQuakeRay() && r_qraySurfaceStains.GetBool();
}

bool QrayStains_ShouldConvertMaterial(const char *materialName)
{
    if (!materialName || materialName[0] == '\0' || !QrayStains_IsEnabled())
    {
        return false;
    }
    return qrayd3::ClassifyStainMaterial(materialName) != QR_SURFACE_STAIN_NONE;
}

bool QrayStains_StampDecal(const idFixedWinding &winding, const idVec3 &projectionOrigin,
                           bool parallel, float fadeDepth, const idMaterial *material)
{
    (void)fadeDepth;
    if (!material)
    {
        return false;
    }
    const char *materialName = material->GetName();
    if (!QrayStains_ShouldConvertMaterial(materialName))
    {
        return false;
    }
    const QrSurfaceStainKind kind = qrayd3::ClassifyStainMaterial(materialName);
    const KindParams params = ResolveKindParams(materialName, kind);

    const int numPoints = winding.GetNumPoints();
    if (numPoints < 4)
    {
        return false;
    }

    idVec3 pts[4];
    for (int i = 0; i < 4; ++i)
    {
        pts[i] = winding[i].ToVec3();
    }

    idVec3 centroid(0.0f, 0.0f, 0.0f);
    for (int i = 0; i < 4; ++i)
    {
        centroid += pts[i];
    }
    centroid *= 0.25f;

    idVec3 derivedNormal = projectionOrigin - centroid;
    const float projDistance = derivedNormal.Normalize();
    if (projDistance < 1e-5f)
    {
        idPlane windingPlane;
        winding.GetPlane(windingPlane);
        derivedNormal = windingPlane.Normal();
        if (derivedNormal.Normalize() < 1e-5f)
        {
            return false;
        }
    }
    const idVec3 rayDir = -derivedNormal;

    idVec3 hitPointUnits;
    idVec3 normal;
    if (parallel)
    {
        if (!TraceStaticStainSurface(projectionOrigin, rayDir, projDistance + 0.05f,
                                     hitPointUnits, normal))
        {
            return false;
        }
    }
    else
    {
        // Non-parallel projection originates on the surface itself.
        hitPointUnits = projectionOrigin;
        normal = derivedNormal;
    }
    if (!std::isfinite(hitPointUnits.x) || !std::isfinite(hitPointUnits.y) ||
        !std::isfinite(hitPointUnits.z) || !std::isfinite(normal.x) ||
        !std::isfinite(normal.y) || !std::isfinite(normal.z))
    {
        return false;
    }

    idVec3 tangentU = pts[1] - pts[0];
    idVec3 tangentV = pts[3] - pts[0];
    float lenU = tangentU.Normalize();
    float lenV = tangentV.Normalize();
    if (lenU < 1e-4f || lenV < 1e-4f)
    {
        return false;
    }
    tangentU -= normal * (tangentU * normal);
    tangentV -= normal * (tangentV * normal);
    if (tangentU.Normalize() < 1e-4f)
    {
        return false;
    }
    tangentV -= tangentU * (tangentV * tangentU);
    if (tangentV.Normalize() < 1e-4f)
    {
        tangentV = normal.Cross(tangentU);
        if (tangentV.Normalize() < 1e-4f)
        {
            return false;
        }
    }

    // Winding edge lengths are the decal's full width/height in Quake units.
    const float halfWidthUnits = 0.25f * (lenU + lenV);
    const float halfWidthMeters = EditorMetersLength(halfWidthUnits);
    const float hitMeters[3] = {
        EditorMetersLength(hitPointUnits.x),
        EditorMetersLength(hitPointUnits.y),
        EditorMetersLength(hitPointUnits.z),
    };

    float desiredRadius = 0.25f;
    switch (kind)
    {
    case QR_SURFACE_STAIN_BLOOD:
    case QR_SURFACE_STAIN_ACID:
        desiredRadius = std::clamp(halfWidthMeters * 0.85f, 0.06f, 0.80f);
        break;
    case QR_SURFACE_STAIN_SCORCH:
        desiredRadius = std::clamp(halfWidthMeters * 0.70f, 0.12f, 1.60f);
        break;
    case QR_SURFACE_STAIN_LAVA:
        desiredRadius = std::clamp(halfWidthMeters * 0.70f, 0.10f, 1.20f);
        break;
    default:
        desiredRadius = std::clamp(halfWidthMeters * 0.75f, 0.06f, 1.00f);
        break;
    }

    float stampRadius = desiredRadius;
    int stampCount = 1;
    float maxOffsetMeters = 0.0f;
    if (desiredRadius > kMaxStampRadiusMeters * 0.98f)
    {
        stampRadius = kMaxStampRadiusMeters * 0.94f;
        const float ratio = desiredRadius / stampRadius;
        stampCount = std::clamp(static_cast<int>(std::ceil(ratio * ratio)), 2, 16);
        maxOffsetMeters = std::max(0.0f, desiredRadius - stampRadius * 0.75f);
    }
    stampRadius = std::clamp(stampRadius, 0.015f, kMaxStampRadiusMeters);

    const uint32_t serial = g_serialCounter.fetch_add(1u);
    const float phase = Rand01(serial * 0x9E3779B9u) * 6.28318530718f;

    std::vector<qrayd3::StainRecord> pending;
    pending.reserve(static_cast<size_t>(stampCount));
    for (int i = 0; i < stampCount; ++i)
    {
        const uint32_t stampSeed = serial ^ (static_cast<uint32_t>(i + 1) * 0x85EBCA6Bu);
        float offset = 0.0f;
        float angle = phase;
        if (stampCount > 1)
        {
            constexpr float kGoldenAngle = 2.39996322973f;
            angle = phase + static_cast<float>(i) * kGoldenAngle;
            offset = maxOffsetMeters * std::sqrt((static_cast<float>(i) + 0.5f) /
                                                 static_cast<float>(stampCount));
        }

        idVec3 posMeters(hitMeters[0], hitMeters[1], hitMeters[2]);
        posMeters += tangentU * (std::cos(angle) * offset);
        posMeters += tangentV * (std::sin(angle) * offset);

        qrayd3::StainRecord rec{};
        QrSurfaceStainInfo &info = rec.info;
        info.position.data[0] = posMeters.x;
        info.position.data[1] = posMeters.y;
        info.position.data[2] = posMeters.z;
        info.normal.data[0] = normal.x;
        info.normal.data[1] = normal.y;
        info.normal.data[2] = normal.z;
        info.velocity.data[0] = 0.0f;
        info.velocity.data[1] = 0.0f;
        info.velocity.data[2] = 0.0f;

        float radiusJitter = 1.0f;
        if (stampCount > 1)
        {
            radiusJitter = 0.84f + 0.16f * Rand01(stampSeed + 11u);
        }
        info.radius = std::clamp(stampRadius * radiusJitter, 0.015f, kMaxStampRadiusMeters);
        info.color.data[0] = params.color[0];
        info.color.data[1] = params.color[1];
        info.color.data[2] = params.color[2];

        const float opacityScale = (stampCount > 1)
                                       ? (0.78f + 0.22f * Rand01(stampSeed + 23u))
                                       : 1.0f;
        info.opacity = std::clamp(params.opacity * opacityScale, 0.0f, 1.0f);
        info.wetness = std::clamp(
            params.wetness * ((stampCount > 1) ? (0.90f + 0.10f * Rand01(stampSeed + 37u)) : 1.0f),
            0.0f, 1.0f);
        info.heat = std::clamp(
            params.heat * ((stampCount > 1) ? (0.88f + 0.12f * Rand01(stampSeed + 41u)) : 1.0f),
            0.0f, 1.0f);
        info.kind = kind;
        info.seed = stampSeed;
        rec.stampTimeSec = 0.0;
        pending.push_back(rec);
    }

    const bool queued = !pending.empty();
    EnqueueStainRecords(pending);
    return queued;
}

bool QrayStains_ProbeStaticSurface(const float positionQu[3], float outPointQu[3],
                                   float outNormal[3])
{
    if (!positionQu || !outPointQu || !outNormal || !R_UseQuakeRay())
    {
        return false;
    }
    if (!std::isfinite(positionQu[0]) || !std::isfinite(positionQu[1]) ||
        !std::isfinite(positionQu[2]))
    {
        return false;
    }
    idVec3 point;
    idVec3 hitPoint;
    idVec3 normal;
    point.Set(positionQu[0], positionQu[1], positionQu[2]);
    if (!TraceStaticStainSurfaceNear(point, hitPoint, normal))
    {
        return false;
    }
    outPointQu[0] = hitPoint.x;
    outPointQu[1] = hitPoint.y;
    outPointQu[2] = hitPoint.z;
    outNormal[0] = normal.x;
    outNormal[1] = normal.y;
    outNormal[2] = normal.z;
    return true;
}

bool QrayStains_StampBloodSplat(const float pointQu[3], const float normal[3],
                                float radiusMeters, uint32_t seed, float opacityScale)
{
    if (!pointQu || !normal || !R_UseQuakeRay() || !r_qraySurfaceStains.GetBool())
    {
        return false;
    }
    if (!std::isfinite(pointQu[0]) || !std::isfinite(pointQu[1]) ||
        !std::isfinite(pointQu[2]) || !std::isfinite(normal[0]) ||
        !std::isfinite(normal[1]) || !std::isfinite(normal[2]) ||
        !std::isfinite(radiusMeters) || !std::isfinite(opacityScale))
    {
        return false;
    }
    idVec3 normalVec(normal[0], normal[1], normal[2]);
    if (normalVec.Normalize() < 1e-4f)
    {
        return false;
    }

    const KindParams params = ResolveKindParams("", QR_SURFACE_STAIN_BLOOD);
    const float clampedRadius = std::clamp(radiusMeters, 0.02f, 0.80f);
    const float maxSingleRadius = kMaxStampRadiusMeters * 0.94f;
    int stampCount = 1;
    if (clampedRadius > maxSingleRadius)
    {
        const float ratio = clampedRadius / maxSingleRadius;
        stampCount = std::clamp(static_cast<int>(std::ceil(ratio * ratio)), 2, 4);
    }
    const float stampRadius = std::clamp(
        stampCount > 1 ? clampedRadius / std::sqrt(static_cast<float>(stampCount))
                       : clampedRadius,
        0.015f, kMaxStampRadiusMeters);

    const idVec3 pointMeters(EditorMetersLength(pointQu[0]), EditorMetersLength(pointQu[1]),
                             EditorMetersLength(pointQu[2]));

    idVec3 tangentU = normalVec.Cross(idVec3(0.0f, 0.0f, 1.0f));
    if (tangentU.Normalize() < 1e-4f)
    {
        tangentU = normalVec.Cross(idVec3(1.0f, 0.0f, 0.0f));
        if (tangentU.Normalize() < 1e-4f)
        {
            tangentU.Set(1.0f, 0.0f, 0.0f);
        }
    }
    const idVec3 tangentV = normalVec.Cross(tangentU);

    const uint32_t baseSeed = HashStainSeed(seed ? seed : 1u);
    const float phase = Rand01(baseSeed ^ 0x9E3779B9u) * 6.28318530718f;
    const float maxOffsetMeters =
        stampCount > 1 ? std::max(0.0f, clampedRadius - stampRadius * 0.75f) : 0.0f;

    std::vector<qrayd3::StainRecord> pending;
    pending.reserve(static_cast<size_t>(stampCount));
    for (int i = 0; i < stampCount; ++i)
    {
        const uint32_t stampSeed = baseSeed ^ (static_cast<uint32_t>(i + 1) * 0x85EBCA6Bu);
        constexpr float kGoldenAngle = 2.39996322973f;
        const float angle = phase + static_cast<float>(i) * kGoldenAngle;
        const float offset = stampCount > 1
                                 ? maxOffsetMeters * std::sqrt((static_cast<float>(i) + 0.5f) /
                                                               static_cast<float>(stampCount))
                                 : 0.0f;
        const idVec3 centerMeters = pointMeters +
                                    tangentU * (std::cos(angle) * offset) +
                                    tangentV * (std::sin(angle) * offset);

        qrayd3::StainRecord rec{};
        QrSurfaceStainInfo &info = rec.info;
        info.position.data[0] = centerMeters.x;
        info.position.data[1] = centerMeters.y;
        info.position.data[2] = centerMeters.z;
        info.normal.data[0] = normalVec.x;
        info.normal.data[1] = normalVec.y;
        info.normal.data[2] = normalVec.z;
        info.velocity.data[0] = 0.0f;
        info.velocity.data[1] = 0.0f;
        info.velocity.data[2] = 0.0f;

        const float radiusJitter = stampCount > 1 ? (0.84f + 0.16f * Rand01(stampSeed + 11u)) : 1.0f;
        info.radius = std::clamp(stampRadius * radiusJitter, 0.015f, kMaxStampRadiusMeters);
        info.color.data[0] = std::clamp(params.color[0], 0.0f, 1.0f);
        info.color.data[1] = std::clamp(params.color[1], 0.0f, 1.0f);
        info.color.data[2] = std::clamp(params.color[2], 0.0f, 1.0f);
        const float opacityJitter = stampCount > 1 ? (0.78f + 0.22f * Rand01(stampSeed + 23u)) : 1.0f;
        info.opacity = std::clamp(params.opacity * opacityScale * opacityJitter, 0.0f, 1.0f);
        info.wetness = std::clamp(
            params.wetness * (stampCount > 1 ? (0.90f + 0.10f * Rand01(stampSeed + 37u)) : 1.0f),
            0.0f, 1.0f);
        info.heat = 0.0f;
        info.kind = QR_SURFACE_STAIN_BLOOD;
        info.seed = stampSeed;
        rec.stampTimeSec = 0.0;
        pending.push_back(rec);
    }

    const bool queued = !pending.empty();
    EnqueueStainRecords(pending);
    return queued;
}

void QrayStains_Flush(QrInstance instance, float frameDtSeconds)
{
    if (!instance)
    {
        return;
    }

    std::lock_guard<std::mutex> lock(g_stainMutex);
    if (std::isfinite(frameDtSeconds) && frameDtSeconds > 0.0f)
    {
        g_simTimeSeconds += static_cast<double>(std::min(frameDtSeconds, 0.25f));
    }

    if (!r_qraySurfaceStains.GetBool())
    {
        if (!g_cvarDisabled)
        {
            g_cvarDisabled = true;
            g_clearPending = true;
            g_submittedCount = 0u;
        }
        if (g_clearPending)
        {
            qrClearSurfaceStains(instance);
            g_clearPending = false;
            g_submittedCount = 0u;
        }
        return;
    }
    if (g_cvarDisabled)
    {
        g_cvarDisabled = false;
        g_clearPending = true;
        g_submittedCount = 0u;
    }

    if (g_clearPending)
    {
        qrClearSurfaceStains(instance);
        g_submittedCount = 0u;
        g_clearPending = false;
    }

    uint32_t submittedThisFrame = 0u;
    while (g_submittedCount < g_journal.size() && submittedThisFrame < kMaxStampsPerFlush)
    {
        const QrSurfaceStainInfo &info = g_journal[g_submittedCount].info;
        if (qrStampSurfaceStain(instance, &info) != QR_SUCCESS)
        {
            break;
        }
        ++g_submittedCount;
        ++submittedThisFrame;
    }
}

void QrayStains_ResetForMap(void)
{
    {
        std::lock_guard<std::mutex> rayLock(g_rayMutex);
        g_rayAccel = D3SceneRayAccelerator{};
    }
    std::lock_guard<std::mutex> lock(g_stainMutex);
    g_journal.clear();
    g_submittedCount = 0u;
    g_simTimeSeconds = 0.0;
    g_clearPending = true;
    g_cvarDisabled = false;
}

void QrayStains_OnBackendReset(void)
{
    std::lock_guard<std::mutex> lock(g_stainMutex);
    const double now = g_simTimeSeconds;
    for (qrayd3::StainRecord &rec : g_journal)
    {
        BakeRecordDecayLocked(rec, now);
    }
    g_submittedCount = 0u;
    g_clearPending = true;
    g_cvarDisabled = false;
}

void QrayStains_ClearAll(void)
{
    std::lock_guard<std::mutex> lock(g_stainMutex);
    g_journal.clear();
    g_submittedCount = 0u;
    g_clearPending = true;
    g_cvarDisabled = false;
}

void QrayStains_GetCounts(uint32_t &outPending, uint32_t &outJournal)
{
    std::lock_guard<std::mutex> lock(g_stainMutex);
    const size_t submitted = std::min(g_submittedCount, g_journal.size());
    outPending = static_cast<uint32_t>(g_journal.size() - submitted);
    outJournal = static_cast<uint32_t>(g_journal.size());
}

bool QrayStains_WriteSavegameState(idFile *file)
{
    if (!file)
    {
        return false;
    }
    std::vector<uint8_t> blob;
    {
        std::lock_guard<std::mutex> lock(g_stainMutex);
        if (!qrayd3::SerializeStainJournal(g_journal, g_simTimeSeconds, blob))
        {
            return false;
        }
    }
    if (file->Write(kSavegameChunkMagic, static_cast<int>(sizeof(kSavegameChunkMagic))) !=
        static_cast<int>(sizeof(kSavegameChunkMagic)))
    {
        return false;
    }
    if (file->WriteInt(static_cast<int>(blob.size())) != static_cast<int>(sizeof(int)))
    {
        return false;
    }
    if (!blob.empty() &&
        file->Write(blob.data(), static_cast<int>(blob.size())) != static_cast<int>(blob.size()))
    {
        return false;
    }
    return true;
}

bool QrayStains_ReadSavegameState(idFile *file)
{
    if (!file)
    {
        return false;
    }
    uint8_t magic[8] = {};
    if (file->Read(magic, static_cast<int>(sizeof(magic))) != static_cast<int>(sizeof(magic)) ||
        std::memcmp(magic, kSavegameChunkMagic, sizeof(magic)) != 0)
    {
        return false;
    }
    int blobSize = 0;
    if (file->ReadInt(blobSize) != static_cast<int>(sizeof(blobSize)) ||
        blobSize < 0 || static_cast<uint32_t>(blobSize) > kMaxSavegameChunkBytes)
    {
        return false;
    }
    std::vector<uint8_t> blob(static_cast<size_t>(blobSize));
    if (blobSize > 0 &&
        file->Read(blob.data(), blobSize) != blobSize)
    {
        return false;
    }

    std::vector<qrayd3::StainRecord> restored;
    std::lock_guard<std::mutex> lock(g_stainMutex);
    if (!qrayd3::DeserializeStainJournal(blob.empty() ? nullptr : blob.data(), blob.size(),
                                         g_simTimeSeconds, restored))
    {
        return false;
    }
    g_journal.swap(restored);
    g_submittedCount = 0u;
    g_clearPending = true;
    if (!g_journal.empty())
    {
        common->Printf("QuakeRay: restored %u surface stain stamps from savegame\n",
                       static_cast<unsigned>(g_journal.size()));
    }
    return true;
}

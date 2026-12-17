#include "sys/platform.h"
#include "framework/Common.h"
#include "framework/CVarSystem.h"
#include "framework/File.h"
#include "renderer/tr_local.h"
#include "renderer/RenderWorld_local.h"
#include "renderer/qray/D3Material.h"
#include "renderer/qray/QrayBackend.h"
#include "renderer/qray/QrayScene.h"
#include "renderer/qray/QrayStains.h"
#include "renderer/qray/QrayStainsCore.h"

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
constexpr float kTraceSlackUnits = 0.5f;
constexpr float kScatterProbeHalfDepthUnits = 24.0f;
constexpr uint8_t kSavegameChunkMagic[8] = { 'Q', 'R', 'S', 'T', 'N', 'S', 'A', 'V' };
constexpr uint32_t kMaxSavegameChunkBytes = 32u * 1024u * 1024u;

std::mutex g_stainMutex;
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
        p.opacity = 0.55f;
        p.wetness = 0.85f;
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

void BakeJournalDecayLocked(double nowSec)
{
    for (qrayd3::StainRecord &rec : g_journal)
    {
        BakeRecordDecayLocked(rec, nowSec);
    }
}

const idRenderEntityLocal *FindTraceDef(const idRenderWorldLocal *world,
                                        const renderEntity_t *parms)
{
    if (!world || !parms)
    {
        return nullptr;
    }
    for (int i = 0; i < world->entityDefs.Num(); ++i)
    {
        idRenderEntityLocal *def = world->entityDefs[i];
        if (def && &def->parms == parms)
        {
            return def;
        }
    }
    return nullptr;
}

bool MaterialCanReceiveStain(const idMaterial *material)
{
    if (!material || !material->IsDrawn() || !material->AllowOverlays() ||
        material->Coverage() == MC_TRANSLUCENT)
    {
        return false;
    }
    const std::string normName = NormalizeD3MaterialName(material->GetName());
    if (const std::shared_ptr<const D3MaterialLibrary> matLib =
            GetCachedD3MaterialLibrary(&QrayScene_GetAssets()))
    {
        if (const D3MaterialDef *def = matLib->Find(normName))
        {
            if (def->isGlass || def->isWater || def->isMirror || def->isSky ||
                def->noDraw || def->translucent)
            {
                return false;
            }
        }
    }
    return true;
}

// Traces the rendered static world (including movers/doors/props) so the
// nearest surface decides whether this projection actually targets static RT
// geometry. Surfaces the stain shader rejects fall back to classic decals.
bool TraceStainHit(const idRenderWorldLocal *world, const idVec3 &start, const idVec3 &end,
                   idVec3 &outPointUnits, idVec3 &outNormal)
{
    if (!world)
    {
        return false;
    }
    modelTrace_t trace;
    if (!world->Trace(trace, start, end, 0.0f, true, false) ||
        !trace.entity || !trace.material)
    {
        return false;
    }
    const idRenderEntityLocal *def = FindTraceDef(world, trace.entity);
    if (!def || def->parms.callback || !def->parms.hModel)
    {
        return false;
    }
    const bool isWorld = def->parms.hModel->IsStaticWorldModel();
    const bool isBaked = QrayScene_IsBakedStaticEntity(def);
    if (!isWorld && !isBaked)
    {
        return false;
    }
    if (!MaterialCanReceiveStain(trace.material))
    {
        return false;
    }
    outNormal = trace.normal;
    if (outNormal.Normalize() < 1e-4f)
    {
        return false;
    }
    outPointUnits = trace.point;
    if (!std::isfinite(outPointUnits.x) || !std::isfinite(outPointUnits.y) ||
        !std::isfinite(outPointUnits.z) || !std::isfinite(outNormal.x) ||
        !std::isfinite(outNormal.y) || !std::isfinite(outNormal.z))
    {
        return false;
    }
    return true;
}

} // namespace

bool QrayStains_ShouldConvertMaterial(const char *materialName)
{
    if (!materialName || materialName[0] == '\0')
    {
        return false;
    }
    if (!R_UseQuakeRay() || !r_qraySurfaceStains.GetBool())
    {
        return false;
    }
    return qrayd3::ClassifyStainMaterial(materialName) != QR_SURFACE_STAIN_NONE;
}

bool QrayStains_StampDecal(const idRenderWorldLocal *world, const idFixedWinding &winding,
                           const idVec3 &projectionOrigin, bool parallel, float fadeDepth,
                           const idMaterial *material)
{
    (void)fadeDepth;
    if (!material || !world)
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

    if (winding.GetNumPoints() < 4)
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
    const idVec3 midpoint = parallel ? (projectionOrigin + centroid) * 0.5f : projectionOrigin;
    const float forwardDistance = parallel ? projDistance * 0.5f : projDistance;
    if (forwardDistance < 0.01f)
    {
        return false;
    }

    // Start just behind the projection origin so a decal sitting directly on a
    // surface and a decal projected across a room both hit the intended surface
    // without sweeping the empty space behind the caller's origin.
    const idVec3 traceStart = midpoint - rayDir * kTraceSlackUnits;
    const idVec3 traceEnd = midpoint + rayDir * (forwardDistance + kTraceSlackUnits);

    idVec3 hitPointUnits;
    idVec3 normal;
    if (!TraceStainHit(world, traceStart, traceEnd, hitPointUnits, normal))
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
        float offsetMeters = 0.0f;
        float angle = phase;
        if (stampCount > 1)
        {
            constexpr float kGoldenAngle = 2.39996322973f;
            angle = phase + static_cast<float>(i) * kGoldenAngle;
            offsetMeters = maxOffsetMeters * std::sqrt((static_cast<float>(i) + 0.5f) /
                                                       static_cast<float>(stampCount));
        }

        idVec3 stampPointUnits = hitPointUnits;
        idVec3 stampNormal = normal;
        if (offsetMeters > 0.0f)
        {
            const float offsetUnits = offsetMeters * kEditorUnitsPerMeterF;
            const idVec3 probeCenter = hitPointUnits +
                                       tangentU * (std::cos(angle) * offsetUnits) +
                                       tangentV * (std::sin(angle) * offsetUnits);
            const idVec3 probeStart = probeCenter + normal * kScatterProbeHalfDepthUnits;
            const idVec3 probeEnd = probeCenter - normal * kScatterProbeHalfDepthUnits;
            if (!TraceStainHit(world, probeStart, probeEnd, stampPointUnits, stampNormal))
            {
                continue;
            }
        }

        qrayd3::StainRecord rec{};
        QrSurfaceStainInfo &info = rec.info;
        info.position.data[0] = EditorMetersLength(stampPointUnits.x);
        info.position.data[1] = EditorMetersLength(stampPointUnits.y);
        info.position.data[2] = EditorMetersLength(stampPointUnits.z);
        info.normal.data[0] = stampNormal.x;
        info.normal.data[1] = stampNormal.y;
        info.normal.data[2] = stampNormal.z;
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
    if (pending.empty())
    {
        return false;
    }

    std::lock_guard<std::mutex> lock(g_stainMutex);
    const double now = g_simTimeSeconds;
    for (qrayd3::StainRecord &rec : pending)
    {
        rec.stampTimeSec = now;
        g_journal.push_back(rec);
    }
    while (g_journal.size() > qrayd3::kMaxStainJournalRecords)
    {
        g_journal.erase(g_journal.begin());
        if (g_submittedCount > 0u)
        {
            --g_submittedCount;
        }
    }
    return true;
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
        g_simTimeSeconds += static_cast<double>(std::min(frameDtSeconds, 0.1f));
    }

    if (!r_qraySurfaceStains.GetBool())
    {
        if (!g_cvarDisabled)
        {
            g_cvarDisabled = true;
            BakeJournalDecayLocked(g_simTimeSeconds);
            g_submittedCount = 0u;
            g_clearPending = true;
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
        BakeJournalDecayLocked(g_simTimeSeconds);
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
        g_journal[g_submittedCount].stampTimeSec = g_simTimeSeconds;
        ++g_submittedCount;
        ++submittedThisFrame;
    }
}

void QrayStains_ResetForMap(void)
{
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
    BakeJournalDecayLocked(g_simTimeSeconds);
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
        // Records still waiting for submission have not started GPU decay yet;
        // cvar-disabled journals were baked at disable time and keep aging.
        if (!g_cvarDisabled)
        {
            const size_t firstPending = std::min(g_submittedCount, g_journal.size());
            for (size_t i = firstPending; i < g_journal.size(); ++i)
            {
                g_journal[i].stampTimeSec = g_simTimeSeconds;
            }
        }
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
    g_cvarDisabled = false;
    if (!g_journal.empty())
    {
        common->Printf("QuakeRay: restored %u surface stain stamps from savegame\n",
                       static_cast<unsigned>(g_journal.size()));
    }
    return true;
}

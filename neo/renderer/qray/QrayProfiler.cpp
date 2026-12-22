#include "sys/platform.h"
#include "framework/CmdSystem.h"
#include "framework/Common.h"
#include "framework/CVarSystem.h"
#include "renderer/qray/QrayBackend.h"
#include "renderer/qray/QrayAudio.h"
#include "renderer/qray/QrayDynamics.h"
#include "renderer/qray/QrayEffects.h"
#include "renderer/qray/QrayLights.h"
#include "renderer/qray/QrayProfiler.h"
#include "renderer/qray/QrayScene.h"

#include <EditorSceneRuntime.h>
#include <imgui.h>
#include <qray/audio_efx.h>
#include <qray/profiler.h>
#include <qray/profiler_overlay.h>
#include <qray/qray.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>

idCVar r_qrayProfiler("r_qrayProfiler", "0", CVAR_RENDERER | CVAR_ARCHIVE,
                      "QuakeRay shared 6-tab performance overlay (0=off, 1=on)");
idCVar r_qrayProfilerTab("r_qrayProfilerTab", "0", CVAR_RENDERER | CVAR_ARCHIVE,
                         "QuakeRay profiler overlay tab: 0=Summary, 1=CPU Tasks, 2=CPU RHI, 3=GPU Light, 4=GPU Post, 5=Rays/World",
                         0.0f, static_cast<float>(QR_PROFILER_TAB_COUNT - 1));

namespace
{

bool g_profilerInitialized = false;
bool g_profilerCommandsRegistered = false;

QrProfilerScope g_hostScopes[static_cast<size_t>(QrayHostProfileStage::Count)] = {
    QR_PROFILER_INVALID_INDEX,
    QR_PROFILER_INVALID_INDEX,
    QR_PROFILER_INVALID_INDEX,
    QR_PROFILER_INVALID_INDEX,
    QR_PROFILER_INVALID_INDEX,
    QR_PROFILER_INVALID_INDEX,
};

QrProfilerCounter g_counterStaticSurfs = QR_PROFILER_INVALID_INDEX;
QrProfilerCounter g_counterOverlays = QR_PROFILER_INVALID_INDEX;
QrProfilerCounter g_counterDynSurfs = QR_PROFILER_INVALID_INDEX;
QrProfilerCounter g_counterRigidHits = QR_PROFILER_INVALID_INDEX;
QrProfilerCounter g_counterInstanced = QR_PROFILER_INVALID_INDEX;
QrProfilerCounter g_counterD3Lights = QR_PROFILER_INVALID_INDEX;
QrProfilerCounter g_counterStaticAreaLights = QR_PROFILER_INVALID_INDEX;
QrProfilerCounter g_counterDynAreaLights = QR_PROFILER_INVALID_INDEX;
QrProfilerCounter g_counterFxDraws = QR_PROFILER_INVALID_INDEX;
QrProfilerCounter g_counterLightGridSources = QR_PROFILER_INVALID_INDEX;
QrProfilerCounter g_counterLightGridOccupied = QR_PROFILER_INVALID_INDEX;
QrProfilerCounter g_counterLightGridTail = QR_PROFILER_INVALID_INDEX;
QrProfilerCounter g_counterAudioRoomCm = QR_PROFILER_INVALID_INDEX;
QrProfilerCounter g_counterAudioDecayMs = QR_PROFILER_INVALID_INDEX;
QrProfilerCounter g_counterAudioSkyPct = QR_PROFILER_INVALID_INDEX;
QrProfilerCounter g_counterAudioWetPct = QR_PROFILER_INVALID_INDEX;
QrProfilerCounter g_counterAudioUnderwater = QR_PROFILER_INVALID_INDEX;

QrProfilerScope RegisterHostScope(const char *name, const char *label, QrProfilerGroup group)
{
    QrProfilerScopeInfo info{};
    info.name = name;
    info.label = label;
    info.group = group;
    info.flags = 0u;
    return qrProfilerRegisterScope(&info);
}

QrProfilerCounter RegisterCounter(const char *name, const char *label, QrProfilerTab tab,
                                  QrProfilerCounterFlags flags)
{
    QrProfilerCounterInfo info{};
    info.name = name;
    info.label = label;
    info.tab = tab;
    info.flags = flags;
    return qrProfilerRegisterCounter(&info);
}

void RegisterScopesAndCounters(void)
{
    g_hostScopes[static_cast<size_t>(QrayHostProfileStage::Scene)] =
        RegisterHostScope("scene", "scene", QR_PROFILER_GROUP_SCENE);
    g_hostScopes[static_cast<size_t>(QrayHostProfileStage::Dynamics)] =
        RegisterHostScope("dynamics", "dynamics & DTAL", QR_PROFILER_GROUP_ENTITIES);
    g_hostScopes[static_cast<size_t>(QrayHostProfileStage::Physics)] =
        RegisterHostScope("physics", "physics", QR_PROFILER_GROUP_ENTITIES);
    g_hostScopes[static_cast<size_t>(QrayHostProfileStage::Lights)] =
        RegisterHostScope("lights", "D3 lights", QR_PROFILER_GROUP_SCENE);
    g_hostScopes[static_cast<size_t>(QrayHostProfileStage::Effects)] =
        RegisterHostScope("effects", "effects & decals", QR_PROFILER_GROUP_ENTITIES);
    g_hostScopes[static_cast<size_t>(QrayHostProfileStage::Audio)] =
        RegisterHostScope("audio", "audio probe", QR_PROFILER_GROUP_SCENE);

    g_counterStaticSurfs = RegisterCounter("static_surfs", "static surfs", QR_PROFILER_TAB_RAYS_WORLD, 0u);
    g_counterOverlays = RegisterCounter("overlays", "overlays", QR_PROFILER_TAB_RAYS_WORLD, 0u);
    g_counterDynSurfs = RegisterCounter("dyn_surfs", "dyn surfs", QR_PROFILER_TAB_RAYS_WORLD, 0u);
    g_counterRigidHits = RegisterCounter("rigid_hits", "rigid cached", QR_PROFILER_TAB_RAYS_WORLD, 0u);
    g_counterInstanced = RegisterCounter("instanced", "instanced", QR_PROFILER_TAB_RAYS_WORLD, 0u);
    g_counterD3Lights = RegisterCounter("d3_lights", "lights (D3)", QR_PROFILER_TAB_RAYS_WORLD, 0u);
    g_counterStaticAreaLights =
        RegisterCounter("static_area_lights", "area lights (static)", QR_PROFILER_TAB_RAYS_WORLD, 0u);
    g_counterDynAreaLights =
        RegisterCounter("dyn_area_lights", "area lights (dyn)", QR_PROFILER_TAB_RAYS_WORLD, 0u);
    g_counterFxDraws = RegisterCounter("fx_draws", "fx draws", QR_PROFILER_TAB_RAYS_WORLD, 0u);
    g_counterLightGridSources =
        RegisterCounter("light_grid_sources", "LightGrid sources", QR_PROFILER_TAB_RAYS_WORLD, 0u);
    g_counterLightGridOccupied =
        RegisterCounter("light_grid_occupied", "LightGrid occupied", QR_PROFILER_TAB_RAYS_WORLD, 0u);
    g_counterLightGridTail =
        RegisterCounter("light_grid_tail", "LightGrid tail", QR_PROFILER_TAB_RAYS_WORLD,
                        QR_PROFILER_COUNTER_WARN_NONZERO_BIT);
    g_counterAudioRoomCm =
        RegisterCounter("audio_room_cm", "Audio room (cm)", QR_PROFILER_TAB_RAYS_WORLD, 0u);
    g_counterAudioDecayMs =
        RegisterCounter("audio_decay_ms", "Audio decay (ms)", QR_PROFILER_TAB_RAYS_WORLD, 0u);
    g_counterAudioSkyPct =
        RegisterCounter("audio_sky_pct", "Audio sky (%)", QR_PROFILER_TAB_RAYS_WORLD, 0u);
    g_counterAudioWetPct =
        RegisterCounter("audio_wet_pct", "Audio wet (%)", QR_PROFILER_TAB_RAYS_WORLD, 0u);
    g_counterAudioUnderwater =
        RegisterCounter("audio_underwater", "Audio underwater", QR_PROFILER_TAB_RAYS_WORLD, 0u);
}

void UpdateProfilerCounters(void)
{
    if (!g_profilerInitialized)
    {
        return;
    }
    const EditorSceneRuntime &rt = QrayScene_GetRuntime();
    qrProfilerSetCounterValue(g_counterStaticSurfs, static_cast<uint64_t>(rt.scene.surfaces.size()));
    qrProfilerSetCounterValue(g_counterOverlays, static_cast<uint64_t>(rt.scene.overlaySurfaces.size()));
    qrProfilerSetCounterValue(g_counterDynSurfs, QrayDynamics_GetLastUploadedSurfaces());
    qrProfilerSetCounterValue(g_counterRigidHits, QrayDynamics_GetLastRigidCachedSurfaces());
    qrProfilerSetCounterValue(g_counterInstanced, QrayDynamics_GetLastInstancedSurfaces());
    qrProfilerSetCounterValue(g_counterD3Lights, QrayLights_GetLastUploadedLights());
    qrProfilerSetCounterValue(g_counterStaticAreaLights, static_cast<uint64_t>(rt.emissiveLights.size()));
    qrProfilerSetCounterValue(g_counterDynAreaLights,
                              static_cast<uint64_t>(QrayDynamics_GetEmissiveLights().size()));
    qrProfilerSetCounterValue(g_counterFxDraws, QrayEffects_GetLastUploadedEffects());

    if (const QrInstance inst = QrayBackend_GetInstance())
    {
        QrLightGridStats lg{};
        if (qrGetLightGridStats(inst, &lg) == QR_SUCCESS)
        {
            qrProfilerSetCounterValue(g_counterLightGridSources, lg.sources);
            qrProfilerSetCounterValue(g_counterLightGridOccupied, lg.occupiedCells);
            qrProfilerSetCounterValue(g_counterLightGridTail, lg.tailEntries);
        }
    }

    QrAudioEfxStatus ast{};
    QrayAudio_GetStatus(&ast);
    qrProfilerSetCounterValue(
        g_counterAudioRoomCm,
        static_cast<uint64_t>(std::llround(std::max(0.0f, ast.room_size_m) * 100.0f)));
    qrProfilerSetCounterValue(
        g_counterAudioDecayMs,
        static_cast<uint64_t>(std::llround(std::max(0.0f, ast.decay_time) * 1000.0f)));
    qrProfilerSetCounterValue(
        g_counterAudioSkyPct,
        static_cast<uint64_t>(std::llround(std::clamp(ast.sky_fraction, 0.0f, 1.0f) * 100.0f)));
    qrProfilerSetCounterValue(
        g_counterAudioWetPct,
        static_cast<uint64_t>(std::llround(std::clamp(ast.wet_gain, 0.0f, 1.0f) * 100.0f)));
    qrProfilerSetCounterValue(g_counterAudioUnderwater, ast.underwater ? 1ull : 0ull);
}

void Cmd_QrayStatsDump_f(const idCmdArgs &args)
{
    if (args.Argc() >= 2 && idStr::Icmp(args.Argv(1), "stop") != 0)
    {
        const char *path = args.Argv(1);
        if (qrProfilerRecordActive() == QR_TRUE)
        {
            if (common)
            {
                common->Printf("QuakeRay: stats recording already active\n");
            }
            return;
        }
        const QrBool32 ok = qrProfilerRecordStart(path, QR_PROFILER_DEFAULT_WINDOW_SEC);
        if (common)
        {
            common->Printf("QuakeRay: stats dump %s to '%s'\n", ok == QR_TRUE ? "started" : "failed", path);
        }
        return;
    }
    if (qrProfilerRecordActive() == QR_TRUE)
    {
        const QrBool32 ok = qrProfilerRecordStop();
        if (common)
        {
            common->Printf("QuakeRay: stats dump %s\n", ok == QR_TRUE ? "stopped and written" : "failed to write");
        }
    }
    else if (common)
    {
        common->Printf("QuakeRay: stats recording not active\n");
    }
}

void RegisterProfilerCommands(void)
{
    if (g_profilerCommandsRegistered || !cmdSystem)
    {
        return;
    }
    cmdSystem->AddCommand("qray_stats_dump", Cmd_QrayStatsDump_f, CMD_FL_RENDERER,
                          "start/stop shared profiler CSV dump: qray_stats_dump <file.csv> | stop");
    g_profilerCommandsRegistered = true;
}

} // namespace

void QrayProfiler_Init(void)
{
    if (g_profilerInitialized)
    {
        return;
    }
    qrProfilerInit(nullptr);
    RegisterScopesAndCounters();
    RegisterProfilerCommands();
    qrProfilerOverlayReset();
    g_profilerInitialized = true;
}

void QrayProfiler_Shutdown(void)
{
    if (qrProfilerRecordActive() == QR_TRUE)
    {
        qrProfilerRecordStop();
    }
    qrProfilerOverlayReset();
    qrProfilerShutdown();
    g_profilerInitialized = false;
}

void QrayProfiler_FrameBegin(void)
{
    if (!g_profilerInitialized || !R_UseQuakeRay())
    {
        return;
    }
    const bool active = r_qrayProfiler.GetBool() || qrProfilerRecordActive() == QR_TRUE;
    qrProfilerFrameBegin(active ? QR_TRUE : QR_FALSE);
}

void QrayProfiler_FrameEnd(void)
{
    if (!g_profilerInitialized || !R_UseQuakeRay())
    {
        return;
    }
    UpdateProfilerCounters();
    qrProfilerFrameEnd(nullptr, 0);
    qrProfilerTryPublish(QR_PROFILER_DEFAULT_WINDOW_SEC);

    const bool overlayOn = r_qrayProfiler.GetBool();
    const bool recOn = qrProfilerRecordActive() == QR_TRUE;
    const QrBool32 sampled = qrProfilerOverlayUpdate(
        QrayBackend_GetInstance(), (overlayOn || recOn) ? QR_TRUE : QR_FALSE,
        QR_PROFILER_DEFAULT_WINDOW_SEC);
    if (sampled == QR_TRUE && recOn)
    {
        if (const QrProfilerSnapshot *snap = qrProfilerOverlaySnapshot())
        {
            qrProfilerRecordSample(snap, qrProfilerNow());
        }
        else
        {
            QrProfilerSnapshot fallback{};
            qrProfilerCaptureSnapshot(QrayBackend_GetInstance(), &fallback);
            qrProfilerRecordSample(&fallback, qrProfilerNow());
        }
    }
}

bool QrayProfiler_IsFrameCaptured(void)
{
    return g_profilerInitialized && qrProfilerFrameCaptured() == QR_TRUE;
}

double QrayProfiler_BeginDrawFrame(void)
{
    return g_profilerInitialized ? qrProfilerBegin() : 0.0;
}

void QrayProfiler_EndDrawFrame(double token)
{
    if (g_profilerInitialized)
    {
        qrProfilerEnd(QR_PROFILER_SCOPE_DRAWFRAME, token);
    }
}

double QrayProfiler_BeginWait(void)
{
    return g_profilerInitialized ? qrProfilerBegin() : 0.0;
}

void QrayProfiler_EndWait(double token)
{
    if (g_profilerInitialized)
    {
        qrProfilerEnd(QR_PROFILER_SCOPE_WAIT, token);
    }
}

void QrayProfiler_RecordFrameStats(void)
{
    if (!g_profilerInitialized || qrProfilerFrameCaptured() != QR_TRUE)
    {
        return;
    }
    if (const QrInstance inst = QrayBackend_GetInstance())
    {
        QrFrameStats stats{};
        if (qrGetFrameStatsEx(inst, &stats) == QR_SUCCESS && stats.cpuTimingValid)
        {
            qrProfilerRecordRenderer(&stats);
        }
    }
}

void QrayProfiler_SampleHostStage(QrayHostProfileStage stage, double ms)
{
    if (!g_profilerInitialized)
    {
        return;
    }
    const size_t idx = static_cast<size_t>(stage);
    if (idx < static_cast<size_t>(QrayHostProfileStage::Count) &&
        g_hostScopes[idx] != QR_PROFILER_INVALID_INDEX)
    {
        qrProfilerSample(g_hostScopes[idx], ms);
    }
}

bool QrayProfiler_IsOverlayEnabled(void)
{
    return r_qrayProfiler.GetBool();
}

void QrayProfiler_SetOverlayEnabled(bool enabled)
{
    r_qrayProfiler.SetBool(enabled);
}

void QrayProfiler_ToggleOverlay(void)
{
    r_qrayProfiler.SetBool(!r_qrayProfiler.GetBool());
}

void QrayProfiler_SetTab(int tab)
{
    const int clamped = std::clamp(tab, 0, static_cast<int>(QR_PROFILER_TAB_COUNT) - 1);
    r_qrayProfilerTab.SetInteger(clamped);
}

int QrayProfiler_GetTab(void)
{
    return std::clamp(r_qrayProfilerTab.GetInteger(), 0, static_cast<int>(QR_PROFILER_TAB_COUNT) - 1);
}

void QrayProfiler_CycleTab(int delta)
{
    const int count = static_cast<int>(QR_PROFILER_TAB_COUNT);
    const int next = ((QrayProfiler_GetTab() + delta) % count + count) % count;
    QrayProfiler_SetTab(next);
}

void QrayProfiler_DrawImGuiOverlay(void)
{
    if (!QrayProfiler_IsOverlayEnabled() || !R_UseQuakeRay() || ImGui::GetCurrentContext() == nullptr)
    {
        return;
    }
    // ProfilerOverlayImGui computes pixel-space font sizes directly from DisplaySize (3840x2160 base)
    // against fixed column widths. Temporarily neutralize ImGui DPI/main font scaling so text is not
    // double-scaled on HiDPI monitors (which otherwise causes huge overlapping labels and values).
    ImGuiStyle &style = ImGui::GetStyle();
    const float prevFontScaleDpi = style.FontScaleDpi;
    const float prevFontScaleMain = style.FontScaleMain;
    style.FontScaleDpi = 1.0f;
    style.FontScaleMain = 1.0f;

    QrProfilerOverlayDrawInfo info{};
    info.tab = static_cast<QrProfilerTab>(QrayProfiler_GetTab());
    info.x = 8.0f;
    info.y = 8.0f;
    info.alpha = 0.0f;
    info.hint = "qray_stats / Ctrl+Shift+P toggle | 1-6 / Ctrl+Shift+Left/Right tabs";
    info.fonts = {};
    qrProfilerOverlayDraw(&info);

    style.FontScaleDpi = prevFontScaleDpi;
    style.FontScaleMain = prevFontScaleMain;
}

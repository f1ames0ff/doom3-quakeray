#ifndef __D3_MAIN_MENU_CONFIG_H__
#define __D3_MAIN_MENU_CONFIG_H__

#include <cctype>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

struct QrayMenuCapabilities
{
    bool hasFsr4 = false;
    bool hasFsr3 = false;
    bool hasDlss = false;
    bool hasFgFsr4 = false;
    bool hasFgFsr3 = false;
};

struct QrayMenuChoiceList
{
    std::string choices;
    std::string values;
};

struct QrayAdvMenuRowDef
{
    const char *rowName;
    const char *titleName;
    const char *primaryName;
    const char *label;
    const char *cvarName;
    std::string choices;
    std::string values;
    int choiceType;
    bool isExisting;
};

inline std::string QrayMenuLowerAscii(const char *src)
{
    if (!src)
    {
        return std::string();
    }
    std::string out(src);
    for (char &ch : out)
    {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return out;
}

inline void QrayMenuAppendChoice(QrayMenuChoiceList &list, const char *label, const char *value)
{
    if (!list.choices.empty())
    {
        list.choices.push_back(';');
    }
    list.choices.append(label);

    if (!list.values.empty())
    {
        list.values.push_back(';');
    }
    list.values.append(value);
}

inline QrayMenuChoiceList BuildQrayUpscalerMenuChoices(const QrayMenuCapabilities &caps)
{
    QrayMenuChoiceList out;
    QrayMenuAppendChoice(out, "Native", "native");
    if (caps.hasFsr4)
    {
        QrayMenuAppendChoice(out, "FSR 4 Quality", "fsr4");
        QrayMenuAppendChoice(out, "FSR 4 Balanced", "fsr4_balanced");
        QrayMenuAppendChoice(out, "FSR 4 Perf", "fsr4_performance");
        QrayMenuAppendChoice(out, "FSR 4 Ultra", "fsr4_ultra_performance");
    }
    if (caps.hasFsr3)
    {
        QrayMenuAppendChoice(out, "FSR 3.1 Quality", "fsr3");
        QrayMenuAppendChoice(out, "FSR 3.1 Balanced", "fsr3_balanced");
        QrayMenuAppendChoice(out, "FSR 3.1 Perf", "fsr3_performance");
        QrayMenuAppendChoice(out, "FSR 3.1 Ultra", "fsr3_ultra_performance");
    }
    if (caps.hasDlss)
    {
        QrayMenuAppendChoice(out, "DLSS Quality", "dlss");
        QrayMenuAppendChoice(out, "DLSS Balanced", "dlss_balanced");
        QrayMenuAppendChoice(out, "DLSS Perf", "dlss_performance");
        QrayMenuAppendChoice(out, "DLSS Ultra", "dlss_ultra_performance");
    }
    return out;
}

inline std::string NormalizeQrayUpscalerForCaps(const char *mode, const QrayMenuCapabilities &caps)
{
    const std::string low = QrayMenuLowerAscii(mode);
    if (low.empty() || low == "native")
    {
        return "native";
    }

    auto presetSuffix = [&](const std::string &m) -> const char * {
        if (m.find("ultra_performance") != std::string::npos)
        {
            return "_ultra_performance";
        }
        if (m.find("performance") != std::string::npos)
        {
            return "_performance";
        }
        if (m.find("balanced") != std::string::npos)
        {
            return "_balanced";
        }
        return "";
    };

    const bool isFsr4OrAuto =
        low == "fsr4" || low.rfind("fsr4_", 0) == 0 ||
        low == "auto" || low == "auto_balanced" ||
        low == "balanced" || low == "performance" || low == "ultra_performance";

    if (isFsr4OrAuto)
    {
        const char *suf = presetSuffix(low);
        if (caps.hasFsr4)
        {
            return std::string("fsr4") + suf;
        }
        if (caps.hasFsr3)
        {
            return std::string("fsr3") + suf;
        }
        if (caps.hasDlss)
        {
            return std::string("dlss") + suf;
        }
        return "native";
    }

    if (low == "fsr3" || low.rfind("fsr3_", 0) == 0)
    {
        return caps.hasFsr3 ? (std::string("fsr3") + presetSuffix(low)) : "native";
    }

    if (low == "dlss" || low.rfind("dlss_", 0) == 0)
    {
        return caps.hasDlss ? (std::string("dlss") + presetSuffix(low)) : "native";
    }

    return "native";
}

inline QrayMenuChoiceList BuildQrayFrameGenMenuChoices(const QrayMenuCapabilities &caps)
{
    QrayMenuChoiceList out;
    if (!caps.hasFgFsr4 && !caps.hasFgFsr3)
    {
        QrayMenuAppendChoice(out, "Unavailable", "0");
        return out;
    }
    QrayMenuAppendChoice(out, "Off", "0");
    if (caps.hasFgFsr4)
    {
        QrayMenuAppendChoice(out, "FSR 4", "1");
    }
    if (caps.hasFgFsr3)
    {
        QrayMenuAppendChoice(out, "FSR 3", "2");
    }
    return out;
}

inline int QrayQualityPresetToMachineSpec(const char *preset)
{
    const std::string low = QrayMenuLowerAscii(preset);
    if (low == "high")
    {
        return 3;
    }
    if (low == "balanced")
    {
        return 2;
    }
    if (low == "performance")
    {
        return 1;
    }
    return 0;
}

inline const char *MachineSpecVideoCmdToQrayPreset(const char *vcmd)
{
    const std::string low = QrayMenuLowerAscii(vcmd);
    if (low == "ultra")
    {
        return "high";
    }
    if (low == "high")
    {
        return "balanced";
    }
    if (low == "medium")
    {
        return "performance";
    }
    if (low == "low")
    {
        return "custom";
    }
    return nullptr;
}

inline std::vector<QrayAdvMenuRowDef> BuildQrayAdvancedMenuRows(const QrayMenuCapabilities &caps)
{
    const QrayMenuChoiceList upscaler = BuildQrayUpscalerMenuChoices(caps);
    const QrayMenuChoiceList frameGen = BuildQrayFrameGenMenuChoices(caps);

    std::vector<QrayAdvMenuRowDef> rows;
    rows.reserve(12);
    rows.push_back({ "ADV1", "ADV1Title", "ADV1Primary", "Upscaler", "r_qrayUpscaler",
                     upscaler.choices, upscaler.values, 1, true });
    rows.push_back({ "ADV2", "ADV2Title", "ADV2Primary", "Frame Generation", "qray_framegen",
                     frameGen.choices, frameGen.values, 1, true });
    rows.push_back({ "ADV3", "ADV3Title", "ADV3Primary", "Tone Mapping", "r_qrayTonemap",
                     "Q2RTX;AgX;ACES;Reinhard;SDR;Off", "q2rtx;agx;aces;reinhard;sdr;off", 1, true });
    rows.push_back({ "ADV4", "ADV4Title", "ADV4Primary", "Global Illumination", "qray_gi_level",
                     "Off;Half Res;1 Bounce;2 Bounce", "0;0.5;1;2", 1, true });
    rows.push_back({ "ADV5", "ADV5Title", "ADV5Primary", "Vertical Sync", "r_swapInterval",
                     "Off;On", "", 0, true });
    rows.push_back({ "ADV7", "ADV7Title", "ADV7Primary", "Volumetric Shafts", "qray_light_shafts",
                     "Off;On", "", 0, true });
    rows.push_back({ "QRAY_ADV8", "QRAY_ADV8Title", "QRAY_ADV8Primary", "Screen Space AO", "qray_ssdo",
                     "Off;On", "", 0, false });
    rows.push_back({ "QRAY_ADV9", "QRAY_ADV9Title", "QRAY_ADV9Primary", "Water Caustics", "qray_caustics",
                     "Off;On", "", 0, false });
    rows.push_back({ "QRAY_ADV10", "QRAY_ADV10Title", "QRAY_ADV10Primary", "Smoke Mode", "r_qraySmokeMode",
                     "Volumetric;Billboard", "volumetric;billboard", 1, false });
    rows.push_back({ "QRAY_ADV11", "QRAY_ADV11Title", "QRAY_ADV11Primary", "Bloom", "qray_bloom",
                     "Off;On", "", 0, false });
    rows.push_back({ "QRAY_ADV12", "QRAY_ADV12Title", "QRAY_ADV12Primary", "Motion Blur", "qray_motionblur",
                     "Off;On", "", 0, false });
    rows.push_back({ "QRAY_ADV13", "QRAY_ADV13Title", "QRAY_ADV13Primary", "RT Profiler", "r_qrayProfiler",
                     "Off;On", "", 0, false });
    return rows;
}

inline std::string FormatQrayMenuRowGuiDef(const QrayAdvMenuRowDef &row, int yPos)
{
    char buf[1536];
    std::string valuesLine;
    if (!row.values.empty())
    {
        valuesLine = "\t\tvalues \"" + row.values + "\"\n";
    }

    std::snprintf(
        buf, sizeof(buf),
        "windowDef %s {\n"
        "\trect 20, %d, 400, 16\n"
        "\tvisible 1\n"
        "\twindowDef %sL {\n"
        "\t\trect 0, 0, 8, 16\n"
        "\t\tvisible 1\n"
        "\t\tbackground \"gui/mainmenu/select_edge\"\n"
        "\t\tmatcolor 0, 0, 0, 1\n"
        "\t\tnoevents 1\n"
        "\t}\n"
        "\twindowDef %sM {\n"
        "\t\trect 8, 0, 384, 16\n"
        "\t\tvisible 1\n"
        "\t\tbackground \"gui/mainmenu/select_border\"\n"
        "\t\tmatcolor 0, 0, 0, 1\n"
        "\t\tnoevents 1\n"
        "\t}\n"
        "\twindowDef %sR {\n"
        "\t\trect 392, 0, 8, 16\n"
        "\t\tvisible 1\n"
        "\t\tbackground \"gui/mainmenu/select_angle\"\n"
        "\t\tmatcolor 0, 0, 0, 1\n"
        "\t\tnoevents 1\n"
        "\t}\n"
        "\twindowDef %s {\n"
        "\t\trect 1, 1, 224, 14\n"
        "\t\tvisible 1\n"
        "\t\ttext \"%s\"\n"
        "\t\tfont \"fonts/bank\"\n"
        "\t\ttextscale 0.25\n"
        "\t\ttextalign 2\n"
        "\t\ttextaligny -6\n"
        "\t\tforecolor 1, 1, 1, 1\n"
        "\t\tnoevents 1\n"
        "\t}\n"
        "\tchoiceDef %s {\n"
        "\t\trect 240, 1, 150, 14\n"
        "\t\tvisible 1\n"
        "\t\tchoices \"%s\"\n"
        "%s"
        "\t\tcvar \"%s\"\n"
        "\t\tchoiceType %d\n"
        "\t\tfont \"fonts/bank\"\n"
        "\t\ttextscale 0.25\n"
        "\t\ttextaligny -6\n"
        "\t\tforecolor 0.6, 0.8, 0.8, 1\n"
        "\t\thovercolor 1, 1, 1, 1\n"
        "\t}\n"
        "}\n",
        row.rowName, yPos,
        row.rowName, row.rowName, row.rowName,
        row.titleName, row.label,
        row.primaryName, row.choices.c_str(),
        valuesLine.c_str(),
        row.cvarName, row.choiceType);
    return std::string(buf);
}

struct QrayAudioChoiceRowDef
{
    const char *rowName;
    const char *titleName;
    const char *primaryName;
    const char *label;
    const char *cvarName;
    std::string choices;
    std::string values;
    int choiceType;
    int xPos;
    int yPos;
    int width;
};

inline std::vector<QrayAudioChoiceRowDef> BuildQrayAudioMenuChoices()
{
    std::vector<QrayAudioChoiceRowDef> rows;
    rows.reserve(6);
    rows.push_back({ "QRAY_AUD_HRTF", "QRAY_AUD_HRTFTitle", "QRAY_AUD_HRTFPrimary",
                     "HRTF", "s_alHRTF", "Auto;Off;On", "-1;0;1", 1, 34, 242, 156 });
    rows.push_back({ "QRAY_AUD_PROFILE", "QRAY_AUD_PROFILETitle", "QRAY_AUD_PROFILEPrimary",
                     "Profile", "s_qrayHrtfProfile", "Neutral;KEMAR", "neutral;kemar", 1, 198, 242, 156 });
    rows.push_back({ "QRAY_AUD_ACOUSTICS", "QRAY_AUD_ACOUSTICSTitle", "QRAY_AUD_ACOUSTICSPrimary",
                     "Acoustics", "s_qrayAcousticsMode", "Off;Subtle;Normal", "0;1;2", 1, 34, 260, 156 });
    rows.push_back({ "QRAY_AUD_OCCLUSION", "QRAY_AUD_OCCLUSIONTitle", "QRAY_AUD_OCCLUSIONPrimary",
                     "Occlusion", "s_qrayOcclusion", "Off;Low;Med;Full", "0;0.35;0.7;1", 1, 198, 260, 156 });
    rows.push_back({ "QRAY_AUD_UNDERWATER", "QRAY_AUD_UNDERWATERTitle", "QRAY_AUD_UNDERWATERPrimary",
                     "Underwater", "s_qrayUnderwater", "Off;On", "", 0, 34, 278, 156 });
    rows.push_back({ "QRAY_AUD_LOUDNESS", "QRAY_AUD_LOUDNESSTitle", "QRAY_AUD_LOUDNESSPrimary",
                     "Loudness", "s_qrayLoudnessNorm", "Off;On", "", 0, 198, 278, 156 });
    return rows;
}

inline std::string FormatQrayAudioChoiceGuiDef(const QrayAudioChoiceRowDef &row)
{
    char buf[1536];
    std::string valuesLine;
    if (!row.values.empty())
    {
        valuesLine = "\t\tvalues \"" + row.values + "\"\n";
    }

    const int midWidth = row.width - 16;
    const int rightX = row.width - 8;
    const int choiceWidth = row.width - 100;

    std::snprintf(
        buf, sizeof(buf),
        "windowDef %s {\n"
        "\trect %d, %d, %d, 16\n"
        "\tvisible 1\n"
        "\twindowDef %sL {\n"
        "\t\trect 0, 0, 8, 16\n"
        "\t\tvisible 1\n"
        "\t\tbackground \"gui/mainmenu/select_edge\"\n"
        "\t\tmatcolor 0, 0, 0, 1\n"
        "\t\tnoevents 1\n"
        "\t}\n"
        "\twindowDef %sM {\n"
        "\t\trect 8, 0, %d, 16\n"
        "\t\tvisible 1\n"
        "\t\tbackground \"gui/mainmenu/select_border\"\n"
        "\t\tmatcolor 0, 0, 0, 1\n"
        "\t\tnoevents 1\n"
        "\t}\n"
        "\twindowDef %sR {\n"
        "\t\trect %d, 0, 8, 16\n"
        "\t\tvisible 1\n"
        "\t\tbackground \"gui/mainmenu/select_angle\"\n"
        "\t\tmatcolor 0, 0, 0, 1\n"
        "\t\tnoevents 1\n"
        "\t}\n"
        "\twindowDef %s {\n"
        "\t\trect 4, 1, 86, 14\n"
        "\t\tvisible 1\n"
        "\t\ttext \"%s\"\n"
        "\t\tfont \"fonts/bank\"\n"
        "\t\ttextscale 0.25\n"
        "\t\ttextalign 2\n"
        "\t\ttextaligny -6\n"
        "\t\tforecolor 1, 1, 1, 1\n"
        "\t\tnoevents 1\n"
        "\t}\n"
        "\tchoiceDef %s {\n"
        "\t\trect 96, 1, %d, 14\n"
        "\t\tvisible 1\n"
        "\t\tchoices \"%s\"\n"
        "%s"
        "\t\tcvar \"%s\"\n"
        "\t\tchoiceType %d\n"
        "\t\tfont \"fonts/bank\"\n"
        "\t\ttextscale 0.25\n"
        "\t\ttextaligny -6\n"
        "\t\tforecolor 0.6, 0.8, 0.8, 1\n"
        "\t\thovercolor 1, 1, 1, 1\n"
        "\t}\n"
        "}\n",
        row.rowName, row.xPos, row.yPos, row.width,
        row.rowName,
        row.rowName, midWidth,
        row.rowName, rightX,
        row.titleName, row.label,
        row.primaryName, choiceWidth, row.choices.c_str(),
        valuesLine.c_str(),
        row.cvarName, row.choiceType);
    return std::string(buf);
}

inline std::string FormatQrayAudioSliderGuiDef(const char *rowName, const char *titleName,
                                               const char *primaryName, const char *label,
                                               const char *cvarName, int yPos,
                                               float low, float high, float step)
{
    char buf[1536];
    std::snprintf(
        buf, sizeof(buf),
        "windowDef %s {\n"
        "\trect 34, %d, 320, 16\n"
        "\tvisible 1\n"
        "\twindowDef %sL {\n"
        "\t\trect 0, 0, 8, 16\n"
        "\t\tvisible 1\n"
        "\t\tbackground \"gui/mainmenu/select_edge\"\n"
        "\t\tmatcolor 0, 0, 0, 1\n"
        "\t\tnoevents 1\n"
        "\t}\n"
        "\twindowDef %sM {\n"
        "\t\trect 8, 0, 304, 16\n"
        "\t\tvisible 1\n"
        "\t\tbackground \"gui/mainmenu/select_border\"\n"
        "\t\tmatcolor 0, 0, 0, 1\n"
        "\t\tnoevents 1\n"
        "\t}\n"
        "\twindowDef %sR {\n"
        "\t\trect 312, 0, 8, 16\n"
        "\t\tvisible 1\n"
        "\t\tbackground \"gui/mainmenu/select_angle\"\n"
        "\t\tmatcolor 0, 0, 0, 1\n"
        "\t\tnoevents 1\n"
        "\t}\n"
        "\twindowDef %s {\n"
        "\t\trect 1, 1, 180, 14\n"
        "\t\tvisible 1\n"
        "\t\ttext \"%s\"\n"
        "\t\tfont \"fonts/bank\"\n"
        "\t\ttextscale 0.25\n"
        "\t\ttextalign 2\n"
        "\t\ttextaligny -6\n"
        "\t\tforecolor 1, 1, 1, 1\n"
        "\t\tnoevents 1\n"
        "\t}\n"
        "\twindowDef %sSliderBG {\n"
        "\t\trect 220, 4, 128, 16\n"
        "\t\tvisible 1\n"
        "\t\tbackground \"guis/assets/mainmenu/slider_bg\"\n"
        "\t\tmatcolor 0.6, 0.8, 0.8, 0.5\n"
        "\t\tnoevents 1\n"
        "\t}\n"
        "\tsliderDef %s {\n"
        "\t\trect 220, 5, 71, 8\n"
        "\t\tvisible 1\n"
        "\t\tforecolor 0.8, 1, 1, 1\n"
        "\t\tmatcolor 1, 1, 1, 1\n"
        "\t\tlow %.2f\n"
        "\t\thigh %.2f\n"
        "\t\tstep %.2f\n"
        "\t\tthumbShader \"guis/assets/mainmenu/slider_bar\"\n"
        "\t\tcvar \"%s\"\n"
        "\t}\n"
        "}\n",
        rowName, yPos,
        rowName, rowName, rowName,
        titleName, label,
        rowName,
        primaryName, low, high, step, cvarName);
    return std::string(buf);
}

#endif // __D3_MAIN_MENU_CONFIG_H__

#ifndef __QRAY_AUDIO_CLASSIFY_H__
#define __QRAY_AUDIO_CLASSIFY_H__

#include <stddef.h>

// Pure C/C++ inline helpers safe for C++98/C++11 OpenAL translation units (neo/sound/*)
// and C++20 runtime. No engine or SDK header dependencies.

inline int QrayAudioAsciiLower(int c)
{
    if (c >= 'A' && c <= 'Z')
    {
        return c - 'A' + 'a';
    }
    return c;
}

inline bool QrayAudioContainsNoCase(const char *haystack, const char *needle)
{
    if (!haystack || !needle || !needle[0])
    {
        return false;
    }
    for (const char *h = haystack; *h; ++h)
    {
        const char *a = h;
        const char *b = needle;
        while (*a && *b && QrayAudioAsciiLower((unsigned char)*a) == QrayAudioAsciiLower((unsigned char)*b))
        {
            ++a;
            ++b;
        }
        if (!*b)
        {
            return true;
        }
    }
    return false;
}

inline bool QrayAudioShaderIsUiName(const char *shaderName)
{
    if (!shaderName || !shaderName[0])
    {
        return false;
    }
    return QrayAudioContainsNoCase(shaderName, "ui/") ||
           QrayAudioContainsNoCase(shaderName, "/ui/") ||
           QrayAudioContainsNoCase(shaderName, "menu") ||
           QrayAudioContainsNoCase(shaderName, "radio") ||
           QrayAudioContainsNoCase(shaderName, "hud");
}

inline bool QrayAudioNameIsExcludedFromClasses(const char *name)
{
    if (!name || !name[0])
    {
        return false;
    }
    return QrayAudioContainsNoCase(name, "reload") ||
           QrayAudioContainsNoCase(name, "pickup") ||
           QrayAudioContainsNoCase(name, "pick_up") ||
           QrayAudioContainsNoCase(name, "empty") ||
           QrayAudioContainsNoCase(name, "click") ||
           QrayAudioContainsNoCase(name, "idle") ||
           QrayAudioContainsNoCase(name, "hum");
}

inline bool QrayAudioNameMatchesExplosion(const char *name)
{
    if (!name || !name[0])
    {
        return false;
    }
    return QrayAudioContainsNoCase(name, "expl") ||
           QrayAudioContainsNoCase(name, "detonat") ||
           QrayAudioContainsNoCase(name, "blast") ||
           QrayAudioContainsNoCase(name, "sboom") ||
           QrayAudioContainsNoCase(name, "boom") ||
           QrayAudioContainsNoCase(name, "thunder");
}

inline bool QrayAudioNameMatchesHeavyWeapon(const char *name)
{
    if (!name || !name[0])
    {
        return false;
    }
    return QrayAudioContainsNoCase(name, "chaingun") ||
           QrayAudioContainsNoCase(name, "chain_gun") ||
           QrayAudioContainsNoCase(name, "chain gun") ||
           QrayAudioContainsNoCase(name, "machinegun") ||
           QrayAudioContainsNoCase(name, "machine_gun") ||
           QrayAudioContainsNoCase(name, "plasma") ||
           QrayAudioContainsNoCase(name, "rocket") ||
           QrayAudioContainsNoCase(name, "bfg") ||
           QrayAudioContainsNoCase(name, "soulcube") ||
           QrayAudioContainsNoCase(name, "flamethrower") ||
           QrayAudioContainsNoCase(name, "grenade") ||
           QrayAudioContainsNoCase(name, "doublebarrel") ||
           QrayAudioContainsNoCase(name, "double_barrel");
}

// Returns QrAudioSourceClass value: 0=default, 1=heavy_weapon, 2=explosion.
inline int QrayAudioClassifyShaderName(const char *shaderName, const char *sampleName)
{
    if (shaderName && QrayAudioContainsNoCase(shaderName, "nav_editor/"))
    {
        return 0;
    }
    if (QrayAudioNameIsExcludedFromClasses(shaderName) ||
        QrayAudioNameIsExcludedFromClasses(sampleName))
    {
        return 0;
    }
    if (QrayAudioNameMatchesExplosion(shaderName) || QrayAudioNameMatchesExplosion(sampleName))
    {
        return 2;
    }
    if (QrayAudioNameMatchesHeavyWeapon(shaderName) || QrayAudioNameMatchesHeavyWeapon(sampleName))
    {
        return 1;
    }
    return 0;
}

inline bool QrayAudioNameIsNonFireWeaponFoley(const char *name)
{
    if (!name || !name[0])
    {
        return false;
    }
    return QrayAudioNameIsExcludedFromClasses(name) ||
           QrayAudioContainsNoCase(name, "raise") ||
           QrayAudioContainsNoCase(name, "putaway") ||
           QrayAudioContainsNoCase(name, "dryfire") ||
           QrayAudioContainsNoCase(name, "lowammo") ||
           QrayAudioContainsNoCase(name, "windup") ||
           QrayAudioContainsNoCase(name, "winddown") ||
           QrayAudioContainsNoCase(name, "motorloop") ||
           QrayAudioContainsNoCase(name, "acquire") ||
           QrayAudioContainsNoCase(name, "pump");
}

inline bool QrayAudioIsBulletImpactOrRicochet(const char *shaderName, const char *sampleName)
{
    return QrayAudioContainsNoCase(shaderName, "bullet_impact") ||
           QrayAudioContainsNoCase(shaderName, "bullet_ricochet") ||
           QrayAudioContainsNoCase(shaderName, "ricochet") ||
           QrayAudioContainsNoCase(shaderName, "bullet_flight") ||
           QrayAudioContainsNoCase(sampleName, "ricochet") ||
           QrayAudioContainsNoCase(sampleName, "bullet_impact");
}

inline bool QrayAudioIsWeaponFireName(const char *shaderName, const char *sampleName)
{
    if (!shaderName || !shaderName[0])
    {
        return false;
    }
    if (QrayAudioContainsNoCase(shaderName, "nav_editor/") ||
        QrayAudioNameIsNonFireWeaponFoley(shaderName) ||
        QrayAudioNameIsNonFireWeaponFoley(sampleName))
    {
        return false;
    }
    return QrayAudioContainsNoCase(shaderName, "chaingun_fire") ||
           QrayAudioContainsNoCase(shaderName, "chain_gun_fire") ||
           QrayAudioContainsNoCase(shaderName, "shotgun_fire") ||
           QrayAudioContainsNoCase(shaderName, "ssg_fire") ||
           QrayAudioContainsNoCase(shaderName, "rocketlauncher_fire") ||
           QrayAudioContainsNoCase(shaderName, "rocket_fire") ||
           QrayAudioContainsNoCase(shaderName, "grenade_fire") ||
           QrayAudioContainsNoCase(shaderName, "grenadelauncher_fire") ||
           QrayAudioContainsNoCase(shaderName, "player_grenade_use") ||
           QrayAudioContainsNoCase(shaderName, "player_handgrenade_throw") ||
           QrayAudioContainsNoCase(shaderName, "bfg_fire") ||
           QrayAudioContainsNoCase(shaderName, "pistol_fire") ||
           QrayAudioContainsNoCase(shaderName, "machinegun_fire") ||
           QrayAudioContainsNoCase(shaderName, "plasma_fire");
}

// Per-weapon fire and bullet impact/ricochet gain balancing on top of -10 dBFS normalization.
inline float QrayAudioComputeWeaponAndImpactGainScale(const char *shaderName, const char *sampleName,
                                                      bool isFirstPerson)
{
    if (shaderName && QrayAudioContainsNoCase(shaderName, "nav_editor/"))
    {
        return 1.0f;
    }
    if (QrayAudioIsBulletImpactOrRicochet(shaderName, sampleName))
    {
        return 0.175f;
    }
    if ((isFirstPerson || QrayAudioContainsNoCase(shaderName, "player_")) &&
        (QrayAudioContainsNoCase(shaderName, "footstep") ||
         QrayAudioContainsNoCase(sampleName, "footstep")))
    {
        return 0.20f;
    }
    if (QrayAudioNameIsNonFireWeaponFoley(shaderName) ||
        QrayAudioNameIsNonFireWeaponFoley(sampleName))
    {
        return 1.0f;
    }
    if (!QrayAudioIsWeaponFireName(shaderName, sampleName))
    {
        return 1.0f;
    }
    if (QrayAudioContainsNoCase(shaderName, "shotgun_fire") ||
        QrayAudioContainsNoCase(shaderName, "ssg_fire"))
    {
        return isFirstPerson ? 4.0f : 1.70f;
    }
    if (QrayAudioContainsNoCase(shaderName, "machinegun_fire"))
    {
        return isFirstPerson ? 2.25f : 1.275f;
    }
    if (!isFirstPerson)
    {
        // Enemy / 3D world weapon shots stay quieter than the player's own 1P weapon.
        return 0.85f;
    }
    if (QrayAudioContainsNoCase(shaderName, "chaingun_fire") ||
        QrayAudioContainsNoCase(shaderName, "chain_gun_fire"))
    {
        return 3.0f;
    }
    if (QrayAudioContainsNoCase(shaderName, "rocketlauncher_fire") ||
        QrayAudioContainsNoCase(shaderName, "rocket_fire") ||
        QrayAudioContainsNoCase(shaderName, "grenade_fire") ||
        QrayAudioContainsNoCase(shaderName, "grenadelauncher_fire") ||
        QrayAudioContainsNoCase(shaderName, "player_grenade_use") ||
        QrayAudioContainsNoCase(shaderName, "player_handgrenade_throw") ||
        QrayAudioContainsNoCase(shaderName, "bfg_fire"))
    {
        return 2.0f;
    }
    if (QrayAudioContainsNoCase(shaderName, "pistol_fire") ||
        QrayAudioContainsNoCase(shaderName, "plasma_fire"))
    {
        return 1.5f;
    }
    return 1.0f;
}

#endif // __QRAY_AUDIO_CLASSIFY_H__

#include "sys/qray_surface_x11.h"

#include <SDL.h>
#include <SDL_syswm.h>

#if defined(__linux__) && !defined(__ANDROID__)
#include <X11/Xlib.h>

// Avoid leaking Xlib macros even locally in this translation unit.
#ifdef None
#undef None
#endif
#ifdef Bool
#undef Bool
#endif
#ifdef True
#undef True
#endif
#ifdef False
#undef False
#endif
#ifdef Status
#undef Status
#endif
#ifdef Success
#undef Success
#endif
#ifdef Always
#undef Always
#endif
#ifdef CurrentTime
#undef CurrentTime
#endif
#ifdef KeyPress
#undef KeyPress
#endif
#ifdef KeyRelease
#undef KeyRelease
#endif
#ifdef FocusIn
#undef FocusIn
#endif
#ifdef FocusOut
#undef FocusOut
#endif
#ifdef FontChange
#undef FontChange
#endif
#ifdef Expose
#undef Expose
#endif
#ifdef Convex
#undef Convex
#endif
#ifdef Button1
#undef Button1
#endif
#ifdef Button2
#undef Button2
#endif
#ifdef Button3
#undef Button3
#endif
#ifdef Button4
#undef Button4
#endif
#ifdef Button5
#undef Button5
#endif
#endif

bool Sys_GetQrayXlibSurface(SDL_Window *window, void **outDisplay, unsigned long *outWindow)
{
    if (!window || !outDisplay || !outWindow)
    {
        return false;
    }
    *outDisplay = nullptr;
    *outWindow = 0;

#if defined(__linux__) && !defined(__ANDROID__) && !defined(D3_SDL3)
    SDL_SysWMinfo wmInfo{};
    SDL_VERSION(&wmInfo.version);
    if (!SDL_GetWindowWMInfo(window, &wmInfo))
    {
        return false;
    }
    if (wmInfo.subsystem != SDL_SYSWM_X11)
    {
        return false;
    }
    *outDisplay = static_cast<void *>(wmInfo.info.x11.display);
    *outWindow = static_cast<unsigned long>(wmInfo.info.x11.window);
    return (*outDisplay != nullptr && *outWindow != 0);
#else
    return false;
#endif
}

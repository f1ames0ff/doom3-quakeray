#include "sys/qray_surface_win32.h"

#include <SDL.h>
#include <SDL_syswm.h>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

bool Sys_GetQrayWin32Surface(SDL_Window *window, void **outInstance, void **outHwnd)
{
    if (!window || !outInstance || !outHwnd)
    {
        return false;
    }
    *outInstance = nullptr;
    *outHwnd = nullptr;

#if defined(_WIN32) && !defined(D3_SDL3)
    SDL_SysWMinfo wmInfo{};
    SDL_VERSION(&wmInfo.version);
    if (!SDL_GetWindowWMInfo(window, &wmInfo))
    {
        return false;
    }
    if (wmInfo.subsystem != SDL_SYSWM_WINDOWS)
    {
        return false;
    }
    *outHwnd = static_cast<void *>(wmInfo.info.win.window);
    *outInstance = static_cast<void *>(wmInfo.info.win.hinstance ? wmInfo.info.win.hinstance
                                                                  : GetModuleHandleW(nullptr));
    return (*outInstance != nullptr && *outHwnd != nullptr);
#else
    return false;
#endif
}

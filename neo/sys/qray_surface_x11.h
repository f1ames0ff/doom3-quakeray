#pragma once

struct SDL_Window;

// Extracts X11 Display* and Window handle from an SDL_Window in a translation unit
// isolated from Doom 3 headers (X11/Xlib.h defines macros like None, Bool, Status).
bool Sys_GetQrayXlibSurface(SDL_Window *window, void **outDisplay, unsigned long *outWindow);

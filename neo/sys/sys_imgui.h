#ifndef NEO_SYS_SYS_IMGUI_H_
#define NEO_SYS_SYS_IMGUI_H_

#ifndef IMGUI_DISABLE
#include "../libs/imgui/imgui.h"
#endif

namespace D3 {
namespace ImGuiHooks {

#ifndef IMGUI_DISABLE

extern ImGuiContext* imguiCtx; // this is only here so IsImguiEnabled() can use it inline

inline bool IsImguiEnabled()
{
	return imguiCtx != NULL;
}

// using void* instead of SDL_Window and SDL_GLContext to avoid dragging SDL headers into sys_imgui.h
extern bool Init(void* sdlWindow, void* sdlGlContext);

extern void Shutdown();

// called with every SDL event by Sys_GetEvent()
// returns true if ImGui has handled the event (so it shouldn't be handled by D3)
extern bool ProcessEvent(const void* sdlEvent);

// returns true if the system cursor should be shown because an ImGui overlay wants focus
extern bool ShouldShowCursor();

// NewFrame() is called once per D3 frame, after all events have been gotten
extern void NewFrame();

// called at the end of the D3 frame, when all other D3 rendering is done
extern void EndFrame();

#else // IMGUI_DISABLE - just stub out everything

inline bool IsImguiEnabled()
{
	return false;
}

inline bool Init(void* sdlWindow, void* sdlGlContext)
{
	return false;
}

inline void Shutdown() {}

inline bool ProcessEvent(const void* sdlEvent) { return false; }

inline bool ShouldShowCursor() { return false; }

inline void NewFrame() {}

inline void EndFrame() {}

#endif

}} //namespace D3::ImGuiHooks

#endif /* NEO_SYS_SYS_IMGUI_H_ */

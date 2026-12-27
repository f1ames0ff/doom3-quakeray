#include "sys_sdl.h"

#if SDL_VERSION_ATLEAST(3, 0, 0)
  // compat with SDL2
  #define SDL_KEYDOWN SDL_EVENT_KEY_DOWN
#endif

#include "sys_imgui.h"

#include "../libs/imgui/backends/imgui_impl_opengl2.h"

#if SDL_VERSION_ATLEAST(3, 0, 0)
  #include "../libs/imgui/backends/imgui_impl_sdl3.h"
  #define ImGui_ImplSDLx_InitForOpenGL ImGui_ImplSDL3_InitForOpenGL
  #define ImGui_ImplSDLx_Shutdown ImGui_ImplSDL3_Shutdown
  #define ImGui_ImplSDLx_NewFrame ImGui_ImplSDL3_NewFrame
#else
  #include "../libs/imgui/backends/imgui_impl_sdl2.h"
  #define ImGui_ImplSDLx_InitForOpenGL ImGui_ImplSDL2_InitForOpenGL
  #define ImGui_ImplSDLx_Shutdown ImGui_ImplSDL2_Shutdown
  #define ImGui_ImplSDLx_NewFrame ImGui_ImplSDL2_NewFrame
#endif

#include "framework/Common.h"
#include "framework/KeyInput.h"
#include "renderer/qgl.h"
#include "renderer/tr_local.h" // glConfig

#ifdef D3_QUAKERAY
#include "renderer/qray/QrayBackend.h"
#include "renderer/qray/QrayProfiler.h"
#endif

namespace D3 {
namespace ImGuiHooks {

#ifdef _MSC_VER
  #include "proggyvector_font.h"
#else
  #include "proggyvector_font_base85.h"
#endif

static SDL_Window* sdlWindow = NULL;
ImGuiContext* imguiCtx = NULL;
static bool haveNewFrame = false;
static bool imgui_initialized = false;

bool Init(void* _sdlWindow, void* sdlGlContext)
{
	common->Printf( "Initializing ImGui\n" );

	sdlWindow = (SDL_Window*)_sdlWindow;

	IMGUI_CHECKVERSION();
	imguiCtx = ImGui::CreateContext();
	if ( imguiCtx == NULL ) {
		common->Warning( "Failed to create ImGui Context!\n" );
		return false;
	}
	ImGuiIO& io = ImGui::GetIO();
	io.IniFilename = nullptr;

	ImGui::StyleColorsDark();

#ifdef _MSC_VER
	io.Fonts->AddFontFromMemoryCompressedTTF(ProggyVector_compressed_data, ProggyVector_compressed_size);
#else
	io.Fonts->AddFontFromMemoryCompressedBase85TTF(ProggyVector_compressed_data_base85);
#endif

#ifdef D3_QUAKERAY
	if ( R_UseQuakeRay() ) {
#if !SDL_VERSION_ATLEAST(3, 0, 0)
		if ( ! ImGui_ImplSDL2_InitForVulkan( sdlWindow ) ) {
			ImGui::DestroyContext( imguiCtx );
			imguiCtx = NULL;
			common->Warning( "Failed to initialize ImGui SDL2 Vulkan backend!\n" );
			return false;
		}
#else
		if ( ! ImGui_ImplSDL3_InitForVulkan( sdlWindow ) ) {
			ImGui::DestroyContext( imguiCtx );
			imguiCtx = NULL;
			common->Warning( "Failed to initialize ImGui SDL3 Vulkan backend!\n" );
			return false;
		}
#endif
		if ( ! QrayUi_ImGuiInit() ) {
			ImGui_ImplSDLx_Shutdown();
			ImGui::DestroyContext( imguiCtx );
			imguiCtx = NULL;
			common->Warning( "Failed to initialize ImGui QuakeRay renderer backend!\n" );
			return false;
		}
	} else
#endif
	{
		if ( ! ImGui_ImplSDLx_InitForOpenGL( sdlWindow, sdlGlContext ) ) {
			ImGui::DestroyContext( imguiCtx );
			imguiCtx = NULL;
			common->Warning( "Failed to initialize ImGui SDL platform backend!\n" );
			return false;
		}

		if ( ! ImGui_ImplOpenGL2_Init() ) {
			ImGui_ImplSDLx_Shutdown();
			ImGui::DestroyContext( imguiCtx );
			imguiCtx = NULL;
			common->Warning( "Failed to initialize ImGui OpenGL renderer backend!\n" );
			return false;
		}
	}

	const char* f10bind = idKeyInput::GetBinding( K_F10 );
	if ( f10bind && idStr::Icmp( f10bind, "dhewm3Settings" ) == 0 ) {
		idKeyInput::SetBinding( K_F10, "" );
	}

	imgui_initialized = true;
	return true;
}

void Shutdown()
{
	if ( imgui_initialized ) {
		common->Printf( "Shutting down ImGui\n" );

#ifdef D3_QUAKERAY
		if ( R_UseQuakeRay() ) {
			QrayUi_ImGuiShutdown();
		} else
#endif
		{
			ImGui_ImplOpenGL2_Shutdown();
		}
		ImGui_ImplSDLx_Shutdown();
		ImGui::DestroyContext( imguiCtx );
		imguiCtx = NULL;
		haveNewFrame = false;
		imgui_initialized = false;
	}
}

void NewFrame()
{
	D3P_ScopedCPUSample(Imgui_NewFrame);
	if ( haveNewFrame ) {
		EndFrame();
	}

#ifdef D3_QUAKERAY
	const bool profilerOverlayActive = R_UseQuakeRay() && QrayProfiler_IsOverlayEnabled();
#else
	const bool profilerOverlayActive = false;
#endif
	if ( !profilerOverlayActive ) {
		return;
	}

#ifdef D3_QUAKERAY
	if ( !R_UseQuakeRay() )
#endif
	{
		ImGui_ImplOpenGL2_NewFrame();
	}

	ImGui::GetIO().ConfigFlags |= ImGuiConfigFlags_NoMouseCursorChange;
	ImGui_ImplSDLx_NewFrame();
	ImGui::NewFrame();
	haveNewFrame = true;
}

bool ProcessEvent(const void* sdlEvent)
{
#ifdef D3_QUAKERAY
	if ( R_UseQuakeRay() && sdlEvent != nullptr ) {
		const SDL_Event* qev = (const SDL_Event*)sdlEvent;
		if ( qev->type == SDL_KEYDOWN ) {
#if SDL_VERSION_ATLEAST(3, 0, 0)
			const SDL_Keycode key = qev->key.key;
			const SDL_Keymod mod = qev->key.mod;
			const bool ctrlShift = ( mod & ( SDL_KMOD_CTRL | SDL_KMOD_SHIFT ) ) == ( SDL_KMOD_CTRL | SDL_KMOD_SHIFT );
#else
			const SDL_Keycode key = qev->key.keysym.sym;
			const Uint16 mod = qev->key.keysym.mod;
			const bool ctrlShift = ( mod & ( KMOD_CTRL | KMOD_SHIFT ) ) == ( KMOD_CTRL | KMOD_SHIFT );
#endif
			if ( ctrlShift && key == SDLK_p ) {
				QrayProfiler_ToggleOverlay();
				return true;
			}
			if ( QrayProfiler_IsOverlayEnabled() ) {
				if ( ctrlShift && key == SDLK_LEFT ) {
					QrayProfiler_CycleTab( -1 );
					return true;
				}
				if ( ctrlShift && key == SDLK_RIGHT ) {
					QrayProfiler_CycleTab( 1 );
					return true;
				}
				if ( key >= SDLK_1 && key <= SDLK_6 ) {
					QrayProfiler_SetTab( (int)( key - SDLK_1 ) );
					return true;
				}
			}
		}
	}
#endif
	return false;
}

bool ShouldShowCursor()
{
	return false;
}

void EndFrame()
{
#ifdef D3_QUAKERAY
	const bool profilerOverlayActive = R_UseQuakeRay() && QrayProfiler_IsOverlayEnabled();
#else
	const bool profilerOverlayActive = false;
#endif
	if ( !haveNewFrame && !profilerOverlayActive ) {
		return;
	}

	if ( !haveNewFrame ) {
		NewFrame();
	}
	haveNewFrame = false;

#ifdef D3_QUAKERAY
	if ( R_UseQuakeRay() ) {
		QrayProfiler_DrawImGuiOverlay();
	}
#endif
	ImGui::Render();

#ifdef D3_QUAKERAY
	if ( R_UseQuakeRay() ) {
		QrayUi_RenderImGui( ImGui::GetDrawData() );
		return;
	}
#endif

	qglDisable( GL_VERTEX_PROGRAM_ARB );
	qglDisable( GL_FRAGMENT_PROGRAM_ARB );

	GLint curArrayBuffer = 0;
	if ( glConfig.ARBVertexBufferObjectAvailable ) {
		qglGetIntegerv( GL_ARRAY_BUFFER_BINDING_ARB, &curArrayBuffer );
		qglBindBufferARB( GL_ARRAY_BUFFER_ARB, 0 );
	}

	for ( int i = glConfig.maxTextureUnits - 1 ; i >= 0 ; i-- ) {
		GL_SelectTexture( i );
		qglDisable( GL_TEXTURE_2D );
		if ( glConfig.texture3DAvailable ) {
			qglDisable( GL_TEXTURE_3D );
		}
		if ( glConfig.cubeMapAvailable ) {
			qglDisable( GL_TEXTURE_CUBE_MAP_EXT );
		}
	}

	ImGui_ImplOpenGL2_RenderDrawData( ImGui::GetDrawData() );

	if ( curArrayBuffer != 0 ) {
		qglBindBufferARB( GL_ARRAY_BUFFER_ARB, curArrayBuffer );
	}
}

}} //namespace D3::ImGuiHooks

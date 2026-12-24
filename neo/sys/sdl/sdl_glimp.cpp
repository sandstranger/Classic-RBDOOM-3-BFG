/*
===========================================================================

Doom 3 GPL Source Code
Copyright (C) 1999-2011 id Software LLC, a ZeniMax Media company.
Copyright (C) 2012 dhewg (dhewm3)
Copyright (C) 2012-2014 Robert Beckebans
Copyright (C) 2013 Daniel Gibson

This file is part of the Doom 3 GPL Source Code ("Doom 3 Source Code").

Doom 3 Source Code is free software: you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation, either version 3 of the License, or
(at your option) any later version.

Doom 3 Source Code is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with Doom 3 Source Code.  If not, see <http://www.gnu.org/licenses/>.

In addition, the Doom 3 Source Code is also subject to certain additional terms. You should have received a copy of these additional terms immediately following the terms and conditions of the GNU General Public License which accompanied the Doom 3 Source Code.  If not, please request a copy in writing from id Software at the address below.

If you have questions concerning this license or the applicable additional terms, you may contact in writing id Software LLC, c/o ZeniMax Media Inc., Suite 120, Rockville, Maryland 20850 USA.

===========================================================================
*/

#include "precompiled.h"
#pragma hdrstop

// DG: SDL.h somehow needs the following functions, so #undef those silly
//     "don't use" #defines from Str.h
#undef strncmp
#undef strcasecmp
#undef vsnprintf
// DG end

#include <SDL3/SDL.h>
#include "res/doom_ico.cpp"

#include "renderer/RenderCommon.h"
#include "sdl_local.h"
#if ANDROID
#include <vector>
#include "AngleShaderCache.h"
#include "SwappyController.h"
#endif

// RB: only relevant if using SDL 2.0
#if defined(__APPLE__) || defined(_WIN32) || defined(__linux__)
// only core profile is supported on OS X
idCVar r_useOpenGL32( "r_useOpenGL32", "2", CVAR_INTEGER, "0 = OpenGL 3.x (compatibility profile if it uses 3.2 or newer), 1 = OpenGL 3.2 compatibility profile, 2 = OpenGL 3.2 core profile", 0, 2 );
#else
idCVar r_useOpenGL32( "r_useOpenGL32", "0", CVAR_INTEGER, "0 = OpenGL 3.x (compatibility profile if it uses 3.2 or newer), 1 = OpenGL 3.2 compatibility profile, 2 = OpenGL 3.2 core profile", 0, 2 );
#endif
// RB end

extern idCVar r_fullscreen;
extern idCVar swf_cursorDPI;

static bool grabbed = false;

static SDL_GLContext context = NULL;

SDL_Window* window = NULL;

#ifdef ANDROID
#include <mutex>
// (set by the launcher through JNA on the java side's thread, read on the game's)
static std::mutex supportedRefreshRatesMutex;
static std::vector<int> supportedRefreshRates;

extern "C"{
__attribute__((used)) __attribute__((visibility("default")))
void setRefreshRates(const int* targetRefreshRates, int size) {
	std::lock_guard<std::mutex> lock(supportedRefreshRatesMutex);
	for (int i = 0; targetRefreshRates != nullptr && i < size; i++)
	{
		supportedRefreshRates.push_back(targetRefreshRates[i]);
	}
}
}
#endif

#ifdef _WIN32
/*
====================
GLW_WM_CREATE
====================
*/
void GLW_WM_CREATE(HWND hWnd)
{}
#endif

/*
===================
GLimp_PreInit

 R_GetModeListForDisplay is called before GLimp_Init(), but SDL needs SDL_Init() first.
 So do that in GLimp_PreInit()
 Calling that function more than once doesn't make a difference
===================
*/

void GLimp_PreInit() // DG: added this function for SDL compatibility
{
	// GK: not needed on this platform anymore, so just do nothing
}

/*
===================
GLimp_GetSupportedVersion
===================
*/
/*
 GK: Supported Version retrieval. First we need a context without the version attributes set,
 in order to retrieve it from the system and use it acordingly later with other flags and attributes
 */
void GLimp_GetSupportedVersion(int* major, int* minor) {
#ifndef ANDROID
	window = SDL_CreateWindow(ENGINE_NAME,
							0, 0, SDL_WINDOW_OPENGL );
	// DG end
	if (window != NULL) {
		context = SDL_GL_CreateContext( window );
		if (context != NULL) {
			int gladResult = gladLoadGL((GLADloadfunc) SDL_GL_GetProcAddress);
			*major = GLAD_VERSION_MAJOR(gladResult);
			*minor = GLAD_VERSION_MINOR(gladResult);
			SDL_GL_DestroyContext(context);
			context = NULL;
		}
		SDL_DestroyWindow(window);
		window = NULL;
	}
#else
	*major = 3;
	*minor = 2;
#endif
}

int SDL_GetDisplayFromIndex(int index) {
	int count = 0;
	SDL_DisplayID* displays = SDL_GetDisplays(&count);
	// DG: SDL2 implementation

	if (displays == 0 || index >= count)
	{
		// requested invalid displaynum
		SDL_free(displays);
		return index;
	}
	SDL_DisplayID result = displays[index - 1];
	SDL_free(displays);
	return result;
}

/*
===================
GLimp_Init
===================
*/
bool GLimp_Init( glimpParms_t parms )
{
	common->Printf( "Initializing OpenGL subsystem\n" );
	
	GLimp_PreInit(); // DG: make sure SDL is initialized
	// DG: make window resizable
#ifndef ANDROID
	Uint32 flags = SDL_WINDOW_OPENGL | SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY | SDL_WINDOW_MOUSE_GRABBED;
	// DG end

	if( parms.fullScreen )
		flags |= SDL_WINDOW_FULLSCREEN;
	else if (parms.fullScreen < 0)
		flags |= SDL_WINDOW_BORDERLESS;
#else
	Uint32 flags = SDL_WINDOW_OPENGL | SDL_WINDOW_HIGH_PIXEL_DENSITY | SDL_WINDOW_FULLSCREEN | SDL_WINDOW_MOUSE_GRABBED;
#endif
		
	//GK: Preffered Pixel Format
	int colorbits = 8;
#ifndef ANDROID
	int depthbits = 24;
#else
	int depthbits = 16;
#endif
	int stencilbits = 8;

	SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);

	SDL_GL_SetAttribute(SDL_GL_STEREO, parms.stereo ? 1 : 0);

#if defined(ANDROID)
	// r_antiAliasing's MSAA without HDR in the window itself: its samples on the tile, resolved as each tile is written
	// out, the scene drawn straight into the window in one render pass (no _post0 resolved and drawn into the window,
	// idRenderBackend::SetupPostChain). Up to 4 samples: more cost tile memory on most GPUs, a scene of more goes through
	// _post0. HDR, and every frame after another count is chosen in the menu (the window keeps the samples it was made
	// with until the next start), have the scene target's samples as before (EXT_multisampled_render_to_texture,
	// Framebuffer::EnsureSceneTargets). Under ANGLE too: the frame's pass resolves the window while it is still open at
	// the swap, and Swappy's EGL fence, which ended it before, is made after the swap for such a window (the app's
	// SwappyController.cpp). A window or a context that can't be made with samples: the same mode again without them
	int windowSamples = ( parms.multiSamples > 1 && parms.multiSamples <= 4 && !r_useHDR.GetBool() ) ? parms.multiSamples : 0;
#else
	SDL_GL_SetAttribute(SDL_GL_MULTISAMPLEBUFFERS, parms.multiSamples ? 1 : 0);
	SDL_GL_SetAttribute(SDL_GL_MULTISAMPLESAMPLES, parms.multiSamples);
#endif

	SDL_GL_SetAttribute(SDL_GL_ACCELERATED_VISUAL, 1);
#ifndef ANDROID
	SDL_GL_SetAttribute(SDL_GL_FRAMEBUFFER_SRGB_CAPABLE, 1);

	int major = 3;
	int minor = r_useOpenGL32.GetInteger() > 0 ? 2 : 0;
	int acceptableMinor = minor;
	GLimp_GetSupportedVersion(&major, &minor);
	if (major < 3 || major == 3 && minor <= acceptableMinor) {
		common->FatalError("GLimp_Init: OpenGL version is not supported!\n");
	}
	SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, major);
	SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, minor);

	if (r_debugContext.GetBool() && major == 4 && minor >= 3)
	{
		SDL_GL_SetAttribute(SDL_GL_CONTEXT_FLAGS, SDL_GL_CONTEXT_DEBUG_FLAG);
	}
	// RB begin
	if (major > 3 || (major == 3 && minor >= 2)) {
		SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, r_useOpenGL32.GetInteger() == 2 ? SDL_GL_CONTEXT_PROFILE_CORE : SDL_GL_CONTEXT_PROFILE_COMPATIBILITY);
		glConfig.driverType = r_useOpenGL32.GetInteger() == 2 ? GLDRV_OPENGL32_CORE_PROFILE : GLDRV_OPENGL32_COMPATIBILITY_PROFILE;
	}
	// RB end
#else
	// an ES 3.2 context and nothing below it: base vertex draws, vertex attrib binding, GLSL ES 3.20
	SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
	SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
	SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 2);
#endif
	
	for( int i = 0; i < 4; i++ )
	{
		if (i >= 1) {
			depthbits = 16;
		}
		if (i >= 2) {
			stencilbits = 0;
		}
		if (i >= 3) {
			colorbits = 4;
		}
			
		SDL_GL_SetAttribute( SDL_GL_RED_SIZE, colorbits );
		SDL_GL_SetAttribute( SDL_GL_GREEN_SIZE, colorbits);
		SDL_GL_SetAttribute( SDL_GL_BLUE_SIZE, colorbits);
		SDL_GL_SetAttribute(SDL_GL_ALPHA_SIZE, colorbits);
		
		SDL_GL_SetAttribute( SDL_GL_DEPTH_SIZE, depthbits);
		SDL_GL_SetAttribute( SDL_GL_STENCIL_SIZE, stencilbits );
#if defined(ANDROID)
		SDL_GL_SetAttribute( SDL_GL_MULTISAMPLEBUFFERS, windowSamples > 0 ? 1 : 0 );
		SDL_GL_SetAttribute( SDL_GL_MULTISAMPLESAMPLES, windowSamples );
#endif

#ifndef ANDROID
		// DG: set display num for fullscreen
		int windowPos = SDL_WINDOWPOS_UNDEFINED;
		int windowPosY = SDL_WINDOWPOS_UNDEFINED;
		if( parms.fullScreen > 0 )
		{
			int count = 0;
			SDL_DisplayID* displays = SDL_GetDisplays(&count);
			if( displays == 0 || parms.fullScreen > count )
			{
				common->Warning( "Couldn't set display to num %i because we only have %i displays",
								 parms.fullScreen, count );
			}
			else
			{
				// -1 because SDL starts counting displays at 0, while parms.fullScreen starts at 1
				SDL_DisplayID displayID = displays[parms.fullScreen - 1];
				windowPos = SDL_WINDOWPOS_UNDEFINED_DISPLAY( ( displayID ) );
				windowPosY = SDL_WINDOWPOS_UNDEFINED_DISPLAY( ( displayID ) );
			}
			SDL_free(displays);
		} else if (parms.fullScreen == 0) {
			windowPos = parms.x;
			windowPosY = parms.y;
		}
		// TODO: if parms.fullScreen == -1 there should be a borderless window spanning multiple displays
		/*
		 * NOTE that this implicitly handles parms.fullScreen == -2 (from r_fullscreen -2) meaning
		 * "do fullscreen, but I don't care on what monitor", at least on my box it's the monitor with
		 * the mouse cursor.
		 */
		

		//GK: Create a dummy window right now in order to initialize SDL_Window, in the end call GLimp_SetScreenParms to apply the expected settings
		 SDL_PropertiesID props = SDL_CreateProperties();
    	 SDL_SetStringProperty(props, SDL_PROP_WINDOW_CREATE_TITLE_STRING, ENGINE_NAME);
    	 SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_X_NUMBER, 250);
    	 SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_Y_NUMBER, 250);
    	 SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_WIDTH_NUMBER, 860);
    	 SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_HEIGHT_NUMBER, 600);
    	 // For window flags you should use separate window creation properties,
    	 // but for easier migration from SDL2 you can use the following:
    	 SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_FLAGS_NUMBER, flags);
     	 window = SDL_CreateWindowWithProperties(props);
    	 SDL_DestroyProperties(props);
		// DG end
#else
		window = SDL_CreateWindow("", 0, 0, flags);
#endif
		if (!window) {
			common->DPrintf("Couldn't make Window with GL Mode %d/%d/%d: %s", colorbits, depthbits, stencilbits, SDL_GetError());
#if defined(ANDROID)
			if( windowSamples > 0 )
			{
				windowSamples = 0;	// this mode again, without samples
				i--;
			}
#endif
			continue;
		}
		
		context = SDL_GL_CreateContext( window );
		
		if( !context )
		{
			common->DPrintf( "Couldn't set GL mode %d/%d/%d: %s\n",
				colorbits, depthbits, stencilbits, SDL_GetError() );
			// the next mode gets a new window (Android has room for only one)
			SDL_DestroyWindow( window );
			window = NULL;
#if defined(ANDROID)
			if( windowSamples > 0 )
			{
				windowSamples = 0;	// this mode again, without samples
				i--;
			}
#endif
			continue;
		}

		bool result = SDL_GL_MakeCurrent(window, context);
		if (!result) {
			common->DPrintf( "Couldn't make GL context %d/%d/%d current: %s\n",
							 colorbits, depthbits, stencilbits, SDL_GetError() );
			SDL_GL_DestroyContext( context );
			context = NULL;
			SDL_DestroyWindow( window );
			window = NULL;
#if defined(ANDROID)
			if( windowSamples > 0 )
			{
				windowSamples = 0;	// this mode again, without samples
				i--;
			}
#endif
			continue;
		}
			
		// RB begin
		SDL_GetWindowSizeInPixels( window, &glConfig.nativeScreenWidth, &glConfig.nativeScreenHeight );
		// RB end

#ifndef ANDROID
		glConfig.isFullscreen = ( SDL_GetWindowFlags( window ) & SDL_WINDOW_FULLSCREEN ) == SDL_WINDOW_FULLSCREEN;
#else
		parms.width = glConfig.nativeScreenWidth;
		parms.height = glConfig.nativeScreenHeight;
		parms.fullScreen = true;
		glConfig.isFullscreen = true;
		r_customWidth.SetInteger(glConfig.nativeScreenWidth);
		r_customHeight.SetInteger(glConfig.nativeScreenHeight);
		r_windowWidth.SetInteger(glConfig.nativeScreenWidth);
		r_windowHeight.SetInteger(glConfig.nativeScreenHeight);
		r_fullscreen.SetInteger(1);
#endif
		
		common->Printf( "Using %d color bits, %d depth, %d stencil display\n",
						colorbits, depthbits, stencilbits );
#if defined(ANDROID)
		// the count the window was made for, 0 when it got no samples (no frame buffer object is bound yet). The driver may
		// round it up (Mali has no 2x and makes 4): compared with the scene's count (Framebuffer::LDRSceneWantsTarget),
		// what it made would never match, and every frame went through _post0
		int madeSamples = 0;
		if( !SDL_GL_GetAttribute( SDL_GL_MULTISAMPLESAMPLES, &madeSamples ) )
		{
			madeSamples = 0;
		}
		glConfig.windowSamples = madeSamples > 1 ? windowSamples : 0;
		common->Printf( "Window samples: %d%s\n", madeSamples, glConfig.windowSamples > 0 ? " (r_antiAliasing's MSAA without HDR in the window)" : "" );
#endif
						
		glConfig.colorBits = colorbits;
		glConfig.depthBits = depthbits;
		glConfig.stencilBits = stencilbits;
		glConfig.pixelAspect = 1.0f;	// FIXME: some monitor modes may be distorted
#ifndef ANDROID
		// should side-by-side stereo modes be consider aspect 0.5?
		swf_cursorDPI.SetFloat(SDL_GetWindowDisplayScale(window));
#else
		swf_cursorDPI.SetFloat(1.5f);
#endif
		// RB end
		
		break;
	}
	
	if( !window )
	{
        common->FatalError("No usable GL mode found: %s", SDL_GetError() );
		return false;
	}

#ifndef ANDROID
	Uint32 rmask, gmask, bmask, amask;
	SDL_PixelFormat format;
#if SDL_BYTEORDER == SDL_BIG_ENDIAN
	int shift = (doom_icon.bytes_per_pixel == 3) ? 8 : 0;
	rmask = 0xff000000 >> shift;
	gmask = 0x00ff0000 >> shift;
	bmask = 0x0000ff00 >> shift;
	amask = 0x000000ff >> shift;
	format = SDL_PIXELFORMAT_RGBA8888;
#else // little endian, like x86
	rmask = 0x000000ff;
	gmask = 0x0000ff00;
	bmask = 0x00ff0000;
	amask = (doom_icon.bytes_per_pixel == 3) ? 0 : 0xff000000;
	format = SDL_PIXELFORMAT_ABGR8888;
#endif
	SDL_Surface* surf = SDL_CreateSurfaceFrom(doom_icon.width, doom_icon.height, format, (void*)doom_icon.pixel_data, doom_icon.width * 4);
#if 0
	SDL_Surface* surf = SDL_CreateRGBSurfaceFrom((void*)doom_icon.pixel_data, doom_icon.width, doom_icon.height,
		doom_icon.bytes_per_pixel * 8, doom_icon.bytes_per_pixel * doom_icon.width, rmask, gmask, bmask, amask);
#endif

	SDL_SetWindowIcon(window, surf);
#endif

	glConfig.swapControlTearAvailable = SDL_GL_SetSwapInterval(-1);
	r_swapInterval.SetModified();
	
#ifndef ANDROID
	int gladResult = gladLoadGL((GLADloadfunc) SDL_GL_GetProcAddress);
	if( !gladResult )
	{
		// gladLoadGL failed, something is seriously wrong
		common->FatalError( "^3GLimp_Init() - GLAD could not load OpenGL subsystem" );
	}
	else
	{
		common->Printf( "Using GLEW %s\n", glewGetString( GLEW_VERSION ) );
	}
#else
	SDL_GL_MakeCurrent(window, context);
	angle_blobcache_install("doom3_bfg_edition");
	if (!gladLoadGLES2Loader((GLADloadproc)SDL_GL_GetProcAddress)) {
        common->FatalError("Failed to initialize GLAD\n");
        return false;
    }
	if (!GLAD_GL_ES_VERSION_3_2) {
		// the renderer draws with ES 3.2 and nothing below it
		common->FatalError("System doesn't support OpenGL ES 3.2\n");
		return false;
	}
#endif
	
	idStr windowDriver = idStr(SDL_GetCurrentVideoDriver());
	common->Printf("SDL Video Driver: %s\n", windowDriver.c_str());
	// DG: disable cursor, we have two cursors in menu (because mouse isn't grabbed in menu)
	SDL_HideCursor();
	// DG end
	//GK: Keep mouse grab disabled by default
	Sys_GrabMouseCursor(false);
	//GK: Properly apply screen parms
	GLimp_SetScreenParms(parms);
	return true;
}
/*
===================
 Helper functions for GLimp_SetScreenParms()
===================
*/

// SDL1 doesn't support multiple displays, so the source is much shorter and doesn't need separate functions
// makes sure the window will be full-screened on the right display and returns the SDL display index
static int ScreenParmsHandleDisplayIndex( glimpParms_t parms )
{
#ifndef ANDROID
	int displayIdx;
	if( parms.fullScreen > 0 )
	{
		displayIdx = 0; // first display for SDL is 0, in parms it's 1
	}
	else // -2 == use current display
	{
		displayIdx = SDL_GetDisplayForWindow( window );
		if( displayIdx < 0 ) // for some reason the display for the window couldn't be detected
			displayIdx = 0;
	}
	int count = 0;
	SDL_DisplayID* displays = SDL_GetDisplays(&count);
	if( displays == 0 || parms.fullScreen > count )
	{
		common->Warning( "Can't set fullscreen mode to display number %i, because SDL2 only knows about %i displays!",
						 parms.fullScreen, count );
		SDL_free(displays);
		return -1;
	}
	displayIdx = displayIdx == 0 ? displays[parms.fullScreen - 1] : displayIdx;
	SDL_free(displays);
	
	if( parms.fullScreen != glConfig.isFullscreen )
	{
		// we have to switch to another display
		if( glConfig.isFullscreen )
		{
			// if we're already in fullscreen mode but want to switch to another monitor
			// we have to go to windowed mode first to move the window.. SDL-oddity.
			SDL_SetWindowFullscreen( window, false );
		}
		// select display ; SDL_WINDOWPOS_UNDEFINED_DISPLAY() doesn't work.
		int x = SDL_WINDOWPOS_CENTERED_DISPLAY( displayIdx );
		// move window to the center of selected display
		SDL_SetWindowPosition( window, x, x );
	}
	return displayIdx;
#else
	return 0;
#endif
}

static bool SetScreenParmsFullscreen( glimpParms_t parms )
{
#ifndef ANDROID
	SDL_DisplayMode* m = NULL;
	int displayIdx = ScreenParmsHandleDisplayIndex( parms );
	if( displayIdx < 0 )
		return false;
		
	// get current mode of display the window should be full-screened on
	
	int modeCount = -1;
	SDL_DisplayMode** displayModes = SDL_GetFullscreenDisplayModes(displayIdx, &modeCount);
	int wDiff = INT32_MAX;
	int hDiff = INT32_MAX;
	int rDiff = INT32_MAX;
	for (int i = 0; i < modeCount; i++) {
		int nwDiff = abs(displayModes[i]->w - parms.width);
		int nhDiff = abs(displayModes[i]->h - parms.height);
		int parsedRefreshRate = idMath::Ceil(displayModes[i]->refresh_rate);
		int nrDiff = abs(parsedRefreshRate - parms.displayHz);
		if (nwDiff < wDiff || nhDiff < hDiff || nrDiff < rDiff) {
			wDiff = nwDiff;
			hDiff = nhDiff;
			rDiff = nrDiff;
			m = displayModes[i];
		}
		if (wDiff == 0 && hDiff == 0 && rDiff == 0) {
			m = displayModes[i];
			break;
		}
	}
	
	// GK: Similar to Windows get the Display mode closest to what the monitor can offer (AND DONT CHECK THE REFRESH RATE)


	// if (parms.width < m.w || parms.height < m.h) {
	// 	m.w = parms.width;
	// 	m.h = parms.height;
	// }

	// if we're currently not in fullscreen mode, we need to switch to fullscreen
	if (!(SDL_GetWindowFlags(window) & SDL_WINDOW_FULLSCREEN))
	{
		if( !SDL_SetWindowFullscreen( window, true ) )
		{
			common->Warning( "Couldn't switch to fullscreen mode, reason: %s!", SDL_GetError() );
			return false;
		}
		SDL_SyncWindow(window);
	}
	
	// set that displaymode
	if( !SDL_SetWindowFullscreenMode( window, m ) )
	{
		common->Warning( "Couldn't set window mode for fullscreen, reason: %s", SDL_GetError() );
		return false;
	}
	SDL_SyncWindow(window);
	const SDL_DisplayMode* mode = SDL_GetWindowFullscreenMode(window);
	if (m->displayID != mode->displayID && m->w != mode->w && m->h != mode->h) {
		common->Warning( "Window mode is not applied, reason: %s", SDL_GetError() );
		return false;
	}
	
	return true;
#else
	return true;
#endif
}

static bool SetScreenParmsWindowed( glimpParms_t parms )
{
#ifndef ANDROID
	// if we're currently in fullscreen mode, we need to disable that
	if( SDL_GetWindowFlags( window ) & SDL_WINDOW_FULLSCREEN)
	{
		if( !SDL_SetWindowFullscreen( window, false ) )
		{
			common->Warning( "Couldn't switch to windowed mode, reason: %s!", SDL_GetError() );
			return false;
		}
		
	}
	SDL_SetWindowSize( window, parms.width, parms.height );
	SDL_SetWindowPosition( window, parms.x, parms.y );
	SDL_SetWindowBordered(window, parms.fullScreen == 0);
	return true;
#else
	return false;
#endif
}

/*
===================
GLimp_SetScreenParms
===================
*/
bool GLimp_SetScreenParms( glimpParms_t parms )
{
#ifndef ANDROID
	if( parms.fullScreen > 0 )
	{
		if( !SetScreenParmsFullscreen( parms ) )
			return false;
	}
	else if( parms.fullScreen <= 0 ) // windowed mode + Borderless mode
	{
		if( !SetScreenParmsWindowed( parms ) )
			return false;
	}
	else
	{
		common->Warning( "GLimp_SetScreenParms: fullScreen -1 (borderless window for multiple displays) currently unsupported!" );
		return false;
	}
#endif
	SDL_SyncWindow(window);
	
	// Note: the following stuff would also work with SDL1.2
	SDL_GL_SetAttribute( SDL_GL_STEREO, parms.stereo ? 1 : 0 );
	
#if defined(ANDROID)
	// (no new window: it keeps the samples GLimp_Init made it with, glConfig.windowSamples)
#else
	SDL_GL_SetAttribute( SDL_GL_MULTISAMPLEBUFFERS, parms.multiSamples ? 1 : 0 );
	SDL_GL_SetAttribute( SDL_GL_MULTISAMPLESAMPLES, parms.multiSamples );
#endif

#ifndef ANDROID
	glConfig.isFullscreen = parms.fullScreen;
#else
	glConfig.isFullscreen = true;
#endif
	glConfig.isStereoPixelFormat = parms.stereo;
	SDL_GetWindowSizeInPixels( window, &glConfig.nativeScreenWidth, &glConfig.nativeScreenHeight );
	glConfig.displayFrequency = parms.displayHz;
	glConfig.multisamples = parms.multiSamples;
#ifndef ANDROID
	swf_cursorDPI.SetFloat(SDL_GetWindowDisplayScale(window));
#else
	swf_cursorDPI.SetFloat(1.5f);
#endif
	return true;
}

/*
===================
GLimp_Shutdown
===================
*/

void GLimp_Shutdown()
{
	common->Printf( "Shutting down OpenGL subsystem\n" );
	
	//GK: This wasn't called anywhere else, and is needed in order to properly destroy SDL context
	Sys_ShutdownInput();
	if( context )
	{
		SDL_GL_DestroyContext( context );
		context = NULL;
	}
	
	if( window )
	{
		SDL_DestroyWindow( window );
		window = NULL;
	}

#ifdef ANDROID
    DestroySwappy();
#endif
	atexit(SDL_Quit);
}

/*
===================
GLimp_SwapBuffers
===================
*/
void GLimp_SwapBuffers()
{
#ifdef ANDROID
    if (SwappySwapBuffers()){
        return;
    }
#endif
	if (r_swapInterval.IsModified())
	{
		r_swapInterval.ClearModified();
		int interval = 0;
		if (r_swapInterval.GetInteger() == 1)
			interval = (glConfig.swapControlTearAvailable) ? -1 : 1;
		else if (r_swapInterval.GetInteger() == 2)
			interval = 1;
		SDL_GL_SetSwapInterval(interval);
	}

	SDL_GL_SwapWindow(window);
}
/*
=================
GLimp_SetGamma
=================
*/
void GLimp_SetGamma( unsigned short red[256], unsigned short green[256], unsigned short blue[256] )
{
	if( !window )
	{
		common->Warning( "GLimp_SetGamma called without window" );
		return;
	}
	

	// if( SDL_SetWindowGammaRamp( window, red, green, blue ) )

	// 	common->Warning( "Couldn't set gamma ramp: %s", SDL_GetError() );
}

/*
===================
GLimp_ExtensionPointer
===================
*/
/*
GLExtension_t GLimp_ExtensionPointer(const char *name) {
	assert(SDL_WasInit(SDL_INIT_VIDEO));

	return (GLExtension_t)SDL_GL_GetProcAddress(name);
}
*/

/*
====================
DumpAllDisplayDevices
====================
*/
void DumpAllDisplayDevices()
{
	common->Printf("\n");
	int videoDriverCount = SDL_GetNumVideoDrivers();
	idStr currentVideoDriver = idStr(SDL_GetCurrentVideoDriver());
	common->Printf("Video Drivers\n");
	common->Printf("-------------\n");
	for (int i = 0; i < videoDriverCount; i++) {
		idStr videoDriver = idStr(SDL_GetVideoDriver(i));
		bool isCurrent = videoDriver == currentVideoDriver;
		common->Printf("%s\t%s\n", (isCurrent ? "*" : " "), videoDriver.c_str());
	}
	common->Printf("-------------\n");
	int displayCount = 0;
	SDL_DisplayID* displayIds = SDL_GetDisplays(&displayCount);
	common->Printf("Display Devices\n");
	common->Printf("-------------\n");
	for (int i = 0; i < displayCount; i++) {
		SDL_DisplayID displayId = displayIds[i];
		common->Printf("%i: %s\n", (i + 1), SDL_GetDisplayName(displayId));
		common->Printf("--------------------------\n");
		const SDL_DisplayMode* currentDisplayMode = SDL_GetCurrentDisplayMode(displayId);
		int modeCount = 0;
		SDL_DisplayMode** displayModes = SDL_GetFullscreenDisplayModes(displayId, &modeCount);
		for (int j = 0; j < modeCount; j++) {
			SDL_DisplayMode* displayMode = displayModes[j];
			if (displayMode->h < 720) {
				continue;
			}
			const SDL_PixelFormatDetails* pfd = SDL_GetPixelFormatDetails(displayMode->format);
			bool isCurrent = displayMode->format == currentDisplayMode->format && displayMode->w == currentDisplayMode->w && displayMode->h == currentDisplayMode->h && displayMode->refresh_rate == currentDisplayMode->refresh_rate;
			common->Printf("%s\tWidth:%i Height:%i Refresh Rate:%3.2fHz bpp:%i-bit\n", (isCurrent ? "*" : " "), displayMode->w, displayMode->h, displayMode->refresh_rate, pfd->bits_per_pixel);
		}

	}
	common->Printf("-------------\n");
	common->Printf("\n");
}



class idSort_VidMode : public idSort_Quick< vidMode_t, idSort_VidMode >
{
public:
	int Compare( const vidMode_t& a, const vidMode_t& b ) const
	{
		int wd = a.width - b.width;
		int hd = a.height - b.height;
		int fd = a.displayHz - b.displayHz;
		return ( hd != 0 ) ? hd : ( wd != 0 ) ? wd : fd;
	}
};

/*
====================
R_GetModeListForDisplay
====================
*/
bool R_GetModeListForDisplay( const unsigned requestedDisplayNum, idList<vidMode_t>& modeList )
{
	assert( requestedDisplayNum >= 0 );
	unsigned displayIndex = requestedDisplayNum + 1;
	
	modeList.Clear();

	int count = 0;
	SDL_DisplayID* displays = SDL_GetDisplays(&count);
	// DG: SDL2 implementation
	if (displays == 0 || displayIndex > (unsigned)count)
	{
		// requested invalid displaynum
		SDL_free(displays);
		return false;
	}
	SDL_DisplayID displayId = displays[displayIndex - 1];
	SDL_free(displays);
	int numModes = 0;
	SDL_DisplayMode** modes = SDL_GetFullscreenDisplayModes(displayId, &numModes);
	if (numModes > 0)
	{
		for (int i = 0; i < numModes; i++)
		{
			SDL_DisplayMode m = *modes[i];
			if (m.h < 720) {
				continue;
			}

			vidMode_t mode;
			mode.width = m.w;
			mode.height = m.h;
			int parsedRefreshRate = idMath::Ceil(m.refresh_rate);
			mode.displayHz = parsedRefreshRate ? parsedRefreshRate : 60; // default to 60 if unknown (0)
			modeList.AddUnique(mode);
		}
	}

	SDL_free(modes);
		
	return modeList.Num() > 0;
	// DG end
}

class idSort_int : public idSort_Quick< int, idSort_int >
{
public:
	int Compare(const int a, const int b) const
	{
		int diff = a - b;
		return diff;
	}
};

/*
====================
R_GetModeListForDisplay
====================
*/
bool R_GetRefreshListForDisplay(const unsigned requestedDisplayNum, idList<int>& refreshList)
{
	refreshList.Clear();
#ifndef ANDROID
	assert(requestedDisplayNum >= 0);
	unsigned displayIndex = requestedDisplayNum;
	int count = 0;
	SDL_DisplayID* displays = SDL_GetDisplays(&count);
	// DG: SDL2 implementation

	if (displays == 0 || displayIndex >= (unsigned)count)
	{
		// requested invalid displaynum
		SDL_free(displays);
		return false;
	}
	SDL_DisplayID displayId = displays[displayIndex];
	SDL_free(displays);

	int numModes = 0;
	SDL_DisplayMode** modes = SDL_GetFullscreenDisplayModes(displayId, &numModes);
	if (numModes > 0)
	{
		for (int i = 0; i < numModes; i++)
		{
			SDL_DisplayMode m = *modes[i];
			int parsedRefreshRate = idMath::Ceil(m.refresh_rate);
			if (refreshList.Find(parsedRefreshRate) != NULL) {
				continue;
			}
			if (m.h < 720) {
				continue;
			}

			refreshList.AddUnique(parsedRefreshRate);
		}

		if (refreshList.Num() < 1)
		{
			common->Warning("Couldn't get a single video mode for display %i, using default ones..!\n", requestedDisplayNum);
			return false;
		}

		// sort with lowest resolution first
		refreshList.SortWithTemplate(idSort_int());
	}
	else
	{
		common->Warning("Can't get Video Info, using default modes...\n");
		if (numModes < 0)
		{
			common->Warning("Reason was: %s\n", SDL_GetError());
		}
		SDL_free(modes);
		return false;
	}
	SDL_free(modes);
	return true;
	// DG end
#else
	std::lock_guard<std::mutex> lock(supportedRefreshRatesMutex);
	for (const int refreshRate : supportedRefreshRates) {
		refreshList.AddUnique(refreshRate);
	}
	return true;
#endif
}

bool R_GetScreenResolution(const unsigned displayNum, int& w, int& h, int& hz) {
#ifndef ANDROID
	SDL_DisplayID display = SDL_GetDisplayFromIndex(displayNum);
	const SDL_DisplayMode* current = SDL_GetCurrentDisplayMode(display);
	if (current != NULL) {
		w = current->w;
		h = current->h;
		int parsedRefreshRate = idMath::Ceil(current->refresh_rate);
		hz = parsedRefreshRate;
		return true;
	}
	return false;
#else
	return false;
#endif

}

/*
====================
Sys_ChangeTitle
====================
 */
 void Sys_ChangeTitle( const char* string )
 {
	 SDL_SetWindowTitle(window, string);
 }

#ifdef USE_OPENXR
void* GetOpenXRGraphicsBinding()
{
	idStr videoDriver = idStr(SDL_GetCurrentVideoDriver());
#ifdef __linux__
	if (!idStr::Icmp(videoDriver, "x11")) {
			x11Binding = {XR_TYPE_GRAPHICS_BINDING_OPENGL_XLIB_KHR};
			x11Binding.xDisplay = (Display *)SDL_GetPointerProperty(SDL_GetWindowProperties(window), SDL_PROP_WINDOW_X11_DISPLAY_POINTER, NULL);
			Window xwindow = (Window)SDL_GetNumberProperty(SDL_GetWindowProperties(window), SDL_PROP_WINDOW_X11_WINDOW_NUMBER, 0);
			XWindowAttributes xattrs;
			XGetWindowAttributes(x11Binding.xDisplay, xwindow, &xattrs);
			x11Binding.visualid = XVisualIDFromVisual(xattrs.visual);
			GLXContext context = (GLXContext)SDL_GL_GetCurrentContext();
			x11Binding.glxContext = context;
			x11Binding.glxDrawable = glXGetCurrentDrawable();
			int elements = 0;
			x11Binding.glxFBConfig = glXGetFBConfigs(x11Binding.xDisplay, 0, &elements)[0];
			return &x11Binding;
		}
		if (!idStr::Icmp(videoDriver, "wayland")) {
			waylandBinding = {XR_TYPE_GRAPHICS_BINDING_OPENGL_WAYLAND_KHR};
			waylandBinding.display = (struct wl_display *)SDL_GetPointerProperty(SDL_GetWindowProperties(window), SDL_PROP_WINDOW_WAYLAND_DISPLAY_POINTER, NULL);
			return &waylandBinding;
		}
#endif
#ifdef _WIN32
		if (!idStr::Icmp(videoDriver, "windows")) {
			win32Binding = { XR_TYPE_GRAPHICS_BINDING_OPENGL_WIN32_KHR };
			win32Binding.hDC = (HDC)SDL_GetPointerProperty(SDL_GetWindowProperties(window), SDL_PROP_WINDOW_WIN32_HDC_POINTER, NULL);
			win32Binding.hGLRC = (HGLRC)SDL_GL_GetCurrentContext();
			return &win32Binding;
		}
#endif
	return NULL;
}
#endif
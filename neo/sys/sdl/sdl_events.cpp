/*
===========================================================================

Doom 3 GPL Source Code
Copyright (C) 1999-2011 id Software LLC, a ZeniMax Media company.
Copyright (C) 2012 dhewg (dhewm3)
Copyright (C) 2012 Robert Beckebans
Copyright (C) 2013 Daniel Gibson
Copyright (C) 2018 George Kalampokis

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
along with Doom 3 Source Code.	If not, see <http://www.gnu.org/licenses/>.

In addition, the Doom 3 Source Code is also subject to certain additional terms. You should have received a copy of these additional terms immediately following the terms and conditions of the GNU General Public License which accompanied the Doom 3 Source Code.  If not, please request a copy in writing from id Software at the address below.

If you have questions concerning this license or the applicable additional terms, you may contact in writing id Software LLC, c/o ZeniMax Media Inc., Suite 120, Rockville, Maryland 20850 USA.

===========================================================================
*/

#include "precompiled.h"
#pragma hdrstop

// DG: SDL.h somehow needs the following functions, so #undef those silly
//"don't use" #defines from Str.h
#undef strncmp
#undef strcasecmp
#undef vsnprintf
// DG end
#include <SDL3/SDL.h>

#include "renderer/RenderCommon.h"
#include "sdl_local.h"
#ifndef _WIN32
#include "../posix/posix_public.h"
#else
#include "../win32/win_local.h"
#endif
#include "../common/localuser.h"
#include "../../framework/Common.h"
#include <atomic>

static const int MAX_JOYSTICKS = 4; //GK: This thing still works only on PC right? Apparently no

// DG: those are needed for moving/resizing windows
extern idCVar r_windowX;
extern idCVar r_windowY;
extern idCVar r_windowWidth;
extern idCVar r_windowHeight;
extern idCVar com_emergencyexit;
// DG end
//GK: This functions will register any newly connected gamepad and remove any connected one.
void registerGamePad(SDL_GamepadDeviceEvent event);
void removeGamePad(SDL_GamepadDeviceEvent event);
//GK: Change active gamepad to the selected one (this is helpfull when using multiple controllers on Classic DOOM)
void changeGamePad(int controller); 
//GK End

const char* kbdNames[] =
{
	"english", "french", "german", "italian", "spanish", "turkish", "norwegian", NULL
};

idCVar in_keyboard( "in_keyboard", "english", CVAR_SYSTEM | CVAR_ARCHIVE | CVAR_NOCHEAT, "keyboard layout", kbdNames, idCmdSystem::ArgCompletion_String<kbdNames> );

idCVar in_mousegrab("in_mousegrab", "0", CVAR_SYSTEM | CVAR_NOCHEAT | CVAR_ROM, "keeps in memory mouse grabbing when it's allowed to disabled mouse grab");

struct kbd_poll_t
{
	int key;
	bool state;
	
	kbd_poll_t()
	{
	}
	
	kbd_poll_t( int k, bool s )
	{
		key = k;
		state = s;
	}
};

struct mouse_poll_t
{
	int action;
	int value;
	
	mouse_poll_t()
	{
	}
	
	mouse_poll_t( int a, int v )
	{
		action = a;
		value = v;
	}
};

static idList<kbd_poll_t> kbd_polls;
static idList<mouse_poll_t> mouse_polls;

struct joystick_poll_t
{
	int action;
	int value;
	
	// joystick_poll_t()
	// {
	// }
	
	// joystick_poll_t( int a, int v )
	// {
	// 	action = a;
	// 	value = v;
	// }
};

// SDL_GAMEPAD_BUTTON_SOUTH .. SDL_GAMEPAD_BUTTON_DPAD_RIGHT
static const int NUM_GAMEPAD_BUTTONS = 15;

struct joyState {
	int buttons[NUM_GAMEPAD_BUTTONS];
	int LTrigger;
	int RTrigger;
	int LXThumb;
	int LYThumb;
	int RXThumb;
	int RYThumb; 
};

static joyState current[4];
static joyState old[4];
#ifdef ANDROID
static unsigned int tappedButtons = 0;	// a bit for each button pressed since Sys_PollJoystickInputEvents()
#endif
static joystick_poll_t joystick_polls[42];
static int numEvents = 0;
int joyAxis[MAX_JOYSTICKS][6];
SDL_Joystick* joy = NULL;
static SDL_Gamepad* gcontroller[MAX_JOYSTICKS] = {NULL}; //GK: Keep the SDL_Controller global in order to free the SDL_Controller when it's get disconnected
int SDL_joystick_has_hat = 0;
bool buttonStates[MAX_JOYSTICKS][K_LAST_KEY];	// For keeping track of button up/down events
bool joyMod = false; //GK: Similar to Keyboard keyMods (alt, ctrl e.t.c) keep track if the select key is press and hold and use it for shortcuts with a controller
static int currentController;
extern SDL_Window* window;


// The events for idEventLoop. SDL_Poll() reads SDL's into here, and into kbd_polls and mouse_polls for usercmdGen. While a
// level loads, a video plays or the game waits for something SDL_Poll() goes on and nobody takes them: so the lists grow,
// and motion adds up in place (a finger, the gyroscope and the sticks send hundreds a second). They were arrays that threw
// the oldest away when full, releases too.
// There is no SE_NONE at the end of what one SDL_Poll() read: idEventLoop stopped at it, and every SDL_Poll() whose events
// were not taken left all the input one more frame late, for good.
static idList<sysEvent_t> eventQue;
static int eventQueRead = 0;	// the next one to take

#include "sdl2_scancode_mappings.h"
#include <map>

static std::map<SDL_JoystickID, int> reverseControllerMap;

static int SDLScanCodeToKeyNum( SDL_Scancode sc )
{
	int idx = int( sc );
	assert( idx >= 0 && idx < SDL_SCANCODE_COUNT );
	
	return scanCodeToKeyNum[idx];
}

static SDL_Scancode KeyNumToSDLScanCode( int keyNum )
{
	if( keyNum < K_JOY1 )
	{
		for( int i = 0; i < SDL_SCANCODE_COUNT; ++i )
		{
			if( scanCodeToKeyNum[i] == keyNum )
			{
				return SDL_Scancode( i );
			}
		}
	}
	return SDL_SCANCODE_UNKNOWN;
}

static void PushConsoleEvent( const char* s )
{
	char* b;
	size_t len;
	
	len = strlen( s ) + 1;
	b = ( char* )Mem_Alloc( len, TAG_EVENTS );
	strcpy( b, s );
	
	SDL_Event event;
	SDL_zero( event );
	event.type = SDL_EVENT_USER;
	event.user.code = SE_CONSOLE;
	event.user.data1 = ( void* )len;
	event.user.data2 = b;
	
	SDL_PushEvent( &event );
}



/*
=================
Sys_InitInput
=================
*/
void Sys_InitInput()
{
	
	eventQue.SetGranularity( 256 );
	kbd_polls.SetGranularity( 256 );
	mouse_polls.SetGranularity( 256 );
	
	for (int i = 0; i < MAX_JOYSTICKS; i++) {
		memset( &buttonStates[i], 0, sizeof( buttonStates[i] ) );
		memset( &joyAxis[i], 0, sizeof( joyAxis[i] ) );
	}
	memset( &current, 0, sizeof(current) );
	memset( &old, 0, sizeof(old) );
	memset( &joystick_polls, 0, sizeof(joystick_polls) );
	
	in_keyboard.SetModified();
#ifdef ANDROID
	ReconnectGamepads();
#else
	//GK: Check and register controllers already connected to the system
	int numOfControllers = 0;
	SDL_JoystickID* controllers = SDL_GetGamepads(&numOfControllers);
	if (controllers != NULL) {
		for (int i = 0; i < numOfControllers; i++) {
			SDL_GamepadDeviceEvent event = {
				SDL_EVENT_GAMEPAD_ADDED,
				0,
				SDL_GetTicksNS(),
				controllers[i]
			};
			registerGamePad(event);
		}
		SDL_free(controllers);
	}
#endif
	Sys_ClearEvents();
}

/*
=================
Sys_ShutdownInput
=================
*/
void Sys_ShutdownInput()
{
	kbd_polls.Clear();
	mouse_polls.Clear();
	reverseControllerMap.clear();
	for (int i = 0; i < MAX_JOYSTICKS; i++) {
		memset( &buttonStates[i], 0, sizeof( buttonStates[i] ) );
		memset( &joyAxis[i], 0, sizeof( joyAxis[i] ) );
		if (gcontroller[i] != NULL) {
			SDL_CloseGamepad(gcontroller[i]);
			gcontroller[i] = NULL;
		}
	}
	memset( &current, 0, sizeof(current) );
	memset( &old, 0, sizeof(old) );
	memset( &joystick_polls, 0, sizeof(joystick_polls) );
}

/*
===========
Sys_InitScanTable
===========
*/
// Windows has its own version due to the tools
#ifndef _WIN32
void Sys_InitScanTable()
{
}
#endif

/*
===============
Sys_GetConsoleKey
===============
*/
unsigned char Sys_GetConsoleKey( bool shifted )
{
	static unsigned char keys[2] = { '`', '~' };
	
	if( in_keyboard.IsModified() )
	{
		idStr lang = in_keyboard.GetString();
		
		if( lang.Length() )
		{
			if( !lang.Icmp( "french" ) )
			{
				keys[0] = '<';
				keys[1] = '>';
			}
			else if( !lang.Icmp( "german" ) )
			{
				keys[0] = '^';
				keys[1] = 176; // °
			}
			else if( !lang.Icmp( "italian" ) )
			{
				keys[0] = '\\';
				keys[1] = '|';
			}
			else if( !lang.Icmp( "spanish" ) )
			{
				keys[0] = 186; // º
				keys[1] = 170; // ª
			}
			else if( !lang.Icmp( "turkish" ) )
			{
				keys[0] = '"';
				keys[1] = 233; // é
			}
			else if( !lang.Icmp( "norwegian" ) )
			{
				keys[0] = 124; // |
				keys[1] = 167; // §
			}
		}
		
		in_keyboard.ClearModified();
	}
	
	return shifted ? keys[1] : keys[0];
}

/*
===============
Sys_MapCharForKey
===============
*/
unsigned char Sys_MapCharForKey( int key )
{
	return key & 0xff;
}

/*
===============
Sys_GrabMouseCursor
===============
*/
void Sys_GrabMouseCursor( bool grabIt )
{
	if (!window)
	{
		common->Warning("Sys_GrabMouseCursor called without window");
		return;
	}

	bool grab = SDL_GetWindowMouseGrab(window);
	if (grab == grabIt) {
		return; //GK: Nothing to do here
	}


	// DG: check for GRAB_ENABLE instead of GRAB_HIDECURSOR because we always wanna hide it
	if (!SDL_SetWindowRelativeMouseMode(window, grabIt)) {
		common->Warning("Sys_GrabMouseCursor: Failed to execute SDL_SetWindowRelativeMouseMode with Error: %s\n", SDL_GetError());
	}
	if (!SDL_SetWindowMouseGrab(window, grabIt)) {
		common->Warning("Sys_GrabMouseCursor: Failed to execute SDL_SetWindowMouseGrab with Error: %s\n", SDL_GetError());
	}
}

// Adds a gamepad to the state: a button is held if it is on any of them, and of the sticks the one pushed the furthest
// counts (whole: an axis from each would make up a direction nobody pushed)
static void ReadGamepadStick( SDL_Gamepad* gamepad, SDL_GamepadAxis axisX, SDL_GamepadAxis axisY, int& x, int& y )
{
	const int newX = SDL_GetGamepadAxis( gamepad, axisX );
	const int newY = SDL_GetGamepadAxis( gamepad, axisY );
	if( Square( float( newX ) ) + Square( float( newY ) ) > Square( float( x ) ) + Square( float( y ) ) )
	{
		x = newX;
		y = newY;
	}
}

static void ReadGamepad( SDL_Gamepad* gamepad, joyState& state )
{
	if( gamepad == nullptr )
	{
		return;
	}
	for( int button = 0; button < NUM_GAMEPAD_BUTTONS; button++ )
	{
		state.buttons[button] |= SDL_GetGamepadButton( gamepad, SDL_GamepadButton( button ) ) ? 1 : 0;
	}
	ReadGamepadStick( gamepad, SDL_GAMEPAD_AXIS_LEFTX, SDL_GAMEPAD_AXIS_LEFTY, state.LXThumb, state.LYThumb );
	ReadGamepadStick( gamepad, SDL_GAMEPAD_AXIS_RIGHTX, SDL_GAMEPAD_AXIS_RIGHTY, state.RXThumb, state.RYThumb );
	state.LTrigger = Max( state.LTrigger, int( SDL_GetGamepadAxis( gamepad, SDL_GAMEPAD_AXIS_LEFT_TRIGGER ) ) );
	state.RTrigger = Max( state.RTrigger, int( SDL_GetGamepadAxis( gamepad, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER ) ) );
}

static bool IsMotionEvent( sysEventType_t type )
{
	return type == SE_MOUSE || type == SE_MOUSE_ABSOLUTE || type == SE_JOYSTICK;
}

/*
================
Sys_QueEvent

Ptr should either be null, or point to a block of data that can
be freed by the game later.
================
*/
void Sys_QueEvent( sysEventType_t type, int value, int value2, int ptrLength, void *ptr, int inputDeviceNum ) {
	if( IsMotionEvent( type ) )
	{
		// all the motion since the last key, button or character is one event
		for( int i = eventQue.Num() - 1; i >= eventQueRead && IsMotionEvent( eventQue[i].evType ); i-- )
		{
			sysEvent_t& last = eventQue[i];
			if( last.evType != type )
			{
				if( last.evType == SE_JOYSTICK || type == SE_JOYSTICK )
				{
					continue;
				}
				break;	// the cursor set and the cursor moved: their order counts
			}
			if( type == SE_MOUSE )
			{
				last.evValue += value;
				last.evValue2 += value2;
				return;
			}
			if( type == SE_MOUSE_ABSOLUTE )
			{
				last.evValue = value;
				last.evValue2 = value2;
				return;
			}
			if( last.evValue == value && last.inputDevice == inputDeviceNum )	// this axis of this gamepad
			{
				last.evValue2 = value2;
				return;
			}
		}
	}

	sysEvent_t ev = { };
	ev.evType = type;
	ev.evValue = value;
	ev.evValue2 = value2;
	ev.evPtrLength = ptrLength;
	ev.evPtr = ptr;
	ev.inputDevice = inputDeviceNum;
	eventQue.Append( ev );
}

// The motion since the last button is one: usercmdGen takes MAX_MOUSE_EVENTS a frame
static void AddMouseMotion( int action, float motion )
{
	const int value = SDL_lroundf( motion * MOUSE_DELTA_UNITS );
	for( int i = mouse_polls.Num() - 1; i >= 0 && ( mouse_polls[i].action == M_DELTAX || mouse_polls[i].action == M_DELTAY ); i-- )
	{
		if( mouse_polls[i].action == action )
		{
			mouse_polls[i].value += value;
			return;
		}
	}
	mouse_polls.Append( mouse_poll_t( action, value ) );
}

int SDL_DisplayIDToIndex(SDL_DisplayID displayId) {
	int displayCount = -1;
	SDL_DisplayID* displays = SDL_GetDisplays(&displayCount);
	if (displayCount > 0) {
		for (int i = 0; i < displayCount; i++) {
			if (displays[i] == displayId) {
				SDL_free(displays);
				return i + 1;
			}
		}
	}
	SDL_free(displays);
	return displayId;
}

// DG: fake a "mousewheel not pressed anymore" event for SDL2
// so scrolling in menus stops after one step
static int mwheelRel = 0;
static int32 uniChar = 0;

static void ReleaseMouseWheel()
{
	if( mwheelRel )
	{
		Sys_QueEvent( SE_KEY, mwheelRel, 0, 0, NULL, 0 );
		mwheelRel = 0;
	}
}

// void PushJoyButton( int key, bool value )
// {
// 	// So we don't keep sending the same SE_KEY message over and over again
// 	if( buttonStates[key] != value )
// 	{
// 		buttonStates[key] = value;
// 		Sys_QueEvent( SE_KEY, key, value, 0, NULL, 0 );
// 	}
// }

#if ANDROID
extern void SetMute(bool mute);

// needToInvokeMouseButtonsEvents() for the java side, worked out on the game's thread every frame (SDL_Poll): the java
// side's thread asked the game itself (Shell_IsActive, IsPDAOpen) while the game's thread changed it
static std::atomic<int> g_javaMouseButtons(0);
#endif

static void ResumeGame(){
	if (cvarSystem == nullptr || soundSystem == nullptr){
		return;
	}
	// unset modifier, in case alt-tab was used to leave window and ALT is still set
	// as that can cause fullscreen-toggling when pressing enter...
	SDL_Keymod currentmod = SDL_GetModState();
	int newmod = SDL_KMOD_NONE;
	if (currentmod & SDL_KMOD_CAPS) // preserve capslock
		newmod |= SDL_KMOD_CAPS;

	SDL_SetModState((SDL_Keymod)newmod);

	// DG: un-pause the game when focus is gained, that also re-grabs the input
	//     disabling the cursor is now done once in GLimp_Init() because it should always be disabled
#ifndef ANDROID
	soundSystem->SetMute(false);	// (android's: the lifecycle event watch, see AndroidLifeCycleEventFilter)
#endif
    cvarSystem->SetCVarBool("com_pausePlatform", false);
	cvarSystem->SetCVarBool("com_pause", false);
}

static void PauseGame(){
	if (cvarSystem == nullptr || soundSystem == nullptr){
		return;
	}
#ifndef ANDROID
	soundSystem->SetMute(true);
#endif
	cvarSystem->SetCVarBool("com_pausePlatform", true);
	cvarSystem->SetCVarBool("com_pause", true);
}

void SDL_Poll()
{
	sysEvent_t res = { };

#if ANDROID
	g_javaMouseButtons = (game != nullptr && (game->Shell_IsActive() || game->IsPDAOpen())) ? 1 : 0;
#endif
	
	SDL_Event ev;
	int key;
	// int range = 16384;
	// int axis = 0;
	// int percent;
#ifndef ANDROID
	sys_jEvents joyEvent;
#endif
	
	// WM0110: previous state of joystick hat
	static int previous_hat_state = SDL_HAT_CENTERED;

	if( uniChar )
	{
		Sys_QueEvent(SE_CHAR, uniChar, 1, 0, NULL, 0);
		
		uniChar = 0;
	}

	ReleaseMouseWheel();

	if (console->Active()) {
		if (!SDL_TextInputActive(window)) {
			if (!SDL_StartTextInput(window)) {
				common->Warning("Error initializing text input: %s\n", SDL_GetError());
			}
		}
	}
	else {
		if (SDL_TextInputActive(window)) {
			SDL_StopTextInput(window);
		}
	}
	// loop until there is an event we care about or no more events
	while ( SDL_PollEvent( &ev ) )
	{
		switch (ev.type)
		{
			/*
			* =====================================
			*				Window
			* =====================================
			*/
#ifndef ANDROID
			case SDL_EVENT_WINDOW_FOCUS_GAINED:
			{
				ResumeGame();
				break;
			}

			case SDL_EVENT_WINDOW_FOCUS_LOST:
				SDL_MinimizeWindow(window);
				PauseGame();
				// DG end
				break;
#endif
			case SDL_EVENT_WINDOW_MOUSE_LEAVE:
				// mouse has left the window
				Sys_QueEvent(SE_MOUSE_LEAVE, 0, 0, 0, NULL, 0);
				break;
#ifndef ANDROID
			// DG: handle resizing and moving of window
			case SDL_EVENT_WINDOW_RESIZED:
#else
			case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
#endif
			{
				int w = ev.window.data1;
				int h = ev.window.data2;
#ifdef ANDROID
				if (w == glConfig.nativeScreenWidth && h == glConfig.nativeScreenHeight) {
					break; // the size the window was made with: nothing to restart for
				}
				r_windowWidth.SetInteger(w);
				r_windowHeight.SetInteger(h);

				r_customWidth.SetInteger(w);
				r_customHeight.SetInteger(h);
#else
				if (r_fullscreen.GetInteger() == 0) {
					r_windowWidth.SetInteger(w);
					r_windowHeight.SetInteger(h);
				}
#endif
				glConfig.nativeScreenWidth = w;
				glConfig.nativeScreenHeight = h;
				cmdSystem->BufferCommandText(CMD_EXEC_APPEND, "vid_restart\n");
				break;
			}
#ifndef ANDROID
			case SDL_EVENT_WINDOW_MOVED:
			{

				int x = ev.window.data1;
				int y = ev.window.data2;
				if (r_fullscreen.GetInteger() == 0) {
					r_windowX.SetInteger(x);
					r_windowY.SetInteger(y);
				}
				cmdSystem->BufferCommandText(CMD_EXEC_APPEND, "vid_restart\n");
				break;
			}
#endif
			case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
			{
				com_emergencyexit.SetBool(true);
				soundSystem->SetMute(true);
				cmdSystem->BufferCommandText(CMD_EXEC_APPEND, "quit\n");
				break;
			}
			case SDL_EVENT_QUIT:
				PushConsoleEvent("quit");
				break;
			/*
			* =====================================
			*				Keyboard
			* =====================================
			*/
			case SDL_EVENT_KEY_DOWN: {
#ifndef ANDROID
				if (ev.key.key == SDLK_RETURN && (ev.key.mod & SDL_KMOD_ALT) > 0)
				{
					// DG: go to fullscreen on current display, instead of always first display
					int fullscreen = 0;
					if (!renderSystem->IsFullScreen())
					{
						// this will be handled as "fullscreen on current window"
						// r_fullscreen 1 means "fullscreen on first window" in d3 bfg
						SDL_Rect* windowRect = new SDL_Rect();
						windowRect->x = r_windowX.GetInteger();
						windowRect->y = r_windowY.GetInteger();
						windowRect->w = r_windowWidth.GetInteger();
						windowRect->h = r_windowHeight.GetInteger();
						fullscreen = SDL_GetDisplayForRect(windowRect);
						fullscreen = SDL_DisplayIDToIndex(fullscreen);
						delete(windowRect);
						if (fullscreen <= 0) {
							common->Printf("SDL3: Failed to detect Display index from Window with error message: %s\n", SDL_GetError());
						}

					}
					cvarSystem->SetCVarInteger("r_fullscreen", fullscreen);
					// DG end
					cmdSystem->BufferCommandText(CMD_EXEC_APPEND, "vid_restart\n");
					break; // handle next event
				}
#endif

				// DG: ctrl-g to un-grab mouse - yeah, left ctrl shoots, then just use right ctrl :)
				if (ev.key.key == SDLK_G && (ev.key.mod & SDL_KMOD_CTRL) > 0)
				{
					bool grab = SDL_GetWindowMouseGrab(window);
					grab = !grab;
					in_mousegrab.SetBool(grab);
					Sys_GrabMouseCursor(grab);
					break; // handle next event
				}
				// DG end
				[[fallthrough]];
			}
			// fall through
			case SDL_EVENT_KEY_UP:
			{

				// DG: special case for SDL_SCANCODE_GRAVE - the console key under Esc
				if (ev.key.scancode == SDL_SCANCODE_GRAVE)
				{
					key = K_GRAVE;
					uniChar = K_BACKSPACE; // bad hack to get empty console inputline..
				} // DG end, the original code is in the else case
				else
				{
					key = SDLScanCodeToKeyNum(ev.key.scancode);

					if (key == 0)
					{
						// SDL2 has no ev.key.keysym.unicode anymore.. but the scancode should work well enough for console
						if (ev.type == SDL_EVENT_KEY_DOWN && !ev.key.repeat) // FIXME: don't complain if this was an ASCII char and the console is open?
							common->Warning("unmapped SDL key %d scancode %d", ev.key.key, ev.key.scancode);

						break; // just handle next event
					}
				}

				kbd_polls.Append(kbd_poll_t(key, ev.key.down == true));

				Sys_QueEvent(SE_KEY, key, (ev.key.down == true ? 1 : 0), 0, NULL, 0);

				if (key == K_BACKSPACE && ev.key.down == true)
					Sys_QueEvent(SE_CHAR, key, 1, 0, NULL, 0);
				break;
			}
			case SDL_EVENT_TEXT_INPUT: {
				// all of it at once: a keyboard's word was kept in an array of 512, a character a frame, and the next one
				// wrote over the rest
				const char* text = ev.text.text;
				while (const Uint32 c = SDL_StepUTF8(&text, NULL))
				{
					if (c != SDL_INVALID_UNICODE_CODEPOINT)
					{
						Sys_QueEvent(SE_CHAR, c, 1, 0, NULL, 0);
					}
				}
				break;
			}
			/*
			* =====================================
			*				Mouse
			* =====================================
			*/
			case SDL_EVENT_MOUSE_MOTION: {
#ifndef ANDROID
				const bool isConsoleActive = console->Active();
				
				if (isConsoleActive) {
					SDL_ShowCursor();
				}
				else {
					SDL_HideCursor();
				}
				Sys_QueEvent(SE_MOUSE_ABSOLUTE, ev.motion.x, ev.motion.y, 0, NULL, 0);
#else
				// absolute in the menus and the PDA (their cursor), relative in game: the touch controls and the gyro
				// are tuned to it (Sys_PollMouseInputEvents queues no SE_MOUSE on Android)
				if (game && (game->Shell_IsActive() || game->IsPDAOpen()))
				{
					Sys_QueEvent(SE_MOUSE_ABSOLUTE, ev.motion.x, ev.motion.y, 0, NULL, 0);
				}
				else
				{
					// in whole pixels, the rest waits for the next motion: a slow finger moves less than one at a time
					static float restX = 0.0f, restY = 0.0f;
					restX += ev.motion.xrel;
					restY += ev.motion.yrel;
					const int dx = (int)restX, dy = (int)restY;
					restX -= dx;
					restY -= dy;
					if (dx != 0 || dy != 0)
					{
						Sys_QueEvent(SE_MOUSE, dx, dy, 0, NULL, 0);
					}
				}
#endif

				// (SDL's motion has fractions: in whole pixels a slow finger, or the gyroscope, did not turn the view at all)
				AddMouseMotion(M_DELTAX, ev.motion.xrel);
				AddMouseMotion(M_DELTAY, ev.motion.yrel);
				break;
			}

			case SDL_EVENT_MOUSE_WHEEL:
				if (ev.wheel.integer_y == 0) {
					break; // (part of a step: SDL counts them up)
				}
				mouse_polls.Append(mouse_poll_t(M_DELTAZ, ev.wheel.integer_y));

				// (the step before in the same frame, the other way maybe: it stayed pressed)
				ReleaseMouseWheel();

				// remember mousewheel direction to issue a "not pressed anymore" event
				mwheelRel = (ev.wheel.integer_y > 0) ? K_MWHEELUP : K_MWHEELDOWN;
				Sys_QueEvent(SE_KEY, mwheelRel, 1, 0, NULL, 0);
				break;

			case SDL_EVENT_MOUSE_BUTTON_DOWN:
			case SDL_EVENT_MOUSE_BUTTON_UP:
				res.evType = SE_KEY;

				switch (ev.button.button)
				{
				case SDL_BUTTON_LEFT:
					res.evValue = K_MOUSE1;
					mouse_polls.Append(mouse_poll_t(M_ACTION1, ev.button.down == true ? 1 : 0));
					break;
				case SDL_BUTTON_MIDDLE:
					res.evValue = K_MOUSE3;
					mouse_polls.Append(mouse_poll_t(M_ACTION3, ev.button.down == true ? 1 : 0));
					break;
				case SDL_BUTTON_RIGHT:
					res.evValue = K_MOUSE2;
					mouse_polls.Append(mouse_poll_t(M_ACTION2, ev.button.down == true ? 1 : 0));
					break;

				default:
					// handle X1 button and above
					if (ev.button.button <= 16) // d3bfg doesn't support more than 16 mouse buttons
					{
						int buttonIndex = ev.button.button - SDL_BUTTON_LEFT;
						res.evValue = K_MOUSE1 + buttonIndex;
						mouse_polls.Append(mouse_poll_t(M_ACTION1 + buttonIndex, ev.button.down == true ? 1 : 0));
						break;
					}
					else // unsupported mouse button
					{
						continue; // just ignore
					}
				}

				res.evValue2 = ev.button.down == true ? 1 : 0;

				Sys_QueEvent(res.evType, res.evValue, res.evValue2, 0, NULL, 0);
				break;
			/*
			* =====================================
			*				Gamepad
			* =====================================
			*/
#ifndef ANDROID // read there as they are, all as one (Sys_PollJoystickInputEvents)
			case SDL_EVENT_GAMEPAD_AXIS_MOTION:
				if (reverseControllerMap.find(ev.gaxis.which) == reverseControllerMap.end()) {
					break; // not open (any more): [] made it the first one's
				}
				joyEvent = (sys_jEvents)(J_AXIS_LEFT_X + ev.gaxis.axis);
				switch(joyEvent) {
					case J_AXIS_LEFT_X:
						current[reverseControllerMap[ev.gaxis.which]].LXThumb = ev.gaxis.value;
						break;
					case J_AXIS_LEFT_Y:
						current[reverseControllerMap[ev.gaxis.which]].LYThumb = ev.gaxis.value;
						break;
					case J_AXIS_RIGHT_X:
						current[reverseControllerMap[ev.gaxis.which]].RXThumb = ev.gaxis.value;
						break;
					case J_AXIS_RIGHT_Y:
						current[reverseControllerMap[ev.gaxis.which]].RYThumb = ev.gaxis.value;
						break;
					case J_AXIS_LEFT_TRIG:
						current[reverseControllerMap[ev.gaxis.which]].LTrigger = ev.gaxis.value;
						break;
					case J_AXIS_RIGHT_TRIG:
						current[reverseControllerMap[ev.gaxis.which]].RTrigger = ev.gaxis.value;
						break;

				}
				break;
			case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
				{
					//GK: If joymod is not active, just check if it's going to get active. If it is active then check for combination keys and apply the right logic
					if (!joyMod) {
						if (ev.gbutton.button == SDL_GAMEPAD_BUTTON_BACK && ev.gbutton.down == true) {
							joyMod = true;
						}
					} else {
						if ((ev.gbutton.button == SDL_GAMEPAD_BUTTON_DPAD_UP || ev.gbutton.button == SDL_GAMEPAD_BUTTON_DPAD_DOWN) && ev.gbutton.down == true) {
							int direction = ev.gbutton.button == SDL_GAMEPAD_BUTTON_DPAD_UP ? 1 : -1;
							// (the next one there is: they leave gaps when they go)
							for (int controller = currentController + direction; controller >= 0 && controller < MAX_JOYSTICKS; controller += direction) {
								if (gcontroller[controller] != NULL) {
									changeGamePad(controller);
									break;
								}
							}
						}
					}

				}
				[[fallthrough]];
			case SDL_EVENT_GAMEPAD_BUTTON_UP: {
				if (joyMod && ev.gbutton.button == SDL_GAMEPAD_BUTTON_BACK && ev.gbutton.down == false) {
					joyMod = false;
				}
				// the paddles, the touchpad and the Share button have no place in it: they went over the triggers and the sticks
				if( ev.gbutton.button < NUM_GAMEPAD_BUTTONS && reverseControllerMap.find(ev.gbutton.which) != reverseControllerMap.end() )
				{
					current[reverseControllerMap[ev.gbutton.which]].buttons[ev.gbutton.button] = (ev.gbutton.down == true ? 1 : 0);
				}
				break;
			}
			case SDL_EVENT_GAMEPAD_ADDED:
			case SDL_EVENT_JOYSTICK_ADDED: {
				registerGamePad(ev.gdevice);
				break;
			}
			case SDL_EVENT_GAMEPAD_REMOVED:
			case SDL_EVENT_JOYSTICK_REMOVED: {
				removeGamePad(ev.gdevice);
				break;
			}
#else
			// The lifecycle event watch (AndroidLifeCycleEventFilter) sees these first, on the java side's thread: what is the
			// game's is done here, on its thread
			case SDL_EVENT_JOYSTICK_ADDED:
			case SDL_EVENT_JOYSTICK_REMOVED:
			case SDL_EVENT_GAMEPAD_ADDED:
			case SDL_EVENT_GAMEPAD_REMAPPED:
			case SDL_EVENT_GAMEPAD_REMOVED:
				ReconnectGamepads();
				break;
			case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
				if (ev.gbutton.button < NUM_GAMEPAD_BUTTONS) {
					tappedButtons |= 1u << ev.gbutton.button;
				}
				break;
			case SDL_EVENT_WILL_ENTER_BACKGROUND:
				PauseGame();
				break;
			case SDL_EVENT_DID_ENTER_FOREGROUND:
				ResumeGame();
				break;
#endif
			/*
			* =====================================
			*				Misc
			* =====================================
			*/
			case SDL_EVENT_USER:
				switch( ev.user.code )
				{
					case SE_CONSOLE:
						Sys_QueEvent(SE_CONSOLE, 0, 0, ( intptr_t )ev.user.data1, ev.user.data2, 0);
						break;
					default:
						common->Warning( "unknown user event %u", ev.user.code );
				}
				break; // just handle next event
			default:
				//common->Warning( "unknown event %u", ev.type ); //GK: We don't have to log everything
				break; // just handle next event
		}
	}
}

/*
================
Sys_GetEvent
================
*/

sysEvent_t Sys_GetEvent() {
	sysEvent_t	ev = { };	// SE_NONE when there is no more

	if( eventQueRead < eventQue.Num() )
	{
		ev = eventQue[eventQueRead++];
		if( eventQueRead == eventQue.Num() )
		{
			eventQue.SetNum( 0 );
			eventQueRead = 0;
		}
	}

	return ev;
}

// What Sys_ClearEvents() leaves in SDL's queue. It emptied it whole: a gamepad that came while a level loaded was never
// opened, and the app could stay paused after its return or keep the size of before
static bool SDLCALL StaysAtClear( void*, SDL_Event* event )
{
	switch( event->type )
	{
		case SDL_EVENT_QUIT:
		case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
		case SDL_EVENT_USER:
		case SDL_EVENT_JOYSTICK_ADDED:
		case SDL_EVENT_JOYSTICK_REMOVED:
		case SDL_EVENT_GAMEPAD_ADDED:
		case SDL_EVENT_GAMEPAD_REMOVED:
		case SDL_EVENT_GAMEPAD_REMAPPED:
#ifdef ANDROID
		case SDL_EVENT_WILL_ENTER_BACKGROUND:
		case SDL_EVENT_DID_ENTER_FOREGROUND:
		case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
#endif
			return true;
		default:
			return false;
	}
}

/*
================
Sys_ClearEvents
================
*/
void Sys_ClearEvents()
{
	SDL_FilterEvents( StaysAtClear, NULL );

	// the console's commands stay, "quit" is one
	int numLeft = 0;
	for( int i = eventQueRead; i < eventQue.Num(); i++ )
	{
		if( eventQue[i].evType == SE_CONSOLE )
		{
			eventQue[numLeft++] = eventQue[i];
		}
	}
	eventQue.SetNum( numLeft );
	eventQueRead = 0;

	kbd_polls.SetNum(0);
	mouse_polls.SetNum(0);
	memset( &joystick_polls, 0, sizeof(joystick_polls) );
	uniChar = 0;
	mwheelRel = 0;

	for( int i = 0; i < MAX_JOYSTICKS; i++ )
	{
#ifndef ANDROID // (read at every poll there)
		memset( &current[i], 0, sizeof( current[i] ) );
		ReadGamepad( gcontroller[i], current[i] );
#endif
		// the sticks and the triggers are sent again as they are: usercmdGen has forgotten them (idUsercmdGenLocal::Clear), and
		// one held through a load did nothing until it moved
		old[i].LTrigger = old[i].RTrigger = 0;
		old[i].LXThumb = old[i].LYThumb = old[i].RXThumb = old[i].RYThumb = 0;
	}
#ifdef ANDROID
	tappedButtons = 0;
#endif
}


/*
================
Sys_GenerateEvents
================
*/
void Sys_GenerateEvents()
{
#ifndef _WIN32
	char* s = Posix_ConsoleInput();
#else
	char* s = Sys_ConsoleInput();
#endif
	
	if( s )
		PushConsoleEvent( s );
		
	//SDL_PumpEvents();
	SDL_Poll();
	//SDL_FlushEvents(SDL_FIRSTEVENT, SDL_LASTEVENT); //GK: Nuke the rest (what could possible go wrong?)
}

/*
================
Sys_PollKeyboardInputEvents
================
*/
int Sys_PollKeyboardInputEvents()
{
	return kbd_polls.Num();
}

/*
================
Sys_ReturnKeyboardInputEvent
================
*/
int Sys_ReturnKeyboardInputEvent( const int n, int& key, bool& state )
{
	if( n >= kbd_polls.Num() )
		return 0;

	key = kbd_polls[n].key;
	state = kbd_polls[n].state;
	return 1;
}

/*
================
Sys_EndKeyboardInputEvents
================
*/
void Sys_EndKeyboardInputEvents()
{
	kbd_polls.SetNum( 0 );
}

/*
================
Sys_PollMouseInputEvents
================
*/
int Sys_PollMouseInputEvents( int mouseEvents[MAX_MOUSE_EVENTS][2] )
{
	int numEvents = mouse_polls.Num();
	
	if( numEvents > MAX_MOUSE_EVENTS )
	{
		numEvents = MAX_MOUSE_EVENTS;
	}
	
	for( int i = 0; i < numEvents; i++ )
	{
		const mouse_poll_t& mp = mouse_polls[i];
		
		mouseEvents[i][0] = mp.action;
		mouseEvents[i][1] = mp.value;
#ifndef ANDROID	// (SDL_Poll queues the relative motion on Android, see SDL_EVENT_MOUSE_MOTION)
		if (mp.action == M_DELTAX) {
			Sys_QueEvent(SE_MOUSE, mp.value / MOUSE_DELTA_UNITS, 0, 0, NULL, 0);
		}
		if (mp.action == M_DELTAY) {
			Sys_QueEvent(SE_MOUSE, 0, mp.value / MOUSE_DELTA_UNITS, 0, NULL, 0);
		}
#endif
	}
	
	// the rest is for the next time: it was thrown away, a button's release with it
	const int numLeft = mouse_polls.Num() - numEvents;
	for( int i = 0; i < numLeft; i++ )
	{
		mouse_polls[i] = mouse_polls[numEvents + i];
	}
	mouse_polls.SetNum( numLeft );
	return numEvents;
}

const char* Sys_GetKeyName( keyNum_t keynum )
{
	// unfortunately, in SDL1.2 there is no way to get the keycode for a scancode, so this doesn't work there.
	// so this is SDL2-only.
	SDL_Scancode scancode = KeyNumToSDLScanCode( ( int )keynum );
	SDL_Keycode keycode = SDL_GetKeyFromScancode( scancode, SDL_KMOD_NONE,  true);
	
	const char* ret = SDL_GetKeyName( keycode );
	if( ret != NULL && ret[0] != '\0' )
	{
		return ret;
	}
	return NULL;
}

char* Sys_GetClipboardData()
{
	char* txt = SDL_GetClipboardText();
	
	if( txt == NULL )
	{
		return NULL;
	}
	else if( txt[0] == '\0' )
	{
		SDL_free( txt );
		return NULL;
	}
	
	char* ret = Mem_CopyString( txt );
	SDL_free( txt );
	return ret;
}

void Sys_SetClipboardData( const char* string )
{
	SDL_SetClipboardText( string );
}


//=====================================================================================
//	Joystick Input Handling
//=====================================================================================

void Sys_SetRumble( int device, int low, int hi )
{
	//GK: This is the code for the rumble effect by using the new SDL_RumbleGamepad.
	//It doesn't affect the game's performance (Remember NO SDL_Delay)

#ifdef ANDROID
	// one player with every gamepad there is
	for (device = 0; device < MAX_JOYSTICKS; device++)
#else
	if (device >= 0 && device < MAX_JOYSTICKS)
#endif
	if (gcontroller[device] != nullptr) {
		SDL_RumbleGamepad(gcontroller[device], idMath::ClampInt(0, 65535, low), idMath::ClampInt(0, 65535, hi), 1000);
	}
}

void Sys_SetRumbleTriggers(int device, int low, int hi)
{
	//GK: This is the code for the rumble effect by using the new SDL_RumbleGamepad.
	//It doesn't affect the game's performance (Remember NO SDL_Delay)

#ifdef ANDROID
	for (device = 0; device < MAX_JOYSTICKS; device++)
#else
	if (device >= 0 && device < MAX_JOYSTICKS)
#endif
	if (gcontroller[device] != nullptr) {
		if (!SDL_RumbleGamepadTriggers(gcontroller[device], idMath::ClampInt(0, 65535, low), idMath::ClampInt(0, 65535, hi), 1000)) {
			//GK: Fallback if the controller doesn't support impulse triggers
			SDL_RumbleGamepad(gcontroller[device], idMath::ClampInt(0, 65535, low), idMath::ClampInt(0, 65535, hi), 1000);
		}
	}
}

//GK: Direct copy from Windows Implementation
void PushButton( int inputDeviceNum, int key, bool value )
{
	// So we don't keep sending the same SE_KEY message over and over again
	if( buttonStates[inputDeviceNum][key] != value )
	{
		buttonStates[inputDeviceNum][key] = value;
		Sys_QueEvent( SE_KEY, key, value, 0, NULL, inputDeviceNum );
	}
}
// A stick or a trigger as a button is let go lower than it is pressed: resting on a single border it pressed by itself,
// the menus ran on
static void PushAxisButton( int inputDeviceNum, int key, int value, int range )
{
	PushButton( inputDeviceNum, key, value > ( buttonStates[inputDeviceNum][key] ? range * 3 / 4 : range ) );
}

//GK: Direct copy from Windows Implementation
void PostInputEvent( int inputDeviceNum, int event, int value, int range = 16384 )
{
	// These events are used for GUI button presses
	if( ( event >= J_ACTION1 ) && ( event <= J_ACTION_MAX ) )
	{
		PushButton( inputDeviceNum, K_JOY1 + ( event - J_ACTION1 ), value != 0 );
	}
	else if( event == J_AXIS_LEFT_X )
	{
		PushAxisButton( inputDeviceNum, K_JOY_STICK1_LEFT, -value, range );
		PushAxisButton( inputDeviceNum, K_JOY_STICK1_RIGHT, value, range );
	}
	else if( event == J_AXIS_LEFT_Y )
	{
		PushAxisButton( inputDeviceNum, K_JOY_STICK1_UP, -value, range );
		PushAxisButton( inputDeviceNum, K_JOY_STICK1_DOWN, value, range );
	}
	else if( event == J_AXIS_RIGHT_X )
	{
		PushAxisButton( inputDeviceNum, K_JOY_STICK2_LEFT, -value, range );
		PushAxisButton( inputDeviceNum, K_JOY_STICK2_RIGHT, value, range );
	}
	else if( event == J_AXIS_RIGHT_Y )
	{
		PushAxisButton( inputDeviceNum, K_JOY_STICK2_UP, -value, range );
		PushAxisButton( inputDeviceNum, K_JOY_STICK2_DOWN, value, range );
	}
	else if( ( event >= J_DPAD_UP ) && ( event <= J_DPAD_RIGHT ) )
	{
		PushButton( inputDeviceNum, K_JOY_DPAD_UP + ( event - J_DPAD_UP ), value != 0 );
	}
	else if( event == J_AXIS_LEFT_TRIG )
	{
		PushAxisButton( inputDeviceNum, K_JOY_TRIGGER1, value, range );
	}
	else if( event == J_AXIS_RIGHT_TRIG )
	{
		PushAxisButton( inputDeviceNum, K_JOY_TRIGGER2, value, range );
	}
	if( event >= J_AXIS_MIN && event <= J_AXIS_MAX )
	{
		int axis = event - J_AXIS_MIN;
		int percent = ( value * 16 ) / range;
		if( joyAxis[inputDeviceNum][axis] != percent )
		{
			joyAxis[inputDeviceNum][axis] = percent;
			Sys_QueEvent( SE_JOYSTICK, axis, percent, 0, NULL, inputDeviceNum );
		}
	}
	
	// These events are used for actual game input
	joystick_polls[numEvents].action = event;
	joystick_polls[numEvents].value = value;
	numEvents++;
}

int Sys_PollJoystickInputEvents( int deviceNum )
{
	numEvents = 0;
	if( deviceNum < 0 || deviceNum >= MAX_JOYSTICKS )
	{
		return 0;
	}
#ifdef ANDROID
	// the first device is all the gamepads, the others stay at rest
	if( deviceNum == 0 )
	{
		// Every gamepad as one, as they are now and not from the events: nothing stays held when one goes, or another comes
		memset( &current[0], 0, sizeof( current[0] ) );
		for( int i = 0; i < MAX_JOYSTICKS; i++ )
		{
			ReadGamepad( gcontroller[i], current[0] );
		}
		// a button pressed and let go since the last time is held for this one
		for( int i = 0; i < NUM_GAMEPAD_BUTTONS; i++ )
		{
			current[0].buttons[i] |= ( tappedButtons >> i ) & 1;
		}
		tappedButtons = 0;
	}
#endif
	int controllerButtonRemap[NUM_GAMEPAD_BUTTONS] =
			{
				{J_ACTION1}, //SDL_CONTROLLER_BUTTON_A
				{J_ACTION2}, //SDL_CONTROLLER_BUTTON_B
				{J_ACTION3}, //SDL_CONTROLLER_BUTTON_X
				{J_ACTION4}, //SDL_CONTROLLER_BUTTON_Y
				{J_ACTION10}, //SDL_CONTROLLER_BUTTON_BACK
				{J_ACTION11}, //SDL_CONTROLLER_BUTTON_GUIDE
				{J_ACTION9}, //SDL_CONTROLLER_BUTTON_START
				{J_ACTION7}, //SDL_CONTROLLER_BUTTON_LEFTSTICK
				{J_ACTION8}, //SDL_CONTROLLER_BUTTON_RIGHTSTICK
				{J_ACTION5}, //SDL_CONTROLLER_BUTTON_LEFTSHOULDER
				{J_ACTION6}, //SDL_CONTROLLER_BUTTON_RIGHTSHOULDER

				{J_DPAD_UP},
				{J_DPAD_DOWN},
				{J_DPAD_LEFT},
				{J_DPAD_RIGHT},
			};

	for (int i = 0; i < NUM_GAMEPAD_BUTTONS; i++) {
		if (current[deviceNum].buttons[i] != old[deviceNum].buttons[i]) {
			PostInputEvent(deviceNum, controllerButtonRemap[i], current[deviceNum].buttons[i]);
		}
	}
	if (current[deviceNum].LXThumb != old[deviceNum].LXThumb) {
		PostInputEvent(deviceNum, J_AXIS_LEFT_X, current[deviceNum].LXThumb);
	}
	if (current[deviceNum].LYThumb != old[deviceNum].LYThumb) {
		PostInputEvent(deviceNum, J_AXIS_LEFT_Y, current[deviceNum].LYThumb);
	}
	if (current[deviceNum].RXThumb != old[deviceNum].RXThumb) {
		PostInputEvent(deviceNum, J_AXIS_RIGHT_X, current[deviceNum].RXThumb);
	}
	if (current[deviceNum].RYThumb != old[deviceNum].RYThumb) {
		PostInputEvent(deviceNum, J_AXIS_RIGHT_Y, current[deviceNum].RYThumb);
	}
	if (current[deviceNum].LTrigger != old[deviceNum].LTrigger) {
		PostInputEvent(deviceNum, J_AXIS_LEFT_TRIG, current[deviceNum].LTrigger);
	}
	if (current[deviceNum].RTrigger != old[deviceNum].RTrigger) {
		PostInputEvent(deviceNum, J_AXIS_RIGHT_TRIG, current[deviceNum].RTrigger);
	}

	old[deviceNum] = current[deviceNum];


	return numEvents;
}

// This funcion called by void idUsercmdGenLocal::Joystick( int deviceNum ) in
// file UsercmdGen.cpp
// action - must have values belonging to enum sys_jEvents (sys_public.h)
// value - must be 1/0 for button or DPAD pressed/released
//         for joystick axes must be in the range (-32769, 32768)
//         for joystick trigger must be in the range (0, 32768)
int Sys_ReturnJoystickInputEvent( const int n, int& action, int& value )
{
	// Get last element of the list and copy into argument references
	if( ( n < 0 ) || ( n >= MAX_JOY_EVENT ) )
	{
		return 0;
	}

	const joystick_poll_t& mp = joystick_polls[n];
	action = mp.action;
	value = mp.value;
	
	return 1;
}

// This funcion called by void idUsercmdGenLocal::Joystick( int deviceNum ) in
// file UsercmdGen.cpp
void Sys_EndJoystickInputEvents()
{
	// Empty the joystick event container. This is called after
	// all joystick events have been read using Sys_ReturnJoystickInputEvent()
	//joystick_polls.Clear();
}

bool Sys_hasConnectedController() {
	bool hasConnected = false;
	for (int i = 0; i < MAX_JOYSTICKS; i++) {
		if (gcontroller[i]) {
			hasConnected = true;
			break;
		}
	}
	return hasConnected;
}

#ifdef ANDROID
// Opens the gamepads that are new and closes those that are gone, on the game's thread. All of them play, the launcher's
// on-screen sticks (a virtual one) next to a real one, as the first input device (Sys_PollJoystickInputEvents).
void ReconnectGamepads() {
	for (int i = 0; i < MAX_JOYSTICKS; i++) {
		if (gcontroller[i] != nullptr && !SDL_GamepadConnected(gcontroller[i])) {
			SDL_CloseGamepad(gcontroller[i]);
			gcontroller[i] = nullptr;
		}
	}

	int count = 0;
	SDL_JoystickID* controllers = SDL_GetGamepads(&count);
	for (int i = 0; controllers != nullptr && i < count; i++) {
		int freeSlot = -1;
		bool open = false;
		for (int slot = 0; slot < MAX_JOYSTICKS; slot++) {
			if (gcontroller[slot] == nullptr) {
				freeSlot = (freeSlot == -1) ? slot : freeSlot;
			} else if (SDL_GetGamepadID(gcontroller[slot]) == controllers[i]) {
				open = true;
			}
		}
		if (open || freeSlot == -1) {
			continue;
		}
		gcontroller[freeSlot] = SDL_OpenGamepad(controllers[i]);
		if (gcontroller[freeSlot] != nullptr) {
			idLib::Printf("Controller Connected: %s\n", SDL_GetGamepadName(gcontroller[freeSlot]));
		} else {
			idLib::Printf("Error Initializing controller: %s\n", SDL_GetError());
		}
	}
	SDL_free(controllers);
}
#endif


#ifdef ANDROID
extern "C"{
__attribute__((used)) __attribute__((visibility("default")))
void onNativeResume() {
}

__attribute__((used)) __attribute__((visibility("default")))
void onNativePause() {
}

// The queries return an int: JNA reads a java 'boolean' result as a 32 bit int, and of a returned C++ 'bool' only the
// low byte is defined on arm64 (AAPCS64 leaves the rest of the register unspecified).
__attribute__((used)) __attribute__((visibility("default")))
int needToInvokeMouseButtonsEvents(){
	return g_javaMouseButtons;
}

__attribute__((used)) __attribute__((visibility("default")))
int needToShowScreenControls() {
    return !g_javaMouseButtons;
}
}

extern "C" void ClearRamCache();
extern "C" void clearBlobShaderCache();
extern bool TryClearTexturesBuffers();

// SDL calls this on the java side's thread, as the events are pushed: only what is thread safe is done here - the sound
// paused and resumed through OpenAL Soft, the caches emptied through their locks (a low memory warning comes while the
// game's thread is blocked in the background). The gamepads were reopened here too (gcontroller and reverseControllerMap,
// which the game's thread uses as it reads them), and the game paused through cvars: SDL_Poll does that, on the game's thread.
bool AndroidLifeCycleEventFilter(void*, SDL_Event* event){
	switch (event->type)
	{
        case SDL_EVENT_LOW_MEMORY:
            ClearRamCache();
            clearBlobShaderCache();
            // the decode buffers of the texture uploads (up to 16 MB each): this is the UI thread,
            // an upload that holds them is not waited for
            TryClearTexturesBuffers();
            break;
		case SDL_EVENT_WILL_ENTER_BACKGROUND:
			SetMute(true);
            ClearRamCache();
			break;
		case SDL_EVENT_DID_ENTER_FOREGROUND:
			SetMute(false);
			break;
	}
	return true;
}
#endif

void changeGamePad(int controller) {
	if (controller < 0 || controller >= MAX_JOYSTICKS)
		return;
	SDL_Gamepad* gamepad = gcontroller[controller];
	if (gamepad == NULL)
		return;
	idLib::Printf("Switching to Controller: %s\n", SDL_GetGamepadName(gamepad));
	currentController = controller;
	if (session->GetSignInManager().GetMasterLocalUser() != NULL) {
		idLocalUserWin* user = dynamic_cast<idLocalUserWin*>(session->GetSignInManager().GetMasterLocalUser());
		if (user != NULL)
			user->SetInputDevice(controller);
	}
}

void registerGamePad(SDL_GamepadDeviceEvent event) {
	SDL_Gamepad* controller = NULL;
	//GK: Avoid duplicate events.
	if (reverseControllerMap.find(event.which) != reverseControllerMap.end()) {
		return;
	}
	//the first free place: a count was past the end with the fifth one, and took a place in use after another had gone
	int slot = 0;
	while (slot < MAX_JOYSTICKS && gcontroller[slot] != NULL) {
		slot++;
	}
	if (slot == MAX_JOYSTICKS) {
		return;
	}
	controller = SDL_OpenGamepad( event.which );
	if( controller )
	{
		reverseControllerMap.insert(std::make_pair(event.which, slot));
		idLib::Printf("Controller Connected: %s\n", SDL_GetGamepadName(controller));
		gcontroller[slot] = controller;
		//GK: Enable controller layout if there is one controller connected
		changeGamePad(slot);
	} else {
		idLib::Printf("Error Initializing controller: %s\n", SDL_GetError());
	}
		
}

void removeGamePad(SDL_GamepadDeviceEvent event) {
	//GK: Avoid duplicate events.
	if (reverseControllerMap.find(event.which) == reverseControllerMap.end()) {
		return;
	}
	int index = reverseControllerMap[event.which];
	reverseControllerMap.erase(event.which);
	idLib::Printf("Controller Disconnected: %s\n", SDL_GetGamepadName(gcontroller[index]));
	SDL_CloseGamepad(gcontroller[index]);
	gcontroller[index]=NULL;
	//nothing of it stays held, and another one takes over
	memset( &current[index], 0, sizeof( current[index] ) );
	joyMod = false;
	for (int i = 0; index == currentController && i < MAX_JOYSTICKS; i++) {
		changeGamePad(i);
	}
}

/* sdl_static.c -- Windows: SDL2 is linked into the game (static: third_party/sdl2/windows_amd64/libSDL2.a, 2.32.8; the
 * launcher's bundle sdl2/libSDL2.a), so there is no library to look its functions up in: xrc_dlopen_sdl2 answers a
 * stand-in (xrc_rt.c) and xrc_dlsym finds a name in the table below. SDL is the game's window, keyboard, mouse, game
 * controllers and sound on Windows as on Linux (since 2026-11-22: vk_d3d9.c's SDL window and events, hle_dinput.c's
 * controllers; no real Win32 window of the game's, no DirectInput). Other targets load SDL2 at run time instead. */
#ifdef _WIN32
#include <stdio.h>
#include <string.h>
#include "xrc_rt.h"
#include "xrc_quiet.h"

/* (each only by its address: the callers have their own prototypes) */
void SDL_Init(void), SDL_InitSubSystem(void), SDL_SetHint(void), SDL_GetError(void), SDL_GetVersion(void),
	SDL_GetCurrentVideoDriver(void), SDL_CreateWindow(void), SDL_GetWindowWMInfo(void), SDL_GetWindowFlags(void),
	SDL_GetWindowSize(void), SDL_SetWindowSize(void), SDL_SetWindowFullscreen(void), SDL_PollEvent(void),
	SDL_SetRelativeMouseMode(void), SDL_ShowCursor(void), SDL_Vulkan_GetInstanceExtensions(void),
	SDL_Vulkan_CreateSurface(void), SDL_Vulkan_GetDrawableSize(void), SDL_NumJoysticks(void), SDL_IsGameController(void),
	SDL_JoystickGetDeviceInstanceID(void), SDL_GameControllerOpen(void), SDL_GameControllerClose(void),
	SDL_GameControllerGetAttached(void), SDL_GameControllerGetJoystick(void), SDL_JoystickInstanceID(void),
	SDL_GameControllerName(void), SDL_GameControllerGetType(void), SDL_GameControllerGetVendor(void), SDL_GameControllerGetAxis(void), SDL_GameControllerGetButton(void), SDL_GameControllerRumble(void),
	SDL_GameControllerUpdate(void), SDL_JoystickAttachVirtual(void), SDL_JoystickOpen(void),
	SDL_JoystickSetVirtualButton(void), SDL_OpenAudioDevice(void), SDL_QueueAudio(void), SDL_GetQueuedAudioSize(void),
	SDL_PauseAudioDevice(void), SDL_CloseAudioDevice(void), SDL_GetCurrentAudioDriver(void), SDL_CreateRGBSurfaceFrom(void),
	SDL_SetWindowIcon(void), SDL_FreeSurface(void), SDL_GetDefaultAudioInfo(void), SDL_GetAudioDeviceSpec(void), SDL_free(void),
	SDL_GetWindowDisplayIndex(void), SDL_GetCurrentDisplayMode(void), SDL_GetDisplayUsableBounds(void), SDL_SetWindowPosition(void), SDL_GetNumVideoDisplays(void), SDL_GetDisplayBounds(void), SDL_GetDisplayName(void), SDL_GetWindowPosition(void), SDL_SetWindowGrab(void),
	SDL_GameControllerAddMapping(void), SDL_GameControllerAddMappingsFromRW(void), SDL_RWFromConstMem(void),
	SDL_JoystickGetDeviceGUID(void), SDL_JoystickGetGUIDString(void), SDL_JoystickNameForIndex(void), SDL_JoystickNumAxes(void),
	SDL_JoystickNumButtons(void), SDL_JoystickNumHats(void), SDL_JoystickClose(void), SDL_JoystickIsVirtual(void),
	SDL_JoystickGetDeviceVendor(void), SDL_JoystickGetDeviceProduct(void), SDL_JoystickDetachVirtual(void), SDL_StopTextInput(void);
#define E(n) {#n, (void *)n}
static const struct { const char *name; void *fn; } syms[] = {
	E(SDL_Init), E(SDL_InitSubSystem), E(SDL_SetHint), E(SDL_GetError), E(SDL_GetVersion), E(SDL_GetCurrentVideoDriver),
	E(SDL_CreateWindow), E(SDL_GetWindowWMInfo), E(SDL_GetWindowFlags), E(SDL_GetWindowSize), E(SDL_SetWindowSize),
	E(SDL_SetWindowFullscreen), E(SDL_PollEvent), E(SDL_SetRelativeMouseMode), E(SDL_ShowCursor),
	E(SDL_Vulkan_GetInstanceExtensions), E(SDL_Vulkan_CreateSurface), E(SDL_Vulkan_GetDrawableSize),
	E(SDL_NumJoysticks), E(SDL_IsGameController), E(SDL_JoystickGetDeviceInstanceID), E(SDL_GameControllerOpen),
	E(SDL_GameControllerClose), E(SDL_GameControllerGetAttached), E(SDL_GameControllerGetJoystick),
	E(SDL_JoystickInstanceID), E(SDL_GameControllerName), E(SDL_GameControllerGetType), E(SDL_GameControllerGetVendor), E(SDL_GameControllerGetAxis), E(SDL_GameControllerGetButton), E(SDL_GameControllerRumble),
	E(SDL_GameControllerUpdate), E(SDL_JoystickAttachVirtual), E(SDL_JoystickOpen), E(SDL_JoystickSetVirtualButton),
	E(SDL_OpenAudioDevice), E(SDL_QueueAudio), E(SDL_GetQueuedAudioSize), E(SDL_PauseAudioDevice), E(SDL_CloseAudioDevice),
	E(SDL_GetCurrentAudioDriver), E(SDL_CreateRGBSurfaceFrom), E(SDL_SetWindowIcon), E(SDL_FreeSurface),
	E(SDL_GetDefaultAudioInfo), E(SDL_GetAudioDeviceSpec), E(SDL_free), E(SDL_GetWindowDisplayIndex), E(SDL_GetCurrentDisplayMode),
	E(SDL_GetDisplayUsableBounds), E(SDL_SetWindowPosition), E(SDL_GetNumVideoDisplays), E(SDL_GetDisplayBounds), E(SDL_GetDisplayName), E(SDL_GetWindowPosition), E(SDL_SetWindowGrab),
	E(SDL_GameControllerAddMapping), E(SDL_GameControllerAddMappingsFromRW), E(SDL_RWFromConstMem),
	E(SDL_JoystickGetDeviceGUID), E(SDL_JoystickGetGUIDString), E(SDL_JoystickNameForIndex), E(SDL_JoystickNumAxes),
	E(SDL_JoystickNumButtons), E(SDL_JoystickNumHats), E(SDL_JoystickClose), E(SDL_JoystickIsVirtual),
	E(SDL_JoystickGetDeviceVendor), E(SDL_JoystickGetDeviceProduct), E(SDL_JoystickDetachVirtual), E(SDL_StopTextInput),
};
#undef E
void *xrc_sdl_static_sym(const char *name) {
	unsigned k;
	for (k = 0; k < sizeof syms / sizeof syms[0]; k++) if (!strcmp(syms[k].name, name)) return syms[k].fn;
	xrc_log("xrc: SDL2 (linked in): %s is not in sdl_static.c's table\n", name);
	return 0;
}
#endif

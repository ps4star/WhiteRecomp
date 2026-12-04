#+build windows
package launcher

import win "core:sys/windows"

// a message box for a launcher that cannot draw its own window (graphics_check.odin)
startup_dialog :: proc(msg: string) {
	win.MessageBoxW(nil, win.utf8_to_wstring(msg), win.utf8_to_wstring(GAME_NAME), win.MB_OK | win.MB_ICONERROR)
}

package main

import (
	"syscall"
	"unsafe"
)

var monitorFromRect = syscall.NewLazyDLL("user32.dll").NewProc("MonitorFromRect")

// windowOnScreen reports whether any part of the rectangle is on a monitor.
// Windows moves a minimised window to -32000,-32000, and a monitor can be
// unplugged between two runs.
func windowOnScreen(x, y, width, height int) bool {
	rect := struct{ left, top, right, bottom int32 }{
		int32(x), int32(y), int32(x + width), int32(y + height)}
	const monitorDefaultToNull = 0
	monitor, _, _ := monitorFromRect.Call(uintptr(unsafe.Pointer(&rect)), monitorDefaultToNull)
	return monitor != 0
}

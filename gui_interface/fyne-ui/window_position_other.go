//go:build !windows

package main

// windowOnScreen: only Windows parks a minimised window off the screen.
func windowOnScreen(x, y, width, height int) bool { return true }

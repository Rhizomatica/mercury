//go:build !(android && mercury_embedded)

package main

// Only on Android does another app start and stop Mercury (control.go).
func startAppControl(shutdown func(), logf func(string)) *appControl { return nil }

func controlExit() {}

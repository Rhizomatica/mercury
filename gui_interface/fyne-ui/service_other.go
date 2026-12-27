//go:build !android

package main

// Only Android needs a foreground service to keep the engine running in the
// background (service_android.go).
func startModemService(logf func(string), ask bool) {}

func stopModemService() {}

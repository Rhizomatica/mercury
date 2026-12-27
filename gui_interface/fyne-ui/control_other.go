//go:build !(android && mercury_embedded)

package main

// Only on Android does another app start and stop Mercury (control_android.go).
type controlRequest struct{}

var errNoMicrophone error

func controlOpener() *controlRequest { return nil }

func (r *controlRequest) calledOff() bool { return false }

func (r *controlRequest) args(args []string) []string { return args }

func (r *controlRequest) failed(err error, shutdown func()) {}

func serveControl(opener *controlRequest, shutdown func(), logf func(string)) {}

func controlExit() {}

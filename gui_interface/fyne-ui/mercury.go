//go:build mercury_embedded

// CGo bridge to the Mercury C engine.
//
// mercury_bridge.c is NOT compiled by CGo: the Makefile's libmercury_core.a
// rule compiles it (engine/mercury_bridge.c -> mercury_bridge.o) with the
// engine's own CFLAGS — including -DGIT_HASH — and archives it. CGo only
// links that archive (-lmercury_core), so the symbols below (and the git hash
// mercury_ui_get_version reports) come from the Makefile-built object, not
// from these #cgo CFLAGS.

package main

/*
#cgo CFLAGS: -I${SRCDIR}/../.. -I${SRCDIR}/../../modem/freedv -I${SRCDIR}/../../modem -I${SRCDIR}/../../datalink_broadcast -I${SRCDIR}/../../data_interfaces -I${SRCDIR}/../../datalink_arq -I${SRCDIR}/../../audioio/ffaudio -I${SRCDIR}/../../common -I${SRCDIR}/../../gui_interface -I${SRCDIR}/../../radio_io -I${SRCDIR}/../../common/iniparser -I${SRCDIR}/engine -pthread -D_GNU_SOURCE

#include <stdlib.h>
#include "mercury_bridge.h"
*/
import "C"
import (
	"fmt"
	"unsafe"
)

// mercuryPrintVersion prints the engine's version banner to the terminal,
// exactly as the standalone daemon does at startup.
func mercuryPrintVersion() {
	C.mercury_print_version()
}

// mercuryInfoCheck forwards the args to the engine's CLI parser and handles the
// exit-only actions (-h/-l/-z/-K/-Q) before the GUI starts. Returns true if
// such an action was handled and the process should exit before opening a window.
func mercuryInfoCheck(args []string, defaultConfig string) bool {
	cArgs := make([]*C.char, len(args))
	for i, a := range args {
		cArgs[i] = C.CString(a)
	}
	defer func() {
		for _, p := range cArgs {
			C.free(unsafe.Pointer(p))
		}
	}()
	var argv **C.char
	if len(cArgs) > 0 {
		argv = &cArgs[0]
	}
	cDefault := C.CString(defaultConfig)
	defer C.free(unsafe.Pointer(cDefault))
	return C.mercury_precheck(C.int(len(args)), argv, cDefault) != 0
}

func mercuryStart(defaultConfig, logPath string, args []string) error {
	// Marshal the Go args into a C argv (char**) so the engine's own CLI
	// parser handles them — one source of truth with the standalone daemon.
	cArgs := make([]*C.char, len(args))
	for i, a := range args {
		cArgs[i] = C.CString(a)
	}
	defer func() {
		for _, p := range cArgs {
			C.free(unsafe.Pointer(p))
		}
	}()

	cDefault := C.CString(defaultConfig)
	cLog := C.CString(logPath)
	defer C.free(unsafe.Pointer(cDefault))
	defer C.free(unsafe.Pointer(cLog))

	var argv **C.char
	if len(cArgs) > 0 {
		argv = &cArgs[0]
	}

	switch rc := C.mercury_init(C.int(len(args)), argv, cDefault, cLog); {
	case rc == C.MERCURY_INIT_CONFIG_ERROR:
		if path, _ := mercuryConfigStatus(); path != "" {
			return fmt.Errorf("the configuration file %s could not be read; run mercury-ui from a terminal to see why", path)
		}
		return fmt.Errorf("the configuration file could not be read; run mercury-ui from a terminal to see why")
	case rc != 0:
		return fmt.Errorf("mercury engine init failed")
	}
	C.mercury_ui_preload_device_lists()
	return nil
}

// mercuryLogStatus reports where the engine log is being written, or why the
// requested file could not be opened. The Windows GUI is linked windowsgui, so
// the engine's stderr warning is invisible there; the caller appends this to
// the UI log. Returns "" when the engine configured no file sink.
func mercuryLogStatus() string {
	if p := C.mercury_log_status(); p != nil {
		return C.GoString(p)
	}
	return ""
}

// mercuryConfigStatus reports the configuration file the engine was started
// with, as a full path, and whether it was found and read. Settings changed in
// the UI are saved to that path either way. Path is "" before mercuryStart.
func mercuryConfigStatus() (path string, loaded bool) {
	if p := C.mercury_config_path(); p != nil {
		path = C.GoString(p)
	}
	return path, C.mercury_config_loaded() != 0
}

// mercuryConfigCreated says mercuryStart found no configuration file and
// created one: every setting in it commented out, at its built-in default.
func mercuryConfigCreated() bool { return C.mercury_config_created() != 0 }
func mercuryRadioOK() bool       { return C.mercury_radio_ok() != 0 }

// mercuryGoodbye ends a session that is up on the air (one DISCONNECT, up
// to 40 s), before the engine is stopped; it returns at once with none.
func mercuryGoodbye() {
	C.mercury_say_goodbye()
}

func mercuryStop() {
	C.mercury_request_shutdown()
	C.mercury_shutdown()
}

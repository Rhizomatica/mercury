//go:build android && mercury_embedded

package main

// Another app on the phone starts and stops Mercury (docs/ANDROID-CONTROL.md).
// android/ControlActivity.java receives its requests, checks them, and opens
// Mercury for a start when it isn't running; this file carries them out.

/*
#include <jni.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "host/mercury_host.h"

// ControlActivity, by the app's own class loader (FindClass would look in the
// system's).  NULL when this build has none.
static jclass control_class(JNIEnv *env, jobject ctx)
{
	jclass ctx_cls = (*env)->GetObjectClass(env, ctx);
	jmethodID get_loader = (*env)->GetMethodID(env, ctx_cls, "getClassLoader", "()Ljava/lang/ClassLoader;");
	jobject loader = (*env)->CallObjectMethod(env, ctx, get_loader);
	jclass loader_cls = (*env)->FindClass(env, "java/lang/ClassLoader");
	jmethodID load = (*env)->GetMethodID(env, loader_cls, "loadClass", "(Ljava/lang/String;)Ljava/lang/Class;");
	jstring name = (*env)->NewStringUTF(env, "org.rhizomatica.mercury.ControlActivity");
	jclass cls = (jclass) (*env)->CallObjectMethod(env, loader, load, name);
	if ((*env)->ExceptionCheck(env)) {
		(*env)->ExceptionClear(env);
		cls = NULL;
	}
	(*env)->DeleteLocalRef(env, name);
	(*env)->DeleteLocalRef(env, loader_cls);
	(*env)->DeleteLocalRef(env, loader);
	(*env)->DeleteLocalRef(env, ctx_cls);
	return cls;
}

// The next request (malloc'd), or NULL.
static char *control_next(uintptr_t envp, uintptr_t ctxp, int wait)
{
	JNIEnv *env = (JNIEnv *) envp;
	char *out = NULL;
	jclass cls = control_class(env, (jobject) ctxp);
	if (cls == NULL)
		return NULL;
	jmethodID m = (*env)->GetStaticMethodID(env, cls, "next", "(Z)Ljava/lang/String;");
	jstring r = m ? (jstring) (*env)->CallStaticObjectMethod(env, cls, m, (jboolean) wait) : NULL;
	if ((*env)->ExceptionCheck(env)) {
		(*env)->ExceptionClear(env);
		r = NULL;
	}
	if (r != NULL) {
		const char *s = (*env)->GetStringUTFChars(env, r, NULL);
		if (s != NULL) {
			out = strdup(s);
			(*env)->ReleaseStringUTFChars(env, r, s);
		}
		(*env)->DeleteLocalRef(env, r);
	}
	(*env)->DeleteLocalRef(env, cls);
	return out;
}

// waiting(id), or serviceUp() with id 0.
static int control_check(uintptr_t envp, uintptr_t ctxp, int id)
{
	JNIEnv *env = (JNIEnv *) envp;
	int rc = 0;
	jclass cls = control_class(env, (jobject) ctxp);
	if (cls == NULL)
		return 0;
	jmethodID m = id ? (*env)->GetStaticMethodID(env, cls, "waiting", "(I)Z")
	                 : (*env)->GetStaticMethodID(env, cls, "serviceUp", "()Z");
	if (m != NULL)
		rc = id ? (*env)->CallStaticBooleanMethod(env, cls, m, (jint) id)
		        : (*env)->CallStaticBooleanMethod(env, cls, m);
	if ((*env)->ExceptionCheck(env)) {
		(*env)->ExceptionClear(env);
		rc = 0;
	}
	(*env)->DeleteLocalRef(env, cls);
	return rc;
}

static void control_answer(uintptr_t envp, uintptr_t ctxp, int id, const char *error, int tnc_port)
{
	JNIEnv *env = (JNIEnv *) envp;
	jclass cls = control_class(env, (jobject) ctxp);
	if (cls == NULL)
		return;
	jmethodID m = (*env)->GetStaticMethodID(env, cls, "answer", "(Landroid/content/Context;ILjava/lang/String;I)V");
	jstring e = (*env)->NewStringUTF(env, error);
	if (m != NULL)
		(*env)->CallStaticVoidMethod(env, cls, m, (jobject) ctxp, (jint) id, e, (jint) tnc_port);
	if ((*env)->ExceptionCheck(env))
		(*env)->ExceptionClear(env);
	(*env)->DeleteLocalRef(env, e);
	(*env)->DeleteLocalRef(env, cls);
}

static void control_close_tasks(uintptr_t envp, uintptr_t ctxp)
{
	JNIEnv *env = (JNIEnv *) envp;
	jclass cls = control_class(env, (jobject) ctxp);
	if (cls == NULL)
		return;
	jmethodID m = (*env)->GetStaticMethodID(env, cls, "closeTasks", "(Landroid/content/Context;)V");
	if (m != NULL)
		(*env)->CallStaticVoidMethod(env, cls, m, (jobject) ctxp);
	if ((*env)->ExceptionCheck(env))
		(*env)->ExceptionClear(env);
	(*env)->DeleteLocalRef(env, cls);
}
*/
import "C"

import (
	"errors"
	"fmt"
	"strconv"
	"strings"
	"sync/atomic"
	"time"
	"unsafe"
)

// controlRequest is a start or a stop that ControlActivity has checked.
type controlRequest struct {
	id        int
	start     bool
	callsign  string // "" keeps Mercury's
	port      int    // 0 keeps Mercury's
	bandwidth int    // 0 keeps Mercury's
	opened    bool   // Mercury wasn't running: ControlActivity opened it for this
	caller    string // the other app's package
}

var errNoMicrophone = errors.New("Mercury may not use the microphone: open Mercury and allow it")

// controlClosing: another app ended this run (controlExit).
var controlClosing atomic.Bool

func nextControlRequest(wait bool) *controlRequest {
	text := ""
	android(func(env, ctx C.uintptr_t) {
		w := C.int(0)
		if wait {
			w = 1
		}
		if s := C.control_next(env, ctx, w); s != nil {
			text = C.GoString(s)
			C.free(unsafe.Pointer(s))
		}
	})
	f := strings.Split(text, "\n")
	if len(f) != 7 {
		return nil
	}
	r := &controlRequest{start: f[1] == "start", callsign: f[2], opened: f[5] == "true", caller: f[6]}
	r.id, _ = strconv.Atoi(f[0])
	r.port, _ = strconv.Atoi(f[3])
	r.bandwidth, _ = strconv.Atoi(f[4])
	return r
}

// waiting is false once the operator has called the request off, or
// ControlActivity itself has answered it.
func (r *controlRequest) waiting() (yes bool) {
	android(func(env, ctx C.uintptr_t) { yes = C.control_check(env, ctx, C.int(r.id)) != 0 })
	return yes
}

// calledOff is waiting's opposite, false when no other app opened Mercury.
func (r *controlRequest) calledOff() bool { return r != nil && !r.waiting() }

func (r *controlRequest) answer(err error, port int) {
	msg := ""
	if err != nil {
		msg = err.Error()
	}
	cs := C.CString(msg)
	defer C.free(unsafe.Pointer(cs))
	android(func(env, ctx C.uintptr_t) { C.control_answer(env, ctx, C.int(r.id), cs, C.int(port)) })
}

// controlOpener is the start that opened Mercury; nil when the operator did.
func controlOpener() *controlRequest {
	if r := nextControlRequest(false); r != nil && r.start {
		return r
	}
	return nil
}

// args adds the request's TNC port to the engine's arguments, for this run.
func (r *controlRequest) args(args []string) []string {
	if r == nil || r.port == 0 {
		return args
	}
	out := append([]string{}, args...)
	if len(out) == 0 {
		out = append(out, "mercury-ui") // argv[0], which Android gives us none of
	}
	return append(out, "-p", strconv.Itoa(r.port))
}

// failed ends the run that a start opened, before its engine runs.
func (r *controlRequest) failed(err error, shutdown func()) {
	if r == nil {
		return
	}
	r.answer(err, 0)
	controlClosing.Store(true)
	shutdown()
}

// serveControl carries out the requests, from the one that opened Mercury (nil
// for none), once the engine runs.
func serveControl(opener *controlRequest, shutdown func(), logf func(string)) {
	stop := func() {
		controlClosing.Store(true)
		shutdown()
	}
	if opener != nil && !opener.carryOut(logf) {
		stop()
	}
	for {
		r := nextControlRequest(true)
		switch {
		case r == nil:
			time.Sleep(time.Second)
		case controlClosing.Load():
			r.answer(errors.New("Mercury is stopping"), 0)
		case r.start:
			r.carryOut(logf)
		case opener == nil:
			// Not the other app's to end: somebody may be using it.
			r.answer(errors.New("Mercury was opened by its operator, and keeps running"), 0)
		default:
			logf("Stopped by " + r.caller + "\n")
			r.answer(nil, 0)
			stop()
		}
	}
}

// carryOut does a start on the running engine, and answers it.
func (r *controlRequest) carryOut(logf func(string)) bool {
	port, err := r.apply(logf)
	if !r.waiting() {
		logf("The start by " + r.caller + " was called off\n")
		return false
	}
	r.answer(err, port)
	if err != nil {
		logf("Did not start for " + r.caller + ": " + err.Error() + "\n")
		return false
	}
	logf(fmt.Sprintf("Started by %s, TNC port %d\n", r.caller, port))
	return true
}

func (r *controlRequest) apply(logf func(string)) (port int, err error) {
	port, _ = (&engineLink{}).TCPPorts()
	if r.port != 0 && r.port != port {
		return port, fmt.Errorf("Mercury is already running, with its TNC port at %d", port)
	}
	if micPermission(false) != 0 {
		return port, errNoMicrophone
	}
	// ControlActivity is on screen, so Android lets the service start.
	startModemService(logf, false)
	for i := 0; !modemServiceUp(); i++ {
		if i == 30 {
			return port, errors.New("Android did not let Mercury run in the background")
		}
		time.Sleep(100 * time.Millisecond)
	}
	if r.callsign == "" && r.bandwidth == 0 {
		return port, nil
	}
	// Through the TNC's one client slot, and only while it is free: neither
	// changes under a client that is using it.  Both stay for the next one.
	if engineTNCHeld() {
		return port, errors.New("Mercury's chat window is using the modem")
	}
	tnc := &engineTNC{}
	defer C.mercury_host_tnc_release()
	if r.callsign != "" {
		err = tnc.command("MYCALL " + r.callsign)
	}
	if err == nil && r.bandwidth != 0 {
		err = tnc.command(fmt.Sprintf("BW%d", r.bandwidth))
	}
	return port, err
}

func modemServiceUp() (up bool) {
	android(func(env, ctx C.uintptr_t) { up = C.control_check(env, ctx, 0) != 0 })
	return up
}

// controlExit runs last before the process ends.  A run that another app ended
// leaves nothing in the recent apps.
func controlExit() {
	if !controlClosing.Load() {
		return
	}
	android(func(env, ctx C.uintptr_t) { C.control_close_tasks(env, ctx) })
	time.Sleep(300 * time.Millisecond) // Android closes them on the main thread
}

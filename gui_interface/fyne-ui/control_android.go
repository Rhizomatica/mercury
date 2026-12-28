//go:build android && mercury_embedded

package main

// Another app on the phone starts and stops Mercury (docs/ANDROID-CONTROL.md).
// android/ControlActivity.java receives its requests, checks them, and opens
// Mercury for a start when it isn't running; control.go decides about them;
// this file joins the two.

/*
#include <jni.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>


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

// One of ControlActivity's "static int name(int)"; 0 when it cannot be called.
static int control_int(uintptr_t envp, uintptr_t ctxp, const char *name, int arg)
{
	JNIEnv *env = (JNIEnv *) envp;
	int rc = 0;
	jclass cls = control_class(env, (jobject) ctxp);
	if (cls == NULL)
		return 0;
	jmethodID m = (*env)->GetStaticMethodID(env, cls, name, "(I)I");
	if (m != NULL)
		rc = (*env)->CallStaticIntMethod(env, cls, m, (jint) arg);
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
	"strconv"
	"strings"
	"time"
	"unsafe"
)

// startAppControl serves the other apps' requests from here on.
func startAppControl(shutdown func(), logf func(string)) *appControl {
	c := newAppControl(androidBridge{}, androidEngine{logf}, appEnd, shutdown, logf)
	c.run()
	return c
}

type androidBridge struct{}

func (androidBridge) next(wait bool) *controlRequest {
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
	if len(f) != 6 {
		return nil
	}
	r := &controlRequest{start: f[1] == "start", callsign: f[2], caller: f[5]}
	r.id, _ = strconv.Atoi(f[0])
	r.port, _ = strconv.Atoi(f[3])
	r.bandwidth, _ = strconv.Atoi(f[4])
	return r
}

// controlInt calls one of ControlActivity's "static int name(int)".
func controlInt(name string, arg int) (n int) {
	cs := C.CString(name)
	defer C.free(unsafe.Pointer(cs))
	android(func(env, ctx C.uintptr_t) { n = int(C.control_int(env, ctx, cs, C.int(arg))) })
	return n
}

func (androidBridge) waiting(id int) bool { return controlInt("waiting", id) != 0 }

func (androidBridge) startWaiting() bool { return controlInt("startWaiting", 0) != 0 }

func (androidBridge) answer(id int, problem string, port int) {
	cs := C.CString(problem)
	defer C.free(unsafe.Pointer(cs))
	android(func(env, ctx C.uintptr_t) { C.control_answer(env, ctx, C.int(id), cs, C.int(port)) })
}

func (androidBridge) promptClosed() func() bool {
	before := controlInt("timesPaused", 0)
	return func() bool { return controlInt("backSince", before) != 0 }
}

type androidEngine struct{ logf func(string) }

func (androidEngine) port() int {
	port, _ := (&engineLink{}).TCPPorts()
	return port
}

func (e androidEngine) available() error {
	if micPermission(false) != 0 {
		return errControlNoMic
	}
	// ControlActivity is on screen, so Android lets the service start.
	startModemService(e.logf, false)
	for i := 0; controlInt("serviceUp", 0) == 0; i++ {
		if i == 30 {
			return errors.New("Android did not let Mercury run in the background")
		}
		time.Sleep(100 * time.Millisecond)
	}
	return nil
}

func (androidEngine) set(callsign string, bandwidth int) error {
	return engineTNCSet(callsign, bandwidth)
}

// controlExit runs last before the process ends.  A run that another app ended
// leaves nothing in the recent apps.
func controlExit() {
	if !appEnd.byApp.Load() {
		return
	}
	android(func(env, ctx C.uintptr_t) { C.control_close_tasks(env, ctx) })
	time.Sleep(300 * time.Millisecond) // Android closes them on the main thread
}

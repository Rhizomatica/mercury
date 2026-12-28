//go:build android

package main

// Android grants the microphone at run time, not at install: without it
// AAudio opens the capture stream and delivers silence.  Ask before the
// engine starts, and wait for the answer.

/*
#cgo LDFLAGS: -landroid
#include <jni.h>
#include <stdint.h>
#include <stdlib.h>

// 0: granted, 1: not granted (asked if ask != 0; with ask 2, not when the
// operator refused it before), -1: no answer from Java.
static int permission(uintptr_t envp, uintptr_t ctxp, const char *name, int code, int ask)
{
	JNIEnv *env = (JNIEnv *) envp;
	jobject ctx = (jobject) ctxp;
	jclass cls = (*env)->GetObjectClass(env, ctx);
	jmethodID check = (*env)->GetMethodID(env, cls, "checkSelfPermission", "(Ljava/lang/String;)I");
	jmethodID req = (*env)->GetMethodID(env, cls, "requestPermissions", "([Ljava/lang/String;I)V");
	if (check == NULL || req == NULL) {
		(*env)->ExceptionClear(env);
		return -1;
	}
	jstring perm = (*env)->NewStringUTF(env, name);
	int rc = (*env)->CallIntMethod(env, ctx, check, perm) == 0 ? 0 : 1;  // PERMISSION_GRANTED is 0
	if (rc == 1 && ask == 2) {
		jmethodID refused = (*env)->GetMethodID(env, cls, "shouldShowRequestPermissionRationale", "(Ljava/lang/String;)Z");
		if (refused == NULL || (*env)->CallBooleanMethod(env, ctx, refused, perm))
			ask = 0;
	}
	if (rc == 1 && ask) {
		jclass str = (*env)->FindClass(env, "java/lang/String");
		jobjectArray perms = (*env)->NewObjectArray(env, 1, str, perm);
		(*env)->CallVoidMethod(env, ctx, req, perms, code);
		(*env)->DeleteLocalRef(env, perms);
		(*env)->DeleteLocalRef(env, str);
	}
	if ((*env)->ExceptionCheck(env)) {
		(*env)->ExceptionClear(env);
		rc = -1;
	}
	(*env)->DeleteLocalRef(env, perm);
	(*env)->DeleteLocalRef(env, cls);
	return rc;
}
*/
import "C"

import (
	"time"
	"unsafe"

	"fyne.io/fyne/v2/driver"
)

func micPermission(ask bool) int {
	a := permCheck
	if ask {
		a = permAsk
	}
	return androidPermission("android.permission.RECORD_AUDIO", 1, a)
}

// What androidPermission does about a permission that is not granted.
const (
	permCheck   = iota // nothing
	permAsk            // ask the operator
	permAskOnce        // ask, unless the operator refused it before
)

// androidPermission returns 0 when the permission is granted, 1 when it is
// not, -1 when Java gave no answer.  code tells one request from another.
func androidPermission(name string, code, ask int) int {
	cname := C.CString(name)
	defer C.free(unsafe.Pointer(cname))
	rc := -1
	_ = driver.RunNative(func(ctx any) error {
		if ac, ok := ctx.(*driver.AndroidContext); ok {
			rc = int(C.permission(C.uintptr_t(ac.Env), C.uintptr_t(ac.Ctx), cname, C.int(code), C.int(ask)))
		}
		return nil
	})
	return rc
}

// ensureMicPermission asks for the microphone and waits up to two minutes
// for the operator's answer.  Without it the engine still runs (it can
// transmit), so a refusal is reported, not fatal.  It reports false when the
// answer did not come: see whenMicGranted.  It stops waiting when giveUp says
// so.
func ensureMicPermission(logf func(string), giveUp func() bool) bool {
	switch micPermission(true) {
	case 0:
		return true
	case -1:
		logf("Could not ask Android for the microphone\n")
		return true
	}
	logf("Waiting for microphone permission...\n")
	for i := 0; i < 240 && !giveUp(); i++ {
		time.Sleep(500 * time.Millisecond)
		if micPermission(false) == 0 {
			return true
		}
	}
	if micPermission(false) == 0 { // granted just as giveUp said so
		return true
	}
	logf("No microphone permission: Mercury cannot hear the radio (Android Settings > Apps > Mercury > Permissions)\n")
	return false
}

// whenMicGranted calls fn once the microphone is granted after
// ensureMicPermission gave up.  The prompt can wait behind a locked screen
// for longer than two minutes, and the engine then opened its audio without
// the microphone; fn restarts it.
func whenMicGranted(fn func()) {
	go func() {
		for micPermission(false) != 0 {
			time.Sleep(time.Second)
		}
		fn()
	}()
}

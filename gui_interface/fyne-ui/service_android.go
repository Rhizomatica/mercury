//go:build android

package main

// The foreground service (android/ModemService.java) that keeps the engine
// running while Mercury is not on screen.  It is started once the engine runs
// and the microphone is granted: Android lets an app start a microphone
// service only while it is on screen, with the permission.  Refused, or too
// late because the operator has just left Mercury, it is started when Mercury
// is back on screen.

/*
#include <android/api-level.h>
#include <jni.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

// NULL, or what went wrong (malloc'd).
static char *modem_service(uintptr_t envp, uintptr_t ctxp, int start)
{
	JNIEnv *env = (JNIEnv *) envp;
	jobject ctx = (jobject) ctxp;
	char *err = NULL;

	// The app's own class loader: FindClass would look in the system's.
	jclass ctx_cls = (*env)->GetObjectClass(env, ctx);
	jmethodID get_loader = (*env)->GetMethodID(env, ctx_cls, "getClassLoader", "()Ljava/lang/ClassLoader;");
	jobject loader = (*env)->CallObjectMethod(env, ctx, get_loader);
	jclass loader_cls = (*env)->FindClass(env, "java/lang/ClassLoader");
	jmethodID load = (*env)->GetMethodID(env, loader_cls, "loadClass", "(Ljava/lang/String;)Ljava/lang/Class;");
	jstring name = (*env)->NewStringUTF(env, "org.rhizomatica.mercury.ModemService");
	jclass svc = (jclass) (*env)->CallObjectMethod(env, loader, load, name);
	if ((*env)->ExceptionCheck(env) || svc == NULL) {
		(*env)->ExceptionClear(env);
		err = strdup("this build has no ModemService");
		goto out;
	}
	if (start) {
		jmethodID m = (*env)->GetStaticMethodID(env, svc, "start", "(Landroid/content/Context;)Ljava/lang/String;");
		jstring r = m ? (jstring) (*env)->CallStaticObjectMethod(env, svc, m, ctx) : NULL;
		if (r != NULL) {
			const char *s = (*env)->GetStringUTFChars(env, r, NULL);
			err = strdup(s);
			(*env)->ReleaseStringUTFChars(env, r, s);
			(*env)->DeleteLocalRef(env, r);
		}
	} else {
		jmethodID m = (*env)->GetStaticMethodID(env, svc, "stop", "(Landroid/content/Context;)V");
		if (m)
			(*env)->CallStaticVoidMethod(env, svc, m, ctx);
	}
	if ((*env)->ExceptionCheck(env)) {
		(*env)->ExceptionClear(env);
		if (err == NULL)
			err = strdup("Java exception");
	}
	(*env)->DeleteLocalRef(env, svc);
out:
	(*env)->DeleteLocalRef(env, name);
	(*env)->DeleteLocalRef(env, loader_cls);
	(*env)->DeleteLocalRef(env, loader);
	(*env)->DeleteLocalRef(env, ctx_cls);
	return err;
}
*/
import "C"

import (
	"sync/atomic"
	"time"
	"unsafe"

	"fyne.io/fyne/v2"
)

// modemServiceWanted: from the first start until shutdown.
var modemServiceWanted atomic.Bool

func modemService(start bool) string {
	msg := ""
	android(func(env, ctx C.uintptr_t) {
		s := C.int(0)
		if start {
			s = 1
		}
		if e := C.modem_service(env, ctx, s); e != nil {
			msg = C.GoString(e)
			C.free(unsafe.Pointer(e))
		}
	})
	return msg
}

// startModemService keeps the engine running in the background, with an
// ongoing notification.  A refusal is reported, not fatal: the engine then
// works while Mercury is on screen, as before.  With ask it then asks to show
// notifications: not for another app's start, where Mercury leaves the screen.
func startModemService(logf func(string), ask bool) {
	if !modemServiceWanted.Swap(true) {
		fyne.CurrentApp().Lifecycle().SetOnEnteredForeground(func() {
			if modemServiceWanted.Load() {
				go modemService(true)
			}
		})
	}
	if msg := modemService(true); msg != "" {
		logf("Could not start the background service (" + msg + "): Mercury keeps working only while it is on screen\n")
	}
	if ask {
		go askNotifications()
	}
}

// askNotifications asks to show notifications on Android 13 and newer, until
// the operator answers (a prompt closed without an answer comes back at the
// next start).  Without that permission the service runs all the same, but its
// notification is only in the system's list of active apps.  Asked after the
// microphone, as Android takes one request at a time.
func askNotifications() {
	const perm = "android.permission.POST_NOTIFICATIONS"
	if C.android_get_device_api_level() < 33 || androidPermission(perm, 2, permAskOnce) != 1 {
		return
	}
	for i := 0; i < 240; i++ {
		time.Sleep(500 * time.Millisecond)
		if androidPermission(perm, 2, permCheck) == 0 {
			// The notification from before the answer was not shown.
			if modemServiceWanted.Load() {
				modemService(true)
			}
			return
		}
	}
}

func stopModemService() {
	modemServiceWanted.Store(false)
	_ = modemService(false)
}

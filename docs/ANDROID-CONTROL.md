# Starting and stopping Mercury from another Android app

A TNC client on the same phone or tablet (an email or chat app, say) can bring
Mercury up for a session and stop it afterwards, so that the operator doesn't
have to go from one app to the other.  Everything else goes over the TNC ports,
as on any other system: see [TNC.md](TNC.md).

## The permission

The operator decides which apps may do it.  Declare the permission, and make
Mercury visible to your app (Android 11 and newer):

```xml
<uses-permission android:name="org.rhizomatica.mercury.permission.CONTROL" />
<queries>
    <package android:name="org.rhizomatica.mercury" />
</queries>
```

Then ask for it at run time, as for the microphone.  Android shows "Allow
*your app* to start and stop the Mercury modem?".  Without the permission,
`startActivity` throws a `SecurityException`.

If Mercury isn't installed, or is too old to have this, Android refuses the
permission without asking, and the intent finds no activity
(`ActivityNotFoundException`).

## START

```java
Intent start = new Intent("org.rhizomatica.mercury.action.START")
        .setPackage("org.rhizomatica.mercury")
        .putExtra("org.rhizomatica.mercury.extra.CALLSIGN", "N0CALL")
        .putExtra("org.rhizomatica.mercury.extra.TNC_PORT", 8300)
        .putExtra("org.rhizomatica.mercury.extra.BANDWIDTH", 500);
startActivityForResult(start, REQUEST_MERCURY);
```

Send it while your app is on screen: Android lets no app open another from the
background, and gives the microphone only to one that is started on screen.

| Extra (`org.rhizomatica.mercury.extra.`) | Type | |
|---|---|---|
| `CALLSIGN` | String | 1 to 14 letters, digits and hyphens, as for `MYCALL` |
| `TNC_PORT` | int | the control port, 1024 to 65534; the data port is the next one |
| `BANDWIDTH` | int | 500, 2300 or 2750, as for `BW` |

All three are optional: without one, Mercury keeps its own setting.  The
callsign and the bandwidth stay in effect until a client sends its own `MYCALL`
or `BW`.  None of the three is written to `mercury.ini` by the start.  (As with
`-p` on a desktop, a setting that the operator saves in Mercury during that run
is saved together with the port in use.)

If Mercury isn't running, it comes on screen while its engine starts, then
goes behind your app again.  The first time, it also asks for the microphone,
and for the radio's USB device if one is configured.  If it is already running,
it stays in the background.  The operator can call a start off with the back
button.  If the operator refuses the microphone, the START is refused; if it is
the radio's USB device, Mercury starts without it.

## STOP

```java
startActivityForResult(new Intent("org.rhizomatica.mercury.action.STOP")
        .setPackage("org.rhizomatica.mercury"), REQUEST_MERCURY);
```

It ends a run that a START began, whichever app sent it.  Mercury that the
operator opened keeps running, and the STOP is refused.  With a session up,
Mercury first ends it on the air, which can take up to 40 s, so end the session
with `DISCONNECT` before you send this.  With Mercury not running there is
nothing to do, and the result is `RESULT_OK`.  So it is when Mercury is already
closing.

A START that comes while Mercury ends its session and closes is refused.  Send
it again once the TNC port is closed.

Wait for one request's result before you send the next.  While Mercury isn't
running, Android can hand over two that are sent together in the other order.

## The result

| Result code | Meaning |
|---|---|
| `RESULT_OK` (-1) | START: the TNC ports are open.  STOP: Mercury is stopping, or wasn't running. |
| `RESULT_FIRST_USER` (1) | Refused.  `org.rhizomatica.mercury.extra.ERROR` (String) says why, in English. |
| `RESULT_CANCELED` (0) | The operator called it off, or Mercury ended before it answered. |

`org.rhizomatica.mercury.extra.TNC_PORT` (int) is the control port Mercury
listens on, when it is known.  Look at it after a refusal too: a running
Mercury doesn't move its ports, and refuses a START that asks for others.

A START is also refused when

- an extra is out of range or of the wrong type,
- Mercury may not use the microphone,
- Android doesn't let it run in the background,
- the engine doesn't start (another program has the port, say),
- it sets a callsign or a bandwidth while a client is connected to the control
  port, the chat window is using the modem, or a session is up (Mercury goes on
  answering calls after a client that sent `LISTEN ON` has left).  Send START
  before you connect; without the two extras it is not refused for this, or
- Mercury is closing.

A run that was opened for a START which is then refused or called off is closed
again.

Once started, Mercury runs until a STOP, or until the operator closes it, even
if your app ends.  Its notification stays up meanwhile.  On Android 13 and newer
it is in the notification drawer only if Mercury was allowed to show
notifications.  It asks when the operator opens it, not for a START; in an .apk
with an older target Android asks by itself, which can come during a START.
Otherwise the run shows only in the system's list of active apps.

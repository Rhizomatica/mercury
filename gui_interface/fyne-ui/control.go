package main

// Another app on the phone starts and stops Mercury (docs/ANDROID-CONTROL.md):
// what is done about its requests, and what it is told.  Android's side of it
// is android/ControlActivity.java, reached through control_android.go; what is
// here needs neither a phone nor an engine, for control_test.go.

import (
	"errors"
	"fmt"
	"strconv"
	"sync"
	"sync/atomic"
	"time"
)

var (
	errControlNoMic    = errors.New("Mercury may not use the microphone: open Mercury and allow it")
	errControlStopping = errors.New("Mercury is stopping")
	errControlOperator = errors.New("Mercury was opened by its operator, and keeps running")
)

// controlRequest is a start or a stop whose values ControlActivity has checked.
type controlRequest struct {
	id        int
	start     bool
	callsign  string // "" keeps Mercury's
	port      int    // 0 keeps Mercury's
	bandwidth int    // 0 keeps Mercury's
	caller    string // the other app's package
}

// controlBridge is ControlActivity.
type controlBridge interface {
	next(wait bool) *controlRequest // nil when there is none
	waiting(id int) bool            // false once it is called off or answered
	startWaiting() bool             // some start is still waiting for its answer
	answer(id int, problem string, port int)
	// promptClosed is called before Mercury asks the operator for something;
	// its result says whether the prompt has been on screen and is gone.
	promptClosed() func() bool
}

// controlEngine is the running engine, and its background service.
type controlEngine interface {
	port() int
	available() error // the microphone is granted and the service up
	set(callsign string, bandwidth int) error
}

// controlEnd is the end of Mercury's run, whoever asked for it.
type controlEnd struct {
	once    sync.Once
	closing chan struct{} // closed as the shutdown begins, before the goodbye
	byApp   atomic.Bool   // another app's doing: nothing stays in the recent apps
}

func newControlEnd() *controlEnd { return &controlEnd{closing: make(chan struct{})} }

func (e *controlEnd) begin() { e.once.Do(func() { close(e.closing) }) }

func (e *controlEnd) begun() bool {
	select {
	case <-e.closing:
		return true
	default:
		return false
	}
}

// appEnd is this run's; main's shutdown() begins it.
var appEnd = newControlEnd()

// appControl serves the other apps from Mercury's start to its end.  A nil one
// (not Android) does nothing.
type appControl struct {
	bridge   controlBridge
	engine   controlEngine
	end      *controlEnd
	shutdown func()
	logf     func(string)

	opener  *controlRequest // the start that opened Mercury; nil when the operator did
	first   *controlRequest // a stop that was there before Mercury ran
	starts  chan *controlRequest
	stopped atomic.Bool   // a stop was accepted
	began   atomic.Bool   // a start was carried out
	ready   chan struct{} // closed by engineDone
	err     error         // engineDone's, read after ready
	tick    time.Duration
}

func newAppControl(b controlBridge, e controlEngine, end *controlEnd, shutdown func(), logf func(string)) *appControl {
	c := &appControl{bridge: b, engine: e, end: end, shutdown: shutdown, logf: logf,
		starts: make(chan *controlRequest, 64), ready: make(chan struct{}), tick: 500 * time.Millisecond}
	if r := b.next(false); r != nil && r.start {
		c.opener = r
	} else {
		c.first = r
	}
	return c
}

func (c *appControl) run() {
	go c.read()
	go c.serveStarts()
}

func (c *appControl) openedByApp() bool { return c != nil && c.opener != nil }

// abandoned: opened by another app, for a start that nobody waits for now.
func (c *appControl) abandoned() bool {
	return c.openedByApp() && (c.stopped.Load() || !c.bridge.startWaiting())
}

// giveUp is called before the operator is asked for something, and its result
// says when to stop waiting for the answer.  Mercury that the operator opened
// waits on.
func (c *appControl) giveUp() func() bool {
	if !c.openedByApp() {
		return func() bool { return false }
	}
	closed := c.bridge.promptClosed()
	return func() bool { return c.abandoned() || closed() }
}

// args adds the opener's TNC port to the engine's arguments, for this run.
func (c *appControl) args(args []string) []string {
	if !c.openedByApp() || c.opener.port == 0 {
		return args
	}
	out := append([]string{}, args...)
	if len(out) == 0 {
		out = append(out, "mercury-ui") // argv[0], which Android gives us none of
	}
	return append(out, "-p", strconv.Itoa(c.opener.port))
}

// engineDone says, once, that the engine runs, or why it will not.  The starts
// have waited for it.
func (c *appControl) engineDone(err error) {
	if c == nil {
		return
	}
	c.err = err
	close(c.ready)
}

// close ends the run for another app.
func (c *appControl) close() {
	c.end.byApp.Store(true)
	c.shutdown()
}

// read takes the requests.  A stop is answered at once, whatever a start is
// waiting for.
func (c *appControl) read() {
	r := c.first
	for {
		switch {
		case r == nil:
		case r.start:
			c.starts <- r
		default:
			c.stop(r)
		}
		if r = c.bridge.next(true); r == nil {
			time.Sleep(c.tick)
		}
	}
}

func (c *appControl) stop(r *controlRequest) {
	switch {
	case c.end.begun() || c.stopped.Load():
		c.bridge.answer(r.id, "", 0) // as asked
	case c.opener == nil:
		// Not the other app's to end: somebody may be using it.
		c.bridge.answer(r.id, errControlOperator.Error(), 0)
	default:
		c.stopped.Store(true)
		c.logf("Stopped by " + r.caller + "\n")
		c.bridge.answer(r.id, "", 0)
		go func() {
			<-c.ready // never under an engine that is just starting
			c.close()
		}()
	}
}

// serveStarts carries the starts out, one by one.
func (c *appControl) serveStarts() {
	r := c.opener
	for {
		if r == nil {
			r = c.nextStart()
		}
		if c.carryOut(r) {
			c.began.Store(true)
		}
		r = nil
	}
}

// nextStart waits for one.  Mercury that was opened for a start which came to
// nothing is closed, unless another start is waiting.
func (c *appControl) nextStart() *controlRequest {
	for {
		var idle <-chan time.Time
		if c.opener != nil && !c.began.Load() && !c.end.begun() {
			idle = time.After(c.tick)
		}
		select {
		case r := <-c.starts:
			return r
		case <-idle:
			if !c.bridge.startWaiting() {
				c.close()
			}
		}
	}
}

func (c *appControl) carryOut(r *controlRequest) bool {
	select {
	case <-c.ready:
	case <-c.end.closing:
	}
	if !c.bridge.waiting(r.id) {
		c.logf("The start by " + r.caller + " was called off\n")
		return false
	}
	port, err := c.apply(r)
	if c.stopping() {
		port, err = 0, errControlStopping
	}
	if !c.bridge.waiting(r.id) {
		c.logf("The start by " + r.caller + " was called off\n")
		return false
	}
	if err != nil {
		c.logf("Did not start for " + r.caller + ": " + err.Error() + "\n")
		c.bridge.answer(r.id, err.Error(), port)
		return false
	}
	c.logf(fmt.Sprintf("Started by %s, TNC port %d\n", r.caller, port))
	c.bridge.answer(r.id, "", port)
	return true
}

func (c *appControl) stopping() bool { return c.end.begun() || c.stopped.Load() }

func (c *appControl) apply(r *controlRequest) (port int, err error) {
	if c.stopping() {
		return 0, errControlStopping
	}
	if c.err != nil {
		return 0, c.err
	}
	port = c.engine.port()
	if r.port != 0 && r.port != port {
		return port, fmt.Errorf("Mercury is already running, with its TNC port at %d", port)
	}
	if err := c.engine.available(); err != nil {
		return port, err
	}
	if r.callsign == "" && r.bandwidth == 0 {
		return port, nil
	}
	return port, c.engine.set(r.callsign, r.bandwidth)
}

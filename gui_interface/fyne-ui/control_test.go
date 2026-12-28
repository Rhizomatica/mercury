package main

import (
	"errors"
	"slices"
	"strings"
	"sync"
	"testing"
	"time"
)

// fakeControl is ControlActivity and the engine.
type fakeControl struct {
	mu       sync.Mutex
	queue    chan *controlRequest
	open     map[int]bool // start?
	answers  map[int]string
	set_     []string
	setErr   error
	setHook  func()
	prompted bool // the prompt has been and gone
}

func newFakeControl() *fakeControl {
	return &fakeControl{queue: make(chan *controlRequest, 16), open: map[int]bool{}, answers: map[int]string{}}
}

func (f *fakeControl) send(r controlRequest) {
	f.mu.Lock()
	f.open[r.id] = r.start
	f.mu.Unlock()
	r.caller = "org.example.client"
	f.queue <- &r
}

func (f *fakeControl) callOff(id int) {
	f.mu.Lock()
	defer f.mu.Unlock()
	delete(f.open, id)
}

func (f *fakeControl) next(wait bool) *controlRequest {
	if wait {
		return <-f.queue
	}
	select {
	case r := <-f.queue:
		return r
	default:
		return nil
	}
}

func (f *fakeControl) waiting(id int) bool {
	f.mu.Lock()
	defer f.mu.Unlock()
	_, ok := f.open[id]
	return ok
}

func (f *fakeControl) startWaiting() bool {
	f.mu.Lock()
	defer f.mu.Unlock()
	for _, start := range f.open {
		if start {
			return true
		}
	}
	return false
}

func (f *fakeControl) answer(id int, problem string, port int) {
	f.mu.Lock()
	defer f.mu.Unlock()
	if _, ok := f.open[id]; !ok {
		return
	}
	delete(f.open, id)
	if problem == "" {
		problem = "OK"
	}
	f.answers[id] = problem
}

func (f *fakeControl) promptClosed() func() bool {
	return func() bool {
		f.mu.Lock()
		defer f.mu.Unlock()
		return f.prompted
	}
}

func (f *fakeControl) port() int        { return 8300 }
func (f *fakeControl) available() error { return nil }
func (f *fakeControl) set(callsign string, bandwidth int) error {
	f.mu.Lock()
	hook, err := f.setHook, f.setErr
	if err == nil {
		f.set_ = append(f.set_, callsign)
	}
	f.mu.Unlock()
	if hook != nil {
		hook()
	}
	return err
}

func eventually(t *testing.T, what string, ok func() bool) {
	t.Helper()
	for end := time.Now().Add(3 * time.Second); time.Now().Before(end); time.Sleep(time.Millisecond) {
		if ok() {
			return
		}
	}
	t.Fatalf("never: %s", what)
}

func (f *fakeControl) expect(t *testing.T, id int, want string) {
	t.Helper()
	got := ""
	eventually(t, "an answer", func() bool {
		f.mu.Lock()
		defer f.mu.Unlock()
		got = f.answers[id]
		return got != ""
	})
	if !strings.Contains(got, want) {
		t.Fatalf("request %d: answered %q, want %q", id, got, want)
	}
}

func (f *fakeControl) callsigns() []string {
	f.mu.Lock()
	defer f.mu.Unlock()
	return slices.Clone(f.set_)
}

// run starts Mercury's side, with whatever has been sent before as the opener.
func (f *fakeControl) run() (*appControl, *controlEnd) {
	end := newControlEnd()
	c := newAppControl(f, f, end, end.begin, func(string) {})
	c.tick = 10 * time.Millisecond
	c.run()
	return c, end
}

func start(id int, callsign string) controlRequest {
	return controlRequest{id: id, start: true, callsign: callsign}
}

func stopReq(id int) controlRequest { return controlRequest{id: id} }

func TestControlStartThenStop(t *testing.T) {
	f := newFakeControl()
	r := start(1, "N0CALL")
	r.port = 8300
	f.send(r)
	c, end := f.run()
	if got := c.args(nil); !slices.Equal(got, []string{"mercury-ui", "-p", "8300"}) {
		t.Fatalf("args %q", got)
	}
	c.engineDone(nil)
	f.expect(t, 1, "OK")
	r = start(2, "")
	r.port = 8400
	f.send(r)
	f.expect(t, 2, "TNC port at 8300")
	time.Sleep(50 * time.Millisecond)
	if end.begun() {
		t.Fatal("a refused later start closed Mercury")
	}
	f.send(stopReq(3))
	f.expect(t, 3, "OK")
	eventually(t, "closed by the stop", end.byApp.Load)
}

// #949 review, 1: opened by hand, and the engine did not start.
func TestControlEngineFailedByHand(t *testing.T) {
	f := newFakeControl()
	c, end := f.run()
	f.send(start(1, "N0CALL")) // waits for the engine
	c.engineDone(errors.New("no engine"))
	f.expect(t, 1, "no engine")
	f.send(start(2, ""))
	f.expect(t, 2, "no engine")
	f.send(stopReq(3))
	f.expect(t, 3, "opened by its operator")
	if end.begun() {
		t.Fatal("closed what the operator opened")
	}
}

func TestControlEngineFailedForApp(t *testing.T) {
	f := newFakeControl()
	f.send(start(1, ""))
	c, end := f.run()
	c.engineDone(errors.New("no engine"))
	f.expect(t, 1, "no engine")
	eventually(t, "closed", end.byApp.Load)
}

// A stop is answered while the engine starts, and ends the run only after.
func TestControlStopWhileStarting(t *testing.T) {
	f := newFakeControl()
	f.send(start(1, "N0CALL"))
	c, end := f.run()
	giveUp := c.giveUp()
	if giveUp() {
		t.Fatal("gave up at once")
	}
	f.send(stopReq(2))
	f.expect(t, 2, "OK")
	if !giveUp() || !c.abandoned() {
		t.Fatal("still waits for the operator")
	}
	if end.begun() {
		t.Fatal("shut down under a starting engine")
	}
	c.engineDone(nil)
	f.expect(t, 1, "stopping")
	eventually(t, "closed", end.begun)
	if got := f.callsigns(); len(got) != 0 {
		t.Fatalf("set %q", got)
	}
}

// Review, 2: the operator closes Mercury, and the goodbye takes a while.
func TestControlWhileClosing(t *testing.T) {
	f := newFakeControl()
	c, end := f.run()
	c.engineDone(nil)
	f.send(start(1, ""))
	f.expect(t, 1, "OK")
	end.begin()
	f.send(start(2, "N0CALL"))
	f.expect(t, 2, "stopping")
	f.send(stopReq(3))
	f.expect(t, 3, "OK")
	if end.byApp.Load() || len(f.callsigns()) != 0 {
		t.Fatal("another app's end, or a setting changed")
	}
}

// The shutdown begins while a start is being carried out.
func TestControlClosingDuringStart(t *testing.T) {
	f := newFakeControl()
	c, end := f.run()
	f.setHook = end.begin
	c.engineDone(nil)
	f.send(start(1, "N0CALL"))
	f.expect(t, 1, "stopping")
}

// Review, 3: a start called off before its turn changes nothing.
func TestControlCalledOffSetsNothing(t *testing.T) {
	f := newFakeControl()
	c, end := f.run()
	f.send(start(1, "N0CALL"))
	f.callOff(1)
	c.engineDone(nil)
	f.send(start(2, "N0CALL-2"))
	f.expect(t, 2, "OK")
	if got := f.callsigns(); !slices.Equal(got, []string{"N0CALL-2"}) {
		t.Fatalf("set %q", got)
	}
	if end.begun() {
		t.Fatal("closed what the operator opened")
	}
}

// Review, 5: what the operator is asked for is not waited for in vain.
func TestControlGiveUp(t *testing.T) {
	f := newFakeControl()
	f.send(start(1, ""))
	c, end := f.run()
	giveUp := c.giveUp()
	f.mu.Lock()
	f.prompted = true
	f.mu.Unlock()
	if !giveUp() || c.abandoned() {
		t.Fatal("a closed prompt: give up waiting, not the start")
	}
	f.mu.Lock()
	f.prompted = false
	f.mu.Unlock()
	f.callOff(1)
	if !giveUp() || !c.abandoned() {
		t.Fatal("called off, and still waits")
	}
	c.engineDone(errControlStopping)
	eventually(t, "closed", end.byApp.Load)

	f = newFakeControl()
	c, _ = f.run()
	giveUp = c.giveUp()
	f.prompted = true
	if giveUp() || c.abandoned() {
		t.Fatal("Mercury opened by hand waits on")
	}
	c.engineDone(nil)
}

// Review, smaller: the first of two starts is called off while the engine
// starts, and the second gets the run.
func TestControlSecondStartKeepsTheRun(t *testing.T) {
	f := newFakeControl()
	f.send(start(1, "N0CALL"))
	c, end := f.run()
	f.send(start(2, "N0CALL-2"))
	f.callOff(1)
	if c.abandoned() {
		t.Fatal("abandoned with a start waiting")
	}
	c.engineDone(nil)
	f.expect(t, 2, "OK")
	time.Sleep(50 * time.Millisecond)
	if got := f.callsigns(); end.begun() || !slices.Equal(got, []string{"N0CALL-2"}) {
		t.Fatalf("closed %v, set %q", end.begun(), got)
	}
}

func TestControlRefusedSetting(t *testing.T) {
	f := newFakeControl()
	f.setErr = errors.New("a session is up")
	c, end := f.run()
	c.engineDone(nil)
	f.send(start(1, "N0CALL"))
	f.expect(t, 1, "a session is up")
	f.send(start(2, "")) // nothing to set
	f.expect(t, 2, "OK")
	if end.begun() {
		t.Fatal("closed")
	}
}

func TestControlNil(t *testing.T) {
	var c *appControl
	c.engineDone(nil)
	if c.openedByApp() || c.abandoned() || c.giveUp()() || c.args(nil) != nil {
		t.Fatal("a nil appControl does something")
	}
}

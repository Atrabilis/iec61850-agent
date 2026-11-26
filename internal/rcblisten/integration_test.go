package rcblisten_test

// Integration tests: the real iec61850-listen against iec61850-sim (tests/sim), a small IEC 61850 server whose model
// mimics a recloser. Run with `make test-integration`; skipped unless IEC61850_SIM and IEC61850_LISTEN are set.

import (
	"bufio"
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"net"
	"os"
	"os/exec"
	"strings"
	"sync"
	"testing"
	"time"

	"github.com/atrabilis/iec61850-agent/internal/rcblisten"
	. "github.com/atrabilis/relay-events/listen"
	"github.com/atrabilis/relay-events/listentest"
)

// memSink is the in-memory sink of relay-events, with the same dedup rules as its sql/events.sql.
type memSink = listentest.MemSink

func newMemSink() *memSink { return listentest.NewMemSink() }

// testLogf prints supervisor logs when IEC61850_TEST_LOG is set.
func testLogf(format string, args ...any) {
	if os.Getenv("IEC61850_TEST_LOG") != "" {
		fmt.Fprintf(os.Stderr, "  log: "+format+"\n", args...)
	}
}

type sim struct {
	t     *testing.T
	cmd   *exec.Cmd
	stdin io.WriteCloser
	out   *bufio.Reader
	port  int
}

func integrationPaths(t *testing.T) (simPath, listenPath string) {
	t.Helper()
	simPath, listenPath = os.Getenv("IEC61850_SIM"), os.Getenv("IEC61850_LISTEN")
	if simPath == "" || listenPath == "" {
		t.Skip("IEC61850_SIM and IEC61850_LISTEN not set (run make test-integration)")
	}
	return simPath, listenPath
}

func freePort(t *testing.T) int {
	t.Helper()
	l, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		t.Fatal(err)
	}
	defer func() { _ = l.Close() }()
	return l.Addr().(*net.TCPAddr).Port
}

// startSim starts the simulated device; extra args e.g. "-s", "2000" (report buffer bytes), "-t", "1000" (BufTm).
func startSim(t *testing.T, port int, extra ...string) *sim {
	t.Helper()
	simPath, _ := integrationPaths(t)
	args := append([]string{"-p", fmt.Sprint(port)}, extra...)
	cmd := exec.Command(simPath, args...)
	stdin, err := cmd.StdinPipe()
	if err != nil {
		t.Fatal(err)
	}
	stdout, err := cmd.StdoutPipe()
	if err != nil {
		t.Fatal(err)
	}
	cmd.Stderr = os.Stderr
	if err := cmd.Start(); err != nil {
		t.Fatal(err)
	}
	s := &sim{t: t, cmd: cmd, stdin: stdin, out: bufio.NewReader(stdout), port: port}
	line, err := s.out.ReadString('\n')
	if err != nil || !strings.HasPrefix(line, "ready") {
		t.Fatalf("simulator did not start: %q %v", line, err)
	}
	t.Cleanup(s.kill)
	return s
}

// do sends commands and waits for each "ok".
func (s *sim) do(cmds ...string) {
	s.t.Helper()
	for _, c := range cmds {
		if _, err := fmt.Fprintln(s.stdin, c); err != nil {
			s.t.Fatalf("sim %q: %v", c, err)
		}
		line, err := s.out.ReadString('\n')
		if err != nil || strings.TrimSpace(line) != "ok" {
			s.t.Fatalf("sim %q: %q %v", c, line, err)
		}
	}
}

func (s *sim) kill() {
	if s.cmd.ProcessState == nil {
		_ = s.cmd.Process.Kill()
		_ = s.cmd.Wait()
	}
}

func simOptions(t *testing.T, port int, rcb string) Options {
	return simOptionsConf(t, port, rcb, nil)
}

func simOptionsConf(t *testing.T, port int, rcb string, confRev *int64) Options {
	_, listenPath := integrationPaths(t)
	src, watchdog, grace := rcblisten.Source(rcblisten.Options{
		ListenPath: listenPath, Host: "127.0.0.1", Port: port, RCB: rcb, ConfRev: confRev, TimeoutMs: 2000,
		GIInterval: 0, Heartbeat: time.Second, Logf: testLogf,
	})
	return Options{
		Source: src, SourceName: rcb, Watchdog: watchdog, StopGrace: grace,
		BackoffMin: 100 * time.Millisecond, BackoffMax: 500 * time.Millisecond, BusyBackoff: 500 * time.Millisecond,
		Logf: testLogf, Metrics: NewMetrics("", "sim", rcb),
	}
}

// supervisor runs Run in the background; stop() cancels it and waits.
type supervisor struct {
	cancel context.CancelFunc
	wg     sync.WaitGroup
	err    error
}

func runSupervisor(o Options, sink Sink) *supervisor {
	ctx, cancel := context.WithCancel(context.Background())
	s := &supervisor{cancel: cancel}
	s.wg.Add(1)
	go func() { defer s.wg.Done(); s.err = Run(ctx, o, sink) }()
	return s
}

func (s *supervisor) stop() error { s.cancel(); s.wg.Wait(); return s.err }

func waitFor(t *testing.T, what string, cond func() bool) {
	t.Helper()
	deadline := time.Now().Add(15 * time.Second)
	for !cond() {
		if time.Now().After(deadline) {
			t.Fatalf("timed out waiting for %s", what)
		}
		time.Sleep(20 * time.Millisecond)
	}
}

// values returns the stored values of one member as (value JSON, reasons) in arrival order.
func values(sink *memSink, ref string) []Event {
	var out []Event
	for _, e := range sink.Snapshot() {
		if e.Kind == KindValue && e.Ref == ref {
			out = append(out, e)
		}
	}
	return out
}

func field(e Event, name string) string {
	var m map[string]json.RawMessage
	if json.Unmarshal(e.Value, &m) != nil {
		return string(e.Value)
	}
	return strings.Trim(string(m[name]), `"`)
}

const (
	statusRCB = "LD0/LLN0.BR.BRCB_Status"
	strRef    = "LD0/PTRC1.Str[ST]"
)

func gotGI(sink *memSink) bool {
	for _, e := range values(sink, strRef) {
		if len(e.Reasons) > 0 && e.Reasons[0] == "gi" {
			return true
		}
	}
	return false
}

func TestIntegrationLiveEventsAndGI(t *testing.T) {
	port := freePort(t)
	dev := startSim(t, port)
	sink := newMemSink()
	sup := runSupervisor(simOptions(t, port, statusRCB), sink)
	waitFor(t, "initial general interrogation", func() bool { return gotGI(sink) })

	dev.do("str 1", "sleep 200", "str 0", "pos open", "qual invalid")
	// "str 0" and "qual invalid" fall in the same BufTm window: the device merges them into one entry with both
	// reasons and the final value (IEC 61850-7-2); two value changes of one member are never merged (see the pulse test).
	waitFor(t, "start, stop with quality change, breaker open", func() bool {
		str := values(sink, strRef)
		return len(str) >= 3 && strings.Contains(strings.Join(str[len(str)-1].Reasons, ","), "qchg") &&
			len(values(sink, "LD0/XCBR1.Pos[ST]")) >= 3
	})
	if err := sup.stop(); err != nil {
		t.Fatal(err)
	}

	str := values(sink, strRef)
	var seq []string
	for _, e := range str[1:] {
		seq = append(seq, field(e, "general")+"/"+strings.Join(e.Reasons, ","))
	}
	if got := strings.Join(seq, " "); got != "true/dchg false/dchg,qchg" {
		t.Errorf("start transitions after GI: %s", got)
	}
	if q := str[len(str)-1].Quality; !strings.HasPrefix(q, "01") {
		t.Errorf("quality should be invalid (validity bits 01): %q", q)
	}
	for i := 2; i < len(str); i++ {
		if str[i].DeviceTS == nil || str[i-1].DeviceTS == nil || str[i].DeviceTS.Before(*str[i-1].DeviceTS) {
			t.Errorf("device time stamps out of order or missing at %d", i)
		}
	}
	pos := values(sink, "LD0/XCBR1.Pos[ST]")
	if field(pos[len(pos)-1], "stVal") != "01" {
		t.Errorf("breaker should be open (01): %s", pos[len(pos)-1].Value)
	}
	if sink.Count(KindGap) != 0 {
		t.Error("no gap expected")
	}
}

func TestIntegrationShortPulseInsideBufTm(t *testing.T) {
	// The device groups changes for BufTm (here 1 s). A start that drops out within it must still give both edges.
	port := freePort(t)
	dev := startSim(t, port, "-t", "1000")
	sink := newMemSink()
	sup := runSupervisor(simOptions(t, port, statusRCB), sink)
	waitFor(t, "initial general interrogation", func() bool { return gotGI(sink) })
	dev.do("str 1", "str 0")
	waitFor(t, "both edges of the pulse", func() bool {
		n := 0
		for _, e := range values(sink, strRef) {
			if strings.Contains(strings.Join(e.Reasons, ","), "dchg") {
				n++
			}
		}
		return n >= 2
	})
	if err := sup.stop(); err != nil {
		t.Fatal(err)
	}
}

func TestIntegrationResumeAfterOutageNoLossNoDuplicates(t *testing.T) {
	port := freePort(t)
	dev := startSim(t, port)
	sink := newMemSink()
	o := simOptions(t, port, statusRCB)
	sup := runSupervisor(o, sink)
	waitFor(t, "initial general interrogation", func() bool { return gotGI(sink) })
	if err := sup.stop(); err != nil {
		t.Fatal(err)
	}
	before := len(sink.Snapshot())

	dev.do("str 1", "str 0", "op 1", "rrec 1") // nobody listening: the device must buffer these
	sup = runSupervisor(o, sink)
	waitFor(t, "buffered events after resuming", func() bool { return len(values(sink, "LD0/RREC1.Op[ST]")) >= 2 })
	if err := sup.stop(); err != nil {
		t.Fatal(err)
	}
	if sink.Count(KindGap) != 0 {
		t.Errorf("resume after a clean stop must not be a gap: %+v", sink.Snapshot())
	}
	if len(sink.States) < 2 || sink.States[1].EntryID == "" {
		t.Fatalf("second session did not resume from a stored EntryID: %+v", sink.States)
	}
	seen := map[string]int{}
	for _, e := range sink.Snapshot()[before:] {
		if e.Kind == KindValue {
			seen[e.EntryID+"|"+e.Ref]++
		}
	}
	for k, n := range seen {
		if n > 1 {
			t.Errorf("stored twice: %s", k)
		}
	}
}

func TestIntegrationBufferOverflowIsAGap(t *testing.T) {
	port := freePort(t)
	dev := startSim(t, port, "-s", "3000")
	sink := newMemSink()
	o := simOptions(t, port, statusRCB)
	sup := runSupervisor(o, sink)
	waitFor(t, "initial general interrogation", func() bool { return gotGI(sink) })
	if err := sup.stop(); err != nil {
		t.Fatal(err)
	}
	dev.do("pulses 100") // far more than a 3000-byte buffer holds
	sup = runSupervisor(o, sink)
	waitFor(t, "an overflow or resume-refused gap", func() bool { return sink.Count(KindGap) > 0 })
	if err := sup.stop(); err != nil {
		t.Fatal(err)
	}
	for _, e := range sink.Snapshot() {
		if e.Kind == KindGap {
			t.Logf("gap recorded: %v (epoch %d)", e.Detail["reason"], e.Epoch)
		}
	}
}

func TestIntegrationDeviceRestartOpensNewEpoch(t *testing.T) {
	port := freePort(t)
	dev := startSim(t, port)
	sink := newMemSink()
	o := simOptions(t, port, statusRCB)
	sup := runSupervisor(o, sink)
	waitFor(t, "initial general interrogation", func() bool { return gotGI(sink) })
	dev.do("str 1", "str 0")
	waitFor(t, "events", func() bool { return len(values(sink, strRef)) >= 3 })
	if err := sup.stop(); err != nil {
		t.Fatal(err)
	}

	dev.kill() // device restart: its buffer and EntryIDs are gone
	startSim(t, port)
	sup = runSupervisor(o, sink)
	waitFor(t, "a resume_refused gap and a new session", func() bool {
		return gapReason(sink) == "resume_refused" && sink.Count(KindGap) == 1 && sink.Count(KindSession) == 2 && gotGIInEpoch(sink, 2)
	})
	if err := sup.stop(); err != nil {
		t.Fatal(err)
	}
}

func gapReason(sink *memSink) string {
	for _, e := range sink.Snapshot() {
		if e.Kind == KindGap {
			return fmt.Sprint(e.Detail["reason"])
		}
	}
	return ""
}

func gotGIInEpoch(sink *memSink, epoch int64) bool {
	for _, e := range values(sink, strRef) {
		if e.Epoch == epoch {
			return true
		}
	}
	return false
}

func TestIntegrationLinkLossReconnects(t *testing.T) {
	port := freePort(t)
	dev := startSim(t, port)
	sink := newMemSink()
	o := simOptions(t, port, statusRCB)
	sup := runSupervisor(o, sink)
	waitFor(t, "first session", func() bool { return o.Metrics.Snapshot().Up })
	dev.kill() // link (and device) lost while we hold the RCB
	waitFor(t, "listener noticing the loss", func() bool { return !o.Metrics.Snapshot().Up })
	startSim(t, port)
	waitFor(t, "second session", func() bool { return sink.Count(KindSession) == 2 })
	if err := sup.stop(); err != nil {
		t.Fatal(err)
	}
}

func TestIntegrationBusyRCBIsNotTaken(t *testing.T) {
	port := freePort(t)
	startSim(t, port)
	_, listenPath := integrationPaths(t)
	other := exec.Command(listenPath, "-h", "127.0.0.1", "-p", fmt.Sprint(port), "-r", statusRCB, "-w", "-b", "1")
	out, _ := other.StdoutPipe()
	if err := other.Start(); err != nil {
		t.Fatal(err)
	}
	r := bufio.NewReader(out)
	for {
		line, err := r.ReadString('\n')
		if err != nil {
			t.Fatal("other client did not take the RCB")
		}
		if strings.Contains(line, `"type":"enabled"`) {
			break
		}
	}
	go func() { _, _ = io.Copy(io.Discard, r) }()

	sink := newMemSink()
	o := simOptions(t, port, statusRCB)
	sup := runSupervisor(o, sink)
	waitFor(t, "busy detected", func() bool { return o.Metrics.Snapshot().Busy })
	if sink.Count(KindSession) != 0 {
		t.Fatal("took an RCB another client holds")
	}
	_ = other.Process.Signal(os.Interrupt) // the other client releases it
	_ = other.Wait()
	waitFor(t, "taking the RCB once released", func() bool { return sink.Count(KindSession) == 1 })
	if err := sup.stop(); err != nil {
		t.Fatal(err)
	}
}

func TestIntegrationConfRevMismatch(t *testing.T) {
	port := freePort(t)
	startSim(t, port, "-c", "1")
	want := int64(2)
	o := simOptionsConf(t, port, statusRCB, &want)
	err := Run(context.Background(), o, newMemSink())
	if !errors.Is(err, ErrMismatch) {
		t.Fatalf("want ErrMismatch, got %v", err)
	}
}

func TestIntegrationSecondLogicalDevice(t *testing.T) {
	port := freePort(t)
	dev := startSim(t, port)
	sink := newMemSink()
	sup := runSupervisor(simOptions(t, port, "GPLD/LLN0.BR.BRCB_GPProt"), sink)
	waitFor(t, "session", func() bool { return sink.Count(KindSession) == 1 })
	dev.do("gpop 1")
	waitFor(t, "operate of the second logical device", func() bool {
		for _, e := range values(sink, "GPLD/PTOC1.Op[ST]") {
			if field(e, "general") == "true" {
				return true
			}
		}
		return false
	})
	if err := sup.stop(); err != nil {
		t.Fatal(err)
	}
}

func TestIntegrationEntryIDAheadOfDeviceIsNotResumed(t *testing.T) {
	// A stored EntryID greater than the device's newest entry means the device restarted (counter-numbered entries):
	// the listener must not write it, even though the device might accept it.
	port := freePort(t)
	startSim(t, port)
	_, listenPath := integrationPaths(t)
	cmd := exec.Command(listenPath, "-h", "127.0.0.1", "-p", fmt.Sprint(port), "-r", statusRCB, "-w", "-e", "ffffffffffffffff", "-b", "1")
	out, err := cmd.StdoutPipe()
	if err != nil {
		t.Fatal(err)
	}
	if err := cmd.Start(); err != nil {
		t.Fatal(err)
	}
	defer func() { _ = cmd.Process.Signal(os.Interrupt); _ = cmd.Wait() }()
	r := bufio.NewReader(out)
	for {
		line, err := r.ReadString('\n')
		if err != nil {
			t.Fatal("no resume line")
		}
		l, perr := ParseLine([]byte(line))
		if perr != nil || l.Type != "resume" {
			continue
		}
		if l.Accepted || l.Reason != "entry_id_ahead_of_device" {
			t.Fatalf("resume line: %s", line)
		}
		return
	}
}

func TestIntegrationControlAndRepeatedMembers(t *testing.T) {
	// The simulated Status data set, like the NOJA ones, lists a CO member (type not requested) and PTRC1.Str twice.
	port := freePort(t)
	dev := startSim(t, port)
	sink := newMemSink()
	sup := runSupervisor(simOptions(t, port, statusRCB), sink)
	waitFor(t, "initial general interrogation", func() bool { return gotGI(sink) })
	dev.do("str 1")
	waitFor(t, "start", func() bool {
		for _, e := range values(sink, strRef) {
			if field(e, "general") == "true" {
				return true
			}
		}
		return false
	})
	if err := sup.stop(); err != nil {
		t.Fatal(err)
	}
	for _, e := range values(sink, strRef) {
		n := 0
		for _, f := range values(sink, strRef) {
			if f.EntryID == e.EntryID {
				n++
			}
		}
		if n > 1 {
			t.Errorf("member listed twice in the data set stored twice for entry %s", e.EntryID)
		}
	}
}

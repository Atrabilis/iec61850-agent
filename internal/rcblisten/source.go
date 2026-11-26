// Package rcblisten runs iec61850-listen (the C listener of one buffered report control block) as a
// listen.Source of github.com/atrabilis/relay-events, which supervises sessions and stores the events.
package rcblisten

import (
	"strconv"
	"time"

	"github.com/atrabilis/relay-events/listen"
)

// Options for one RCB.
type Options struct {
	ListenPath string // iec61850-listen binary
	Host       string
	Port       int
	RCB        string // e.g. LD0/LLN0.BR.BRCB_Status
	ConfRev    *int64 // expected ConfRev; nil = do not check
	TimeoutMs  int
	GIInterval time.Duration // 0 = only at session start
	Heartbeat  time.Duration // default 30s
	Logf       func(format string, args ...any)
}

// Source returns the listen.Source, plus the watchdog and stop grace that fit its heartbeat and timeouts.
func Source(o Options) (src listen.Source, watchdog, stopGrace time.Duration) {
	if o.Heartbeat <= 0 {
		o.Heartbeat = 30 * time.Second
	}
	if o.TimeoutMs <= 0 {
		o.TimeoutMs = 10000
	}
	timeout := time.Duration(o.TimeoutMs) * time.Millisecond
	args := func(from listen.State) []string {
		a := []string{"-h", o.Host, "-p", strconv.Itoa(o.Port), "-r", o.RCB, "-t", strconv.Itoa(o.TimeoutMs),
			"-g", strconv.Itoa(int(o.GIInterval / time.Second)), "-b", strconv.Itoa(int(o.Heartbeat / time.Second)), "-w"}
		if o.ConfRev != nil {
			a = append(a, "-c", strconv.FormatInt(*o.ConfRev, 10))
		}
		if from.EntryID != "" {
			a = append(a, "-e", from.EntryID)
		}
		return a
	}
	return &listen.ExecSource{Path: o.ListenPath, Args: args, Logf: o.Logf}, 3*o.Heartbeat + timeout, timeout + 5*time.Second
}

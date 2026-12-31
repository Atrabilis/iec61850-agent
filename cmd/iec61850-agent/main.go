// Command iec61850-agent collects data from IEC 61850 devices into PostgreSQL. Modes:
//
//	poll          (default) read each device once (iec61850-read) and write one JSONB row per group to shadow
//	              tables; one run per invocation, scheduled by a systemd timer.
//	listen        run continuously for one device (-device): take its buffered report control block through
//	              iec61850-listen and store every reported value; restarts the listener after failures.
//	listen-check  read-only: check that the device's RCB exists, is buffered, has the expected ConfRev and is not
//	              enabled by another client; exit status as iec61850-listen (0 ok, 4 busy, 5 mismatch).
package main

import (
	"context"
	"encoding/json"
	"errors"
	"flag"
	"fmt"
	"io/fs"
	"log"
	"os"
	"os/exec"
	"os/signal"
	"strconv"
	"syscall"
	"time"

	dotenv "github.com/joho/godotenv"

	"github.com/atrabilis/iec61850-agent/internal/bridge"
	"github.com/atrabilis/iec61850-agent/internal/config"
	"github.com/atrabilis/iec61850-agent/internal/payload"
	"github.com/atrabilis/iec61850-agent/internal/rcblisten"
	"github.com/atrabilis/iec61850-agent/storage"
	"github.com/atrabilis/iec61850-agent/storage/postgres_shadow"
	"github.com/atrabilis/relay-events/listen"
	"github.com/atrabilis/relay-events/storage/postgres_events"
)

func main() {
	configPath := flag.String("config", "", "Path to the YAML config file")
	envPath := flag.String("env-file", "/etc/iec61850-agent/iec61850-agent.env", "Path to the dotenv file with the output credentials")
	interrogateOnly := flag.Bool("read-only", false, "Read the devices and print the rows as JSON, without writing to the outputs")
	checkConfig := flag.Bool("check-config", false, "Validate the config file and exit")
	showVersion := flag.Bool("version", false, "Print the version and exit")
	mode := flag.String("mode", "poll", "poll, listen or listen-check")
	deviceName := flag.String("device", "", "Device to listen to (-mode listen and listen-check)")
	metricsFile := flag.String("metrics-file", "", "Prometheus textfile for the listener metrics (-mode listen)")
	_ = parseOptions(flag.CommandLine, os.Args[1:], os.Stderr) // exits by itself on error

	if *showVersion {
		printVersion()
		return
	}
	if *configPath == "" {
		log.Fatal("--config is required")
	}
	cfg, err := config.Load(*configPath)
	if err != nil {
		log.Fatalf("config: %v", err)
	}
	if *checkConfig {
		fmt.Printf("config OK: %d device(s)\n", len(cfg.Devices))
		return
	}
	switch *mode {
	case "poll":
	case "listen", "listen-check":
		os.Exit(runListen(cfg, *mode, *deviceName, *envPath, *metricsFile))
	default:
		log.Fatalf("-mode %q: must be poll, listen or listen-check", *mode)
	}
	if err := dotenv.Load(*envPath); err != nil && !errors.Is(err, fs.ErrNotExist) {
		log.Fatalf("env file %s: %v", *envPath, err)
	}
	os.Exit(run(cfg, *interrogateOnly))
}

// runListen runs -mode listen (until SIGTERM) or -mode listen-check (once) for one device.
func runListen(cfg *config.File, mode, deviceName, envPath, metricsFile string) int {
	if deviceName == "" {
		log.Printf("-device is required with -mode %s", mode)
		return 2
	}
	d, ok := cfg.FindDevice(deviceName)
	if !ok || d.Listen == nil {
		log.Printf("device %q has no listen block in the config", deviceName)
		return 2
	}
	l := d.Listen
	listenPath, err := bridge.ResolveHelper("iec61850-listen", cfg.Reader.ListenPath)
	if err != nil {
		log.Printf("listener iec61850-listen not found: %v", err)
		return 1
	}
	gi, _ := l.GI()
	hb, _ := l.HeartbeatInterval()

	if mode == "listen-check" {
		args := []string{"-h", d.Host, "-p", strconv.Itoa(d.Port), "-r", l.RCB}
		if cfg.Reader.TimeoutMs > 0 {
			args = append(args, "-t", strconv.Itoa(cfg.Reader.TimeoutMs))
		}
		if l.ExpectedConfRev != nil {
			args = append(args, "-c", strconv.FormatInt(*l.ExpectedConfRev, 10))
		}
		// Runs this agent's own listener program, resolved like the reader, with
		// separate arguments and no shell.
		// nosemgrep: go.lang.security.audit.dangerous-exec-command.dangerous-exec-command
		cmd := exec.Command(listenPath, args...)
		cmd.Stdout, cmd.Stderr = os.Stdout, os.Stderr
		err := cmd.Run()
		var ee *exec.ExitError
		if errors.As(err, &ee) {
			return ee.ExitCode()
		}
		if err != nil {
			log.Printf("running %s: %v", listenPath, err)
			return 1
		}
		return 0
	}

	if !l.AllowRCBWrite {
		log.Printf("device %q: listen.allow_rcb_write is false; taking the RCB writes to the device, so -mode listen "+
			"refuses to start (use -mode listen-check to only read)", d.Name)
		return 2
	}
	if err := dotenv.Load(envPath); err != nil && !errors.Is(err, fs.ErrNotExist) {
		log.Printf("env file %s: %v", envPath, err)
		return 1
	}
	out, _ := cfg.Storage.Find(l.Output)
	_, pc, _ := out.Resolve()

	ctx, stop := signal.NotifyContext(context.Background(), syscall.SIGTERM, syscall.SIGINT)
	defer stop()
	sink, err := postgres_events.New(ctx, out.Name, pc, cfg.Plant, d.Name, l.RCB)
	if err != nil {
		log.Printf("%v", err)
		return 1
	}
	defer sink.Close()

	log.Printf("listening to device %q (%s:%d), RCB %s, agent %s", d.Name, d.Host, d.Port, l.RCB, agentVersion())
	src, watchdog, grace := rcblisten.Source(rcblisten.Options{
		ListenPath: listenPath, Host: d.Host, Port: d.Port, RCB: l.RCB, ConfRev: l.ExpectedConfRev,
		TimeoutMs: cfg.Reader.TimeoutMs, GIInterval: gi, Heartbeat: hb, Logf: log.Printf,
	})
	err = listen.Run(ctx, listen.Options{
		Source: src, SourceName: l.RCB, Watchdog: watchdog, StopGrace: grace,
		Logf:    log.Printf,
		Metrics: listen.NewMetrics(metricsFile, d.Name, l.RCB),
	}, sink)
	if err != nil {
		log.Printf("device %q: %v", d.Name, err)
		return 1
	}
	log.Printf("device %q: stopped", d.Name)
	return 0
}

// run reads every device and writes its rows; it returns 1 when any device or output failed, so the
// systemd unit shows the failure.
func run(cfg *config.File, interrogateOnly bool) int {
	ctx := context.Background()
	resolution, _ := cfg.Resolution()
	runTimeout, _ := cfg.RunTimeout()
	ts := time.Now().Truncate(resolution).UTC()
	if resolution == 0 {
		ts = time.Now().UTC()
	}

	readerPath, err := bridge.ResolveReaderPath(cfg.Reader.Path)
	if err != nil {
		log.Printf("reader iec61850-read not found: %v", err)
		return 1
	}

	var writers []*postgres_shadow.Writer
	if !interrogateOnly {
		for _, o := range cfg.Storage.Outputs {
			kind, pc, _ := o.Resolve()
			if !o.IsEnabled() || kind != storage.KindPostgresShadow {
				continue // event outputs belong to -mode listen
			}
			w, err := postgres_shadow.New(ctx, o.Name, pc)
			if err != nil {
				log.Printf("output %q unavailable: %v", o.Name, err)
				continue
			}
			defer w.Close()
			writers = append(writers, w)
		}
		if len(writers) == 0 {
			log.Printf("no output available; nothing will be written")
			return 1
		}
	}

	failed := false
	for _, entry := range cfg.Devices {
		d := entry.Device
		if len(d.Groups) == 0 {
			continue // listen-only device
		}
		delay := cfg.Reader.DelayMs
		if delay == 0 {
			delay = 20
		}
		snap, err := bridge.Read(ctx, bridge.Options{
			ReaderPath: readerPath, Host: d.Host, Port: d.Port,
			TimeoutMs: cfg.Reader.TimeoutMs, DelayMs: delay,
			FC: d.FCUnion(), RunTimeout: runTimeout,
		})
		if err != nil {
			log.Printf("device %q (%s:%d): %v", d.Name, d.Host, d.Port, err)
			failed = true
			continue
		}
		if snap.Meta.Failures > 0 {
			log.Printf("device %q: %d of %d reads failed; writing what was read", d.Name, snap.Meta.Failures, snap.Meta.Reads)
			failed = true
		}
		for _, row := range payload.Build(d, snap, agentVersion()) {
			if interrogateOnly {
				out, _ := json.Marshal(map[string]any{
					"plant": cfg.Plant, "ts": ts, "device_name": d.Name, "series_key": row.Group, "payload": row.Payload,
				})
				fmt.Println(string(out))
				continue
			}
			if row.Items == 0 {
				log.Printf("device %q group %q: no items matched; row not written", d.Name, row.Group)
				continue
			}
			for _, w := range writers {
				if err := w.Write(ctx, cfg.Plant, ts, d.Name, row.Group, row.Payload); err != nil {
					log.Printf("device %q group %q: %v", d.Name, row.Group, err)
					failed = true
				}
			}
		}
		log.Printf("device %q: %d reads, IED %q", d.Name, snap.Meta.Reads, snap.Meta.IED)
	}
	if failed {
		return 1
	}
	return 0
}

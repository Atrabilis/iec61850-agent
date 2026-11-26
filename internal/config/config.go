// Package config loads and validates the agent YAML (one file per device type).
package config

import (
	"fmt"
	"os"
	"strings"
	"time"

	"gopkg.in/yaml.v3"

	"github.com/atrabilis/iec61850-agent/storage"
)

// DefaultPort is the IEC 61850 MMS port.
const DefaultPort = 102

// File is the whole configuration file.
type File struct {
	Plant               string         `yaml:"plant"`
	TimestampResolution string         `yaml:"timestamp_resolution,omitempty"`
	Reader              Reader         `yaml:"reader,omitempty"`
	Devices             []DeviceEntry  `yaml:"devices"`
	Storage             storage.Config `yaml:"storage"`
}

// Reader controls how the C reader (iec61850-read) is run.
type Reader struct {
	// Path to the iec61850-read binary; empty means next to the agent binary, then $PATH.
	Path string `yaml:"path,omitempty"`
	// Per-request MMS timeout in ms (default 10000).
	TimeoutMs int `yaml:"timeout_ms,omitempty"`
	// Pause between reads in ms, to go easy on protection devices (default 20).
	DelayMs int `yaml:"delay_ms,omitempty"`
	// Whole-run limit for one device, as a Go duration (default 2m).
	RunTimeout string `yaml:"run_timeout,omitempty"`
	// Path to the iec61850-listen binary; empty means next to the agent binary, then $PATH.
	ListenPath string `yaml:"listen_path,omitempty"`
}

// DeviceEntry is one item of `devices:`, written as `- device: {...}`.
type DeviceEntry struct {
	Device Device `yaml:"device"`
}

// Device is one IEC 61850 server (IED).
type Device struct {
	Name   string  `yaml:"name"`
	Host   string  `yaml:"host"`
	Port   int     `yaml:"port,omitempty"`
	Groups []Group `yaml:"groups"` // polling (-mode poll); may be empty when only listen is used
	Listen *Listen `yaml:"listen,omitempty"`
}

// Listen configures the report listener (-mode listen) of a device: one buffered report control block.
type Listen struct {
	// Buffered RCB relative to the IED name, e.g. "LD0/LLN0.BR.BRCB_Status".
	RCB string `yaml:"rcb"`
	// Expected ConfRev of the RCB; if the device reports another one the listener stops (model changed).
	ExpectedConfRev *int64 `yaml:"expected_conf_rev,omitempty"`
	// Must be true for -mode listen: taking the RCB writes its attributes (OptFlds, TrgOps, EntryID, RptEna, GI)
	// on the device. -mode listen-check only reads.
	AllowRCBWrite bool `yaml:"allow_rcb_write"`
	// General interrogation every interval while listening (Go duration, default 1h; "0s" = only at session start).
	GIInterval string `yaml:"gi_interval,omitempty"`
	// Link check and heartbeat line every interval (default 30s).
	Heartbeat string `yaml:"heartbeat,omitempty"`
	// Name of a storage output of type postgres_events.
	Output string `yaml:"output"`
}

// Group selects part of the device model; each group becomes one shadow row per run (series_key = name).
type Group struct {
	Name string `yaml:"name"`
	// Functional constraints to keep, e.g. [MX] or [ST]. CO (controls) is rejected.
	FC []string `yaml:"fc"`
	// Optional filters on logical device instances (e.g. LD0) and logical nodes (e.g. MMXU1). Empty = all.
	LogicalDevices []string `yaml:"logical_devices,omitempty"`
	LogicalNodes   []string `yaml:"logical_nodes,omitempty"`
}

// Load reads and validates a configuration file.
func Load(path string) (*File, error) {
	data, err := os.ReadFile(path)
	if err != nil {
		return nil, err
	}
	var f File
	if err := yaml.Unmarshal(data, &f); err != nil {
		return nil, fmt.Errorf("parsing %s: %w", path, err)
	}
	if err := f.Validate(); err != nil {
		return nil, err
	}
	return &f, nil
}

// Validate checks the configuration and fills defaults.
func (f *File) Validate() error {
	if strings.TrimSpace(f.Plant) == "" {
		return fmt.Errorf("plant is empty")
	}
	if _, err := f.Resolution(); err != nil {
		return err
	}
	if _, err := f.RunTimeout(); err != nil {
		return err
	}
	if f.Reader.TimeoutMs < 0 || f.Reader.DelayMs < 0 {
		return fmt.Errorf("reader.timeout_ms and reader.delay_ms must not be negative")
	}
	if len(f.Devices) == 0 {
		return fmt.Errorf("devices is empty")
	}
	names := map[string]bool{}
	for i := range f.Devices {
		d := &f.Devices[i].Device
		if d.Name == "" {
			return fmt.Errorf("devices[%d].device.name is empty", i)
		}
		if names[d.Name] {
			return fmt.Errorf("devices[%d].device.name %q is repeated", i, d.Name)
		}
		names[d.Name] = true
		if d.Host == "" {
			return fmt.Errorf("device %q: host is empty", d.Name)
		}
		if d.Port == 0 {
			d.Port = DefaultPort
		}
		if d.Port < 0 || d.Port > 65535 {
			return fmt.Errorf("device %q: port %d out of range", d.Name, d.Port)
		}
		if len(d.Groups) == 0 && d.Listen == nil {
			return fmt.Errorf("device %q: groups is empty and there is no listen block", d.Name)
		}
		if d.Listen != nil {
			if err := f.validateListen(d); err != nil {
				return err
			}
		}
		groups := map[string]bool{}
		for j := range d.Groups {
			g := &d.Groups[j]
			if g.Name == "" {
				return fmt.Errorf("device %q: groups[%d].name is empty", d.Name, j)
			}
			if groups[g.Name] {
				return fmt.Errorf("device %q: group %q is repeated", d.Name, g.Name)
			}
			groups[g.Name] = true
			if len(g.FC) == 0 {
				return fmt.Errorf("device %q group %q: fc is empty", d.Name, g.Name)
			}
			for k, fc := range g.FC {
				fc = strings.ToUpper(strings.TrimSpace(fc))
				if len(fc) != 2 {
					return fmt.Errorf("device %q group %q: fc %q is not a two-letter functional constraint", d.Name, g.Name, g.FC[k])
				}
				if fc == "CO" {
					return fmt.Errorf("device %q group %q: fc CO (controls) is not allowed; the agent only reads", d.Name, g.Name)
				}
				g.FC[k] = fc
			}
		}
	}
	if err := storage.Validate(f.Storage); err != nil {
		return err
	}
	for _, e := range f.Devices {
		d := e.Device
		if d.Listen == nil {
			continue
		}
		o, ok := f.Storage.Find(d.Listen.Output)
		if !ok {
			return fmt.Errorf("device %q: listen.output %q is not a storage output", d.Name, d.Listen.Output)
		}
		if kind, _, _ := o.Resolve(); kind != storage.KindPostgresEvents {
			return fmt.Errorf("device %q: listen.output %q must be of type %s", d.Name, d.Listen.Output, storage.KindPostgresEvents)
		}
	}
	return nil
}

func (f *File) validateListen(d *Device) error {
	l := d.Listen
	if !strings.Contains(l.RCB, "/") || !strings.Contains(l.RCB, ".BR.") {
		return fmt.Errorf("device %q: listen.rcb %q must be a buffered RCB like LD0/LLN0.BR.<name>", d.Name, l.RCB)
	}
	if l.Output == "" {
		return fmt.Errorf("device %q: listen.output is empty", d.Name)
	}
	if l.ExpectedConfRev != nil && *l.ExpectedConfRev < 0 {
		return fmt.Errorf("device %q: listen.expected_conf_rev must not be negative", d.Name)
	}
	if _, err := l.GI(); err != nil {
		return fmt.Errorf("device %q: %w", d.Name, err)
	}
	if _, err := l.HeartbeatInterval(); err != nil {
		return fmt.Errorf("device %q: %w", d.Name, err)
	}
	return nil
}

// GI is the general interrogation interval (default 1h, 0 = only at session start).
func (l *Listen) GI() (time.Duration, error) {
	if strings.TrimSpace(l.GIInterval) == "" {
		return time.Hour, nil
	}
	d, err := time.ParseDuration(l.GIInterval)
	if err != nil || d < 0 || (d > 0 && d < time.Second) {
		return 0, fmt.Errorf("listen.gi_interval %q: must be 0 or at least 1s", l.GIInterval)
	}
	return d, nil
}

// HeartbeatInterval is the link check interval (default 30s, at least 1s).
func (l *Listen) HeartbeatInterval() (time.Duration, error) {
	if strings.TrimSpace(l.Heartbeat) == "" {
		return 30 * time.Second, nil
	}
	d, err := time.ParseDuration(l.Heartbeat)
	if err != nil || d < time.Second {
		return 0, fmt.Errorf("listen.heartbeat %q: must be at least 1s", l.Heartbeat)
	}
	return d, nil
}

// FindDevice returns the device with the given name.
func (f *File) FindDevice(name string) (*Device, bool) {
	for i := range f.Devices {
		if f.Devices[i].Device.Name == name {
			return &f.Devices[i].Device, true
		}
	}
	return nil, false
}

// Resolution is the step the run timestamp is rounded down to (default 1m, "0s" = no rounding).
func (f *File) Resolution() (time.Duration, error) {
	raw := strings.TrimSpace(f.TimestampResolution)
	if raw == "" {
		return time.Minute, nil
	}
	d, err := time.ParseDuration(raw)
	if err != nil {
		return 0, fmt.Errorf("timestamp_resolution %q: %w", raw, err)
	}
	if d < 0 {
		return 0, fmt.Errorf("timestamp_resolution %q: must not be negative", raw)
	}
	return d, nil
}

// RunTimeout limits one reader run (default 2m).
func (f *File) RunTimeout() (time.Duration, error) {
	raw := strings.TrimSpace(f.Reader.RunTimeout)
	if raw == "" {
		return 2 * time.Minute, nil
	}
	d, err := time.ParseDuration(raw)
	if err != nil || d <= 0 {
		return 0, fmt.Errorf("reader.run_timeout %q: must be a positive duration", raw)
	}
	return d, nil
}

// FCUnion returns the functional constraints any group of the device needs, in a stable order.
func (d Device) FCUnion() []string {
	seen := map[string]bool{}
	var out []string
	for _, g := range d.Groups {
		for _, fc := range g.FC {
			if !seen[fc] {
				seen[fc] = true
				out = append(out, fc)
			}
		}
	}
	return out
}

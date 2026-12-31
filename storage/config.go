// Package storage describes where the agent sends data. Connection values come from environment variables
// named in the YAML, never from the YAML itself.
package storage

import (
	"fmt"
	"sort"
	"strings"

	"github.com/atrabilis/relay-events/storage/pgconn"
)

// KindPostgresShadow writes one JSONB payload per row (plain PostgreSQL; no TimescaleDB needed). Used by polling.
const KindPostgresShadow = "postgres_shadow"

// KindPostgresEvents writes one row per reported value (relay-events sql/events.sql). Used by the report listener.
const KindPostgresEvents = "postgres_events"

// Config is the `storage:` block.
type Config struct {
	Outputs []OutputConfig `yaml:"outputs"`
}

// OutputConfig is one destination.
type OutputConfig struct {
	Name           string         `yaml:"name"`
	Type           string         `yaml:"type"`
	Enabled        *bool          `yaml:"enabled,omitempty"`
	PostgresShadow PostgresConfig `yaml:"postgres_shadow,omitempty"`
	PostgresEvents PostgresConfig `yaml:"postgres_events,omitempty"`
}

// PostgresConfig is the connection (by environment variable name) and target table.
type PostgresConfig = pgconn.Config

// IsEnabled defaults to true when `enabled` is omitted.
func (o OutputConfig) IsEnabled() bool { return o.Enabled == nil || *o.Enabled }

// Resolve returns the output kind and its settings.
func (o OutputConfig) Resolve() (string, PostgresConfig, error) {
	switch kind := strings.ToLower(strings.TrimSpace(o.Type)); kind {
	case KindPostgresShadow:
		return kind, o.PostgresShadow, nil
	case KindPostgresEvents:
		return kind, o.PostgresEvents, nil
	default:
		return "", PostgresConfig{}, fmt.Errorf("storage output %q: unsupported type %q (supported: %s, %s)",
			o.Name, o.Type, KindPostgresShadow, KindPostgresEvents)
	}
}

// Find returns the output with the given name.
func (c Config) Find(name string) (OutputConfig, bool) {
	for _, o := range c.Outputs {
		if o.Name == name {
			return o, true
		}
	}
	return OutputConfig{}, false
}

// Validate checks every output; unknown types are rejected at load time so --check-config catches them.
func Validate(c Config) error {
	if len(c.Outputs) == 0 {
		return fmt.Errorf("storage.outputs is empty")
	}
	names := map[string]bool{}
	for i, o := range c.Outputs {
		if o.Name == "" {
			return fmt.Errorf("storage.outputs[%d].name is empty", i)
		}
		if names[o.Name] {
			return fmt.Errorf("storage.outputs[%d].name %q is repeated", i, o.Name)
		}
		names[o.Name] = true
		_, cfg, err := o.Resolve()
		if err != nil {
			return fmt.Errorf("storage.outputs[%d]: %w", i, err)
		}
		missing := []string{}
		for field, v := range map[string]string{
			"host_env": cfg.HostEnv, "port_env": cfg.PortEnv, "user_env": cfg.UserEnv,
			"password_env": cfg.PasswordEnv, "database_env": cfg.DatabaseEnv, "schema": cfg.Schema, "table": cfg.Table,
		} {
			if strings.TrimSpace(v) == "" {
				missing = append(missing, field)
			}
		}
		sort.Strings(missing)
		if len(missing) > 0 {
			return fmt.Errorf("storage output %q: empty %s", o.Name, strings.Join(missing, ", "))
		}
	}
	return nil
}

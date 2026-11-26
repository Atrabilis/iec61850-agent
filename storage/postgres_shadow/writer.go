// Package postgres_shadow writes one JSONB row per device group and run (table layout in
// sql/postgres_shadow.sql).
package postgres_shadow

import (
	"context"
	"encoding/json"
	"fmt"
	"time"

	"github.com/jackc/pgx/v5/pgxpool"

	"github.com/atrabilis/iec61850-agent/storage"
	"github.com/atrabilis/relay-events/storage/pgconn"
)

// Writer is one postgres_shadow output.
type Writer struct {
	name string
	fqn  string
	pool *pgxpool.Pool
}

// New connects using the environment variables named in cfg. It does not create tables.
func New(ctx context.Context, name string, cfg storage.PostgresConfig) (*Writer, error) {
	pool, fqn, err := pgconn.Connect(ctx, name, cfg)
	if err != nil {
		return nil, err
	}
	return &Writer{name: name, fqn: fqn, pool: pool}, nil
}

// Name of the output.
func (w *Writer) Name() string { return w.name }

// Write upserts one row: a later run in the same timestamp step overwrites the row.
func (w *Writer) Write(ctx context.Context, plant string, ts time.Time, device, group string, payload map[string]any) error {
	data, err := json.Marshal(payload)
	if err != nil {
		return fmt.Errorf("output %q: encoding payload: %w", w.name, err)
	}
	query := fmt.Sprintf(`INSERT INTO %s (plant, ts, device_name, slave_name, series_key, payload)
VALUES ($1, $2, $3, $4, $5, $6)
ON CONFLICT (plant, device_name, slave_name, ts, series_key)
DO UPDATE SET payload = EXCLUDED.payload, ingested_at = now()`, w.fqn)
	// slave_name carries the group; series_key repeats it, so the table can share its layout and
	// primary key with shadow tables written by other collectors.
	_, err = w.pool.Exec(ctx, query, plant, ts.UTC(), device, group, group, json.RawMessage(data))
	if err != nil {
		return fmt.Errorf("output %q: %w", w.name, err)
	}
	return nil
}

// Close releases the pool.
func (w *Writer) Close() { w.pool.Close() }

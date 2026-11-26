# Changelog

## Unreleased

- **Report listener** (`-mode listen`, `-mode listen-check`): new C program `iec61850-listen` (one buffered RCB, JSON
  lines; writes only that RCB's attributes, refuses an RCB enabled by another client) and a Go supervisor that stores
  every reported value in a `postgres_events` table (`sql/events.sql` of relay-events), resumes from the last stored EntryID,
  records gaps (refused resume, buffer overflow) with epochs, and writes Prometheus textfile metrics.
- The supervisor, event table and metrics live in github.com/atrabilis/relay-events (shared with other protocol
  agents); metrics are named `relay_events_*` with labels `device` and `source`.
- `iec61850-sim`, a small IEC 61850 server for tests, and `make test-integration` (listener against the simulator).
- Shared MMS-to-JSON code (`bridge/mms_json.c`); the reader output is unchanged (checked byte for byte).

- First version: `iec61850-read` reader (C, libiec61850 v1.5.3, read-only, never `CO`) and `iec61850-agent` (Go) with
  YAML configuration per device type, groups by functional constraint, `postgres_shadow` output and the
  `-interrogateOnly`, `-checkConfig` and `-version` options.
- Tested against a NOJA Power recloser (firmware 1.27) and a local PostgreSQL 17.9: one row per group (`mx`, `st`) with
  the IED name, nameplate and device timestamps in the payload.

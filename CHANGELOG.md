# Changelog

## Unreleased

- Options are written in lowercase with dashes, as GNU programs do: `--config` (was `configPath`), `--env-file` (`envPath`), `--check-config` (`checkConfig`), `--read-only` (`interrogateOnly`) and `--metrics-file` (`metricsFile`). The old names still work and print a notice.
- **Security:** `toolchain go1.27.5` in `go.mod`. Builds used the `go` line (Go 1.25.0) and carried its
  standard-library vulnerabilities (crypto/tls, crypto/x509 and others, reported by govulncheck). The `go` line stays
  as the minimum.
- CI: `security` workflow on every push and pull request with pinned scanners: gitleaks (new commits), Semgrep
  `p/default`, Trivy (dependencies, misconfigurations, licenses) and govulncheck, without the libiec61850 submodule.
  Any finding fails the check, except vulnerabilities without a fixed version (only reported) and permissive licenses.
- CI: golangci-lint v2.14.0 (default linters plus gofmt, `.golangci.yml`); actions referenced by commit SHA;
  read-only permissions.
- `-version` prints `iec61850-agent <version>`, the commit and the Go toolchain (it printed the bare version). The
  same string is logged by the listener and written as `agent_version`; a plain build reports `dev+<commit>`.
- The two calls that run the reader and the listener programs are marked for Semgrep (`dangerous-exec-command`)
  with the reason: they run this agent's own programs, with separate arguments and no shell.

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

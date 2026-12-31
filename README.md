# iec61850-agent

General-purpose IEC 61850 (MMS) telemetry collector for protection and control devices (for example NOJA Power
reclosers), with two modes:

- **poll** (default): reads the device **read-only** and writes one JSONB row per data group to a PostgreSQL "shadow"
  table (raw data, from which typed tables can be derived later). One run per invocation, for a systemd timer or cron.
- **listen**: runs continuously and stores every value the device reports through one **buffered report control
  block (BRCB)**, with the device's own millisecond time stamp, resuming after outages without losing or duplicating
  events. Meant for sequence-of-events records, e.g. to rebuild binary channels of fault records.

It is configured with one YAML file per device type and takes credentials from environment variables.

## How it is built

Separate executables that only talk through command-line arguments and standard output:

| Executable | Language | What it does |
|---|---|---|
| `iec61850-read` | C, linked with [libiec61850](https://github.com/mz-automation/libiec61850) v1.5.3 (submodule in `third_party/`) | Opens **one** MMS association with the device, walks its model and prints JSON with the name and value of every data attribute, with its quality (`q`) and timestamp (`t`). It only uses read services (list domains and variables, get type definitions, read). **It never touches controls (`CO`)**, even if asked to |
| `iec61850-listen` | C, same libiec61850 | Takes **one** buffered RCB and prints every report as a JSON line. The only writes it ever makes are to the attributes of that RCB (see below). Without `-w` it only reads and checks |
| `iec61850-agent` | Go, no cgo | Reads the YAML; in poll mode runs the reader and writes groups to PostgreSQL; in listen mode supervises the listener and stores its events |
| `iec61850-sim` | C, test only | Small IEC 61850 server whose model mimics a recloser, driven by commands on stdin; used by the integration tests |

The reader takes every field name from the type definitions the device itself provides, so the output is
deterministic. Logical device keys drop the IED name (`LD0`, not `MyIEDLD0`) so they do not change if the IED is
renamed; the IED name is kept separately in `ied`.

## Configuration

See [`configs/example.yml`](configs/example.yml). The essentials:

```yaml
plant: example_plant
timestamp_resolution: 1m          # row timestamp = run start rounded down to this step
reader:
  timeout_ms: 10000               # per MMS request
  delay_ms: 20                    # pause between reads, to go easy on the device
  run_timeout: 2m                 # limit for reading one whole device
devices:
  - device:
      name: "noja_recloser"
      host: "192.0.2.10"
      port: 102
      groups:                      # each group is one row per run (series_key = name)
        - name: "mx"
          fc: ["MX"]               # measurements
        - name: "st"
          fc: ["ST"]               # states and events
storage:
  outputs:
    - name: "local_shadow"
      type: "postgres_shadow"
      postgres_shadow:
        host_env: "PG_HOST"       # names of environment variables, not values
        port_env: "PG_PORT"
        user_env: "PG_USER"
        password_env: "PG_PASSWORD"
        database_env: "PG_DATABASE"
        schema: "edge"
        table: "noja_recloser_shadow"
```

Each group filters by functional constraint (`fc`, required) and, optionally, by logical device (`logical_devices`)
and logical node (`logical_nodes`). `CO` is rejected: the agent only reads. For the target table see
[`sql/postgres_shadow.sql`](sql/postgres_shadow.sql); the agent does not create tables.

Most used functional constraints: `MX` measurements; `ST` states (positions, alarms, protection start and operate,
counters, `Mod`/`Beh`/`Loc`); `DC` descriptions and nameplates; `CF` data configuration; `SP` setpoints.

## Listening to reports (`--mode listen`)

The supervision, event table and metrics come from [relay-events](https://github.com/Atrabilis/relay-events), shared
with other protocol agents; this repository adds `iec61850-listen`, the IEC 61850 side.

Polling cannot rebuild a sequence of events: it only sees the last change of each signal, and a protection start that
drops out between two reads is lost. A **buffered** report control block makes the device send every change as it
happens, each value with its own time stamp (`t`, set by the device), and keep the changes in its buffer while no
client is connected; the client resumes from the last report it stored (`EntryID`).

### What it writes on the device

Taking an RCB is a write. `iec61850-listen -w` writes, in this order and only on the configured RCB: `OptFlds` (include
sequence number, time stamp, reason, data set, data reference, buffer overflow, EntryID, ConfRev), `TrgOps` (data change,
quality change, general interrogation), `EntryID` (to resume), `RptEna = true`, and `GI` (general interrogation, at
the start and every `gi_interval`). On a clean stop it writes `RptEna = false`. **Never** controls (`CO`), settings,
another RCB or `PurgeBuf`. The YAML must say `allow_rcb_write: true`, otherwise `--mode listen` refuses to start.

It **refuses an RCB another client has enabled** (exit 4; the agent retries every few minutes and reports
`relay_events_channel_busy`), and stops for good (exit 5) when the RCB is not found, is not buffered, its data set cannot
be read or its `ConfRev` differs from `expected_conf_rev` (the device model changed).

### Configuration

```yaml
devices:
  - device:
      name: "recloser"
      host: "192.0.2.10"
      groups: [...]                      # optional: poll mode uses them, listen mode does not
      listen:
        rcb: "LD0/LLN0.BR.BRCB_Status"   # relative to the IED name
        expected_conf_rev: 1
        allow_rcb_write: true
        gi_interval: 1h                  # general interrogation while listening (0s = only at session start)
        heartbeat: 30s                   # re-reads the RCB: detects a dead link and an RCB disabled from outside
        output: "local_events"
storage:
  outputs:
    - name: "local_events"
      type: "postgres_events"            # table layout and indexes: sql/events.sql in relay-events
      postgres_events: { host_env: "PG_HOST", port_env: "PG_PORT", user_env: "PG_USER", password_env: "PG_PASSWORD",
                         database_env: "PG_DATABASE", schema: "edge", table: "recloser_events" }
```

```bash
iec61850-agent --config recloser.yml --mode listen-check --device recloser   # read-only: 0 ok, 4 busy, 5 mismatch
iec61850-agent --config recloser.yml --mode listen --device recloser --metrics-file /var/lib/node_exporter/textfile_collector/relay_events_recloser.prom
```

Run `--mode listen` as a long-running service (systemd `Restart=on-failure`); it exits only on SIGTERM (status 0) or a
configuration mismatch (status 1).

### What is stored

One row per data set member included in a report (`kind = 'value'`: reference, reasons, value, device time stamp and
its time quality, quality bits, EntryID, sequence number, time of entry, ConfRev, arrival time), plus `session` rows
(a session took the RCB, and whether it resumed) and `gap` rows (events may be missing).

### How failures are handled

| Situation | Behaviour |
|---|---|
| Link lost, device or agent restarted, database unavailable | The listener stops (the device keeps buffering) and a new session resumes after the last **stored** EntryID. Each report is stored in one transaction, so resuming never skips a half-stored report. Reports the device sends again are skipped by the unique key (epoch, EntryID, member) |
| The device no longer knows our EntryID (it restarted, or its buffer wrapped) | `gap` row `resume_refused`, and a new **epoch**: the device's EntryIDs may start over, so later rows are kept apart |
| Our stored EntryID is greater than the device's newest one | Not written (devices that number entries with a counter start over after a restart and could accept a stale EntryID): `gap` row `resume_refused` (`entry_id_ahead_of_device`) and a new epoch. Not detectable: a restarted counter that already passed our stored value |
| The device keeps its own OptFlds and sends no EntryID | Logged and exported (`relay_events_reports_without_entry_id`); sessions cannot resume, the device re-sends its buffer, and rows are deduplicated by member, device time stamp and value (members without their own time stamp may be stored again) |
| Control (`CO`) or repeated members in the data set | `CO` members are received but their type is never requested (positional names); a member listed twice is stored once |
| Buffer overflow flag | A `gap` row `buffer_overflow` only when history was known (resume accepted, or a report without the flag already arrived). The device sets the flag at start-up and after an unknown EntryID (IEC 61850-7-2), which is not a new loss |
| Device clock not synchronized | Stored as is; `time_quality` keeps the flags (0x20 not synchronized, 0x40 failure) and `relay_events_unsynced_timestamps_total` counts them |
| Listener silent (no line for 3 heartbeats) | Killed and restarted |
| Changes of one member within the device's `BufTm` | Two value changes are never merged (the device sends the pending report first); a value change and a quality change can be merged into one row with both reasons and the final value |

Metrics (`--metrics-file`): `relay_events_up`, `_channel_busy`, `_last_exit_status`, `_sessions_total`, `_reports_total`,
`_gaps_total`, `_bad_lines_total`, `_unsynced_timestamps_total`, `_reports_without_entry_id`, `_last_report_timestamp_seconds`,
`_last_heartbeat_timestamp_seconds`.

## Usage

```bash
iec61850-agent --config /etc/iec61850-agent/noja.yml   # one run
iec61850-agent --config noja.yml --read-only   # read and print the rows, write nothing
iec61850-agent --config noja.yml --check-config   # validate the YAML
iec61850-read -h 192.0.2.10 -f ST,MX                                  # the reader alone, to inspect a device
```

The old names of the options (`-configPath`, `-envPath`, `-checkConfig`, `-interrogateOnly` and `-metricsFile`) still
work and print a notice.

Other options: `--env-file` (dotenv file with the credentials; default `/etc/iec61850-agent/iec61850-agent.env`) and
`--version`. The agent looks for `iec61850-read` in `reader.path`, then next to its own binary, then in `PATH`. It exits
with status 1 if any device or output failed.

## Building

```bash
git submodule update --init
make test             # go vet + go test
make agent            # bin/iec61850-agent (Go, static, no cgo)
make reader listen    # bin/iec61850-read and bin/iec61850-listen with the system compiler (for development)
make reader-static    # bin/iec61850-read-<arch> and bin/iec61850-listen-<arch>, static with musl (Alpine container)
make test-integration # the real listener against bin/iec61850-sim (set IEC61850_E2E_PG to also test the SQL writer)
```

To distribute the C programs, use **`make reader-static`**: a binary linked against the glibc of a newer system does not
start on an older one (for example, built on Ubuntu 24.04 it does not run on 20.04).

## Measured performance

NOJA Power recloser with firmware 1.27, from a server on the same LAN: states and measurements (89 reads, ~1470
values) in **3.7 s** with the 20 ms pause; the whole model in 9.8 s. Each row takes about 1.3 KB (`mx`) and 3.4 KB
(`st`) in PostgreSQL, compressed.

## License

**GNU GPL v3** (see [`LICENSE`](LICENSE)), because the reader links libiec61850, which is distributed under GPLv3 (or
a commercial license from MZ Automation GmbH). The libiec61850 source matching each version is pinned as a submodule
in `third_party/libiec61850`.

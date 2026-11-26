/*
 * MMS values as JSON, shared by iec61850-read and iec61850-listen.
 *
 * Copyright (C) 2026 The iec61850-agent authors. Licensed under the GNU General Public License v3 (see LICENSE).
 */
#ifndef MMS_JSON_H
#define MMS_JSON_H

#include <stdint.h>
#include <stdio.h>

#include "mms_value.h"
#include "mms_type_spec.h"

/* Options for json_value. */
#define JSON_TIME_QUALITY 1 /* UTC times as {"ts": "...Z", "tq": <time quality byte>} instead of a plain string */

void json_string(FILE *out, const char *s);

/* ISO 8601 UTC with milliseconds, e.g. "2026-11-19T18:21:51.602Z", from milliseconds since the epoch. */
void json_utc_ms(FILE *out, uint64_t ms);

/* One MMS value, using its type specification (may be NULL) for structure member names. */
void json_value(FILE *out, MmsValue *v, MmsVariableSpecification *spec, int options);

/* Octet string (e.g. a report EntryID) as lower-case hex, quoted. */
void json_hex(FILE *out, MmsValue *v);

#endif

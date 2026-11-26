/*
 * MMS values as JSON, shared by iec61850-read and iec61850-listen.
 *
 * Copyright (C) 2026 The iec61850-agent authors. Licensed under the GNU General Public License v3 (see LICENSE).
 */
#include "mms_json.h"

#include <inttypes.h>
#include <math.h>
#include <time.h>

void json_string(FILE *out, const char *s)
{
    fputc('"', out);
    for (; s && *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') {
            fputc('\\', out);
            fputc(c, out);
        } else if (c < 0x20) {
            fprintf(out, "\\u%04x", c);
        } else {
            fputc(c, out);
        }
    }
    fputc('"', out);
}

void json_utc_ms(FILE *out, uint64_t ms)
{
    char buf[32];
    time_t secs = (time_t)(ms / 1000);
    struct tm tmv;
    gmtime_r(&secs, &tmv);
    strftime(buf, sizeof buf, "%Y-%m-%dT%H:%M:%S", &tmv);
    fprintf(out, "\"%s.%03" PRIu64 "Z\"", buf, ms % 1000);
}

void json_hex(FILE *out, MmsValue *v)
{
    if (v == NULL || MmsValue_getType(v) != MMS_OCTET_STRING) {
        fputs("null", out);
        return;
    }
    int n = MmsValue_getOctetStringSize(v);
    uint8_t *b = MmsValue_getOctetStringBuffer(v);
    fputc('"', out);
    for (int i = 0; i < n; i++)
        fprintf(out, "%02x", b[i]);
    fputc('"', out);
}

void json_value(FILE *out, MmsValue *v, MmsVariableSpecification *spec, int options)
{
    char buf[512];
    if (v == NULL) {
        fputs("null", out);
        return;
    }
    switch (MmsValue_getType(v)) {
    case MMS_STRUCTURE: {
        int n = MmsValue_getArraySize(v);
        int named = spec && MmsVariableSpecification_getSize(spec) == n;
        fputc('{', out);
        for (int i = 0; i < n; i++) {
            MmsVariableSpecification *child = named ? MmsVariableSpecification_getChildSpecificationByIndex(spec, i) : NULL;
            if (i)
                fputc(',', out);
            if (child) {
                json_string(out, MmsVariableSpecification_getName(child));
            } else {
                snprintf(buf, sizeof buf, "_%d", i); /* no type information: positional member names */
                json_string(out, buf);
            }
            fputc(':', out);
            json_value(out, MmsValue_getElement(v, i), child, options);
        }
        fputc('}', out);
        break;
    }
    case MMS_ARRAY: {
        int n = MmsValue_getArraySize(v);
        MmsVariableSpecification *el = spec ? MmsVariableSpecification_getArrayElementSpecification(spec) : NULL;
        fputc('[', out);
        for (int i = 0; i < n; i++) {
            if (i)
                fputc(',', out);
            json_value(out, MmsValue_getElement(v, i), el, options);
        }
        fputc(']', out);
        break;
    }
    case MMS_BOOLEAN:
        fputs(MmsValue_getBoolean(v) ? "true" : "false", out);
        break;
    case MMS_INTEGER:
        fprintf(out, "%" PRId64, MmsValue_toInt64(v));
        break;
    case MMS_UNSIGNED:
        fprintf(out, "%" PRIu32, MmsValue_toUint32(v));
        break;
    case MMS_FLOAT: {
        double d = MmsValue_toDouble(v);
        if (isfinite(d))
            fprintf(out, "%.9g", d);
        else
            fputs("null", out); /* JSON has no NaN/Inf */
        break;
    }
    case MMS_UTC_TIME:
        if (options & JSON_TIME_QUALITY) {
            fputs("{\"ts\":", out);
            json_utc_ms(out, MmsValue_getUtcTimeInMs(v));
            fprintf(out, ",\"tq\":%u}", (unsigned)MmsValue_getUtcTimeQuality(v));
        } else {
            json_utc_ms(out, MmsValue_getUtcTimeInMs(v));
        }
        break;
    default:
        /* Bit strings (quality, double-point positions), strings, octet strings, binary time. */
        MmsValue_printToBuffer(v, buf, sizeof buf);
        json_string(out, buf);
    }
}

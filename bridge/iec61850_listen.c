/*
 * iec61850-listen: receives the reports of one buffered report control block (BRCB) of an IEC 61850 server and
 * prints them as JSON lines on stdout.
 *
 * Copyright (C) 2026 The iec61850-agent authors. Licensed under the GNU General Public License v3 (see LICENSE).
 * Links libiec61850 (MZ Automation GmbH, GPLv3), pinned in third_party/libiec61850.
 *
 * Without -w it only reads (check mode): the RCB, its data set directory and the type of each member, then prints
 * one "check" line and exits with the status the listen mode would start with. With -w it takes the RCB: the ONLY
 * writes it ever makes are to attributes of that one RCB (OptFlds, TrgOps, EntryID, RptEna, GI). Never controls
 * (CO), never settings, never another RCB, never PurgeBuf. It refuses an RCB another client has enabled.
 *
 * Output, one JSON object per line:
 *   {"type":"hello", ...}      RCB and data set as found (both modes)
 *   {"type":"resume", ...}     listen: whether the device accepted the EntryID to resume from (-e)
 *   {"type":"enabled", ...}    listen: RCB taken; reports follow
 *   {"type":"report", ...}     one received report: entry_id, seq_num, time_of_entry, buf_ovfl, values
 *   {"type":"heartbeat", ...}  every -b seconds, after a successful read of the RCB (proves the link is alive)
 *   {"type":"end", ...}        last line, with the reason
 *
 * Exit status: 0 stopped by SIGTERM/SIGINT (RCB released) or check passed; 1 usage or connection error;
 * 2 connection lost or heartbeat read failed; 4 RCB enabled by another client; 5 RCB/model mismatch (not found,
 * not buffered, unexpected ConfRev, data set unreadable); 6 the device refused to enable the RCB;
 * 7 the RCB was disabled from outside while we held it.
 */
#include <inttypes.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "iec61850_client.h"
#include "mms_json.h"

#define EXIT_OK 0
#define EXIT_USAGE 1
#define EXIT_LOST 2
#define EXIT_BUSY 4
#define EXIT_MISMATCH 5
#define EXIT_ENABLE 6
#define EXIT_DISABLED 7

#define MAX_MEMBERS 1024

static volatile sig_atomic_t running = 1;
static pthread_mutex_t out_lock = PTHREAD_MUTEX_INITIALIZER;

typedef struct {
    int n;
    char *ref[MAX_MEMBERS];                     /* LD-relative, e.g. "LD0/XCBR1.Pos[ST]" */
    MmsVariableSpecification *spec[MAX_MEMBERS]; /* points into specs owned by the cache (may be NULL) */
    long reports;
} Listener;

/* Cache of "LN$FC" type specifications per domain, to name the members of report values. */
typedef struct {
    char key[256];
    MmsVariableSpecification *spec;
} SpecEntry;
static SpecEntry spec_cache[256];
static int spec_cache_n;

static void on_signal(int sig)
{
    (void)sig;
    running = 0;
}

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

static void usage(const char *prog)
{
    fprintf(stderr,
            "usage: %s -h <host> -r <LD/LLN0.BR.<name>> [-p <port>] [-t <timeout_ms>] [-c <conf_rev>] [-e <entry_id_hex>]\n"
            "          [-g <gi_seconds>] [-b <heartbeat_seconds>] [-w]\n"
            "  -r  buffered RCB, relative to the IED name (e.g. LD0/LLN0.BR.BRCB_Status)\n"
            "  -c  expected ConfRev; any other value exits with status 5\n"
            "  -e  EntryID (hex) of the last stored report, to resume after it\n"
            "  -g  general interrogation every N seconds while listening (default 3600, 0 = only at start)\n"
            "  -b  heartbeat every N seconds: re-reads the RCB to check the link and that we still hold it (default 30)\n"
            "  -w  take the RCB and listen (writes RCB attributes only); without -w, check and exit\n",
            prog);
}

/* IEC 61850 domain name = IED name + LD instance. Same rule as iec61850-read: with several domains the IED name is
 * their common prefix; with a single domain nothing is stripped. */
static size_t ied_prefix_len(LinkedList domains)
{
    const char *first = NULL;
    size_t len = 0;
    int count = 0;
    for (LinkedList d = LinkedList_getNext(domains); d; d = LinkedList_getNext(d)) {
        const char *name = (const char *)LinkedList_getData(d);
        count++;
        if (!first) {
            first = name;
            len = strlen(name);
            continue;
        }
        size_t i = 0;
        while (i < len && name[i] == first[i])
            i++;
        len = i;
    }
    return count > 1 ? len : 0;
}

/* Type of one data set member "DOMAIN/LN.DO.DA[FC]": the "LN$FC" specification, then the DO/DA path inside it. */
static MmsVariableSpecification *member_spec(MmsConnection mms, const char *fullRef)
{
    char domain[130], ln[66], path[256], fc[4];
    const char *slash = strchr(fullRef, '/');
    const char *bracket = strrchr(fullRef, '[');
    if (!slash || !bracket || bracket - fullRef < 1 || strlen(bracket) < 4)
        return NULL;
    snprintf(domain, sizeof domain, "%.*s", (int)(slash - fullRef), fullRef);
    snprintf(fc, sizeof fc, "%.2s", bracket + 1);
    const char *lnStart = slash + 1;
    const char *dot = memchr(lnStart, '.', (size_t)(bracket - lnStart));
    if (!dot)
        return NULL;
    snprintf(ln, sizeof ln, "%.*s", (int)(dot - lnStart), lnStart);
    snprintf(path, sizeof path, "%.*s", (int)(bracket - dot - 1), dot + 1);
    for (char *p = path; *p; p++)
        if (*p == '.')
            *p = '$';

    char key[256];
    snprintf(key, sizeof key, "%s/%s$%s", domain, ln, fc);
    MmsVariableSpecification *top = NULL;
    for (int i = 0; i < spec_cache_n; i++)
        if (strcmp(spec_cache[i].key, key) == 0)
            top = spec_cache[i].spec;
    if (!top && spec_cache_n < (int)(sizeof spec_cache / sizeof spec_cache[0])) {
        char item[80];
        MmsError err = MMS_ERROR_NONE;
        snprintf(item, sizeof item, "%s$%s", ln, fc);
        top = MmsConnection_getVariableAccessAttributes(mms, &err, domain, item);
        snprintf(spec_cache[spec_cache_n].key, sizeof spec_cache[0].key, "%s", key);
        spec_cache[spec_cache_n++].spec = top;
    }
    if (!top)
        return NULL;
    return path[0] ? MmsVariableSpecification_getNamedVariableRecursive(top, path) : top;
}

static void print_reasons(FILE *out, int r)
{
    static const struct {
        int bit;
        const char *name;
    } names[] = {{IEC61850_REASON_DATA_CHANGE, "dchg"}, {IEC61850_REASON_QUALITY_CHANGE, "qchg"},
                 {IEC61850_REASON_DATA_UPDATE, "dupd"}, {IEC61850_REASON_INTEGRITY, "integrity"},
                 {IEC61850_REASON_GI, "gi"}, {IEC61850_REASON_UNKNOWN, "unknown"}};
    fputc('[', out);
    int first = 1;
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) {
        if (r & names[i].bit) {
            if (!first)
                fputc(',', out);
            first = 0;
            json_string(out, names[i].name);
        }
    }
    fputc(']', out);
}

/* Runs in the connection thread of libiec61850. */
static void on_report(void *param, ClientReport report)
{
    Listener *L = (Listener *)param;
    uint64_t received = now_ms();
    pthread_mutex_lock(&out_lock);
    L->reports++;
    printf("{\"type\":\"report\",\"received_at\":");
    json_utc_ms(stdout, received);
    printf(",\"entry_id\":");
    json_hex(stdout, ClientReport_getEntryId(report));
    if (ClientReport_hasSeqNum(report))
        printf(",\"seq_num\":%" PRIu16, ClientReport_getSeqNum(report));
    if (ClientReport_hasSubSeqNum(report))
        printf(",\"sub_seq_num\":%" PRIu16 ",\"more_segments\":%s", ClientReport_getSubSeqNum(report),
               ClientReport_getMoreSeqmentsFollow(report) ? "true" : "false");
    if (ClientReport_hasTimestamp(report)) {
        printf(",\"time_of_entry\":");
        json_utc_ms(stdout, ClientReport_getTimestamp(report));
    }
    if (ClientReport_hasConfRev(report))
        printf(",\"conf_rev\":%" PRIu32, ClientReport_getConfRev(report));
    printf(",\"buf_ovfl\":%s", ClientReport_hasBufOvfl(report) && ClientReport_getBufOvfl(report) ? "true" : "false");
    printf(",\"values\":[");
    MmsValue *values = ClientReport_getDataSetValues(report);
    int first = 1;
    for (int i = 0; i < L->n; i++) {
        int reason = ClientReport_getReasonForInclusion(report, i);
        MmsValue *v = values ? MmsValue_getElement(values, i) : NULL;
        /* libiec61850 keeps the last value of every member in the data set values, so a member is part of this
         * report only if its reason says so. Without reasons in the report (the device ignored OptFlds), fall back
         * to every member that has a value, with an empty reason list. */
        if (v == NULL || (ClientReport_hasReasonForInclusion(report) && reason == IEC61850_REASON_NOT_INCLUDED))
            continue;
        if (!first)
            putchar(',');
        first = 0;
        printf("{\"i\":%d,\"ref\":", i);
        json_string(stdout, L->ref[i]);
        printf(",\"reason\":");
        print_reasons(stdout, reason);
        printf(",\"value\":");
        json_value(stdout, v, L->spec[i], JSON_TIME_QUALITY);
        putchar('}');
    }
    printf("]}\n");
    fflush(stdout);
    pthread_mutex_unlock(&out_lock);
}

static void emit_end(const char *reason, long reports, int status)
{
    pthread_mutex_lock(&out_lock);
    printf("{\"type\":\"end\",\"reason\":");
    json_string(stdout, reason);
    printf(",\"reports\":%ld,\"exit\":%d}\n", reports, status);
    fflush(stdout);
    pthread_mutex_unlock(&out_lock);
}

int main(int argc, char **argv)
{
    const char *host = NULL, *rcbArg = NULL, *entryHex = NULL;
    int port = 102, timeout_ms = 10000, gi_s = 3600, hb_s = 30, take = 0, opt;
    long expectConfRev = -1;

    while ((opt = getopt(argc, argv, "h:p:t:r:c:e:g:b:w")) != -1) {
        switch (opt) {
        case 'h': host = optarg; break;
        case 'p': port = atoi(optarg); break;
        case 't': timeout_ms = atoi(optarg); break;
        case 'r': rcbArg = optarg; break;
        case 'c': expectConfRev = atol(optarg); break;
        case 'e': entryHex = optarg; break;
        case 'g': gi_s = atoi(optarg); break;
        case 'b': hb_s = atoi(optarg); break;
        case 'w': take = 1; break;
        default: usage(argv[0]); return EXIT_USAGE;
        }
    }
    if (!host || !rcbArg || port <= 0 || timeout_ms <= 0 || gi_s < 0 || hb_s <= 0 || !strstr(rcbArg, ".BR.")) {
        usage(argv[0]);
        return EXIT_USAGE;
    }
    uint8_t entryBuf[64];
    int entryLen = 0;
    if (entryHex) {
        size_t n = strlen(entryHex);
        if (n == 0 || n % 2 || n / 2 > sizeof entryBuf) {
            fprintf(stderr, "iec61850-listen: bad -e %s\n", entryHex);
            return EXIT_USAGE;
        }
        for (size_t i = 0; i < n; i += 2) {
            unsigned int b;
            if (sscanf(entryHex + i, "%2x", &b) != 1) {
                fprintf(stderr, "iec61850-listen: bad -e %s\n", entryHex);
                return EXIT_USAGE;
            }
            entryBuf[entryLen++] = (uint8_t)b;
        }
    }

    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_signal;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);

    IedClientError err = IED_ERROR_OK;
    IedConnection con = IedConnection_create();
    IedConnection_setConnectTimeout(con, (uint32_t)timeout_ms);
    IedConnection_setRequestTimeout(con, (uint32_t)timeout_ms);
    IedConnection_connect(con, &err, host, port);
    if (err != IED_ERROR_OK) {
        fprintf(stderr, "iec61850-listen: connect to %s:%d failed (error %d)\n", host, port, (int)err);
        emit_end("connect_failed", 0, EXIT_USAGE);
        IedConnection_destroy(con);
        return EXIT_USAGE;
    }
    MmsConnection mms = IedConnection_getMmsConnection(con);

    MmsError merr = MMS_ERROR_NONE;
    LinkedList domains = MmsConnection_getDomainNames(mms, &merr);
    if (!domains) {
        fprintf(stderr, "iec61850-listen: could not list domains (MMS error %d)\n", (int)merr);
        emit_end("connect_failed", 0, EXIT_USAGE);
        IedConnection_destroy(con);
        return EXIT_USAGE;
    }
    size_t prefix = ied_prefix_len(domains);
    char ied[128] = "";
    if (LinkedList_getNext(domains))
        snprintf(ied, sizeof ied, "%.*s", (int)prefix, (const char *)LinkedList_getData(LinkedList_getNext(domains)));
    LinkedList_destroy(domains);

    char rcbRef[256];
    snprintf(rcbRef, sizeof rcbRef, "%s%s", ied, rcbArg);
    ClientReportControlBlock rcb = IedConnection_getRCBValues(con, &err, rcbRef, NULL);
    if (err != IED_ERROR_OK || rcb == NULL) {
        fprintf(stderr, "iec61850-listen: RCB %s not readable (error %d)\n", rcbRef, (int)err);
        emit_end("rcb_not_found", 0, EXIT_MISMATCH);
        IedConnection_destroy(con);
        return EXIT_MISMATCH;
    }

    Listener L;
    memset(&L, 0, sizeof L);
    const char *dsRef = ClientReportControlBlock_getDataSetReference(rcb);
    const char *rptId = ClientReportControlBlock_getRptId(rcb);
    int buffered = ClientReportControlBlock_isBuffered(rcb);
    int enabled = ClientReportControlBlock_getRptEna(rcb);
    uint32_t confRev = ClientReportControlBlock_getConfRev(rcb);
    LinkedList members = dsRef ? IedConnection_getDataSetDirectory(con, &err, dsRef, NULL) : NULL;
    int dsOk = members != NULL && err == IED_ERROR_OK;
    for (LinkedList m = members ? LinkedList_getNext(members) : NULL; m && L.n < MAX_MEMBERS; m = LinkedList_getNext(m)) {
        const char *full = (const char *)LinkedList_getData(m);
        L.ref[L.n] = strdup(strlen(full) > prefix ? full + prefix : full);
        /* Like iec61850-read, nothing under CO (controls) is requested, not even its type: such members (some devices
         * put them in data sets) are printed with positional names. */
        L.spec[L.n] = strstr(full, "[CO]") ? NULL : member_spec(mms, full);
        L.n++;
    }

    printf("{\"type\":\"hello\",\"host\":");
    json_string(stdout, host);
    printf(",\"port\":%d,\"ied\":", port);
    json_string(stdout, ied);
    printf(",\"rcb\":");
    json_string(stdout, rcbArg);
    printf(",\"rpt_id\":");
    json_string(stdout, rptId);
    printf(",\"buffered\":%s,\"rpt_ena\":%s,\"conf_rev\":%" PRIu32 ",\"entry_id\":", buffered ? "true" : "false",
           enabled ? "true" : "false", confRev);
    json_hex(stdout, ClientReportControlBlock_getEntryId(rcb));
    printf(",\"opt_flds\":%d,\"trg_ops\":%d,\"buf_tm\":%" PRIu32 ",\"intg_pd\":%" PRIu32 ",\"dataset\":",
           ClientReportControlBlock_getOptFlds(rcb), ClientReportControlBlock_getTrgOps(rcb),
           ClientReportControlBlock_getBufTm(rcb), ClientReportControlBlock_getIntgPd(rcb));
    json_string(stdout, dsRef && strlen(dsRef) > prefix ? dsRef + prefix : dsRef);
    printf(",\"members\":[");
    for (int i = 0; i < L.n; i++) {
        if (i)
            putchar(',');
        printf("{\"ref\":");
        json_string(stdout, L.ref[i]);
        printf(",\"typed\":%s}", L.spec[i] ? "true" : "false");
    }
    printf("]}\n");
    fflush(stdout);

    int status = EXIT_OK;
    const char *why = take ? "stopped" : "check_ok";
    if (!buffered) {
        status = EXIT_MISMATCH, why = "not_buffered";
    } else if (expectConfRev >= 0 && (long)confRev != expectConfRev) {
        status = EXIT_MISMATCH, why = "conf_rev_mismatch";
    } else if (!dsOk || L.n == 0) {
        status = EXIT_MISMATCH, why = "dataset_unreadable";
    } else if (enabled) {
        status = EXIT_BUSY, why = "rcb_in_use";
    }
    if (status != EXIT_OK || !take) {
        emit_end(why, 0, status);
        goto done;
    }

    /* From here on we write, and only to this RCB. Each step is a separate request, so a device that refuses a
     * multi-variable write still works and an EntryID it no longer knows does not block the rest. */
    IedConnection_installReportHandler(con, rcbRef, rptId, on_report, &L);

    ClientReportControlBlock_setOptFlds(rcb, RPT_OPT_SEQ_NUM | RPT_OPT_TIME_STAMP | RPT_OPT_REASON_FOR_INCLUSION |
                                                 RPT_OPT_DATA_SET | RPT_OPT_DATA_REFERENCE | RPT_OPT_BUFFER_OVERFLOW |
                                                 RPT_OPT_ENTRY_ID | RPT_OPT_CONF_REV);
    ClientReportControlBlock_setTrgOps(rcb, TRG_OPT_DATA_CHANGED | TRG_OPT_QUALITY_CHANGED | TRG_OPT_GI);
    IedConnection_setRCBValues(con, &err, rcb, RCB_ELEMENT_OPT_FLDS | RCB_ELEMENT_TRG_OPS, false);
    if (err != IED_ERROR_OK)
        fprintf(stderr, "iec61850-listen: OptFlds/TrgOps not accepted (error %d); keeping the device's\n", (int)err);

    if (entryLen > 0) {
        /* Devices that number entries with a counter (e.g. 0x0614) start over after a restart: once the new counter
         * passes our stored EntryID, the device would accept it and resume from the wrong entry. If our EntryID is
         * ahead of the device's newest one, the device has restarted (or does not use a counter): do not resume. */
        MmsValue *cur = ClientReportControlBlock_getEntryId(rcb);
        int ahead = 0;
        if (cur && MmsValue_getType(cur) == MMS_OCTET_STRING && MmsValue_getOctetStringSize(cur) == entryLen)
            ahead = memcmp(entryBuf, MmsValue_getOctetStringBuffer(cur), (size_t)entryLen) > 0;
        if (ahead) {
            err = IED_ERROR_UNKNOWN;
            fprintf(stderr, "iec61850-listen: stored EntryID %s is ahead of the device's newest entry; not resuming\n", entryHex);
        } else {
            MmsValue *eid = MmsValue_newOctetString(entryLen, entryLen);
            MmsValue_setOctetString(eid, entryBuf, entryLen);
            ClientReportControlBlock_setEntryId(rcb, eid);
            MmsValue_delete(eid);
            IedConnection_setRCBValues(con, &err, rcb, RCB_ELEMENT_ENTRY_ID, false);
        }
        printf("{\"type\":\"resume\",\"entry_id\":\"%s\",\"accepted\":%s,\"error\":%d,\"reason\":\"%s\"}\n", entryHex,
               err == IED_ERROR_OK ? "true" : "false", (int)err,
               ahead ? "entry_id_ahead_of_device" : err == IED_ERROR_OK ? "ok" : "refused_by_device");
        fflush(stdout);
    }

    ClientReportControlBlock_setRptEna(rcb, true);
    IedConnection_setRCBValues(con, &err, rcb, RCB_ELEMENT_RPT_ENA, false);
    if (err != IED_ERROR_OK) {
        fprintf(stderr, "iec61850-listen: enabling %s refused (error %d)\n", rcbRef, (int)err);
        status = EXIT_ENABLE, why = "enable_refused";
        emit_end(why, L.reports, status);
        goto done;
    }
    /* What the device really applied: some keep their own OptFlds/TrgOps whatever the client writes. Without EntryID
     * in the reports a session cannot resume, so the agent must know. */
    int effOpt = -1, effTrg = -1;
    ClientReportControlBlock eff = IedConnection_getRCBValues(con, &err, rcbRef, NULL);
    if (eff && err == IED_ERROR_OK) {
        effOpt = ClientReportControlBlock_getOptFlds(eff);
        effTrg = ClientReportControlBlock_getTrgOps(eff);
    }
    if (eff)
        ClientReportControlBlock_destroy(eff);
    pthread_mutex_lock(&out_lock);
    printf("{\"type\":\"enabled\",\"at\":");
    json_utc_ms(stdout, now_ms());
    printf(",\"opt_flds\":%d,\"trg_ops\":%d,\"entry_id_in_reports\":%s}\n", effOpt, effTrg,
           effOpt >= 0 && (effOpt & RPT_OPT_ENTRY_ID) ? "true" : "false");
    fflush(stdout);
    pthread_mutex_unlock(&out_lock);

    ClientReportControlBlock_setGI(rcb, true);
    IedConnection_setRCBValues(con, &err, rcb, RCB_ELEMENT_GI, false);
    if (err != IED_ERROR_OK)
        fprintf(stderr, "iec61850-listen: general interrogation refused (error %d)\n", (int)err);

    time_t lastHb = time(NULL), lastGi = time(NULL);
    while (running) {
        struct timespec pause = {0, 100 * 1000000L};
        nanosleep(&pause, NULL);
        if (IedConnection_getState(con) != IED_STATE_CONNECTED) {
            status = EXIT_LOST, why = "connection_lost";
            break;
        }
        time_t now = time(NULL);
        if (now - lastHb >= hb_s) {
            lastHb = now;
            /* A real request: detects a dead link that TCP alone would not, and that we still hold the RCB. */
            ClientReportControlBlock probe = IedConnection_getRCBValues(con, &err, rcbRef, NULL);
            if (err != IED_ERROR_OK || probe == NULL) {
                status = EXIT_LOST, why = "heartbeat_failed";
                if (probe)
                    ClientReportControlBlock_destroy(probe);
                break;
            }
            int stillEnabled = ClientReportControlBlock_getRptEna(probe);
            ClientReportControlBlock_destroy(probe);
            if (!stillEnabled) {
                status = EXIT_DISABLED, why = "rcb_disabled_externally";
                break;
            }
            pthread_mutex_lock(&out_lock);
            printf("{\"type\":\"heartbeat\",\"at\":");
            json_utc_ms(stdout, now_ms());
            printf(",\"reports\":%ld}\n", L.reports);
            fflush(stdout);
            pthread_mutex_unlock(&out_lock);
        }
        if (gi_s > 0 && now - lastGi >= gi_s) {
            lastGi = now;
            ClientReportControlBlock_setGI(rcb, true);
            IedConnection_setRCBValues(con, &err, rcb, RCB_ELEMENT_GI, false);
            if (err != IED_ERROR_OK)
                fprintf(stderr, "iec61850-listen: periodic general interrogation refused (error %d)\n", (int)err);
        }
    }

    if (status == EXIT_OK || status == EXIT_DISABLED) {
        /* Release the RCB when we stop on purpose; the device keeps buffering for the next session. */
        if (IedConnection_getState(con) == IED_STATE_CONNECTED && status == EXIT_OK) {
            ClientReportControlBlock_setRptEna(rcb, false);
            IedConnection_setRCBValues(con, &err, rcb, RCB_ELEMENT_RPT_ENA, false);
        }
    }
    emit_end(why, L.reports, status);

done:
    if (members)
        LinkedList_destroy(members);
    IedConnection_close(con);
    ClientReportControlBlock_destroy(rcb);
    for (int i = 0; i < spec_cache_n; i++)
        if (spec_cache[i].spec)
            MmsVariableSpecification_destroy(spec_cache[i].spec);
    for (int i = 0; i < L.n; i++)
        free(L.ref[i]);
    IedConnection_destroy(con);
    return status;
}

/*
 * iec61850-sim: a small IEC 61850 server for tests. Its model mimics the parts of a recloser that iec61850-listen
 * uses: two logical devices (so the IED name prefix is stripped as on a real device), a breaker position, protection
 * start/operate, auto-reclose, a single-point status and a buffered RCB per logical device. Like the NOJA, the
 * Status data set also lists a control (CO) member and one member twice.
 *
 * Copyright (C) 2026 The iec61850-agent authors. Licensed under the GNU General Public License v3 (see LICENSE).
 * Links libiec61850 (MZ Automation GmbH, GPLv3).
 *
 * usage: iec61850-sim -p <port> [-c <conf_rev>] [-s <report_buffer_bytes>] [-t <buf_tm_ms>]
 *
 * Commands on stdin, one per line; each answers "ok" (or "error ...") on stdout:
 *   pos open|closed|inter|bad      XCBR1.Pos
 *   str 0|1                        PTRC1.Str.general (protection start)
 *   op 0|1                         PTRC1.Op.general (protection operate)
 *   rrec 0|1                       RREC1.Op.general (reclose)
 *   ind 0|1                        GGIO1.Ind1.stVal (member without its own time stamp in the data set)
 *   gpop 0|1                       GPLD PTOC1.Op.general (second logical device)
 *   qual good|invalid              quality of PTRC1.Str
 *   pulses N                       N start/stop pairs of PTRC1.Str, back to back (bursts, buffer overflow)
 *   sleep MS
 *   quit
 * After start it prints "ready <port>".
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "hal_thread.h"
#include "hal_time.h"
#include "iec61850_dynamic_model.h"
#include "iec61850_server.h"

static IedServer server;
static IedModel *model;

static DataAttribute *attr(const char *ref)
{
    DataAttribute *a = (DataAttribute *)IedModel_getModelNodeByObjectReference(model, ref);
    if (!a) {
        fprintf(stderr, "iec61850-sim: no attribute %s\n", ref);
        exit(1);
    }
    return a;
}

static void set_bool(const char *val_ref, const char *t_ref, int v)
{
    IedServer_lockDataModel(server);
    IedServer_updateUTCTimeAttributeValue(server, attr(t_ref), Hal_getTimeInMs());
    IedServer_updateBooleanAttributeValue(server, attr(val_ref), v != 0);
    IedServer_unlockDataModel(server);
}

int main(int argc, char **argv)
{
    int port = 10102, opt;
    unsigned confRev = 1, bufTm = 50;
    int bufSize = 65536;
    while ((opt = getopt(argc, argv, "p:c:s:t:")) != -1) {
        switch (opt) {
        case 'p': port = atoi(optarg); break;
        case 'c': confRev = (unsigned)atoi(optarg); break;
        case 's': bufSize = atoi(optarg); break;
        case 't': bufTm = (unsigned)atoi(optarg); break;
        default: fprintf(stderr, "usage: %s -p port [-c conf_rev] [-s buffer_bytes] [-t buf_tm_ms]\n", argv[0]); return 1;
        }
    }

    model = IedModel_create("SIMIED");
    uint8_t opts = RPT_OPT_SEQ_NUM | RPT_OPT_TIME_STAMP | RPT_OPT_REASON_FOR_INCLUSION | RPT_OPT_DATA_SET |
                   RPT_OPT_DATA_REFERENCE | RPT_OPT_BUFFER_OVERFLOW | RPT_OPT_ENTRY_ID | RPT_OPT_CONF_REV;
    uint8_t trg = TRG_OPT_DATA_CHANGED | TRG_OPT_QUALITY_CHANGED | TRG_OPT_GI;

    LogicalDevice *ld0 = LogicalDevice_create("LD0", model);
    LogicalNode *lln0 = LogicalNode_create("LLN0", ld0);
    CDC_ENS_create("Mod", (ModelNode *)lln0, 0);
    LogicalNode *xcbr = LogicalNode_create("XCBR1", ld0);
    CDC_DPS_create("Pos", (ModelNode *)xcbr, 0);
    LogicalNode *ptrc = LogicalNode_create("PTRC1", ld0);
    CDC_ACD_create("Str", (ModelNode *)ptrc, 0);
    CDC_ACT_create("Op", (ModelNode *)ptrc, 0);
    LogicalNode *rrec = LogicalNode_create("RREC1", ld0);
    CDC_ACT_create("Op", (ModelNode *)rrec, 0);
    LogicalNode *cswi = LogicalNode_create("CSWI1", ld0);
    CDC_DPC_create("Pos", (ModelNode *)cswi, 0, CDC_CTL_MODEL_DIRECT_NORMAL);
    LogicalNode *ggio = LogicalNode_create("GGIO1", ld0);
    CDC_SPS_create("Ind1", (ModelNode *)ggio, 0);
    DataSet *ds = DataSet_create("Status", lln0);
    DataSetEntry_create(ds, "XCBR1$ST$Pos", -1, NULL);
    DataSetEntry_create(ds, "PTRC1$ST$Str", -1, NULL);
    DataSetEntry_create(ds, "PTRC1$ST$Op", -1, NULL);
    DataSetEntry_create(ds, "RREC1$ST$Op", -1, NULL);
    DataSetEntry_create(ds, "GGIO1$ST$Ind1$stVal", -1, NULL);
    /* Like the NOJA data sets: a control (CO) member and a member listed twice. */
    DataSetEntry_create(ds, "CSWI1$CO$Pos", -1, NULL);
    DataSetEntry_create(ds, "PTRC1$ST$Str", -1, NULL);
    ReportControlBlock_create("BRCB_Status", lln0, "RP_Status", true, "Status", confRev, trg, opts, bufTm, 0);
    ReportControlBlock_create("URCB_Status", lln0, "RP_StatusU", false, "Status", confRev, trg, opts, bufTm, 0);

    LogicalDevice *gpld = LogicalDevice_create("GPLD", model);
    LogicalNode *gpln0 = LogicalNode_create("LLN0", gpld);
    CDC_ENS_create("Mod", (ModelNode *)gpln0, 0);
    LogicalNode *ptoc = LogicalNode_create("PTOC1", gpld);
    CDC_ACT_create("Op", (ModelNode *)ptoc, 0);
    DataSet *gds = DataSet_create("GP_Prot", gpln0);
    DataSetEntry_create(gds, "PTOC1$ST$Op", -1, NULL);
    ReportControlBlock_create("BRCB_GPProt", gpln0, "RP_GPProt", true, "GP_Prot", confRev, trg, opts, bufTm, 0);

    IedServerConfig cfg = IedServerConfig_create();
    IedServerConfig_setReportBufferSize(cfg, bufSize);
    server = IedServer_createWithConfig(model, NULL, cfg);
    IedServerConfig_destroy(cfg);

    /* Initial state: breaker closed, nothing active, good quality, valid time stamps. */
    IedServer_lockDataModel(server);
    uint64_t now = Hal_getTimeInMs();
    IedServer_updateDbposValue(server, attr("SIMIEDLD0/XCBR1.Pos.stVal"), DBPOS_ON);
    IedServer_updateUTCTimeAttributeValue(server, attr("SIMIEDLD0/XCBR1.Pos.t"), now);
    IedServer_updateUTCTimeAttributeValue(server, attr("SIMIEDLD0/PTRC1.Str.t"), now);
    IedServer_updateUTCTimeAttributeValue(server, attr("SIMIEDLD0/PTRC1.Op.t"), now);
    IedServer_updateUTCTimeAttributeValue(server, attr("SIMIEDLD0/RREC1.Op.t"), now);
    IedServer_updateUTCTimeAttributeValue(server, attr("SIMIEDLD0/GGIO1.Ind1.t"), now);
    IedServer_updateUTCTimeAttributeValue(server, attr("SIMIEDGPLD/PTOC1.Op.t"), now);
    IedServer_unlockDataModel(server);

    IedServer_start(server, port);
    if (!IedServer_isRunning(server)) {
        fprintf(stderr, "iec61850-sim: cannot listen on port %d\n", port);
        return 1;
    }
    printf("ready %d\n", port);
    fflush(stdout);

    char line[256];
    while (fgets(line, sizeof line, stdin)) {
        char cmd[32] = "", arg[64] = "";
        if (sscanf(line, "%31s %63s", cmd, arg) < 1)
            continue;
        int v = atoi(arg);
        if (strcmp(cmd, "pos") == 0) {
            Dbpos p = strcmp(arg, "open") == 0 ? DBPOS_OFF : strcmp(arg, "closed") == 0 ? DBPOS_ON
                      : strcmp(arg, "inter") == 0 ? DBPOS_INTERMEDIATE_STATE : DBPOS_BAD_STATE;
            IedServer_lockDataModel(server);
            IedServer_updateUTCTimeAttributeValue(server, attr("SIMIEDLD0/XCBR1.Pos.t"), Hal_getTimeInMs());
            IedServer_updateDbposValue(server, attr("SIMIEDLD0/XCBR1.Pos.stVal"), p);
            IedServer_unlockDataModel(server);
        } else if (strcmp(cmd, "str") == 0) {
            set_bool("SIMIEDLD0/PTRC1.Str.general", "SIMIEDLD0/PTRC1.Str.t", v);
        } else if (strcmp(cmd, "op") == 0) {
            set_bool("SIMIEDLD0/PTRC1.Op.general", "SIMIEDLD0/PTRC1.Op.t", v);
        } else if (strcmp(cmd, "rrec") == 0) {
            set_bool("SIMIEDLD0/RREC1.Op.general", "SIMIEDLD0/RREC1.Op.t", v);
        } else if (strcmp(cmd, "ind") == 0) {
            set_bool("SIMIEDLD0/GGIO1.Ind1.stVal", "SIMIEDLD0/GGIO1.Ind1.t", v);
        } else if (strcmp(cmd, "gpop") == 0) {
            set_bool("SIMIEDGPLD/PTOC1.Op.general", "SIMIEDGPLD/PTOC1.Op.t", v);
        } else if (strcmp(cmd, "qual") == 0) {
            IedServer_lockDataModel(server);
            IedServer_updateQuality(server, attr("SIMIEDLD0/PTRC1.Str.q"),
                                    strcmp(arg, "invalid") == 0 ? QUALITY_VALIDITY_INVALID : QUALITY_VALIDITY_GOOD);
            IedServer_unlockDataModel(server);
        } else if (strcmp(cmd, "pulses") == 0) {
            for (int i = 0; i < v; i++) {
                set_bool("SIMIEDLD0/PTRC1.Str.general", "SIMIEDLD0/PTRC1.Str.t", 1);
                set_bool("SIMIEDLD0/PTRC1.Str.general", "SIMIEDLD0/PTRC1.Str.t", 0);
            }
        } else if (strcmp(cmd, "sleep") == 0) {
            Thread_sleep(v);
        } else if (strcmp(cmd, "quit") == 0) {
            break;
        } else {
            printf("error unknown command %s\n", cmd);
            fflush(stdout);
            continue;
        }
        printf("ok\n");
        fflush(stdout);
    }

    IedServer_stop(server);
    IedServer_destroy(server);
    IedModel_destroy(model);
    return 0;
}

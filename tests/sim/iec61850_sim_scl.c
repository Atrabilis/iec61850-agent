/*
 * iec61850-sim-scl: an IEC 61850 server built from a real device's model (an SCL/CID file converted with libiec61850's
 * genconfig.jar), to rehearse model changes and client behaviour without touching the device.
 *
 * Copyright (C) 2026 The iec61850-agent authors. Licensed under the GNU General Public License v3 (see LICENSE).
 * Links libiec61850 (MZ Automation GmbH, GPLv3).
 *
 * usage: iec61850-sim-scl -m <model.cfg> [-p <port>] [-s <report_buffer_bytes>]
 *   java -jar third_party/libiec61850/tools/model_generator/genconfig.jar device.cid model.cfg -ied <name> -ap <ap>
 *
 * Commands on stdin, one per line; each answers "ok" or "error ...":
 *   bool <attribute reference> 0|1   set a boolean attribute (e.g. RC_Prueba_1GPLD/PTRC1.Str.phsA) and the t of its
 *                                    data object, as a device does on a change
 *   quit
 * After start it prints "ready <port>".
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "hal_time.h"
#include "iec61850_server.h"
#include "iec61850_config_file_parser.h"

int main(int argc, char **argv)
{
    const char *cfgPath = NULL;
    int port = 10102, bufSize = 65536, opt;
    while ((opt = getopt(argc, argv, "m:p:s:")) != -1) {
        switch (opt) {
        case 'm': cfgPath = optarg; break;
        case 'p': port = atoi(optarg); break;
        case 's': bufSize = atoi(optarg); break;
        default: fprintf(stderr, "usage: %s -m model.cfg [-p port] [-s buffer_bytes]\n", argv[0]); return 1;
        }
    }
    if (!cfgPath) {
        fprintf(stderr, "usage: %s -m model.cfg [-p port] [-s buffer_bytes]\n", argv[0]);
        return 1;
    }
    IedModel *model = ConfigFileParser_createModelFromConfigFileEx(cfgPath);
    if (!model) {
        fprintf(stderr, "iec61850-sim-scl: cannot load %s\n", cfgPath);
        return 1;
    }
    IedServerConfig cfg = IedServerConfig_create();
    IedServerConfig_setReportBufferSize(cfg, bufSize);
    IedServer server = IedServer_createWithConfig(model, NULL, cfg);
    IedServerConfig_destroy(cfg);
    IedServer_start(server, port);
    if (!IedServer_isRunning(server)) {
        fprintf(stderr, "iec61850-sim-scl: cannot listen on port %d\n", port);
        return 1;
    }
    printf("ready %d\n", port);
    fflush(stdout);

    char line[512];
    while (fgets(line, sizeof line, stdin)) {
        char cmd[16] = "", ref[256] = "";
        int v = 0;
        if (sscanf(line, "%15s %255s %d", cmd, ref, &v) < 1)
            continue;
        if (strcmp(cmd, "quit") == 0)
            break;
        if (strcmp(cmd, "bool") != 0) {
            printf("error unknown command %s\n", cmd);
            fflush(stdout);
            continue;
        }
        DataAttribute *da = (DataAttribute *)IedModel_getModelNodeByObjectReference(model, ref);
        /* The data object's time stamp: replace the last ".<attribute>" with ".t". */
        char tref[300];
        snprintf(tref, sizeof tref, "%s", ref);
        char *dot = strrchr(tref, '.');
        DataAttribute *t = NULL;
        if (dot) {
            strcpy(dot, ".t");
            t = (DataAttribute *)IedModel_getModelNodeByObjectReference(model, tref);
        }
        if (!da) {
            printf("error no attribute %s\n", ref);
            fflush(stdout);
            continue;
        }
        IedServer_lockDataModel(server);
        if (t)
            IedServer_updateUTCTimeAttributeValue(server, t, Hal_getTimeInMs());
        IedServer_updateBooleanAttributeValue(server, da, v != 0);
        IedServer_unlockDataModel(server);
        printf("ok\n");
        fflush(stdout);
    }
    IedServer_stop(server);
    IedServer_destroy(server);
    IedModel_destroy(model);
    return 0;
}

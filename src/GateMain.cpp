#include "gate_compat.h"
#include "gate_db_interface.h"
#include "gateVersion.h"
#include <iocsh.h>
#include <epicsExit.h>
#include <epicsThread.h>
#include <epicsStdio.h>
#include <epicsVersion.h>
#include <iostream>
#include <cstdio>
#include <cstdlib>
#ifndef _WIN32
#  include <signal.h>
#  include <pthread.h>
#endif

/* iocshFuncDef gained a trailing `usage` string field in Base 7.0 (flagged by its own
 * IOCSHFUNCDEF_HAS_USAGE feature-detection macro); Base 3.15's is one field shorter. */
#ifdef IOCSHFUNCDEF_HAS_USAGE
#  define GATE_IOCSH_FUNCDEF(name, nargs, args, usage) { name, nargs, args, usage }
#else
#  define GATE_IOCSH_FUNCDEF(name, nargs, args, usage) { name, nargs, args }
#endif

extern "C" {
void rsrvIocRegister(void);
static const iocshArg clA0 = { "name", iocshArgString }, clA1 = { "addrlist", iocshArgString }, clA2 = { "autoaddrlist", iocshArgInt }, clA3 = { "serverport", iocshArgInt };
static const iocshArg * const clAs[] = { &clA0, &clA1, &clA2, &clA3 };
static const iocshFuncDef clDef = GATE_IOCSH_FUNCDEF("gateCreateClient", 4, clAs,
    "Create an upstream CA client (serverport 0: default)");
static void clCall(const iocshArgBuf *a) { gate_create_client_cmd(a[0].sval, a[1].sval, a[2].ival, a[3].ival); }

static const iocshArg svA0 = { "name", iocshArgString }, svA1 = { "interfaces", iocshArgString }, svA2 = { "clients", iocshArgString },
                      svA3 = { "addrlist", iocshArgString }, svA4 = { "autoaddrlist", iocshArgInt }, svA5 = { "serverport", iocshArgInt };
static const iocshArg * const svAs[] = { &svA0, &svA1, &svA2, &svA3, &svA4, &svA5 };
static const iocshFuncDef svDef = GATE_IOCSH_FUNCDEF("gateCreateServer", 6, svAs,
    "Create a downstream CA server before gateStart (interfaces/clients: lists; addrlist/autoaddrlist: beacons; serverport 0: from the environment)");
static void svCall(const iocshArgBuf *a) { gate_create_server_cmd(a[0].sval, a[1].sval, a[2].sval, a[3].sval, a[4].ival, a[5].ival); }

static const iocshArg stA0 = { "", iocshArgString };
static const iocshArg * const stAs[] = { &stA0 };
static const iocshFuncDef stDef = GATE_IOCSH_FUNCDEF("gateStart", 0, stAs,
    "Start the CA server on all servers' interfaces");
static void stCall(const iocshArgBuf *) {
    if (gate_start() != 0) return;
    if (rsrv_psrv) {
        if (rsrv_psrv->init) rsrv_psrv->init();
        if (rsrv_psrv->run) rsrv_psrv->run();
    }
    int skipped = gate_report_skipped_interfaces();
    if (skipped)
        errlogPrintf("gateStart: CA server running, but without %d of its interfaces\n", skipped);
    else
        errlogPrintf("gateStart: CA server running\n");
}

static const iocshArg pvA0 = { "server", iocshArgString }, pvA1 = { "pattern", iocshArgString }, pvA2 = { "client", iocshArgString },
                      pvA3 = { "as_group", iocshArgString }, pvA4 = { "asl", iocshArgInt }, pvA5 = { "target", iocshArgString };
static const iocshArg * const pvAs[] = { &pvA0, &pvA1, &pvA2, &pvA3, &pvA4, &pvA5 };
static const iocshFuncDef pvDef = GATE_IOCSH_FUNCDEF("gateAddPV", 6, pvAs,
    "Add an ALLOW/ALIAS route to a server (client \"\": any of the server's; target: PCRE2 $1-style upstream name)");
static void pvCall(const iocshArgBuf *a) { gate_add_pv_cmd(a[0].sval, a[1].sval, a[2].sval, a[3].sval, a[4].ival, a[5].sval); }

static const iocshArg dnA0 = { "server", iocshArgString }, dnA1 = { "pattern", iocshArgString }, dnA2 = { "hosts", iocshArgString };
static const iocshArg * const dnAs[] = { &dnA0, &dnA1, &dnA2 };
static const iocshFuncDef dnDef = GATE_IOCSH_FUNCDEF("gateAddDeny", 3, dnAs,
    "Add a DENY route to a server (hosts: list for DENY FROM; empty: deny for everyone)");
static void dnCall(const iocshArgBuf *a) { gate_add_deny_cmd(a[0].sval, a[1].sval, a[2].sval); }

static const iocshArg plA0 = { "server", iocshArgString }, plA1 = { "filename", iocshArgString };
static const iocshArg * const plAs[] = { &plA0, &plA1 };
static const iocshFuncDef plDef = GATE_IOCSH_FUNCDEF("gateLoadPVList", 2, plAs,
    "Append the routes of a pvlist file to a server");
static void plCall(const iocshArgBuf *a) { gate_load_pvlist_cmd(a[0].sval, a[1].sval); }

static const iocshArg crA0 = { "server", iocshArgString };
static const iocshArg * const crAs[] = { &crA0 };
static const iocshFuncDef crDef = GATE_IOCSH_FUNCDEF("gateClearRoutes", 1, crAs,
    "Remove all routes of a server (it then denies everything)");
static void crCall(const iocshArgBuf *a) { gate_clear_routes_cmd(a[0].sval); }

static const iocshArg rrA0 = { "server", iocshArgString };
static const iocshArg * const rrAs[] = { &rrA0 };
static const iocshFuncDef rrDef = GATE_IOCSH_FUNCDEF("gateRouteReport", 1, rrAs,
    "List the servers (or one) with their interfaces, clients and routes");
static void rrCall(const iocshArgBuf *a) { gate_route_report_cmd(a[0].sval); }

static const iocshArg atA0 = { "server", iocshArgString }, atA1 = { "pv", iocshArgString },
                      atA2 = { "user", iocshArgString }, atA3 = { "peer", iocshArgString },
                      atA4 = { "roles", iocshArgString };
static const iocshArg * const atAs[] = { &atA0, &atA1, &atA2, &atA3, &atA4 };
static const iocshFuncDef atDef = GATE_IOCSH_FUNCDEF("gateAsTest", 5, atAs,
    "Show the route and access a client (user, peer host or address) would get for a PV on a server (roles: ignored, CA has none)");
static void atCall(const iocshArgBuf *a) { gate_as_test_cmd(a[0].sval, a[1].sval, a[2].sval, a[3].sval, a[4].sval); }

static const iocshArg ldA0 = { "filename", iocshArgString };
static const iocshArg * const ldAs[] = { &ldA0 };
static const iocshFuncDef ldDef = GATE_IOCSH_FUNCDEF("gateLoadConfig", 1, ldAs, "Load JSON config");
static void ldCall(const iocshArgBuf *a) { gate_load_config(a[0].sval); }

static const iocshArg laA0 = { "filename", iocshArgString };
static const iocshArg * const laAs[] = { &laA0 };
static const iocshFuncDef laDef = GATE_IOCSH_FUNCDEF("gateLoadAccess", 1, laAs, "Load access security (ACF) file");
static void laCall(const iocshArgBuf *a) { gate_load_access(a[0].sval); }

static const iocshArg siA0 = { "server", iocshArgString }, siA1 = { "prefix", iocshArgString }, siA2 = { "as_group", iocshArgString };
static const iocshArg * const siAs[] = { &siA0, &siA1, &siA2 };
static const iocshFuncDef siDef = GATE_IOCSH_FUNCDEF("gateInitStats", 3, siAs,
    "Create gateway statistics PVs <prefix>vctotal etc. on a server (prefix used verbatim); as_group defaults to DEFAULT");
static void siCall(const iocshArgBuf *a) { gate_init_stats_cmd(a[0].sval, a[1].sval, a[2].sval); }

static const iocshArg ptA0 = { "addr", iocshArgString }, ptA1 = { "config", iocshArgInt }, ptA2 = { "timeout", iocshArgDouble };
static const iocshArg * const ptAs[] = { &ptA0, &ptA1, &ptA2 };
static const iocshFuncDef ptDef = GATE_IOCSH_FUNCDEF("gateLoadPutLogText", 3, ptAs,
    "Configure the traditional-format caPutLog network sink (config: -1 none/0 on-change/1 all/2 all-no-filter)");
static void ptCall(const iocshArgBuf *a) { gate_load_put_log_text_cmd(a[0].sval, a[1].ival, a[2].dval); }

static const iocshArg pjA0 = { "addr", iocshArgString }, pjA1 = { "config", iocshArgInt }, pjA2 = { "timeout", iocshArgDouble };
static const iocshArg * const pjAs[] = { &pjA0, &pjA1, &pjA2 };
static const iocshFuncDef pjDef = GATE_IOCSH_FUNCDEF("gateLoadPutLogJson", 3, pjAs,
    "Configure the JSON-format caPutLog network sink (config: -1 none/0 on-change/1 all/2 all-no-filter)");
static void pjCall(const iocshArgBuf *a) { gate_load_put_log_json_cmd(a[0].sval, a[1].ival, a[2].dval); }

static const iocshArg pfA0 = { "filename", iocshArgString };
static const iocshArg * const pfAs[] = { &pfA0 };
static const iocshFuncDef pfDef = GATE_IOCSH_FUNCDEF("gateLoadPutLogFile", 1, pfAs,
    "Configure a local put-log file (drop-in replacement for the old Gateway's -putlog <file>)");
static void pfCall(const iocshArgBuf *a) { gate_load_put_log_file_cmd(a[0].sval); }

static const iocshArg qlA0 = { "maxElements", iocshArgInt }, qlA1 = { "maxBytes", iocshArgInt }, qlA2 = { "policy", iocshArgString };
static const iocshArg * const qlAs[] = { &qlA0, &qlA1, &qlA2 };
static const iocshFuncDef qlDef = GATE_IOCSH_FUNCDEF("gateSetQueueLimits", 3, qlAs,
    "Bound each downstream client's delivery queue (0 = unlimited; policy: oldest|newest)");
static void qlCall(const iocshArgBuf *a) { gate_set_queue_limits_cmd(a[0].ival, a[1].ival, a[2].sval); }

static const iocshFuncDef vrDef = GATE_IOCSH_FUNCDEF("gateVersion", 0, NULL,
    "Show the versions of the gateway and of the EPICS Base it was built with");
static void vrCall(const iocshArgBuf *) {
    printf("CA Gateway " GATEWAY_VERSION_STRING ", " EPICS_VERSION_STRING "\n");
}

static const iocshArg qrA0 = { "level", iocshArgInt };
static const iocshArg * const qrAs[] = { &qrA0 };
static const iocshFuncDef qrDef = GATE_IOCSH_FUNCDEF("gateQueueReport", 1, qrAs,
    "Report downstream delivery queue totals (level > 0: also per connected client)");
static void qrCall(const iocshArgBuf *a) { gate_queue_report_cmd(a[0].ival); }

static const iocshArg udA0 = { "seconds", iocshArgDouble };
static const iocshArg * const udAs[] = { &udA0 };
static const iocshFuncDef udDef = GATE_IOCSH_FUNCDEF("gateSetUnsubscribeDelay", 1, udAs,
    "Cancel upstream subscriptions after they've been unused for this long (default 30 s)");
static void udCall(const iocshArgBuf *a) { gate_set_unsubscribe_delay_cmd(a[0].dval); }

static const iocshArg dtA0 = { "seconds", iocshArgDouble };
static const iocshArg * const dtAs[] = { &dtA0 };
static const iocshFuncDef dtDef = GATE_IOCSH_FUNCDEF("gateSetDeadTimeout", 1, dtAs,
    "Remove unclaimed upstream channels that haven't connected after this long (default 120 s; 0: never)");
static void dtCall(const iocshArgBuf *a) { gate_set_dead_timeout_cmd(a[0].dval); }

static const iocshArg itA0 = { "seconds", iocshArgDouble };
static const iocshArg * const itAs[] = { &itA0 };
static const iocshFuncDef itDef = GATE_IOCSH_FUNCDEF("gateSetInactiveTimeout", 1, itAs,
    "Remove connected upstream channels no client has used for this long (default 7200 s; 0: never)");
static void itCall(const iocshArgBuf *a) { gate_set_inactive_timeout_cmd(a[0].dval); }

static const iocshArg xtA0 = { "seconds", iocshArgDouble };
static const iocshArg * const xtAs[] = { &xtA0 };
static const iocshFuncDef xtDef = GATE_IOCSH_FUNCDEF("gateSetDisconnectTimeout", 1, xtAs,
    "Remove disconnected upstream channels no client uses after this long (default 7200 s; 0: never)");
static void xtCall(const iocshArgBuf *a) { gate_set_disconnect_timeout_cmd(a[0].dval); }

static const iocshArg riA0 = { "seconds", iocshArgDouble };
static const iocshArg * const riAs[] = { &riA0 };
static const iocshFuncDef riDef = GATE_IOCSH_FUNCDEF("gateSetReconnectInhibit", 1, riAs,
    "Minimum time between beacon anomalies for reconnected upstream channels (default 300 s; 0: none)");
static void riCall(const iocshArgBuf *a) { gate_set_reconnect_inhibit_cmd(a[0].dval); }

static const iocshArg gmA0 = { "server", iocshArgString }, gmA1 = { "mode", iocshArgString },
                      gmA2 = { "holdoff", iocshArgDouble };
static const iocshArg * const gmAs[] = { &gmA0, &gmA1, &gmA2 };
static const iocshFuncDef gmDef = GATE_IOCSH_FUNCDEF("gateSetGetMode", 3, gmAs,
    "How a server answers gets: \"upstream\" (default; at most one per PV and holdoff seconds) or \"cache\"");
static void gmCall(const iocshArgBuf *a) { gate_set_get_mode_cmd(a[0].sval, a[1].sval, a[2].dval); }

#ifdef GATE_FAULT_INJECT
static const iocshArg ifA0 = { "site", iocshArgString }, ifA1 = { "count", iocshArgInt };
static const iocshArg * const ifAs[] = { &ifA0, &ifA1 };
static const iocshFuncDef ifDef = GATE_IOCSH_FUNCDEF("gateInjectFault", 2, ifAs,
    "Test builds: make the next <count> libca requests at <site> fail (-1: all, 0: none)");
static void ifCall(const iocshArgBuf *a) { gate_inject_fault_cmd(a[0].sval, a[1].ival); }
#endif

void gateIocRegister(void) {
    iocshRegister(&gmDef, gmCall);
    iocshRegister(&clDef, clCall);
    iocshRegister(&svDef, svCall);
    iocshRegister(&stDef, stCall);
    iocshRegister(&pvDef, pvCall);
    iocshRegister(&dnDef, dnCall);
    iocshRegister(&plDef, plCall);
    iocshRegister(&crDef, crCall);
    iocshRegister(&rrDef, rrCall);
    iocshRegister(&atDef, atCall);
    iocshRegister(&ldDef, ldCall);
    iocshRegister(&laDef, laCall);
    iocshRegister(&siDef, siCall);
    iocshRegister(&ptDef, ptCall);
    iocshRegister(&pjDef, pjCall);
    iocshRegister(&pfDef, pfCall);
    iocshRegister(&qlDef, qlCall);
    iocshRegister(&qrDef, qrCall);
    iocshRegister(&vrDef, vrCall);
    iocshRegister(&udDef, udCall);
    iocshRegister(&dtDef, dtCall);
    iocshRegister(&itDef, itCall);
    iocshRegister(&xtDef, xtCall);
    iocshRegister(&riDef, riCall);
#ifdef GATE_FAULT_INJECT
    iocshRegister(&ifDef, ifCall);
#endif
}
}

// The orderly exit, from main() once iocsh() returns (exit, or EOF on stdin) and from
// signal_thread(). Never returns from main(): rsrv's server and per-client threads keep running
// until the process ends (rsrv has no shutdown in the supported Base versions), so static
// destructors would race them -- e.g. a downstream client disconnecting during exit tore down
// its event queue (gate_queue_destroy) while g_queues was already destroyed. Stop our own
// background threads (gate_shutdown; the upstream CA contexts stay up for rsrv), run Base's
// epicsAtExit handlers (errlog and logClient flush there), flush stdout and stderr (the put-log
// file is flushed after every record) and leave without running static destructors.
// Not fflush(NULL): it locks every stream, stdin too, and on a signal the main thread may be
// blocked reading stdin -- with Base's own command line library (a Base built without
// readline, or IOCSH_HISTEDIT_DISABLE) in getc(), which holds stdin's lock until a line or EOF
// arrives. Under procServ or gateway-v2 stdin stays open, so the exit hung until the watchdog.
#ifdef GATE_COVERAGE
// A --coverage build (the CI coverage job): gcov writes its counters from an exit handler,
// which std::_Exit() skips, so they are written here.
extern "C" void __gcov_dump(void);
#define GATE_COVERAGE_DUMP() __gcov_dump()
#else
#define GATE_COVERAGE_DUMP() ((void)0)
#endif

static void gate_exit(int status) {
    gate_shutdown();
    epicsExitCallAtExits();
    std::cout.flush();
    std::cerr.flush();
    fflush(stdout);
    fflush(stderr);
    GATE_COVERAGE_DUMP();
    std::_Exit(status);
}

// Called by rsrv's init (on gateStart's thread) when it could set up none of the interfaces, e.g.
// as another gateway uses the port. rsrv can't be started a second time, and Base's
// cantProceed(), used there, would leave a process that serves nothing and whose console is
// dead. So end it, for procServ or systemd to notice (and restart it).
extern "C" void gate_rsrv_failed(void) {
    errlogPrintf("gateStart: can't serve on any interface, exiting\n");
    gate_exit(1);
}

#ifndef _WIN32
// SIGTERM, SIGHUP and SIGINT end the gateway like `exit` does, so that, e.g., the put-log file
// is complete: what a process supervisor sends -- procServ's kill command with --killsig 15,
// systemd, kill(1) -- or a terminal on hangup or ^C. They are blocked in all threads (main()
// blocks them before any thread starts) and taken here with sigwait(), where the exit can run
// normally. If it hangs, the watchdog ends the process anyway.
static sigset_t g_exitSignals;

static void exit_watchdog(void*) {
    epicsThreadSleep(5.0);
    fprintf(stderr, "gateway: orderly exit timed out\n");
    GATE_COVERAGE_DUMP();
    std::_Exit(1);
}

static void signal_thread(void*) {
    int sig = 0;
    while (sigwait(&g_exitSignals, &sig) != 0) {}
    fprintf(stderr, "\ngateway: signal %d, exiting\n", sig);
    epicsThreadCreate("gateExitWatchdog", epicsThreadPriorityHigh,
                      epicsThreadGetStackSize(epicsThreadStackSmall), exit_watchdog, NULL);
    gate_exit(0);
}
#endif

// gateway [startup-script]: like an IOC, runs the script (if given) and then reads commands from
// stdin. So a script starting with "#!/path/to/gateway" (iocsh skips that line as a comment) can
// be run directly, e.g. by procServ. Exiting -- `exit`, EOF on stdin, or a signal above -- ends
// the process, which procServ then restarts.
int main(int argc, char *argv[]) {
#ifndef _WIN32
    sigemptyset(&g_exitSignals);
    sigaddset(&g_exitSignals, SIGTERM);
    sigaddset(&g_exitSignals, SIGHUP);
    sigaddset(&g_exitSignals, SIGINT);
    pthread_sigmask(SIG_BLOCK, &g_exitSignals, NULL); // inherited by every thread created below
    epicsThreadCreate("gateSignals", epicsThreadPriorityHigh,
                      epicsThreadGetStackSize(epicsThreadStackSmall), signal_thread, NULL);
#endif
    gate_init(); rsrvIocRegister(); gateIocRegister();
    // rsrv is only started by gateStart, once the servers (and so its interfaces) are known.
    std::cout << "CA Gateway " GATEWAY_VERSION_STRING ": configure, then gateStart" << std::endl;
    if (argc > 2) {
        std::cerr << "Usage: " << argv[0] << " [startup-script]" << std::endl;
        gate_exit(1);
    }
    if (argc == 2 && iocsh(argv[1]) != 0)
        std::cerr << "gateway: startup script '" << argv[1] << "' failed" << std::endl;
    iocsh(NULL);
    gate_exit(0);
}

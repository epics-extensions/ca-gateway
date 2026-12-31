#include <stdlib.h>
#include <string.h>
#include <stddef.h>
#include <limits.h>
#include "gate_compat.h"
#include "gate_db_interface.h"
/* For rsrvCurrentClient / struct client -- see gate_current_client_addrs() below. This is
 * rsrv's own per-client-thread identity, already set up (unmodified, vendored) by
 * casAttachThreadToClient() in caservertask.c/cast_server.c. */
#include "server.h"
#include "special.h" /* SPC_NOMOD */

struct dbBase dummy_dbbase;
struct dbBase *pdbbase = &dummy_dbbase;
volatile int interruptAccept = 1;
dbServer *rsrv_psrv = NULL;

struct dbChannelGate {
    struct dbChannel chan;
    void* gateHandle;
    const char *name; /* as requested, in full; allocated with the struct */
    /* name without '%', for RECORD_NAME() in camessage.c. Cut if long (a name with a channel
     * filter can be): rsrv's error replies have a buffer of 512 bytes for the whole message. */
    char recordName[256];
};

int dbRegisterServer(dbServer *psrv) {
    rsrv_psrv = psrv;
    return 0;
}

/*
 * rsrv's UDP search-reply handler (search_reply_udp() in camessage.c) calls the real
 * dbChannelTest() directly -- unlike dbNameToAddr/dbChannel_create below, it never goes
 * through a dbAddr/dbChannel at all. The real dbChannelTest() does its own static-database
 * lookup against pdbbase (dbFindRecordPart -> dbPvdFind), which segfaults here since
 * dummy_dbbase has no process-variable directory. Overriding it is required for ANY CA
 * client's normal UDP "who has this PV" search to work at all (returns 0 = found, matching
 * the real function's convention).
 */
static void gate_current_client_addrs(unsigned int *local, unsigned short *localPort, unsigned int *peer);

long dbChannelTest(const char *pname) {
    unsigned int local, peer;
    unsigned short localPort;
    gate_current_client_addrs(&local, &localPort, &peer);
    return gate_channel_exists(pname, local, localPort, peer) ? 0 : -1;
}

/*
 * Fills in a dbAddr for gh's upstream native type/count. Used both for the plain dbAddr
 * dbNameToAddr() returns AND for struct dbChannel's embedded .addr member below --
 * read_reply() in camessage.c (rsrv's real, unmodified monitor/get-reply code) reads
 * dbch->addr.no_elements directly to size the outgoing message buffer; leaving it
 * zero-initialized (as plain calloc would) undersizes that buffer for every real event,
 * corrupting the reply once dbChannel_get_count() (gate_get_count()) writes the real
 * element count into it -- caServerIO's cas_commit_msg() catches the mismatch via
 * assert(size <= ntohs(pMsg->m_postsize)) and aborts the process.
 */
static void gate_fill_addr(struct dbAddr *paddr, void *gh) {
    memset(paddr, 0, sizeof(*paddr));
    int ca_type = gate_native_ca_type(gh);
    if (ca_type < 0) ca_type = DBR_DOUBLE; /* not connected yet: reasonable fallback */
    paddr->no_elements = gate_native_count(gh);
    /* field_type/dbr_field_type feed real, unshimmed Base macros (dbChannelExportType/
     * dbChannelExportCAType, camessage.c) that index Base's own dbDBRnewToDBRold[] table --
     * they need the real, per-version dbFldTypes.h ordering, not gate_dbr_to_dbf()'s portable
     * one (see gate_compat.h's gate_dbf_to_real_dbf() comment). */
    paddr->field_type = (short)gate_dbf_to_real_dbf(gate_dbr_to_dbf(ca_type));
    paddr->field_size = dbr_value_size[ca_type];
    paddr->dbr_field_type = paddr->field_type;
    /* rsrv's rsrvCheckPut() treats SPC_NOMOD as unwritable: no write access for the client,
     * and a put is refused before asTrapWrite (caPutLog) sees it. */
    paddr->special = gate_channel_writable(gh) ? 0 : SPC_NOMOD;
}

/*
 * The request being handled on this thread: `local`:`localPort` is the TCP endpoint of the rsrv
 * interface it came in through, which selects the gateway server (see gate_channel_exists()/
 * gate_create_channel_for_client() in GateLogic.cpp), `peer` the requesting client, for DENY
 * FROM routes. Addresses IPv4 in network byte order, the port in host order; 0 if unknown.
 * rsrv runs every request of a client on a thread attached to that client
 * (casAttachThreadToClient(), caservertask.c): the per-client TCP thread, or the UDP thread of
 * the interface a search arrived on, so rsrvCurrentClient is the right client here.
 * client->iface (a GATEWAY PATCH in the vendored rsrv) is that interface -- for UDP too, where
 * tcpAddr is the TCP endpoint search replies announce. client->addr is the TCP peer, or for
 * UDP the sender of the datagram being processed (cast_server() sets it before camessage()).
 */
static void gate_current_client_addrs(unsigned int *local, unsigned short *localPort, unsigned int *peer) {
    struct client *c;
    *local = *peer = 0;
    *localPort = 0;
    if (!rsrvCurrentClient) return;
    c = (struct client *) epicsThreadPrivateGet(rsrvCurrentClient);
    if (!c) return;
    *peer = c->addr.sin_addr.s_addr;
    if (c->iface) {
        *local = c->iface->tcpAddr.ia.sin_addr.s_addr;
        *localPort = ntohs(c->iface->tcpAddr.ia.sin_port);
    }
}

long dbNameToAddr(const char *pname, struct dbAddr *paddr) {
    unsigned int local, peer;
    unsigned short localPort;
    void* gh;
    gate_current_client_addrs(&local, &localPort, &peer);
    gh = gate_create_channel_for_client(pname, local, localPort, peer);
    if (!gh) return -1;
    gate_wait_channel_ready(gh);
    if (gate_native_ca_type(gh) < 0) { /* not connected: see dbChannel_create() */
        gate_cancel_claim(gh);
        return -1;
    }
    gate_fill_addr(paddr, gh);
    gate_cancel_claim(gh); /* a dbAddr holds no claim (and rsrv doesn't use this) */
    return 0;
}

struct dbChannel * dbChannel_create(const char *name) {
    unsigned int local, peer;
    unsigned short localPort;
    void* gh;
    gate_current_client_addrs(&local, &localPort, &peer);
    gh = gate_create_channel_for_client(name, local, localPort, peer);
    if (!gh) return NULL;
    /* Claim first: claiming is what creates the upstream data subscription that
     * gate_wait_channel_ready() waits for. */
    gate_channel_claim(gh);
    gate_wait_channel_ready(gh);
    /* Still not connected (the wait timed out, or the upstream channel went away after the
     * search): refuse the claim. Its native type and element count are fixed once the client
     * is told, so it would stay a scalar DBR_DOUBLE whatever the PV is; refused, the client
     * searches again, and the search is answered once the upstream channel is connected. */
    if (gate_native_ca_type(gh) < 0) {
        gate_delete_channel(gh);
        return NULL;
    }
    size_t nameSize = strlen(name) + 1;
    struct dbChannelGate *gchan = (struct dbChannelGate *)calloc(1, sizeof(struct dbChannelGate) + nameSize);
    if (!gchan) {
        gate_delete_channel(gh);
        return NULL;
    }
    gchan->gateHandle = gh;
    gchan->name = (const char *)memcpy(gchan + 1, name, nameSize);
    gchan->chan.name = gchan->name;
    {
        size_t i;
        for (i = 0; gchan->name[i] && i < sizeof(gchan->recordName) - 1; i++)
            gchan->recordName[i] = gchan->name[i] == '%' ? '_' : gchan->name[i];
    }
    gate_fill_addr(&gchan->chan.addr, gh);
    gchan->chan.final_no_elements = gchan->chan.addr.no_elements;
    gchan->chan.final_type = gchan->chan.addr.field_type;
    return &gchan->chan;
}

void dbChannelDelete(struct dbChannel *chan) {
    struct dbChannelGate *gchan = (struct dbChannelGate *)((char*)chan - offsetof(struct dbChannelGate, chan));
    gate_delete_channel(gchan->gateHandle);
    free(gchan);
}

void dbChannelShow(dbChannel *chan, int level, unsigned short indent) {}

/*
 * Recovers the gate_create_channel_for_client()-returned handle from a real struct dbChannel*
 * -- used by GateLogic.cpp's asTrapWriteListener (caPutLog integration) to map
 * asTrapWriteMessage::serverSpecific (which rsrv's write_action()/write_notify_action() set to
 * pciu->dbch, i.e. exactly this dbChannelGate's embedded .chan) back to the GateChannel it
 * belongs to. GateLogic.cpp has no visibility into struct dbChannelGate's layout.
 */
void* gate_handle_from_dbchannel(struct dbChannel *chan) {
    struct dbChannelGate *gchan = (struct dbChannelGate *)((char*)chan - offsetof(struct dbChannelGate, chan));
    return gchan->gateHandle;
}

/* For RECORD_NAME() in camessage.c (GATEWAY PATCH): rsrv names the record in error messages. */
const char *gate_dbchannel_record_name(struct dbChannel *chan) {
    struct dbChannelGate *gchan = (struct dbChannelGate *)((char*)chan - offsetof(struct dbChannelGate, chan));
    return gchan->recordName;
}

/* rsrv_gate_disconnect_channels() predicate (under rsrv's locks: takes none of the gateway's). */
int gate_dbchannel_on_upstream(struct dbChannel *chan, void *upstream) {
    void *gh = gate_handle_from_dbchannel(chan);
    return gh && gate_handle_on_upstream(gh, upstream);
}

int dbChannel_get_count(struct dbChannel *chan, int buffer_type, void *pbuffer, long *nRequest, void *pfl) {
    struct dbChannelGate *gchan = (struct dbChannelGate *)((char*)chan - offsetof(struct dbChannelGate, chan));
    return gate_get_count(gchan->gateHandle, buffer_type, pbuffer, nRequest, pfl);
}

int dbChannel_get(struct dbChannel *chan, int buffer_type, void *pbuffer, long no_elements, void *pfl) {
    long nRequest = no_elements;
    int status = dbChannel_get_count(chan, buffer_type, pbuffer, &nRequest, pfl);
    /* As Base's: the caller sends all no_elements, so those there is no value for must be
     * zeroed (the client got whatever was in the send buffer otherwise). */
    if (status >= 0 && nRequest < no_elements) {
        size_t valueSize = dbr_value_size[buffer_type];
        size_t used = dbr_size[buffer_type] - valueSize + nRequest * valueSize;
        memset((char *)pbuffer + used, 0, (no_elements - nRequest) * valueSize);
    }
    return status;
}

int dbChannel_put(struct dbChannel *chan, int src_type, const void *psrc, long no_elements) {
    struct dbChannelGate *gchan = (struct dbChannelGate *)((char*)chan - offsetof(struct dbChannelGate, chan));
    return gate_put(gchan->gateHandle, src_type, psrc, no_elements);
}

/*
 * Used by write_notify_action() (camessage.c) in place of the real dbProcessNotify(),
 * so a downstream put-with-callback (wait=True) only gets its completion reply once the
 * upstream IOC has genuinely acknowledged the write.
 */
void dbChannel_put_notify(struct dbChannel *chan, int buffer_type, const void *pbuffer,
                          long no_elements, gate_put_notify_callback *cb, void *user_arg) {
    struct dbChannelGate *gchan = (struct dbChannelGate *)((char*)chan - offsetof(struct dbChannelGate, chan));
    gate_put_notify(gchan->gateHandle, buffer_type, pbuffer, no_elements, cb, user_arg);
}

/*
 * The vendored rsrv's asynchronous READ_NOTIFY (a GATEWAY PATCH, see rsrv_gate_read_notify()
 * in camessage.c and server.h): a get forwarded to the upstream IOC.
 */
int dbChannel_get_notify(struct dbChannel *chan, short dbrType, unsigned long count,
                         dbChannelGetNotifyDone *done, void *arg) {
    struct dbChannelGate *gchan = (struct dbChannelGate *)((char*)chan - offsetof(struct dbChannelGate, chan));
    return gate_get_notify(gchan->gateHandle, dbrType, count, (gate_get_notify_callback *)done, arg);
}
void dbChannel_get_notify_cancel(void *arg) { gate_get_notify_cancel(arg); }
void dbChannel_get_notify_release(void *result) { gate_get_notify_release(result); }

/*
 * rsrv calls the real dbNotifyCancel() before freeing a busy put-notify (client going away,
 * or a new put while one is pending). Base's needs a record and dbProcessNotify()'s state;
 * here, the put-notify is gate_put_notify()'s, keyed by the processNotify (user_arg above).
 */
void dbNotifyCancel(processNotify *ppn) {
    gate_put_notify_cancel(ppn);
}

/*
 * A real dbEventCtx runs a background "event task" thread that drains queued work
 * (single-event callbacks, and the "extra labor" queue used for e.g. put-notify
 * completion replies -- see rsrv_extra_labor() in camessage.c) without blocking the
 * database. rsrv creates exactly one of these per TCP client (client->evuser, in
 * create_tcp_client()), which makes it the natural home for this Gateway's own
 * per-downstream-client delivery queue: db_init_events() creates the queue,
 * db_start_events() starts its reader thread, db_close_events() stops and frees it. See
 * GateLogic.cpp's GateClientQueue for why that decoupling matters (one slow client must not
 * stall an upstream circuit).
 *
 * The extra labor (rsrv_extra_labor(): put-notify and asynchronous get replies, access
 * rights updates) runs on the queue's reader thread as well, as on a real event task: it is
 * posted from upstream (libca) threads, which must never send to a client themselves.
 */
struct GateEventCtx {
    EXTRALABORFUNC *extraLaborFunc;
    void *extraLaborArg;
    void *queue;
};

dbEventCtx db_init_events(void) {
    struct GateEventCtx *ctx = (struct GateEventCtx *)calloc(1, sizeof(struct GateEventCtx));
    if (ctx) ctx->queue = gate_queue_create();
    return (dbEventCtx)ctx;
}

dbEventSubscription db_add_event(dbEventCtx ctx, struct dbChannel *chan, EVENTFUNC* user_sub, void *user_arg, unsigned int select) {
    struct dbChannelGate *gchan = (struct dbChannelGate *)((char*)chan - offsetof(struct dbChannelGate, chan));
    struct GateEventCtx *gctx = (struct GateEventCtx *)ctx;
    /* user_sub is really rsrv's read_reply(pArg, dbChannel*, eventsRemaining, db_field_log*);
     * it must be invoked with the real dbChannel* (chan) -- NOT our internal handle -- since
     * read_reply() calls dbChannel_get_count(dbch, ...), which does pointer arithmetic on
     * dbch assuming it's really the `chan` member embedded in a dbChannelGate. */
    /* rsrv's user_arg is the subscription's struct event_ext, which has the requested type. */
    int dbrType = user_arg ? (int)((struct event_ext *)user_arg)->msg.m_dataType : -1;
    /* As Base's db_add_event(): a mask that can't trigger anything is refused, and rsrv then
     * sends ECA_ALLOCMEM and closes the circuit, as an IOC does. (libca would refuse an empty
     * mask upstream anyway.) */
    if (select == 0 || select > UCHAR_MAX) return NULL;
    return (dbEventSubscription)gate_add_event(gchan->gateHandle, (gate_event_callback*)user_sub,
                                               user_arg, chan, select, gctx ? gctx->queue : NULL,
                                               dbrType);
}

void db_cancel_event(dbEventSubscription sub) { gate_cancel_event((void*)sub); }
void db_close_events(dbEventCtx ctx) {
    struct GateEventCtx *gctx = (struct GateEventCtx *)ctx;
    if (gctx) gate_queue_destroy(gctx->queue);
    free(ctx);
}
/* rsrv calls these when a channel's read access changes (casAccessRightsCB()): the monitor is
 * told at once (ECA_NORDACCESS, or the current value), and gets no updates without access. */
void db_event_enable(dbEventSubscription sub) { gate_event_enable((void*)sub, 1); }
void db_event_disable(dbEventSubscription sub) { gate_event_enable((void*)sub, 0); }
void db_post_single_event(dbEventSubscription sub) { gate_post_single_event((void*)sub); }
int db_post_extra_labor(dbEventCtx ctx) {
    struct GateEventCtx *gctx = (struct GateEventCtx *)ctx;
    if (!gctx) return 0;
    /* Only without a reader thread (none yet, or gone) right here. */
    if (!gate_queue_post_labor(gctx->queue) && gctx->extraLaborFunc)
        gctx->extraLaborFunc(gctx->extraLaborArg);
    return 0;
}
/*
 * dbEventCtx here is always the real per-client GateEventCtx* from db_init_events()
 * above, not a real event_user* -- the real dbEvent.c versions of these dereference a
 * different struct entirely and would crash.
 */
int db_add_extra_labor_event(dbEventCtx ctx, EXTRALABORFUNC *func, void *arg) {
    struct GateEventCtx *gctx = (struct GateEventCtx *)ctx;
    if (gctx) {
        gctx->extraLaborFunc = func;
        gctx->extraLaborArg = arg;
        gate_queue_set_labor(gctx->queue, func, arg);
    }
    return DB_EVENT_OK;
}
/* Waits for extra labor in progress, as Base's does: rsrv then frees what it used. */
void db_flush_extra_labor_event(dbEventCtx ctx) {
    struct GateEventCtx *gctx = (struct GateEventCtx *)ctx;
    if (gctx) gate_queue_flush_labor(gctx->queue);
}
/* CA_PROTO_EVENTS_OFF/EVENTS_ON (events_off_action/events_on_action, camessage.c): now really
 * implemented, by pausing/resuming this client's queue reader instead of being a no-op. */
void db_event_flow_ctrl_mode_on(dbEventCtx ctx) {
    struct GateEventCtx *gctx = (struct GateEventCtx *)ctx;
    if (gctx) gate_queue_set_flow_ctrl(gctx->queue, 1);
}
void db_event_flow_ctrl_mode_off(dbEventCtx ctx) {
    struct GateEventCtx *gctx = (struct GateEventCtx *)ctx;
    if (gctx) gate_queue_set_flow_ctrl(gctx->queue, 0);
}
void db_event_change_priority(dbEventCtx ctx, unsigned epicsPriority) {}
int db_start_events(dbEventCtx ctx, const char *taskname, void (*init_func)(void *), void *init_func_arg, unsigned osiPriority) {
    struct GateEventCtx *gctx = (struct GateEventCtx *)ctx;
    /* rsrv passes init_func == NULL (caservertask.c); a real dbEvent.c would run it on the
     * event task for per-thread setup, so keep honoring it here for the same purpose. */
    if (init_func) init_func(init_func_arg);
    if (gctx) gate_queue_start(gctx->queue, taskname, osiPriority);
    return 0;
}

rset * dbGetRset(const struct dbAddr *paddr) { return NULL; }
void dbScanLock(struct dbCommon *prec) {}
void dbScanUnlock(struct dbCommon *prec) {}
void recGblDbaddrError(long status, const struct dbAddr *paddr, const char *pmsg) {}

void* asDbGetMemberPvt(struct dbChannel *chan) {
    struct dbChannelGate *gchan = (struct dbChannelGate *)((char*)chan - offsetof(struct dbChannelGate, chan));
    return gate_get_as_member(gchan->gateHandle);
}
int asDbGetAsl(struct dbChannel *chan) {
    struct dbChannelGate *gchan = (struct dbChannelGate *)((char*)chan - offsetof(struct dbChannelGate, chan));
    return gate_get_asl(gchan->gateHandle);
}

const ENV_PARAM gate_mcast_ttl = { (char*)"EPICS_CA_MCAST_TTL", (char*)"32" };
const ENV_PARAM gate_auto_array_bytes = { (char*)"EPICS_CA_AUTO_ARRAY_BYTES", (char*)"YES" };
int gate_asCheckClientIP = 0;

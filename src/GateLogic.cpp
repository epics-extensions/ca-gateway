#include "gate_compat.h"
#include "gate_db_interface.h"
#include "GateFormat.h"
#include "GateQueue.h"
#include "GateConfig.h"
#include "gateVersion.h"
#include <string>
#include <cmath>
#include <map>
#include <unordered_map>
#include <vector>
#include <memory>
#include <mutex>
#include <condition_variable>
#include <chrono>
#include <algorithm>
#include <atomic>
#include <deque>
#include <functional>
#include <set>
#include <tuple>
#include <epicsThread.h>
#include <epicsString.h>
#include <iostream>
#include <fstream>
#include <sstream>
#include <cstring>
#include <cstdio>
#include <epicsTimer.h>
#include <epicsEvent.h>
#include <epicsStdio.h>
#include <osiSock.h>
#include <envDefs.h>
#include <caProto.h> // CA_SERVER_PORT
// caPutLog support (gateLoadPutLogText/gateLoadPutLogJson) is only compiled in when CAPUTLOG
// is set in RELEASE.local -- see src/Makefile, which turns that into -DWITH_CAPUTLOG. Without
// it, gate_load_put_log_text_cmd()/gate_load_put_log_json_cmd() (below, outside this #ifdef)
// still exist -- so the iocsh commands are always registered -- but just report the feature
// isn't built in, rather than the gateway failing to build at all.
#ifdef WITH_CAPUTLOG
#include <asTrapWrite.h>
#include <caPutLog.h>
#include <caPutLogTask.h>
#include <logClient.h>
#endif
#define PCRE2_CODE_UNIT_WIDTH 8
#include <pcre2.h>

// Fault injection, in test builds only (-DGATE_FAULT_INJECT: CI's coverage and ASan jobs):
// gateInjectFault <site> <count> makes the next <count> libca requests at <site> fail
// (-1: all of them, 0: none), as libca itself would when it can't send a request -- which no
// IOC can make happen, so the error paths after these calls are tested this way. Elsewhere,
// GATE_CA() is just the call.
#ifdef GATE_FAULT_INJECT
enum GateFaultSite { F_SUBSCRIBE, F_PROP_SUBSCRIBE, F_META_GET, F_GET, F_PUT, F_PUT_CALLBACK,
                     F_COUNT };
static const char* const g_faultNames[F_COUNT] = {
    "subscribe",      // a data subscription (the Gateway's own, or for a downstream mask)
    "prop-subscribe", // the property watcher
    "meta-get",       // the metadata refresh after a DBE_PROPERTY event
    "get",            // a forwarded get
    "put",            // a plain put
    "put-callback",   // a put with completion callback
};
static std::atomic<int> g_faults[F_COUNT];

static bool gate_fault(GateFaultSite site) {
    int n = g_faults[site].load();
    while (n != 0) {
        if (n < 0) return true;
        if (g_faults[site].compare_exchange_weak(n, n - 1)) return true;
    }
    return false;
}
#define GATE_CA(site, call) (gate_fault(site) ? ECA_INTERNAL : (call))
#else
#define GATE_CA(site, call) (call)
#endif

struct GateData {
    int dbrType;
    long count;
    std::vector<char> data;
    short status = 0;
    short severity = 0;
    epicsTimeStamp stamp = {0, 0};
    // `data` is a complete reply of type dbrType, as the IOC sent it, for exactly that type:
    // a forwarded get's result (gate_get_notify()), or an event of a DBR_STSACK_STRING
    // subscription. Otherwise it is a DBR_TIME_<native> event, which gate_get_count() converts.
    bool exact = false;
    // A forwarded get that failed: gate_get_count() reports the failure to the client.
    bool failed = false;
};

// The Gateway's own data subscription, held while at least one downstream client claims the
// channel (independent of any downstream client's requested mask): the cache plain gets are
// served from. DBE_VALUE|DBE_ALARM is what camonitor, pyepics and CS-Studio/Phoebus subscribe
// with by default, so the common downstream monitor shares this upstream subscription instead
// of opening a second one with the same payload -- which for a waveform/image PV would mean
// every frame crossing the upstream network, and being copied and cached, twice.
//
// Upstream limit/precision/units/enum-string changes are tracked by a separate DBE_PROPERTY
// "property watcher" subscription (GateChannel::propWatch) of type DBR_CTRL_<native> and count
// 1: it delivers exactly the metadata (gchan->meta, served by gate_get_count() no matter which
// masksub's event triggered delivery) without ever carrying the array itself. That is what
// keeps CTRL/GR-formatted responses accurate for e.g. a plain DBE_VALUE-only downstream
// monitor after a .HIHI change upstream.
static const unsigned int GATE_DATA_MASK = DBE_VALUE | DBE_ALARM;
// A DBR_STSACK_STRING subscription's key in GateChannel::maskSubs: its mask plus this bit, so
// that it never takes the place of the DBR_TIME subscription with the same mask.
static const unsigned int GATE_STSACK_KEY = 0x10000u;

struct PendingGet; // a get forwarded to the upstream IOC, see gate_get_notify()

// How long an upstream subscription is kept after it stops being used (its last downstream
// subscriber left; for the data subscription and property watcher: the last downstream client
// released the channel) before it is cancelled. Set with gateSetUnsubscribeDelay; checked by
// the idle-subscription sweep thread (see sweep_idle_subscriptions()) once per second.
static std::atomic<double> g_unsubscribeDelay{30.0};

// How long an upstream channel that has never connected, and no downstream client claims, is kept
// before it is removed (gateSetDeadTimeout, like the old CA Gateway's -dead option, whose
// default it shares; 0 = never). Counted from the channel's creation: CA can't tell a slowly
// connecting PV from a name no IOC serves, and clients keep searching for dead names, so it
// must not restart on every search. A later search for the name just creates the channel anew.
static std::atomic<double> g_deadTimeout{120.0};

// The old CA Gateway's -inactive, -disconnect and -reconnect options, with their defaults
// (0 = never/none). A connected upstream channel no downstream client has claimed for
// g_inactiveTimeout is removed, views and all (one only ever searched for goes after
// g_unsubscribeDelay). One that was connected and has been disconnected for
// g_disconnectTimeout, unclaimed, too: until then, its reconnection -- e.g. the IOC restarted,
// which libca notices by its beacons -- makes the gateway restart its own fast beacon
// sequence, so that downstream clients, whose channels were disconnected with the upstream
// one, search for them again at once; at most once per g_reconnectInhibit.
static std::atomic<double> g_inactiveTimeout{7200.0};
static std::atomic<double> g_disconnectTimeout{7200.0};
static std::atomic<double> g_reconnectInhibit{300.0};

// Appends ":port" to each whitespace-separated address that doesn't already specify one.
// EPICS_CA_SERVER_PORT is process-wide and also governs the Gateway's own CAS listening
// port (set via the environment before the process starts) -- if the upstream client just
// inherited it, and the upstream IOC listens on a different port, ca_create_channel() would
// silently search on the wrong port and never connect. Per-address ":port" in
// EPICS_CA_ADDR_LIST overrides the default port for that address regardless.
static std::string with_port(const std::string& addr_list, int port) {
    if (port <= 0) return addr_list;
    std::istringstream iss(addr_list);
    std::string token, result;
    while (iss >> token) {
        if (!result.empty()) result += " ";
        result += token;
        if (token.find(':') == std::string::npos)
            result += ":" + std::to_string(port);
    }
    return result;
}

// Makes `ctx` the calling thread's current CA client context for the guard's lifetime, then
// restores whatever was current before (possibly none). CA contexts are per-thread, and the
// gateway calls into libca from whichever thread happens to need it: rsrv's server threads
// (UDP search, per-client TCP threads), the iocsh thread, and libca's own callback threads of
// any client's context. Only ca_create_channel() and ca_flush_io() actually use the current
// context -- get/put/subscribe/clear calls go through the chid's own context -- but those two
// must always act on the context of the GateClient the channel belongs to: a thread with no
// context makes them fail silently (upstream channel never connects, put never sent), and a
// thread with another client's context would create the channel on the wrong network.
class CaContextGuard {
public:
    explicit CaContextGuard(ca_client_context* ctx) : prev(ca_current_context()), switched(prev != ctx) {
        if (!switched) return;
        if (prev) ca_detach_context();
        ca_attach_context(ctx);
    }
    ~CaContextGuard() {
        if (!switched) return;
        ca_detach_context();
        if (prev) ca_attach_context(prev);
    }
    CaContextGuard(const CaContextGuard&) = delete;
    CaContextGuard& operator=(const CaContextGuard&) = delete;
private:
    ca_client_context* prev;
    bool switched;
};

// Sets an environment variable for the guard's lifetime, then restores (or unsets) it.
class EnvGuard {
public:
    EnvGuard(const char* name, const std::string& value) : name(name), had(getenv(name) != NULL) {
        if (had) old = getenv(name);
        setenv(name, value.c_str(), 1);
    }
    ~EnvGuard() {
        if (had) setenv(name, old.c_str(), 1);
        else unsetenv(name);
    }
    EnvGuard(const EnvGuard&) = delete;
    EnvGuard& operator=(const EnvGuard&) = delete;
private:
    const char* name;
    bool had;
    std::string old;
};

// One upstream CA client: its own CA client context, configured with its own address list,
// auto-address-list flag and port. libca only takes these from the environment, and reads
// them at two different moments: EPICS_CA_SERVER_PORT (the default port, e.g. for the
// auto-address-list broadcasts) when the context is created, and EPICS_CA_ADDR_LIST/
// EPICS_CA_AUTO_ADDR_LIST only when the context creates its first channel (that's when its
// UDP search interface is built). The constructor therefore sets all three, creates the
// context *and* one throwaway channel to force that second read, and restores the environment
// -- after which this client's configuration is fixed, regardless of other clients, the
// process environment, or which thread later creates channels in it. `env` (the client's
// "EPICS_CA_*" configuration keys) is set the same way, after (so overriding) the three: every
// variable libca reads for a context is read at one of those two moments.
class GateClient {
public:
    GateClient(const std::string& name, const std::string& addr_list, bool auto_addr, int port,
               const std::map<std::string, std::string>& env) : name(name), ctx(NULL) {
        // Always set, even when empty: otherwise the process's own EPICS_CA_ADDR_LIST would leak
        // into a client configured with no address list.
        EnvGuard addrEnv("EPICS_CA_ADDR_LIST", with_port(addr_list, port));
        std::unique_ptr<EnvGuard> portEnv;
        EnvGuard autoEnv("EPICS_CA_AUTO_ADDR_LIST", auto_addr ? "YES" : "NO");
        if (port > 0) portEnv.reset(new EnvGuard("EPICS_CA_SERVER_PORT", std::to_string(port)));
        // Declared after the guards above, so restored before them; the keys are distinct.
        std::vector<std::unique_ptr<EnvGuard>> passEnv;
        for (const auto& kv : env) passEnv.emplace_back(new EnvGuard(kv.first.c_str(), kv.second));

        ca_client_context* prev = ca_current_context();
        if (prev) ca_detach_context();
        if (ca_context_create(ca_enable_preemptive_callback) == ECA_NORMAL) {
            ctx = ca_current_context();
            // Never searched for: cleared before the search timer first fires.
            chid probe = NULL;
            std::string probeName = "gateway:client:" + name + ":init";
            if (ca_create_channel(probeName.c_str(), NULL, NULL, CA_PRIORITY_DEFAULT, &probe) == ECA_NORMAL)
                ca_clear_channel(probe);
            ca_detach_context();
        }
        if (prev) ca_attach_context(prev);
    }
    ~GateClient() {
        if (!ctx) return;
        ca_client_context* prev = ca_current_context();
        if (prev == ctx) prev = NULL;
        else if (prev) ca_detach_context();
        ca_attach_context(ctx);
        ca_context_destroy();  // destroys the current context and detaches it
        if (prev) ca_attach_context(prev);
    }
    GateClient(const GateClient&) = delete;
    GateClient& operator=(const GateClient&) = delete;
    ca_client_context* getCtx() const { return ctx; }
private:
    std::string name;
    ca_client_context* ctx;
};

// Forward-declared so GateChannel's constructor can register it as the connection
// callback; defined below (after GateChannel) since it operates on a complete GateChannel.
static void ca_conn_cb(struct connection_handler_args args);

// One upstream channel: a chid in one GateClient's context, keyed by (client name, upstream PV
// name) in `channels`, so every server and every downstream name that resolves to the same
// upstream PV through the same client shares one connection and one set of subscriptions.
// What a downstream client actually holds is a GateView (below), which adds the server, the
// downstream name and the access-security group/level of the route it was claimed through.
struct GateChannel {
    std::string clientName;
    std::string upstreamName;
    chid caChid;
    // The owning GateClient's context; see CaContextGuard. GateClients are never destroyed
    // while the gateway runs (gate_create_client_cmd() refuses to redefine one), so this
    // stays valid for the channel's whole lifetime.
    ca_client_context* caCtx;

    // Lifetime bookkeeping, all guarded by channelsMutex. A UDP search creates the channel (so
    // the upstream connect starts right away), but only a claim binds it to a GateView. The
    // sweep removes a channel nothing claims (views included) once it has expired, see
    // channel_expired_locked(). probeRefs counts claims currently waiting for one of several
    // candidate channels to connect: those must not be removed under them.
    bool bound = false;
    int probeRefs = 0;
    std::chrono::steady_clock::time_point lastTouched = std::chrono::steady_clock::now();
    const std::chrono::steady_clock::time_point createdAt = std::chrono::steady_clock::now();
    // Claims between gate_create_channel_for_client() handing out a view and
    // gate_channel_claim() counting it in downstreamRefs: the sweep must not remove the view
    // in between.
    int pendingClaims = 0;
    // Since when no downstream client claims it (or it was last handed out): for
    // g_inactiveTimeout.
    std::chrono::steady_clock::time_point idleSince = std::chrono::steady_clock::now();
    // Set on the first connect; disconnectedAt on every disconnect (g_disconnectTimeout).
    // disconnectPending: the downstream channels still have to be disconnected (the sweep
    // thread does it, see forward_disconnects()).
    bool everConnected = false;
    bool disconnectPending = false;
    std::chrono::steady_clock::time_point disconnectedAt;

    // Created with make_shared (get_or_create_mask_sub_locked()); shared_from_this() lets a
    // deferred property-change delivery (MetaRefreshCtx) keep its MaskSub alive even if the
    // idle sweep removes it from maskSubs meanwhile.
    struct MaskSub : std::enable_shared_from_this<MaskSub> {
        evid caEvid = NULL; // NULL until the upstream subscription exists (channel connected)
        unsigned int mask = 0;
        // A DBR_STSACK_STRING subscription (alarm acknowledgement state, for clients asking
        // for that type, such as the Alarm Handler), created on demand, as the classic
        // Gateway did; otherwise DBR_TIME_<native>.
        bool stsack = false;
        struct GateChannel* gchan = nullptr;
        std::shared_ptr<GateData> lastData;
        // Idle-sweep bookkeeping (sweep_idle_subscriptions(), guarded by gchan->maskMutex).
        bool idle = false;
        std::chrono::steady_clock::time_point idleSince;
        // Set (under gchan->readyMutex) when the sweep cancels this data subscription, so a
        // callback still in flight for it can't mark the channel ready for its successor.
        bool released = false;
        struct UserSub {
            void (*cb)(void*, void*, int, void*);
            void* user_arg;
            void* dbchan; // the real struct dbChannel* rsrv gave db_add_event(), NOT this MaskSub
            struct MaskSub* owner; // so gate_cancel_event() can find+erase itself
            // The subscribing downstream client's delivery queue -- events are handed off to it
            // rather than written straight to that client's socket from this (upstream) thread.
            // See GateClientQueue's comment. NULL only if rsrv somehow never started an event
            // context for the client, in which case delivery falls back to the old direct call.
            GateClientQueue* queue;
            bool enabled; // gets updates: false while the client has no read access
            bool fresh;   // until rsrv's first gate_post_single_event(), which does nothing
        };
        std::vector<UserSub*> userSubs;
        // Guards both lastData and userSubs together (not two separate mutexes): ca_event_cb()
        // ("record the new value, then deliver to whoever is currently subscribed") and
        // gate_add_event() ("register a subscriber, then deliver the current value to it if
        // any") must each run as one atomic step with respect to the other, or a subscriber
        // that registers in the gap between "set lastData" and "iterate userSubs" can be
        // delivered the same event twice -- once by ca_event_cb's loop (which already sees it
        // in userSubs) and once by gate_add_event's own immediate-delivery fallback (which now
        // sees the just-updated lastData). Seen in practice for freshly-created, non-default
        // mask subscriptions (e.g. a bare DBE_ALARM monitor) against a fast loopback upstream.
        std::mutex mtx;
    };
    std::map<unsigned int, std::shared_ptr<MaskSub>> maskSubs;
    // Gets forwarded to the upstream IOC (gate_get_notify()), by requested (type, count): later
    // ones join a pending one. lastGet: when the last one was sent, for the server's
    // getholdoff. Guarded by g_getMutex.
    std::map<std::pair<int, unsigned long>, std::shared_ptr<PendingGet>> pendingGets;
    std::chrono::steady_clock::time_point lastGet;
    bool anyGet = false;
    // The DBE_PROPERTY property watcher (see GATE_DATA_MASK's comment); exists exactly as long
    // as the GATE_DATA_MASK entry in maskSubs has an upstream subscription. Its own object
    // (the subscription's callback argument), so that, like MaskSub::released, a late event of
    // a watcher the sweep already cancelled can't count for its successor.
    struct PropWatch {
        struct GateChannel* gchan = nullptr;
        evid caEvid = NULL;
        bool released = false; // guarded by gchan->readyMutex
    };
    std::shared_ptr<PropWatch> propWatch;
    // Monitors being added (gate_add_event()) that wait for the watcher's first event, before
    // they are in maskSubs: the sweep must not take the watcher for unused. Guarded by maskMutex.
    int pendingMonitors = 0;
    // An upstream subscription (a MaskSub's, or the property watcher) couldn't be created: the
    // sweep thread retries, see retry_failed_subscriptions().
    std::atomic<bool> subscribeFailed{false};
    // Guards maskSubs and propWatch. Never call ca_clear_subscription() while holding it: that
    // waits for this context's callbacks to finish, and ca_conn_cb() takes this mutex.
    std::mutex maskMutex;

    GateStaticMeta meta;
    std::mutex metaMutex;

    // Number of downstream dbChannels (one per client currently claiming this PV name)
    // currently open -- incremented/decremented 1:1 with dbChannel_create/dbChannelDelete
    // (see gate_channel_claim()/gate_delete_channel()). Drives the "active" (>0) vs
    // "inactive" (==0, still upstream-connected) statistics PVs, mirroring the old PCAS-based
    // Gateway's per-PV client-reference counting. While >0, the data subscription and property
    // watcher exist (whenever connected); once 0 for g_unsubscribeDelay, the sweep cancels them.
    std::atomic<int> downstreamRefs{0};
    // Those of them through a server that answers gets from the cache ("getcache"): only they
    // need the data subscription and property watcher while nothing monitors the channel (a
    // server forwarding gets needs no cache: see needs_data()).
    std::atomic<int> cacheRefs{0};

    // `ready` is set once the current data (GATE_DATA_MASK) subscription *and* the current
    // property watcher have both delivered their first event, so a claiming client can wait
    // briefly for real data instead of being handed a channel that will fail every get/monitor
    // request until the upstream connection happens to land -- and whose first DBR_CTRL/GR
    // reply would lack units, limits, precision and enum strings, as `meta` is only filled by
    // the watcher's events. (The two first events arrive in no fixed order: both come from the
    // IOC's event task.) All reset when the sweep cancels the subscriptions. readyCv is also
    // signaled on upstream connect, for gate_wait_channel_ready()'s unclaimed case.
    std::mutex readyMutex;
    std::condition_variable readyCv;
    bool dataReady = false;
    bool metaReady = false;
    bool ready = false;

    // Caller holds readyMutex. Always wakes the waiters: gate_add_event() waits for metaReady
    // alone.
    void update_ready_locked() {
        if (dataReady && metaReady) ready = true;
        readyCv.notify_all();
    }

    GateChannel(const std::string& client_name, const std::string& upstream_name, ca_client_context* ctx)
        : clientName(client_name), upstreamName(upstream_name), caChid(NULL), caCtx(ctx) {
        CaContextGuard guard(caCtx);
        ca_create_channel(upstream_name.c_str(), ca_conn_cb, this, 20, &caChid);
    }
};

// A put-log sink is configured: caPutLog's old value comes from the cache.
static std::atomic<bool> g_putLogActive{false};

// Whether a claimed channel needs the data subscription and property watcher even with no
// monitor: for gets answered from the cache, and for put-logging's old values. A server that
// forwards gets to the IOC (the default) needs neither, so a claim through it subscribes to
// nothing; the first monitor brings them (with its mask, see gate_add_event()).
static bool needs_data(const GateChannel* gchan) {
    return gchan->downstreamRefs.load() > 0 &&
           (gchan->cacheRefs.load() > 0 || g_putLogActive.load());
}

// Keyed by (client name, upstream PV name). Guarded by channelsMutex, as are `clients`, the
// GateChannel lifetime fields above and `views`.
typedef std::pair<std::string, std::string> ChannelKey;
static std::map<ChannelKey, std::shared_ptr<GateChannel>> channels;
static std::mutex channelsMutex;
static std::map<std::string, std::shared_ptr<GateClient>> clients;

// Signaled (under g_connMutex) whenever an upstream channel connects: a claim whose route has
// several candidate clients waits on it for the first of them to connect.
static std::mutex g_connMutex;
static std::condition_variable g_connCv;

// Set from the configuration's top-level "readOnly": every downstream put is refused.
static std::atomic<bool> g_readOnly{false};

struct GateServer;

// What rsrv's shim holds as a channel handle (gateShim.c's dbChannelGate::gateHandle) for a
// real, upstream-backed PV: one downstream name, as claimed through one server, bound to the
// upstream channel and the access-security group/level the matching route resolved to. Keyed
// by all of these, so a route edited at runtime gives later claims a new view while existing
// ones keep theirs. Removed with its channel by the sweep, which only removes channels nothing
// claims (rsrv holds a handle only between dbChannel_create() and dbChannelDelete()).
struct GateView {
    GateServer* server;
    std::string name;
    std::shared_ptr<GateChannel> chan;
    std::string asg;
    int asl;
    ASMEMBERPVT asMember = NULL;
    // Downstream claims through this view, and whether they count in chan->cacheRefs (its
    // server answers gets from the cache). Both guarded by channelsMutex; gateSetGetMode moves
    // them between the two.
    int claims = 0;
    bool cacheCounted = false;
};
typedef std::tuple<const GateServer*, std::string, const GateChannel*, std::string, int> ViewKey;
static std::map<ViewKey, std::unique_ptr<GateView>> views;

// Hands one event for `owner` to its client's queue -- or, if that client somehow has no event
// context, falls back to delivering inline (the pre-queue behavior). `data` may be null for a
// statistics-PV update, whose value is recomputed at delivery time.
static void gate_deliver(GateClientQueue* queue, const void* owner,
                          void (*cb)(void*, void*, int, void*), void* user_arg, void* dbchan,
                          const std::shared_ptr<GateData>& data) {
    if (!queue) {
        cb(user_arg, dbchan, 0, data ? (void*)data.get() : NULL);
        return;
    }
    GateClientQueue::Entry e;
    e.data = data;
    e.cb = cb;
    e.user_arg = user_arg;
    e.dbchan = dbchan;
    e.owner = owner;
    e.bytes = data ? data->data.size() : 0;
    gate_queue_push(queue, std::move(e));
}

// --- Gateway statistics PVs (gateInitStats), comparable to the old PCAS-based Gateway's
// STAT_PVS (vctotal/pvtotal/connected/active/inactive; see CLAUDE.md) and RATE_STATS
// (clientEventRate/clientPostRate, here split into an upstream/downstream pair each for
// update-count and byte-volume -- see the RateCounters comment below). Unlike a real
// GateChannel, a GateStatEntry has no upstream chid at all -- its value is a live snapshot
// (or, for the rate entries, a periodically-refreshed cached one) computed from `channels`/
// rsrv's own client list, not cached CA event data. CAS_DIAGNOSTICS (a PCAS-library-native
// diagnostic with no rsrv equivalent), CONTROL_PVS (debug/report/quit flags -- iocsh already
// covers that role here) and HEARTBEAT_PV don't map onto anything meaningful in this
// architecture and are skipped, per CLAUDE.md.
struct GateStatEntry {
    std::string name;
    std::function<double()> getter;
    bool isDouble = false; // false: DBF_LONG counter; true: DBF_DOUBLE rate (Hz or bytes/sec)
    // A DBF_STRING constant instead, `text`: the "<name>.DESC" and "<name>.EGU" companions of
    // each statistics PV, as a record's fields (the old Gateway served DESC) for StripTool
    // legends, PV info dialogs, caget pv.DESC.
    bool isString = false;
    std::string text;
    std::string units;     // only consulted for GR_*/CTRL_* requests; also served as .EGU
    short precision = 0;   // only consulted for GR_*/CTRL_* requests
    std::string asg;       // the access security group of asMember
    ASMEMBERPVT asMember = NULL;
    double lastValue = -1;
    // The servers this entry is visible on (gateInitStats/"statusprefix" per server; several
    // servers may share one prefix, and so one entry).
    std::set<const GateServer*> servers;

    struct Sub {
        void (*cb)(void*, void*, int, void*);
        void* user_arg;
        void* dbchan;
        GateStatEntry* owner;
        GateClientQueue* queue; // subscribing client's delivery queue, as for MaskSub::UserSub
        bool enabled; // as GateChannel::MaskSub::UserSub's, guarded by mtx
        bool fresh;
    };
    std::vector<Sub*> subs;
    std::mutex mtx;
};
static std::map<std::string, std::unique_ptr<GateStatEntry>> statEntries;
static std::mutex statEntriesMutex;
// Identifies a void* handle/event-id as belonging to a GateStatEntry/GateStatEntry::Sub rather
// than a GateChannel/GateChannel::MaskSub::UserSub -- simpler than adding a common tagged base
// class to structures that are otherwise plain and, in UserSub's case, aggregate-initialized.
static std::set<const void*> statHandles;
static std::set<const void*> statSubHandles;
static std::mutex statHandlesMutex;

static bool is_stat_handle(const void* h) {
    std::lock_guard<std::mutex> lock(statHandlesMutex);
    return statHandles.count(h) != 0;
}
static bool is_stat_sub(const void* h) {
    std::lock_guard<std::mutex> lock(statHandlesMutex);
    return statSubHandles.count(h) != 0;
}

// Defined below (after count_channels()/sum_channels(), which its callers -- and this file's
// other statistics-PV plumbing -- build on); forward-declared so RateStatsTimer::expire() can
// call it.
static void notify_stats_changed();

// Comparable to the old PCAS-based Gateway's RATE_STATS (clientEventRate/clientPostRate),
// but split explicitly by direction (upstream: gateway<-IOC, downstream: gateway->client) and
// paired update-count/byte-volume rates rather than just one event rate each: an "update" is
// one event delivered (an upstream monitor callback landing, or one downstream client
// receiving one posted value), a "volume" is the size in bytes of that event's raw
// DBR_TIME_<native> payload (0 for a connection-state-change event, which has no payload).
// `record()` is called from the hot event-delivery paths (ca_event_cb/ca_meta_cb/ca_conn_cb/
// gate_add_event) and just accumulates atomically; `tick()` is called once per
// RATE_STATS_INTERVAL by RateStatsTimer::expire() to turn the accumulated deltas into a
// per-second rate, mirroring the old gateRateStatsTimer's delta-count/delta-time computation.
struct RateCounters {
    std::atomic<uint64_t> events{0};
    std::atomic<uint64_t> bytes{0};
    uint64_t lastEvents = 0;
    uint64_t lastBytes = 0;
    std::atomic<double> eventRate{0.0};
    std::atomic<double> byteRate{0.0};

    void record(size_t n) {
        events.fetch_add(1, std::memory_order_relaxed);
        bytes.fetch_add(n, std::memory_order_relaxed);
    }
    void tick(double dtSeconds) {
        uint64_t e = events.load(std::memory_order_relaxed);
        uint64_t b = bytes.load(std::memory_order_relaxed);
        eventRate.store((double)(e - lastEvents) / dtSeconds, std::memory_order_relaxed);
        byteRate.store((double)(b - lastBytes) / dtSeconds, std::memory_order_relaxed);
        lastEvents = e;
        lastBytes = b;
    }
};
static RateCounters g_upstreamRate;   // events/bytes received from upstream IOCs
static RateCounters g_downstreamRate; // events/bytes posted to downstream clients
// Searches answered (gate_channel_exists(), UDP and TCP, found or not; bytes unused): the old
// Gateway's existTestRate, which counted every pvExistTest() call the same way.
static RateCounters g_searchRate;

static const double RATE_STATS_INTERVAL = 2.0; // seconds, matches old code's typical period

// Periodically converts the RateCounters' raw accumulators into per-second rates and pushes a
// statistics-PV update (notify_stats_changed() also runs off of real channel/connection
// activity, but rates must keep refreshing -- decaying towards 0 -- even when nothing else
// happens to trigger it). Only instantiated once gateInitStats actually registers a rate
// entry (see gate_init_stats_cmd()), so a gateway that never enables statistics never pays for
// a background timer thread.
class RateStatsTimer : public epicsTimerNotify {
public:
    explicit RateStatsTimer(epicsTimerQueueActive& queue)
        : timer(queue.createTimer()), prev(epicsTime::getCurrent()) {
        timer.start(*this, RATE_STATS_INTERVAL);
    }
    ~RateStatsTimer() { timer.destroy(); }
    expireStatus expire(const epicsTime& currentTime) override {
        double dt = currentTime - prev;
        prev = currentTime;
        if (dt > 0) {
            g_upstreamRate.tick(dt);
            g_downstreamRate.tick(dt);
            g_searchRate.tick(dt);
            notify_stats_changed();
        }
        return expireStatus(epicsTimerNotify::restart, RATE_STATS_INTERVAL);
    }
private:
    epicsTimer& timer;
    epicsTime prev;
};
static RateStatsTimer* g_rateStatsTimer = nullptr;

// Set by gate_shutdown(): from then on ca_conn_cb() and notify_stats_changed() skip their
// work rather than updating statistics nobody will read.
static std::atomic<bool> g_shuttingDown{false};
static std::once_flag g_rateStatsTimerOnce;

template <typename Pred>
static long count_channels(Pred pred) {
    std::lock_guard<std::mutex> lock(channelsMutex);
    long n = 0;
    for (auto& kv : channels) if (pred(kv.second.get())) n++;
    return n;
}

template <typename F>
static long sum_channels(F f) {
    std::lock_guard<std::mutex> lock(channelsMutex);
    long total = 0;
    for (auto& kv : channels) total += f(kv.second.get());
    return total;
}

// Re-evaluates every registered statistics PV and delivers a monitor update to whichever of
// its subscribers changed value. Called after anything that can move one of these counters:
// a channel is created (gate_create_channel_for_client), its downstream reference count
// changes (gate_channel_claim/gate_delete_channel), or its upstream connection state changes
// (ca_conn_cb). Not called on VC (rsrv TCP client) connect/disconnect, since that happens in
// vendored, unmodified rsrv code we don't hook into -- vctotal is still always correct on a
// fresh get, just not proactively pushed to monitors the instant it changes.
static void notify_stats_changed() {
    if (g_shuttingDown) return;
    std::vector<GateStatEntry*> changed;
    {
        std::lock_guard<std::mutex> lock(statEntriesMutex);
        for (auto& kv : statEntries) {
            GateStatEntry* e = kv.second.get();
            double v = e->getter();
            if (v != e->lastValue) {
                e->lastValue = v;
                changed.push_back(e);
            }
        }
    }
    for (auto* e : changed) {
        std::vector<GateStatEntry::Sub*> subsCopy;
        {
            std::lock_guard<std::mutex> lock(e->mtx);
            for (auto* sub : e->subs)
                if (sub->enabled) subsCopy.push_back(sub);
        }
        for (auto* sub : subsCopy)
            gate_deliver(sub->queue, sub, sub->cb, sub->user_arg, sub->dbchan, nullptr);
    }
}

// --- caPutLog integration (gateLoadPutLogText / gateLoadPutLogJson) ---
//
// This whole section (through gate_trap_write_cb() below) only exists when built with
// WITH_CAPUTLOG (see the #include block near the top of this file, and src/Makefile).
#ifdef WITH_CAPUTLOG
//
// caPutLog (CAPUTLOG in RELEASE.local) is the real EPICS put-logging module. Its normal entry
// points -- caPutLogInit() (traditional text), caPutJsonLogInit()/CaPutJsonLogTask::initialize()
// (JSON) -- all internally call caPutLogAsInit(), which registers *its own*
// asTrapWriteListener (caPutLogAs(), in caPutLogAs.c) that builds a LOGDATA via dbGetField()
// against the trapped channel's real dbAddr/rset. That crashes here: gateShim.c's dbGetRset()
// always returns NULL (there is no real database/records behind a GateChannel), and
// caPutLogAs.c's caPutLogActualArraySize() dereferences it unconditionally for any array PV.
//
// This also rules out caPutLogTaskStart()/caPutLogTaskSend() (the real burst-coalescing
// background sender) and caPutLogDataCalloc()/caPutLogDataFree(), even though none of those
// three touch dbAccess themselves: they all operate on a single process-wide free list
// (logDataFreeList, a `static` in caPutLogAs.c) that is *only* initialized inside
// caPutLogAsInit() -- there is no other exported entry point that sets it up. Calling
// caPutLogDataCalloc()/caPutLogTaskSend() without first calling caPutLogAsInit() crashes
// immediately (freeListCalloc() against an uninitialized/NULL free-list pointer -- confirmed
// with gdb: SIGSEGV in freeListCalloc(), called from gate_trap_write_cb()'s first put).
//
// So neither sink can lean on any of caPutLog's runtime code paths -- only its plain data
// definitions (LOGDATA/VALUE, caPutLogTask.h) and config enum (caPutLog.h) are used here. Both
// sinks are our own formatter (text matching the old Gateway/caPutLogTask.c wire format,
// json matching caPutJsonLogTask.h's documented message schema) sent over the real transport
// Base itself provides (logClientCreate()/logClientSend(), <logClient.h> -- the same transport
// caPutLogClientSend() uses internally). Neither sink has real burst-coalescing (that needs
// caPutLogTask.c's own background thread, which needs the free list); "log all" and
// "log all, no filter" are therefore equivalent here -- both just mean "no on-change filter".
//
// We register our own asTrapWriteListener (gate_trap_write_cb below) and build the LOGDATA
// ourselves from data we already have -- the channel's own cached upstream value (for "old")
// and the asTrapWriteMessage's own dbrType/no_elements/data (for "new" -- exactly the client's
// put payload, already host-byte-order, since write_action()/write_notify_action() in
// camessage.c call asTrapWriteWithData() right after caNetConvert()).

static asTrapWriteId g_trapWriteListenerId = NULL;
static std::once_flag g_trapWriteListenerOnce;

struct PutLogSink {
    std::vector<std::pair<logClientId, std::string>> clients; // id, address (address for dedup)
    std::mutex mutex;
    std::atomic<int> config{caPutLogNone}; // caPutLogNone/OnChange/All/AllNoFilter
};
static PutLogSink g_textSink;
static PutLogSink g_jsonSink;

// gateLoadPutLogFile: a drop-in replacement for the old PCAS-based Gateway's own "-putlog
// <file>" local log file (gateResources::putLog(), master:src/gateResources.cc) -- a plain
// FILE*, not a PutLogSink (no network destinations, no on-change config: the old file sink
// always logged every trapped write unconditionally, so this does too).
struct PutLogFileSink {
    FILE* fp = nullptr;
    std::atomic<bool> enabled{false};
    std::mutex mutex;
};
static PutLogFileSink g_fileSink;

// Same 12-entry table as caPutLogAs.c's caPutLogMaxArraySize() (indexed by a *real*
// dbFldTypes.h value) -- reimplemented locally rather than calling that function, so this
// file's caPutLog usage is visibly limited to plain data/config definitions, never runtime
// code with the free-list dependency described above.
static long gate_putlog_max_array_size(short realDbf) {
    static const long table[] = {
        MAX_ARRAY_SIZE_BYTES / MAX_STRING_SIZE,     /* STRING */
        MAX_ARRAY_SIZE_BYTES / sizeof(epicsInt8),   /* CHAR */
        MAX_ARRAY_SIZE_BYTES / sizeof(epicsUInt8),  /* UCHAR */
        MAX_ARRAY_SIZE_BYTES / sizeof(epicsInt16),  /* SHORT */
        MAX_ARRAY_SIZE_BYTES / sizeof(epicsUInt16), /* USHORT */
        MAX_ARRAY_SIZE_BYTES / sizeof(epicsInt32),  /* LONG */
        MAX_ARRAY_SIZE_BYTES / sizeof(epicsUInt32), /* ULONG */
#ifdef DBR_INT64
        MAX_ARRAY_SIZE_BYTES / sizeof(epicsInt64),  /* INT64 */
        MAX_ARRAY_SIZE_BYTES / sizeof(epicsUInt64), /* UINT64 */
#endif
        MAX_ARRAY_SIZE_BYTES / sizeof(epicsFloat32),/* FLOAT */
        MAX_ARRAY_SIZE_BYTES / sizeof(epicsFloat64),/* DOUBLE */
        MAX_ARRAY_SIZE_BYTES / sizeof(epicsUInt16)  /* ENUM */
    };
    long count = sizeof(table) / sizeof(table[0]);
    if (realDbf < 0 || realDbf >= count) return 1;
    return table[realDbf];
}

// Converts `count` elements of `srcCanonical`-typed raw data (portable G_S_DBF_* numbering,
// e.g. from gate_dbr_to_dbf()) into `dst`, typed `dstRealDbf` (a *real*, per-version
// dbFldTypes.h value -- see gate_compat.h) -- reusing Base's own dbGetConvertRoutine table,
// exactly as GateFormat.cpp's gate_format_response() does for downstream responses. Returns
// the number of elements actually converted (capped at dstMaxElems; none for an empty array).
static long gate_convert_for_putlog(int srcCanonical, const void* srcRaw, long count,
                                     int dstRealDbf, void* dst, long dstMaxElems) {
    if (count <= 0) return 0;
    long available = count;
    long n = available > dstMaxElems ? dstMaxElems : available;
    GETCONVERTFUNC convert = dbGetConvertRoutine[gate_dbf_to_real_dbf(srcCanonical)][dstRealDbf];
    if (!convert) return 0;
    struct dbAddr addr;
    memset(&addr, 0, sizeof(addr));
    addr.field_type = (short)gate_dbf_to_real_dbf(srcCanonical);
    addr.field_size = gate_dbf_value_size(srcCanonical);
    addr.pfield = (void*)srcRaw;
    addr.no_elements = available;
    convert(&addr, dst, n, available, 0);
    return n;
}

// Equality of a put's old and new value -- used for the "on change" filter (caPutLogOnChange).
// Arrays are equal if their lengths and all (logged) elements are, as in caPutLog's JSON logger
// (CaPutJsonLogTask::compareValues(), which is private).
static bool gate_putlog_values_equal(const LOGDATA& pld, int canonical) {
    const VALUE& a = pld.old_value;
    const VALUE& b = pld.new_value.value;
    if (pld.is_array && pld.old_log_size != pld.new_log_size) return false;
    long n = pld.is_array ? pld.new_log_size : 1;
    switch (canonical) {
        case G_S_DBF_STRING:
            for (long i = 0; i < n; ++i)
                if (strncmp(a.a_string[i], b.a_string[i], MAX_STRING_SIZE) != 0) return false;
            return true;
        case G_S_DBF_CHAR:   return memcmp(a.a_int8, b.a_int8, n * sizeof(epicsInt8)) == 0;
        case G_S_DBF_SHORT:  return memcmp(a.a_int16, b.a_int16, n * sizeof(epicsInt16)) == 0;
        case G_S_DBF_LONG:   return memcmp(a.a_int32, b.a_int32, n * sizeof(epicsInt32)) == 0;
        case G_S_DBF_FLOAT:  return memcmp(a.a_float, b.a_float, n * sizeof(epicsFloat32)) == 0;
        case G_S_DBF_DOUBLE: return memcmp(a.a_double, b.a_double, n * sizeof(epicsFloat64)) == 0;
        case G_S_DBF_ENUM:   return memcmp(a.a_uint16, b.a_uint16, n * sizeof(epicsUInt16)) == 0;
        default: return false;
    }
}

// Renders one element (index `idx`) of `v` (typed `canonical`) in either style. `idx==0` reads
// identically for a scalar or an array (VALUE's a_TYPE[0] aliases v_TYPE, same union offset).
// Traditional style matches both caPutLogTask.c's val_to_string() (network sinks) and the old
// Gateway's own VALUE_to_string() (master:src/gateResources.cc, file sink) -- the two happen to
// agree on every numeric format specifier; only the string case differs (quoted vs. bare), see
// gate_append_value()'s caller-supplied `quoteStrings`.
enum class ValueStyle { Traditional, Json };

// Appends `s` as a JSON string, quotes included.
static void gate_append_json_string(std::string& out, const char* s) {
    out += '"';
    for (const char* p = s; *p; ++p) {
        unsigned char c = (unsigned char)*p;
        if (c == '"' || c == '\\') {
            out += '\\';
            out += *p;
        } else if (c < 0x20) {
            char buf[8];
            snprintf(buf, sizeof(buf), "\\u%04x", c);
            out += buf;
        } else {
            out += *p;
        }
    }
    out += '"';
}

// Appends a floating point value. JSON has no NaN or infinity: strings, spelled as by
// caPutLog's JSON logger.
static void gate_append_double(std::string& out, double v, ValueStyle style) {
    if (style == ValueStyle::Json && std::isnan(v)) {
        out += "\"Nan\"";
    } else if (style == ValueStyle::Json && std::isinf(v)) {
        out += v > 0 ? "\"Infinity\"" : "\"-Infinity\"";
    } else {
        char buf[64];
        snprintf(buf, sizeof(buf), "%g", v);
        out += buf;
    }
}

static void gate_append_scalar(std::string& out, const VALUE& v, int canonical, long idx,
                                ValueStyle style, bool quoteStrings) {
    char buf[64];
    switch (canonical) {
        case G_S_DBF_STRING: {
            const char* s = v.a_string[idx];
            if (style == ValueStyle::Json) {
                gate_append_json_string(out, s);
            } else if (quoteStrings) {
                out += '"';
                for (const char* p = s; *p; ++p) {
                    if (*p == '"' || *p == '\\') out += '\\';
                    out += *p;
                }
                out += '"';
            } else {
                out += s;
            }
            break;
        }
        case G_S_DBF_CHAR: // CA's DBR_CHAR is unsigned
            snprintf(buf, sizeof(buf), "%d", (int)v.a_uint8[idx]); out += buf; break;
        case G_S_DBF_SHORT:
            snprintf(buf, sizeof(buf), "%d", (int)v.a_int16[idx]); out += buf; break;
        case G_S_DBF_LONG:
            snprintf(buf, sizeof(buf), "%ld", (long)v.a_int32[idx]); out += buf; break;
        case G_S_DBF_FLOAT:
            gate_append_double(out, v.a_float[idx], style); break;
        case G_S_DBF_DOUBLE:
            gate_append_double(out, v.a_double[idx], style); break;
        case G_S_DBF_ENUM:
            snprintf(buf, sizeof(buf), "%u", (unsigned)v.a_uint16[idx]); out += buf; break;
        default:
            if (style == ValueStyle::Json) out += "null";
            break;
    }
}

// `asArray` brackets the rendering ("[e0, e1, ...]", matching Python's str(list) exactly, which
// is also valid JSON) regardless of `count` -- driven by the *channel's* dimensionality
// (NELM > 1), not this particular event's count, matching how the old Gateway's
// gdd_to_log_string() branched on the gdd's dimension() rather than its current element count.
static void gate_append_value(std::string& out, const VALUE& v, int canonical, long count,
                               bool asArray, ValueStyle style, bool quoteStrings = false) {
    if (asArray) {
        out += '[';
        for (long i = 0; i < count; ++i) {
            if (i) out += ", ";
            gate_append_scalar(out, v, canonical, i, style, quoteStrings);
        }
        out += ']';
    } else {
        gate_append_scalar(out, v, canonical, 0, style, quoteStrings);
    }
}

// One put, kept from gate_trap_write_cb()'s call before the write to the one after it: a LOGDATA
// plus what it has no room for.
struct PutLogEntry {
    LOGDATA data;
    // LOGDATA::pv_name (unused) has 61 characters, too few for a name with a channel filter.
    std::string pvName;
    // Whether an old value was cached at all (see gate_send_put_log_file()'s "old=?").
    bool hasOldValue = false;
};

// Formats `entry` (traditional or JSON, depending on `sink`) and sends it to every configured
// destination of that sink. `canonical` is the portable G_S_DBF_* type both
// old_value/new_value.value are stored as; `asArray` brackets multi-element values (see
// gate_append_value()).
static void gate_send_put_log(PutLogSink& sink, bool json, const PutLogEntry& entry, int canonical, bool asArray) {
    const LOGDATA& pld = entry.data;
    std::string msg;
    if (json) {
        char datebuf[16], timebuf[16];
        epicsTimeToStrftime(datebuf, sizeof(datebuf), "%d-%m-%Y", &pld.new_value.time);
        epicsTimeToStrftime(timebuf, sizeof(timebuf), "%H:%M:%S", &pld.new_value.time);
        msg = "{\"date\":\"";
        msg += datebuf;
        msg += "\",\"time\":\"";
        msg += timebuf;
        // Host, user and PV name are the client's: escaped like string values.
        msg += "\",\"host\":";
        gate_append_json_string(msg, pld.hostid);
        msg += ",\"user\":";
        gate_append_json_string(msg, pld.userid);
        msg += ",\"pv\":";
        gate_append_json_string(msg, entry.pvName.c_str());
        msg += ",\"new\":";
        gate_append_value(msg, pld.new_value.value, canonical, pld.new_log_size, asArray, ValueStyle::Json);
        msg += ",\"old\":";
        gate_append_value(msg, pld.old_value, canonical, pld.old_log_size, asArray, ValueStyle::Json);
        msg += "}\n";
    } else {
        // "<time> <hostid> <userid> <pv_name> new=<value> old=<value>", matching
        // caPutLogTask.c's log_msg()/do_log() field order exactly.
        char timebuf[64];
        epicsTimeToStrftime(timebuf, sizeof(timebuf), "%d-%b-%y %H:%M:%S", &pld.new_value.time);
        msg = timebuf;
        msg += ' ';
        msg += pld.hostid;
        msg += ' ';
        msg += pld.userid;
        msg += ' ';
        msg += entry.pvName;
        msg += " new=";
        gate_append_value(msg, pld.new_value.value, canonical, pld.new_log_size, asArray, ValueStyle::Traditional, true);
        msg += " old=";
        gate_append_value(msg, pld.old_value, canonical, pld.old_log_size, asArray, ValueStyle::Traditional, true);
        msg += "\n";
    }

    std::lock_guard<std::mutex> lock(sink.mutex);
    for (auto& c : sink.clients) {
        // logClientSend() alone only batches (periodic flush every 5s, or on cache overflow,
        // per its own doc comment) -- flush immediately so a put-log entry isn't lost to that
        // delay if the gateway happens to restart shortly after.
        logClientSend(c.first, msg.c_str());
        logClientFlush(c.first);
    }
}

// gateLoadPutLogFile sink: a drop-in replacement for the old PCAS-based Gateway's own
// "-putlog <file>" local log file (master:src/gateResources.cc's putLog(), called from
// gateVc.cc's write()/writeNotify()) -- same line format exactly: "<time> <user>@<host>
// <pv_name> <new value> old=<old value>\n", time as "%b %d %H:%M:%S" (no year, matching
// master:src/gateResources.cc's timeStamp()), values unquoted even for strings (matching its
// VALUE_to_string()), "old=?" when no old value was available at all (matching its own
// "acOldVal[0]='?'" fallback when old_value was NULL) rather than a zeroed value.
static void gate_send_put_log_file(const PutLogEntry& entry, int canonical, bool asArray) {
    const LOGDATA& pld = entry.data;
    char timebuf[32];
    epicsTimeToStrftime(timebuf, sizeof(timebuf), "%b %d %H:%M:%S", &pld.new_value.time);

    std::string msg = timebuf;
    msg += ' ';
    msg += pld.userid;
    msg += '@';
    msg += pld.hostid;
    msg += ' ';
    msg += entry.pvName;
    msg += ' ';
    gate_append_value(msg, pld.new_value.value, canonical, pld.new_log_size, asArray, ValueStyle::Traditional);
    msg += " old=";
    if (entry.hasOldValue)
        gate_append_value(msg, pld.old_value, canonical, pld.old_log_size, asArray, ValueStyle::Traditional);
    else
        msg += '?';
    msg += '\n';

    std::lock_guard<std::mutex> lock(g_fileSink.mutex);
    if (g_fileSink.fp) {
        fputs(msg.c_str(), g_fileSink.fp);
        fflush(g_fileSink.fp);
    }
}


// The asTrapWriteListener registered once (lazily) by gateLoadPutLogText/gateLoadPutLogJson/
// gateLoadPutLogFile. Called twice per trapped write (real, unmodified asLib/rsrv machinery --
// see the architecture comment above): once before (after==0, to snapshot the "old" value) and
// once after (after==1, once pmessage->data/dbrType/no_elements -- the "new" value -- are valid
// and the write has actually been forwarded upstream).
static void gate_trap_write_cb(asTrapWriteMessage* pmessage, int after) {
    // asTrapWriteMessage::serverSpecific is a plain `void*` on Base 3.15 and a
    // `struct dbChannel*` on 7.0, so it has to be cast explicitly to compile on both (rsrv
    // sets it to pciu->dbch either way -- see write_action()/write_notify_action()).
    struct dbChannel* dbch = (struct dbChannel*)pmessage->serverSpecific;
    if (!dbch) return;
    void* handle = gate_handle_from_dbchannel(dbch);
    if (!handle || is_stat_handle(handle)) return; // statistics PVs are read-only, never trapped
    GateChannel* gchan = ((GateView*)handle)->chan.get();
    int nativeCaType = gate_native_ca_type(handle);
    int canonical = gate_dbr_to_dbf(nativeCaType >= 0 ? nativeCaType : DBR_DOUBLE);
    int realDbf = gate_dbf_to_real_dbf(canonical);

    if (!after) {
        PutLogEntry* entry = new PutLogEntry();
        pmessage->userPvt = entry;
        LOGDATA* pld = &entry->data;

        epicsSnprintf(pld->userid, MAX_USERID_SIZE, "%s", pmessage->userid ? pmessage->userid : "");
        epicsSnprintf(pld->hostid, MAX_HOSTID_SIZE, "%s", pmessage->hostid ? pmessage->hostid : "");
        entry->pvName = dbch->name ? dbch->name : "";
        pld->type = (short)realDbf;
        // Bracket multi-element values based on the channel's own dimensionality (NELM > 1),
        // not this event's current count, matching the old Gateway's gdd_to_log_string()
        // (which branched on the gdd's dimension(), not its element count).
        pld->is_array = gate_native_count(handle) > 1;

        long maxElems = gate_putlog_max_array_size(pld->type);
        long oldCount = 0;
        // Best-effort "old" value: our own cached copy of the channel's most recent upstream
        // value -- there is no real record behind a GateChannel to read a pre-put snapshot
        // from, unlike caPutLogAs.c's dbGetField() (see architecture comment above).
        std::shared_ptr<GateChannel::MaskSub> msub;
        {
            std::lock_guard<std::mutex> lock(gchan->maskMutex);
            auto it = gchan->maskSubs.find(GATE_DATA_MASK);
            if (it != gchan->maskSubs.end()) msub = it->second;
        }
        std::shared_ptr<GateData> data;
        if (msub) {
            std::lock_guard<std::mutex> lock(msub->mtx);
            data = msub->lastData;
        }
        if (data) {
            int srcCanonical = gate_dbr_to_dbf(data->dbrType);
            const void* rawValue = (const void*)((const char*)data->data.data() + dbr_size[data->dbrType] - dbr_value_size[data->dbrType]);
            oldCount = gate_convert_for_putlog(srcCanonical, rawValue, data->count, pld->type, &pld->old_value, maxElems);
        }
        pld->old_size = pld->old_log_size = (int)oldCount;
        entry->hasOldValue = (data != nullptr);
        return;
    }

    std::unique_ptr<PutLogEntry> entry((PutLogEntry*)pmessage->userPvt);
    if (!entry) return;
    LOGDATA* pld = &entry->data;

    int textConfig = g_textSink.config.load(std::memory_order_relaxed);
    int jsonConfig = g_jsonSink.config.load(std::memory_order_relaxed);
    bool wantText = textConfig != caPutLogNone;
    bool wantJson = jsonConfig != caPutLogNone;
    bool wantFile = g_fileSink.enabled.load(std::memory_order_relaxed);
    if (!wantText && !wantJson && !wantFile) return;

    long maxElems = gate_putlog_max_array_size(pld->type);
    // The put's own wire type (mp->m_dataType, forwarded verbatim into the trap message) --
    // not necessarily the channel's native type, e.g. a client may PUT a DBR_STRING to a
    // DBR_DOUBLE channel. Always converted into pld->type (the channel's native type) so
    // old_value and new_value.value share one consistent representation.
    int newSrcCanonical = gate_dbr_to_dbf(pmessage->dbrType);
    long newCount = gate_convert_for_putlog(newSrcCanonical, pmessage->data, pmessage->no_elements,
                                             pld->type, &pld->new_value.value, maxElems);
    pld->new_size = pld->new_log_size = (int)newCount;
    epicsTimeGetCurrent(&pld->new_value.time);

    // Without an old value, there's nothing to be unchanged from.
    bool unchanged = entry->hasOldValue && gate_putlog_values_equal(*pld, canonical);
    if (wantText && !(textConfig == caPutLogOnChange && unchanged))
        gate_send_put_log(g_textSink, false, *entry, canonical, pld->is_array);
    if (wantJson && !(jsonConfig == caPutLogOnChange && unchanged))
        gate_send_put_log(g_jsonSink, true, *entry, canonical, pld->is_array);
    if (wantFile)
        gate_send_put_log_file(*entry, canonical, pld->is_array);
}
#endif // WITH_CAPUTLOG

// One route of a server: one pvlist line (ALLOW/ALIAS/DENY), or one entry of a server's JSON
// "pvs" list, or one gateAddPV/gateAddDeny command. Matching follows p4p's gateway (see
// match_routes_locked()): every pattern must match the whole name, a matching DENY always
// wins, and otherwise the last matching ALLOW/ALIAS route decides.
struct Route {
    std::string pattern;   // as given, for reports
    pcre2_code* re = NULL; // compiled as "(?:pattern)\z", PCRE2_ANCHORED: a full match
    bool deny = false;
    // ALLOW/ALIAS only:
    std::string client;    // empty: all of the server's clients, first to connect wins
    std::string asg = "DEFAULT";
    int asl = 0;
    std::string target;    // PCRE2 substitution ("$1"-style); empty: the downstream name
    // DENY only: empty = blanket deny; otherwise DENY FROM these peer IPv4 addresses
    // (network byte order), resolved from host names when the route was added.
    std::vector<unsigned int> denyAddrs;
    std::vector<std::string> denyHosts; // as given, for reports
    Route() = default;
    Route(const Route&) = delete;
    Route& operator=(const Route&) = delete;
    ~Route() { if (re) pcre2_code_free(re); }
};

// One downstream CA server: a set of interfaces rsrv listens on, on the server's own port, the
// upstream clients its routes may use, and its routes. Created before gateStart (which
// configures rsrv from all servers' interfaces) and never destroyed. A request belongs to the
// server that owns the rsrv interface (address and port) it came in through (see
// server_for_local()).
struct GateServer {
    std::string name;
    std::vector<std::string> interfaces;   // as configured
    std::vector<unsigned int> ifaceAddrs;  // resolved, network byte order; 0 = wildcard
    std::vector<std::string> clients;      // in configured order
    std::string beaconAddrList;
    bool autoBeacon = true;
    std::vector<std::string> ignoreAddrs;
    int port = 0;                          // 0: rsrv's default (default_server_port())
    // Its "EPICS_CA*" settings that rsrv has once for all servers (GateServerSpec::env).
    std::map<std::string, std::string> rsrvEnv;
    // Gets: answered from the cache ("getcache"), or forwarded to the IOC (the default, as in
    // p4p's gateway), at most one per PV and getHoldoff seconds (p4p's "getholdoff").
    std::atomic<bool> getCache{false};
    std::atomic<double> getHoldoff{0.0};
    // Guarded by routesMutex. A server whose routes were never configured (no "pvlist" or
    // "pvs", no route command) allows everything, as p4p's default pvlist ".* ALLOW";
    // once configured, even an empty list (e.g. after gateClearRoutes) denies everything.
    std::vector<std::shared_ptr<Route>> routes;
    bool explicitRoutes = false;
};
static std::map<std::string, std::unique_ptr<GateServer>> servers; // guarded by serversMutex
static std::mutex serversMutex;
static std::mutex routesMutex;

// Filled by gate_start() before rsrv starts, read-only afterwards. Keyed by (interface address,
// port), both as rsrv's interface TCP endpoint has them: network-order address (0 for the
// wildcard), host-order port. A server on rsrv's default port is keyed with port 0, as rsrv may
// have to move the default port to a random one if it's taken.
static std::atomic<bool> g_started{false};
typedef std::pair<unsigned int, unsigned short> IfaceKey;
static std::map<IfaceKey, GateServer*> g_ifaceServers;

// rsrv's default server port, by its own rule: EPICS_CAS_SERVER_PORT, else EPICS_CA_SERVER_PORT.
// An interface on any other port gets its own (a GATEWAY PATCH in the vendored rsrv).
static unsigned short default_server_port() {
    if (envGetConfigParamPtr(&EPICS_CAS_SERVER_PORT))
        return envGetInetPortConfigParam(&EPICS_CAS_SERVER_PORT, (unsigned short)CA_SERVER_PORT);
    return envGetInetPortConfigParam(&EPICS_CA_SERVER_PORT, (unsigned short)CA_SERVER_PORT);
}

static unsigned short effective_port(const GateServer& srv) {
    return srv.port ? (unsigned short)srv.port : default_server_port();
}

static GateServer* find_server(const std::string& name) {
    std::lock_guard<std::mutex> lock(serversMutex);
    auto it = servers.find(name);
    return it == servers.end() ? nullptr : it->second.get();
}

// The server owning the rsrv interface whose TCP endpoint is `local`:`localPort` (network-order
// address, host-order port; see gateShim.c's gate_current_client_addrs()): the server on that
// address and port, else the one on that address and rsrv's default port.
static GateServer* server_for_local(unsigned int local, unsigned short localPort) {
    if (!g_started.load(std::memory_order_acquire)) return nullptr;
    auto it = g_ifaceServers.find(IfaceKey(local, localPort));
    if (it == g_ifaceServers.end()) it = g_ifaceServers.find(IfaceKey(local, 0));
    return it == g_ifaceServers.end() ? nullptr : it->second;
}

// Metadata refresh is always async (ca_array_get_callback, never a blocking ca_pend_io call):
// this is triggered from a CA callback (ca_event_cb) that itself runs on libca's
// single callback-dispatch thread even in preemptive-callback mode -- blocking that thread on
// a wait that itself depends on that same thread processing more I/O just times out (tried
// this, it silently left gchan->meta stale/zeroed rather than working). So a DBE_PROPERTY
// event's downstream delivery is deferred: instead of notifying subscribers immediately with
// (possibly stale) metadata, ca_event_cb stashes the event and hands off to ca_meta_cb, which
// delivers it once the refresh actually lands.
struct MetaRefreshCtx {
    GateChannel* gchan;
    // Whose subscribers to notify once refreshed. Owning: the idle sweep may remove this
    // MaskSub from maskSubs (and cancel its subscription) while the refresh is outstanding.
    std::shared_ptr<GateChannel::MaskSub> msub;
    std::shared_ptr<GateData> data;
};

// Delivers the event a metadata refresh held back, whether the refresh worked or not.
static void deliver_after_refresh(MetaRefreshCtx* ctx) {
    if (ctx->msub && ctx->data) {
        std::lock_guard<std::mutex> lock(ctx->msub->mtx);
        size_t sz = ctx->data->data.size();
        for (auto usub : ctx->msub->userSubs) {
            if (!usub->enabled) continue;
            // This is the deferred delivery of the same upstream event ca_event_cb() already
            // counted as received -- only count it as a downstream post here, once per
            // subscriber it actually reaches.
            g_downstreamRate.record(sz);
            // See ca_event_cb()'s comment: hand ctx->data itself over as the "db_field_log"
            // argument so gate_get_count() serves this specific (deferred) event's own data.
            // The queue holds a shared_ptr to it, keeping it alive until actually delivered.
            gate_deliver(usub->queue, usub, usub->cb, usub->user_arg, usub->dbchan, ctx->data);
        }
    }
}

static void ca_meta_cb(struct event_handler_args args) {
    std::unique_ptr<MetaRefreshCtx> ctx((MetaRefreshCtx*)args.usr);
    if (args.status == ECA_NORMAL && args.dbr) {
        int dbf = gate_dbr_to_dbf(args.type);
        std::lock_guard<std::mutex> lock(ctx->gchan->metaMutex);
        gate_format_extract_meta(dbf, args.dbr, &ctx->gchan->meta);
    }
    deliver_after_refresh(ctx.get());
}

static void refresh_static_meta(GateChannel* gchan, chid ch, std::shared_ptr<GateChannel::MaskSub> pending_msub, std::shared_ptr<GateData> pending_data) {
    short native = ca_field_type(ch);
    short ctrl_type = (short)(native + 28); // DBR_CTRL_STRING(28) + native basic type (0..6)
    auto* ctx = new MetaRefreshCtx{gchan, std::move(pending_msub), std::move(pending_data)};
    CaContextGuard guard(gchan->caCtx);
    if (GATE_CA(F_META_GET, ca_array_get_callback(ctrl_type, 1, ch, ca_meta_cb, ctx)) != ECA_NORMAL) {
        // No refresh: the event is delivered with the metadata the gateway has. The property
        // watcher's own event updates it anyway.
        std::unique_ptr<MetaRefreshCtx> owned(ctx);
        deliver_after_refresh(ctx);
        return;
    }
    ca_flush_io();
}

// The property watcher's callback (see GATE_DATA_MASK's comment). Its DBR_CTRL_<native>
// events -- the initial one when the subscription is created, then one per upstream property
// change -- carry the channel's metadata themselves, so no separate get is needed.
static void ca_prop_cb(struct event_handler_args args) {
    GateChannel::PropWatch* pw = (GateChannel::PropWatch*)args.usr;
    GateChannel* gchan = pw->gchan;
    if (args.status != ECA_NORMAL || !args.dbr) return;
    g_upstreamRate.record(dbr_size_n(args.type, args.count));
    int dbf = gate_dbr_to_dbf(args.type);
    {
        std::lock_guard<std::mutex> lock(gchan->metaMutex);
        gate_format_extract_meta(dbf, args.dbr, &gchan->meta);
    }
    std::lock_guard<std::mutex> lock(gchan->readyMutex);
    if (!pw->released && !gchan->metaReady) {
        gchan->metaReady = true;
        gchan->update_ready_locked();
    }
}

// Upstream subscriptions are always created with type (DBR_TIME_STRING + native field type),
// regardless of the event mask or of what format downstream clients eventually request: this
// is what gives gate_get_count() real status/severity/timestamp to work with (see GateFormat.h).
static void ca_event_cb(struct event_handler_args args) {
    GateChannel::MaskSub* msub = (GateChannel::MaskSub*)args.usr;
    if (args.status != ECA_NORMAL) return;
    auto newData = std::make_shared<GateData>();
    newData->dbrType = args.type;
    newData->count = args.count;
    size_t sz = dbr_size_n(args.type, args.count);
    newData->data.assign((char*)args.dbr, (char*)args.dbr + sz);
    // One upstream update received, regardless of how many downstream clients it's fanned out
    // to below (that fan-out is what g_downstreamRate counts instead).
    g_upstreamRate.record(sz);
    if (msub->stsack) {
        newData->exact = true; // served as it is, to the DBR_STSACK_STRING monitors
    } else {
        int dbf = gate_dbr_to_dbf(args.type);
        gate_format_extract_time(dbf, args.dbr, &newData->status, &newData->severity, &newData->stamp);
    }
    // A DBR_STSACK_STRING event carries no properties to wait for (see refresh_static_meta()).
    bool isProperty = (msub->mask & DBE_PROPERTY) != 0 && !msub->stsack;
    {
        // See MaskSub::mtx's comment: setting lastData and delivering to the current
        // userSubs must happen as one atomic step (skipped here for a DBE_PROPERTY mask,
        // whose delivery is deferred to ca_meta_cb instead -- see below).
        std::lock_guard<std::mutex> lock(msub->mtx);
        msub->lastData = newData;
        if (!isProperty) {
            for (auto usub : msub->userSubs) {
                if (!usub->enabled) continue;
                g_downstreamRate.record(sz);
                // usub->cb is really rsrv's read_reply(pArg, dbChannel*, eventsRemaining,
                // db_field_log*): pass the real dbChannel* (not msub), eventsRemaining=0 (so
                // its `if (!eventsRemaining) cas_send_bs_msg(...)` actually flushes this event
                // promptly), and newData itself as the 4th ("db_field_log") argument -- read_reply
                // forwards it unchanged into dbChannel_get_count()/gate_get_count(), which must
                // use THIS event's own data instead of whatever's cached for the data
                // subscription (GATE_DATA_MASK): an event on another mask (e.g. a DBE_LOG-only
                // archive-deadband update) is generally not the data subscription's latest
                // one, so falling back to that cache silently delivers a different value or
                // status/severity than the event that triggered this delivery. Handing it to
                // the client's own queue (rather than calling read_reply() straight from this
                // upstream thread) is what keeps one slow client from stalling this whole
                // upstream circuit -- see GateClientQueue.
                gate_deliver(usub->queue, usub, usub->cb, usub->user_arg, usub->dbchan, newData);
            }
        }
    }
    if (msub->mask == GATE_DATA_MASK && !msub->stsack) {
        GateChannel* gchan = msub->gchan;
        std::lock_guard<std::mutex> lock(gchan->readyMutex);
        // A late event of a data subscription the sweep already cancelled must not mark the
        // channel ready: its successor (if any) has no cached data yet.
        if (!gchan->dataReady && !msub->released) {
            gchan->dataReady = true;
            gchan->update_ready_locked();
        }
    }
    if (isProperty) {
        // A property change may have altered limits/precision/units/enum strings upstream;
        // defer this event's delivery until the refreshed metadata actually lands (see
        // refresh_static_meta()'s comment) instead of notifying subscribers immediately with
        // what could still be the old cached values.
        refresh_static_meta(msub->gchan, msub->gchan->caChid, msub->shared_from_this(), newData);
    }
}

// Creates `msub`'s upstream CA subscription (type DBR_TIME_STRING + native) if it has none
// yet and the channel is connected; if not connected, ca_conn_cb() does it on connect.
// Caller holds gchan->maskMutex.
static void subscribe_mask_sub_locked(GateChannel* gchan, GateChannel::MaskSub* msub) {
    if (msub->caEvid || ca_state(gchan->caChid) != cs_conn) return;
    short native = ca_field_type(gchan->caChid);
    short time_type = (short)(native + 14); // DBR_TIME_STRING(14) + native basic type (0..6)
    if (msub->stsack) time_type = DBR_STSACK_STRING; // one string value, whatever the native type
    // Count 0 = autosize: the real upstream IOC then reports each event's actual
    // current element count (e.g. a waveform's NORD), not the fixed native max
    // (NELM). Requesting a fixed count instead pins every delivered GateData::count
    // at NELM (CA pads non-autosize subscriptions to the requested count with
    // zeros), permanently masking the real, current count from everything
    // downstream that reads it.
    CaContextGuard guard(gchan->caCtx);
    if (GATE_CA(F_SUBSCRIBE, ca_create_subscription(time_type, 0, gchan->caChid, msub->mask, ca_event_cb,
                                                    msub, &msub->caEvid)) != ECA_NORMAL) {
        msub->caEvid = NULL;
        gchan->subscribeFailed = true;
    }
    ca_flush_io();
}

// Returns the MaskSub for `select`, creating it (and, if connected, its upstream
// subscription) on first use. Used both for downstream-requested masks (gate_add_event) and
// for the data subscription (ensure_subscriptions_locked()). Caller holds gchan->maskMutex.
static std::shared_ptr<GateChannel::MaskSub> get_or_create_mask_sub_locked(GateChannel* gchan, unsigned int select,
                                                                         bool stsack = false) {
    unsigned int key = select | (stsack ? GATE_STSACK_KEY : 0u);
    auto it = gchan->maskSubs.find(key);
    if (it != gchan->maskSubs.end()) return it->second;
    auto msub = std::make_shared<GateChannel::MaskSub>();
    msub->mask = select;
    msub->stsack = stsack;
    msub->gchan = gchan;
    gchan->maskSubs[key] = msub;
    subscribe_mask_sub_locked(gchan, msub.get());
    return msub;
}

// Whether a monitor (other than a DBR_STSACK_STRING one, which carries no properties) uses
// the channel: the property watcher is needed for its events' metadata. Caller holds
// gchan->maskMutex.
static bool has_monitors_locked(GateChannel* gchan) {
    for (auto& kv : gchan->maskSubs) {
        if (kv.second->stsack) continue;
        std::lock_guard<std::mutex> lock(kv.second->mtx);
        if (!kv.second->userSubs.empty()) return true;
    }
    return false;
}

// Creates the property watcher if there is none and the channel is connected; true if this
// created one. Caller holds gchan->maskMutex.
static bool ensure_watcher_locked(GateChannel* gchan) {
    if (gchan->propWatch || ca_state(gchan->caChid) != cs_conn) return false;
    auto pw = std::make_shared<GateChannel::PropWatch>();
    pw->gchan = gchan;
    short ctrl_type = (short)(ca_field_type(gchan->caChid) + 28); // DBR_CTRL_STRING(28) + native
    CaContextGuard guard(gchan->caCtx);
    bool made = GATE_CA(F_PROP_SUBSCRIBE, ca_create_subscription(ctrl_type, 1, gchan->caChid,
                        DBE_PROPERTY, ca_prop_cb, pw.get(), &pw->caEvid)) == ECA_NORMAL;
    if (made) {
        gchan->propWatch = pw;
    } else {
        // No metadata will come for now: don't make claims wait for it. The sweep retries.
        gchan->subscribeFailed = true;
        std::lock_guard<std::mutex> lock(gchan->readyMutex);
        gchan->metaReady = true;
        gchan->update_ready_locked();
    }
    ca_flush_io();
    return made;
}

// Brings a channel's upstream subscriptions up to its current state: once connected, every
// MaskSub gets its upstream subscription; the data subscription and property watcher exist
// while needs_data(), and the watcher also while a monitor uses the channel. Called on claim,
// on (re)connect, on a get mode change and by the retry; the opposite direction is
// sweep_idle_subscriptions()'s job. Caller holds gchan->maskMutex.
static void ensure_subscriptions_locked(GateChannel* gchan) {
    if (ca_state(gchan->caChid) != cs_conn) return;
    bool data = needs_data(gchan);
    // The watcher first: the channel is only ready once both have delivered (see
    // GateChannel::ready).
    if (data || (gchan->downstreamRefs.load() > 0 && has_monitors_locked(gchan)))
        ensure_watcher_locked(gchan);
    if (data) get_or_create_mask_sub_locked(gchan, GATE_DATA_MASK);
    for (auto& kv : gchan->maskSubs) subscribe_mask_sub_locked(gchan, kv.second.get());
}

// Signaled by gate_shutdown() to stop the sweep thread early, and by ca_conn_cb() to have it
// forward an upstream disconnect right away; the thread signals g_sweepDone once it has exited
// its loop.
static epicsEventId g_sweepWake;
static epicsEventId g_sweepDone;

// Restarts rsrv's fast beacon sequence (a GATEWAY PATCH in the vendored online_notify.c),
// which downstream clients take as a server (re)appearing: they search for their disconnected
// channels at once instead of waiting for their search backoff. At most one per
// g_reconnectInhibit (one makes clients search for minutes anyway): one requested sooner is
// remembered and sent by the sweep thread once the inhibit time has passed
// (send_deferred_beacon_anomaly()), however many reconnects were requested meanwhile.
static std::mutex g_beaconMutex;
static bool g_beaconSent = false;      // any anomaly sent yet
static bool g_beaconDeferred = false;  // one requested within the inhibit time
static std::chrono::steady_clock::time_point g_beaconLast;

// Caller holds g_beaconMutex.
static bool beacon_inhibited_locked(std::chrono::steady_clock::time_point now) {
    return g_beaconSent &&
           now - g_beaconLast < std::chrono::duration<double>(g_reconnectInhibit.load());
}

static void request_beacon_anomaly() {
    if (!g_started.load(std::memory_order_acquire)) return;
    auto now = std::chrono::steady_clock::now();
    {
        std::lock_guard<std::mutex> lock(g_beaconMutex);
        if (beacon_inhibited_locked(now)) {
            g_beaconDeferred = true;
            return;
        }
        g_beaconSent = true;
        g_beaconDeferred = false;
        g_beaconLast = now;
    }
    rsrv_gate_beacon_anomaly();
}

// A route or the access security file changed while serving (gateAddPV and the other route
// commands, gateLoadPVList, gateLoadAccess, gateLoadConfig): names hidden before may be
// served now, and clients still searching for them find them at once after a beacon anomaly,
// as with the classic Gateway, which sent one after rereading its pvlist and access file.
// Taken by the sweep thread, so that all changes of one command (or of a script's commands
// run in a row) give one anomaly, not one now and another after the reconnect inhibit time.
static std::atomic<bool> g_configChanged{false};

static void config_changed() {
    if (g_started.load(std::memory_order_acquire)) g_configChanged = true;
}

// Called once per sweep.
static void send_deferred_beacon_anomaly() {
    auto now = std::chrono::steady_clock::now();
    {
        std::lock_guard<std::mutex> lock(g_beaconMutex);
        if (!g_beaconDeferred || beacon_inhibited_locked(now)) return;
        g_beaconDeferred = false;
        g_beaconLast = now;
    }
    rsrv_gate_beacon_anomaly();
}

static void ca_conn_cb(struct connection_handler_args args) {
    if (g_shuttingDown) return;
    GateChannel* gchan = (GateChannel*)ca_puser(args.chid);
    bool reconnected = false;
    {
        std::lock_guard<std::mutex> lock(channelsMutex);
        if (args.op == CA_OP_CONN_UP) {
            reconnected = gchan->everConnected;
            gchan->everConnected = true;
            gchan->disconnectPending = false; // back before the sweep got to it
        } else {
            gchan->disconnectedAt = std::chrono::steady_clock::now();
            gchan->disconnectPending = true;
        }
    }
    if (args.op != CA_OP_CONN_UP) epicsEventSignal(g_sweepWake);
    if (reconnected) request_beacon_anomaly();
    if (args.op == CA_OP_CONN_UP) {
        // libca re-establishes existing subscriptions by itself after a reconnect; this only
        // creates those that couldn't be created while disconnected.
        {
            std::lock_guard<std::mutex> lock(gchan->maskMutex);
            ensure_subscriptions_locked(gchan);
        }
        {
            // For gate_wait_channel_ready()'s unclaimed case, which only waits for a connection.
            std::lock_guard<std::mutex> lock(gchan->readyMutex);
            gchan->readyCv.notify_all();
        }
        {
            // For a claim waiting for the first of several candidate clients to connect.
            std::lock_guard<std::mutex> lock(g_connMutex);
            g_connCv.notify_all();
        }
    }
    // A connection-state transition is itself an upstream-originated event (no value payload,
    // hence size 0 -- it doesn't contribute to the upstream volume rate, only the event rate).
    g_upstreamRate.record(0);
    // Either direction can move the "connected"/"active"/"inactive" statistics PVs.
    notify_stats_changed();
}

static bool is_connected(const GateChannel* c) {
    return c->caChid && ca_state(c->caChid) == cs_conn;
}

// Clears channels already erased from `channels` (under channelsMutex, so nothing can find,
// bind or count them any more). Called without any gateway lock held: ca_clear_channel() waits
// for the channel's callbacks in progress, and ca_conn_cb() takes channelsMutex through
// notify_stats_changed().
static void drop_unused_channels(std::vector<std::shared_ptr<GateChannel>>& unused) {
    if (unused.empty()) return;
    for (auto& c : unused) {
        CaContextGuard guard(c->caCtx);
        ca_clear_channel(c->caChid);
        ca_flush_io();
    }
    unused.clear();
    notify_stats_changed(); // "pvtotal"/"connected"/"inactive" may have changed
}

// Disconnects the downstream channels of upstream channels that went down (ca_conn_cb() sets
// disconnectPending and wakes the sweep thread), unless they came back meanwhile. The vendored
// rsrv (GATEWAY PATCH, rsrv_gate_disconnect_channels()) only flags them here; each client's
// own thread then tells the client, which forgets the channel and searches for it again --
// answered once the upstream channel is back -- and releases its claim. Called with no gateway
// lock held: rsrv calls gate_dbchannel_on_upstream() under its own locks.
static void forward_disconnects() {
    std::vector<std::shared_ptr<GateChannel>> down;
    {
        std::lock_guard<std::mutex> lock(channelsMutex);
        for (auto& kv : channels) {
            GateChannel* c = kv.second.get();
            if (!c->disconnectPending) continue;
            c->disconnectPending = false;
            if (!is_connected(c) && c->downstreamRefs.load() > 0) down.push_back(kv.second);
        }
    }
    for (auto& c : down) rsrv_gate_disconnect_channels(gate_dbchannel_on_upstream, c.get());
}

// Whether the sweep removes an unclaimed channel now (caller holds channelsMutex, and has
// checked that nothing claims or is about to claim it).
static bool channel_expired_locked(const GateChannel* c, std::chrono::steady_clock::time_point now) {
    auto secs = [](double s) { return std::chrono::duration<double>(s); };
    if (is_connected(c)) {
        // Only ever searched for: nobody connected to it after finding it.
        if (!c->bound) return now - c->lastTouched >= secs(g_unsubscribeDelay.load());
        double t = g_inactiveTimeout.load();
        return t > 0 && now - c->idleSince >= secs(t);
    }
    if (c->everConnected) {
        double t = g_disconnectTimeout.load();
        return t > 0 && now - c->disconnectedAt >= secs(t);
    }
    double t = g_deadTimeout.load();
    return t > 0 && now - c->createdAt >= secs(t);
}

// Cancels upstream subscriptions that have gone unused for g_unsubscribeDelay: a MaskSub with
// no downstream subscribers left, and the data subscription plus property watcher of a channel
// no downstream client claims any more. Without this, one client merely looking at a PV once
// left the gateway receiving its updates for good -- for a waveform/image PV, the full frame
// stream. The channel itself stays connected ("inactive" in the statistics PVs); claiming it
// again recreates the subscriptions, and the claim waits for fresh data as for a new channel.
//
// "Unused" is sampled once per sweep, so a subscription only in use between two sweeps can be
// cancelled up to one sweep interval early. ca_clear_subscription() is called with none of the
// gateway's locks held: it waits for the context's callbacks in progress to finish, and
// ca_conn_cb()/ca_event_cb() take maskMutex/msub->mtx/readyMutex. Holding the removed
// MaskSubs' shared_ptrs until it has returned keeps a callback still running for one of them
// from touching freed memory.
//
// It also removes upstream channels nothing claims once they have expired (see
// channel_expired_locked()): one only ever searched for (gate_channel_exists()) once nobody has
// searched for it for g_unsubscribeDelay (a client found the name but never connected to it),
// one bound to views after g_inactiveTimeout unclaimed, a disconnected one after
// g_disconnectTimeout, and one that never connected once it has existed for g_deadTimeout (a
// slowly connecting PV must get longer than the unsubscribe delay, or with a short delay its
// upstream search would restart on every downstream search and it could never be found, while
// names no IOC serves must not accumulate, each with its own upstream search, for good). Its
// views go with it; drop_unused_channels() clears it.
static void sweep_idle_subscriptions() {
    forward_disconnects();
    if (g_configChanged.exchange(false)) request_beacon_anomaly();
    send_deferred_beacon_anomaly();
    auto now = std::chrono::steady_clock::now();
    auto delay = std::chrono::duration<double>(g_unsubscribeDelay.load());
    std::vector<std::shared_ptr<GateChannel>> chans;
    std::vector<std::shared_ptr<GateChannel>> unused;
    std::vector<std::unique_ptr<GateView>> unusedViews;
    {
        std::lock_guard<std::mutex> lock(channelsMutex);
        chans.reserve(channels.size());
        std::set<const GateChannel*> removed;
        for (auto it = channels.begin(); it != channels.end(); ) {
            GateChannel* c = it->second.get();
            if (c->probeRefs == 0 && c->pendingClaims == 0 && c->downstreamRefs.load() == 0 &&
                    channel_expired_locked(c, now)) {
                if (c->bound) removed.insert(c);
                unused.push_back(it->second);
                it = channels.erase(it);
                continue;
            }
            chans.push_back(it->second);
            ++it;
        }
        // Their views: nothing holds one without a claim (downstreamRefs/pendingClaims).
        if (!removed.empty()) {
            for (auto it = views.begin(); it != views.end(); ) {
                if (removed.count(std::get<2>(it->first))) {
                    unusedViews.push_back(std::move(it->second));
                    it = views.erase(it);
                } else {
                    ++it;
                }
            }
        }
    }
    for (auto& v : unusedViews) {
        if (!v->asMember) continue; // access security wasn't active when it was made
        long status = asRemoveMember(&v->asMember);
        if (status && status != S_asLib_asNotActive)
            errlogPrintf("gateway: asRemoveMember('%s') failed (status=%ld)\n", v->name.c_str(), status);
    }
    unusedViews.clear();
    drop_unused_channels(unused);
    for (auto& gchan : chans) {
        std::vector<std::shared_ptr<GateChannel::MaskSub>> dropped;
        std::shared_ptr<GateChannel::PropWatch> propWatch;
        {
            std::lock_guard<std::mutex> lock(gchan->maskMutex);
            // Checked under maskMutex: gate_channel_claim() increments it before taking
            // maskMutex to recreate the subscriptions, so a claim racing this sweep either
            // keeps the data subscription here or recreates it right after.
            bool needsData = needs_data(gchan.get());
            for (auto it = gchan->maskSubs.begin(); it != gchan->maskSubs.end(); ) {
                auto msub = it->second;
                bool idle;
                {
                    std::lock_guard<std::mutex> l(msub->mtx);
                    idle = msub->userSubs.empty();
                }
                if (msub->mask == GATE_DATA_MASK && !msub->stsack) idle = idle && !needsData;
                if (!idle) {
                    msub->idle = false;
                    ++it;
                    continue;
                }
                if (!msub->idle) {
                    msub->idle = true;
                    msub->idleSince = now;
                }
                if (now - msub->idleSince < delay) {
                    ++it;
                    continue;
                }
                if (msub->mask == GATE_DATA_MASK && !msub->stsack) {
                    std::lock_guard<std::mutex> l(gchan->readyMutex);
                    msub->released = true;
                    gchan->ready = gchan->dataReady = false;
                }
                dropped.push_back(msub);
                it = gchan->maskSubs.erase(it);
            }
            // The property watcher goes with the last subscription it serves (they had their
            // unsubscribe delay), unless the cache still needs it.
            bool served = needsData || gchan->pendingMonitors > 0;
            for (auto& kv : gchan->maskSubs) served = served || !kv.second->stsack;
            if (gchan->propWatch && !served) {
                propWatch.swap(gchan->propWatch);
                std::lock_guard<std::mutex> l(gchan->readyMutex);
                propWatch->released = true;
                gchan->ready = gchan->metaReady = false;
            }
        }
        if (dropped.empty() && !propWatch) continue;
        // Holding `dropped` and `propWatch` until the subscriptions are cleared keeps a callback
        // still running for one of them from touching freed memory.
        CaContextGuard guard(gchan->caCtx);
        for (auto& msub : dropped)
            if (msub->caEvid) ca_clear_subscription(msub->caEvid);
        if (propWatch) ca_clear_subscription(propWatch->caEvid);
        ca_flush_io();
    }
}

// Retries the upstream subscriptions that couldn't be created (libca refused the request),
// about once a second: a downstream monitor's, or a claimed channel's data subscription or
// property watcher. Otherwise a monitor would get no updates, and claims would wait in vain,
// until the channel reconnected or was claimed again. A subscription the IOC answers with an
// error status isn't one of them: it exists, and an IOC goes on sending its updates.
static void retry_failed_subscriptions() {
    std::vector<std::shared_ptr<GateChannel>> failed;
    {
        std::lock_guard<std::mutex> lock(channelsMutex);
        for (auto& kv : channels)
            if (kv.second->subscribeFailed.exchange(false)) failed.push_back(kv.second);
    }
    for (auto& gchan : failed) {
        // Not connected: ca_conn_cb() subscribes on the connect.
        std::lock_guard<std::mutex> lock(gchan->maskMutex);
        ensure_subscriptions_locked(gchan.get());
    }
}

static void sweep_thread(void*) {
    for (;;) {
        epicsEventWaitWithTimeout(g_sweepWake, 1.0);
        if (g_shuttingDown) break;
        sweep_idle_subscriptions();
        retry_failed_subscriptions();
    }
    epicsEventSignal(g_sweepDone);
}

// Declared in libca's internal udpiiu.h; exported by libca in all supported Base versions
// (calling convention: epicsStdCall on 7.0, epicsShareAPI on 3.15; empty except on Windows).
#if defined(epicsStdCall)
#  define GATE_LIBCA_CALL epicsStdCall
#elif defined(epicsShareAPI)
#  define GATE_LIBCA_CALL epicsShareAPI
#else
#  define GATE_LIBCA_CALL
#endif
void GATE_LIBCA_CALL caStartRepeaterIfNotInstalled(unsigned repeaterPort);

// The gateway changes the environment while running (GateClient's EnvGuard, gate_start()),
// which races with any other thread's getenv(): setenv() of a new variable and unsetenv() can
// move the environment array under it (seen as a SIGSEGV in getenv()). The one such thread is
// the CA repeater libca starts in this process when it can't start the caRepeater executable:
// it reads EPICS_CAS_BEACON_ADDR_LIST/EPICS_CA_ADDR_LIST right after starting, i.e. at a random
// moment after the first upstream client was created. So start it now, while nothing changes
// the environment, and wait until it answers a registration (REPEATER_CONFIRM), which it only
// does from its main loop, after those reads. A caRepeater process answers as well.
// Not on Base 3.15: its libca starts no repeater thread where it can spawn processes, and its
// repeater doesn't read those variables; with no repeater running, the wait just took 5 s.
static void wait_for_ca_repeater() {
#if !EPICS_VERSION_AT_LEAST(7,0,0,0)
    return;
#endif
    unsigned short port = envGetInetPortConfigParam(&EPICS_CA_REPEATER_PORT,
                                                    (unsigned short)CA_REPEATER_PORT);
    caStartRepeaterIfNotInstalled(port);
    SOCKET sock = epicsSocketCreate(AF_INET, SOCK_DGRAM, 0);
    if (sock == INVALID_SOCKET) return;
    osiSockAddr to;
    memset(&to, 0, sizeof(to));
    to.ia.sin_family = AF_INET;
    to.ia.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    to.ia.sin_port = htons(port);
    caHdr msg;
    memset(&msg, 0, sizeof(msg));
    msg.m_cmmd = htons(REPEATER_REGISTER);
    msg.m_available = htonl(INADDR_LOOPBACK);
    bool confirmed = false;
    for (int i = 0; i < 50 && !confirmed; i++) { // 5 s
        sendto(sock, (const char*)&msg, sizeof(msg), 0, &to.sa, sizeof(to.ia));
        fd_set fds;
        FD_ZERO(&fds);
        FD_SET(sock, &fds);
        struct timeval tmo = {0, 100000};
        while (!confirmed && select((int)sock + 1, &fds, NULL, NULL, &tmo) > 0) {
            caHdr reply;
            int n = recv(sock, (char*)&reply, sizeof(reply), 0);
            confirmed = n >= (int)sizeof(reply) && ntohs(reply.m_cmmd) == REPEATER_CONFIRM;
            tmo.tv_sec = 0;
            tmo.tv_usec = 0;
        }
    }
    epicsSocketDestroy(sock);
    if (!confirmed)
        errlogPrintf("gateway: warning: no CA repeater answered on port %u\n", port);
}

extern "C" {
// Every upstream CA client context belongs to a GateClient (gate_create_client_cmd), and every
// libca call selects the right one -- see CaContextGuard. Starts the CA repeater (see
// wait_for_ca_repeater()) and the idle-subscription sweep.
void gate_init(void) {
    wait_for_ca_repeater();
    g_sweepWake = epicsEventMustCreate(epicsEventEmpty);
    g_sweepDone = epicsEventMustCreate(epicsEventEmpty);
    epicsThreadCreate("gateSweep", epicsThreadPriorityLow,
                      epicsThreadGetStackSize(epicsThreadStackMedium), sweep_thread, NULL);
}

// Called by main() once iocsh() returns; main() then runs Base's epicsAtExit handlers and
// leaves via _Exit() without running static destructors (see there). Stops our own background
// activity (sweep thread, rate timer) and nothing else: rsrv has no shutdown, so its server,
// per-client and queue-reader threads keep serving downstream requests until the process ends,
// and every one of those can reach libca (a put, a new claim's ca_create_channel(), a new
// monitor's ca_create_subscription(), ca_state() in a statistics getter). The upstream CA
// contexts therefore stay alive until _Exit(), which closes their circuits like any other
// socket. (They used to be destroyed here, leaving every chid dangling while rsrv still used
// them; libca registers no exit handlers, so nothing else tears them down.) g_shuttingDown
// stops notify_stats_changed() and ca_conn_cb() from doing work nobody will see.
void gate_shutdown(void) {
    if (g_shuttingDown.exchange(true)) return;
    if (g_sweepWake) {
        epicsEventSignal(g_sweepWake);
        epicsEventMustWait(g_sweepDone);
    }
    // epicsTimer::destroy() waits for an expire() in progress on the timer queue's thread.
    delete g_rateStatsTimer;
    g_rateStatsTimer = nullptr;
}


// The outcome of matching a downstream name against a server's routes.
struct RouteMatch {
    bool allowed = false;
    std::string upstream; // name to search for upstream (ALIAS target applied)
    std::string client;   // empty: any of the server's clients
    std::string asg = "DEFAULT";
    int asl = 0;
};

// p4p's PVList.compute(), on this server's routes: if any DENY route matches (a blanket one, or
// a DENY FROM listing the requesting peer's address), the name is denied. Otherwise the last
// matching ALLOW/ALIAS route decides, and with none matching the name is denied too -- except
// that a server whose routes were never configured allows everything (p4p's default pvlist
// ".* ALLOW").
// `peer` is the requesting client's IPv4 address (network byte order), 0 if unknown.
static RouteMatch match_routes_locked(const GateServer* srv, const char* name, unsigned int peer) {
    RouteMatch result;
    if (!srv->explicitRoutes) {
        result.allowed = true;
        result.upstream = name;
        return result;
    }
    const Route* allow = nullptr;
    size_t len = strlen(name);
    for (const auto& rp : srv->routes) {
        const Route& route = *rp;
        pcre2_match_data* md = pcre2_match_data_create_from_pattern(route.re, NULL);
        int rc = pcre2_match(route.re, (PCRE2_SPTR)name, len, 0, 0, md, NULL);
        pcre2_match_data_free(md);
        if (rc < 0) continue;
        if (route.deny) {
            if (route.denyAddrs.empty()) return result;
            for (unsigned int a : route.denyAddrs)
                if (peer && a == peer) return result;
        } else {
            allow = &route;
        }
    }
    if (!allow) return result;
    result.upstream = name;
    if (!allow->target.empty()) {
        PCRE2_UCHAR outbuf[512];
        PCRE2_SIZE outlen = sizeof(outbuf) / sizeof(PCRE2_UCHAR);
        int rc = pcre2_substitute(allow->re, (PCRE2_SPTR)name, len, 0,
                                  PCRE2_SUBSTITUTE_UNSET_EMPTY, NULL, NULL,
                                  (PCRE2_SPTR)allow->target.c_str(), allow->target.size(),
                                  outbuf, &outlen);
        if (rc < 0) {
            // The target itself was checked (gate_check_target()), so e.g. a name too long for
            // outbuf: deny rather than guess.
            PCRE2_UCHAR msg[128];
            pcre2_get_error_message(rc, msg, sizeof(msg));
            errlogPrintf("gateway: route '%s': target '%s' failed for '%s' (%s), denying\n",
                         allow->pattern.c_str(), allow->target.c_str(), name, (const char*)msg);
            return result;
        }
        result.upstream.assign((const char*)outbuf, outlen);
    }
    result.allowed = true;
    result.client = allow->client;
    result.asg = allow->asg;
    result.asl = allow->asl;
    return result;
}

// Matches `name` on `srv`, then lists the upstream clients that may serve it: the route's own
// client if it names one, else all of the server's clients, in configured order. Unknown
// clients are skipped (gate_add_pv_cmd()/gateCreateServer warned about them).
static bool resolve_route(const GateServer* srv, const char* name, unsigned int peer,
                          RouteMatch& m, std::vector<std::string>& candidates) {
    {
        std::lock_guard<std::mutex> lock(routesMutex);
        m = match_routes_locked(srv, name, peer);
    }
    if (!m.allowed) return false;
    if (!m.client.empty()) candidates.push_back(m.client);
    else candidates = srv->clients;
    return !candidates.empty();
}

// Finds the upstream channel for (client, upstream), creating it -- which starts the upstream
// search and connect -- if there is none. Caller holds channelsMutex. Returns null if the
// client doesn't exist; sets `created` if a new channel was made (the caller must then flush
// the client's context and notify the statistics, after releasing channelsMutex).
static std::shared_ptr<GateChannel> get_channel_locked(const std::string& client,
                                                       const std::string& upstream, bool& created) {
    auto it = channels.find(ChannelKey(client, upstream));
    if (it != channels.end()) {
        it->second->lastTouched = std::chrono::steady_clock::now();
        return it->second;
    }
    auto cit = clients.find(client);
    if (cit == clients.end() || !cit->second->getCtx()) return nullptr;
    auto gchan = std::make_shared<GateChannel>(client, upstream, cit->second->getCtx());
    channels[ChannelKey(client, upstream)] = gchan;
    created = true;
    return gchan;
}

// The first of the candidates' existing channels for `upstream` that is connected, in
// candidate order, without creating any. Search and claim use it before get_channel_locked():
// once one client serves the name, there's no reason to (re)create channels on the others --
// they could never connect, and would search upstream until the dead timeout. Caller holds
// channelsMutex.
static std::shared_ptr<GateChannel> find_connected_locked(const std::vector<std::string>& candidates,
                                                          const std::string& upstream) {
    for (const auto& c : candidates) {
        auto it = channels.find(ChannelKey(c, upstream));
        if (it != channels.end() && is_connected(it->second.get())) {
            it->second->lastTouched = std::chrono::steady_clock::now();
            return it->second;
        }
    }
    return nullptr;
}

static void flush_new_channels(const std::vector<std::shared_ptr<GateChannel>>& created) {
    if (created.empty()) return;
    for (auto& c : created) {
        CaContextGuard guard(c->caCtx);
        ca_flush_io();
    }
    notify_stats_changed(); // a new channel changes "pvtotal"
}

// The view for (srv, name, chan, asg, asl), created on first use. Caller holds channelsMutex.
static GateView* get_view_locked(GateServer* srv, const std::string& name,
                                 const std::shared_ptr<GateChannel>& chan, const RouteMatch& m) {
    ViewKey key(srv, name, chan.get(), m.asg, m.asl);
    auto it = views.find(key);
    if (it != views.end()) return it->second.get();
    std::unique_ptr<GateView> view(new GateView());
    view->server = srv;
    view->name = name;
    view->chan = chan;
    view->asg = m.asg;
    view->asl = m.asl;
    // asLib keeps the group name pointer (asAddMember() doesn't copy it, and asInitialize()
    // compares it on every reload): the view's own copy, never moved, not the caller's.
    long as_status = asAddMember(&view->asMember, view->asg.c_str());
    if (as_status && as_status != S_asLib_asNotActive)
        errlogPrintf("gateway: asAddMember('%s', as_group='%s') failed (status=%ld)\n",
                     name.c_str(), m.asg.c_str(), as_status);
    chan->bound = true;
    GateView* raw = view.get();
    views[key] = std::move(view);
    return raw;
}

// The view a claim gets (see GateChannel::pendingClaims). Caller holds channelsMutex.
static GateView* claim_view_locked(GateServer* srv, const std::string& name,
                                   const std::shared_ptr<GateChannel>& chan, const RouteMatch& m) {
    GateView* view = get_view_locked(srv, name, chan, m);
    if (view->claims == 0) view->cacheCounted = srv->getCache.load();
    chan->pendingClaims++;
    chan->idleSince = std::chrono::steady_clock::now();
    return view;
}

// A statistics PV of that name visible on `srv`, if any.
static GateStatEntry* find_stat(const GateServer* srv, const char* name) {
    std::lock_guard<std::mutex> lock(statEntriesMutex);
    auto it = statEntries.find(name);
    if (it == statEntries.end() || !it->second->servers.count(srv)) return nullptr;
    return it->second.get();
}

// Once a claim has bound `winner`, the other candidates for the same upstream name that haven't
// connected have nothing left to find: erases them from `channels` into `losers`, for
// drop_unused_channels(), unless something else uses them (bound by another view, or waited on
// by another claim). Connected ones are left to the sweep, like any unclaimed channel. Caller
// holds channelsMutex.
static void take_losers_locked(const std::vector<std::shared_ptr<GateChannel>>& chans,
                               const GateChannel* winner,
                               std::vector<std::shared_ptr<GateChannel>>& losers) {
    for (const auto& ch : chans) {
        if (ch.get() == winner || ch->bound || ch->probeRefs > 0 || is_connected(ch.get())) continue;
        auto it = channels.find(ChannelKey(ch->clientName, ch->upstreamName));
        if (it == channels.end() || it->second != ch) continue; // already removed
        channels.erase(it);
        losers.push_back(ch);
    }
}

// How long a claim waits for the first of several candidate clients to connect, matching
// gate_wait_channel_ready()'s budget.
static const std::chrono::seconds CLAIM_CONNECT_TIMEOUT(10);

// The claim path (gateShim.c's dbNameToAddr()/dbChannel_create(), on the requesting client's
// TCP thread): `local` is the address the request arrived on, which selects the server, and
// `peer` the client's address, for DENY FROM. Routes are re-evaluated on every claim, so a
// route edited at runtime applies to the next claim.
//
// With one candidate client, its channel is bound at once (gate_wait_channel_ready() then
// waits for data). With several -- a route without a client on a server with several -- the
// first candidate already connected wins, in configured order, and the others' unconnected
// channels are cleared; if none is connected, the claim starts all of them and waits for the
// first to connect, as p4p's gateway searches all of a server's clients. Usually a UDP search
// has already started them (gate_channel_exists()).
void* gate_create_channel_for_client(const char* name, unsigned int local, unsigned short localPort,
                                     unsigned int peer) {
    GateServer* srv = server_for_local(local, localPort);
    if (!srv) return NULL;
    if (GateStatEntry* stat = find_stat(srv, name)) return (void*)stat;

    RouteMatch m;
    std::vector<std::string> candidates;
    if (!resolve_route(srv, name, peer, m, candidates)) return NULL;

    std::vector<std::shared_ptr<GateChannel>> created;
    std::vector<std::shared_ptr<GateChannel>> chans;
    std::vector<std::shared_ptr<GateChannel>> losers;
    GateView* view = nullptr;
    {
        std::lock_guard<std::mutex> lock(channelsMutex);
        if (candidates.size() > 1) {
            // One client already serves the name: bind it, create nothing on the others, and
            // clear their channels an earlier search left still connecting.
            if (auto ch = find_connected_locked(candidates, m.upstream)) {
                view = claim_view_locked(srv, name, ch, m);
                std::vector<std::shared_ptr<GateChannel>> existing;
                for (const auto& c : candidates) {
                    auto it = channels.find(ChannelKey(c, m.upstream));
                    if (it != channels.end()) existing.push_back(it->second);
                }
                take_losers_locked(existing, ch.get(), losers);
            }
        }
        if (!view) {
            for (const auto& c : candidates) {
                bool isNew = false;
                auto ch = get_channel_locked(c, m.upstream, isNew);
                if (!ch) continue;
                if (isNew) created.push_back(ch);
                chans.push_back(ch);
            }
            if (chans.size() == 1)
                view = claim_view_locked(srv, name, chans[0], m);
            else
                for (auto& ch : chans) ch->probeRefs++; // none connected: wait below
        }
    }
    flush_new_channels(created);
    drop_unused_channels(losers);
    if (view || chans.empty()) return (void*)view;

    // Several candidates, none connected yet: wait for the first. probeRefs keeps the sweep
    // from removing (and clearing the chid of) any of them meanwhile.
    {
        std::unique_lock<std::mutex> lk(g_connMutex);
        g_connCv.wait_for(lk, CLAIM_CONNECT_TIMEOUT, [&]{
            for (auto& ch : chans) if (is_connected(ch.get())) return true;
            return false;
        });
    }
    {
        std::lock_guard<std::mutex> lock(channelsMutex);
        for (auto& ch : chans) {
            if (!view && is_connected(ch.get())) view = claim_view_locked(srv, name, ch, m);
            ch->probeRefs--;
            ch->lastTouched = std::chrono::steady_clock::now();
        }
        if (view) take_losers_locked(chans, view->chan.get(), losers);
    }
    drop_unused_channels(losers);
    return (void*)view;
}

// The search path's yes/no answer (gateShim.c's dbChannelTest(), from rsrv's UDP and TCP
// search handlers). Answers yes only once an upstream channel for the name is connected through
// one of the route's candidate clients; until then it starts them (if not already started) and
// answers no, and the client's own search retries find it connected -- the behavior of p4p's
// gateway and of the old CA Gateway, so a name is never advertised that no IOC serves.
// A channel created here that no claim ever binds is removed by the sweep once nobody has
// searched for it for gateSetUnsubscribeDelay seconds; no subscription is made before a claim.
int gate_channel_exists(const char* name, unsigned int local, unsigned short localPort, unsigned int peer) {
    g_searchRate.record(0);
    GateServer* srv = server_for_local(local, localPort);
    if (!srv) return 0;
    if (find_stat(srv, name)) return 1;

    RouteMatch m;
    std::vector<std::string> candidates;
    if (!resolve_route(srv, name, peer, m, candidates)) return 0;

    std::vector<std::shared_ptr<GateChannel>> created;
    bool found = false;
    {
        std::lock_guard<std::mutex> lock(channelsMutex);
        if (find_connected_locked(candidates, m.upstream)) return 1;
        for (const auto& c : candidates) {
            bool isNew = false;
            auto ch = get_channel_locked(c, m.upstream, isNew);
            if (!ch) continue;
            if (isNew) created.push_back(ch);
            if (is_connected(ch.get())) found = true;
        }
    }
    flush_new_channels(created);
    return found ? 1 : 0;
}

// Waits briefly for the data subscription's first event, so a channel a downstream client is
// claiming doesn't come back "connected" while still guaranteed to fail every get/monitor
// request until the async upstream connect+subscribe happens to land later -- the common
// case in short-lived test fixtures, where every test starts against a cold gateway, and
// after the idle sweep cancelled an inactive channel's subscriptions. Must be called after
// gate_channel_claim(), which is what creates that subscription. An unclaimed channel (e.g.
// gateShim.c's dbNameToAddr()) has no data subscription, so only its connection is waited for.
// Gives up after a few seconds regardless (e.g. the upstream PV doesn't exist) rather than
// blocking this thread forever.
void gate_wait_channel_ready(void* handle) {
    if (is_stat_handle(handle)) return; // no async upstream connect to wait for
    GateChannel* gchan = ((GateView*)handle)->chan.get();
    std::unique_lock<std::mutex> lock(gchan->readyMutex);
    // 10s to match this test suite's own standard wait budget (cond.wait(timeout=10.0)),
    // rather than a shorter, arbitrary value that starts timing out under real system load.
    // Without needs_data() (a server forwarding gets, nothing to cache), only the connection.
    gchan->readyCv.wait_for(lock, std::chrono::seconds(10), [&]{
        return gchan->ready || (!needs_data(gchan) && ca_state(gchan->caChid) == cs_conn);
    });
}

// Real (CA-wire-ordered, 0..6) native type/element count of the upstream channel, once
// connected -- used by gateShim.c's dbNameToAddr()/dbChannel_create() so a downstream client
// is told the record's real type/array size instead of a hardcoded DBR_DOUBLE/1, which broke
// every non-double and every array/waveform PV (clients that promote their request type from
// the reported native type, e.g. pyepics, would ask for the wrong representation entirely).
// Statistics PVs (gateInitStats) are always a scalar DBF_LONG counter, (for the rate
// entries) a DBF_DOUBLE or (for the .DESC/.EGU entries) a DBF_STRING -- there's no upstream chid to ask.
int gate_native_ca_type(void* handle) {
    if (is_stat_handle(handle)) {
        const GateStatEntry* stat = (const GateStatEntry*)handle;
        return stat->isString ? DBR_STRING : stat->isDouble ? DBR_DOUBLE : DBR_LONG;
    }
    GateChannel* gchan = ((GateView*)handle)->chan.get();
    if (!gchan->caChid || ca_state(gchan->caChid) != cs_conn) return -1;
    return ca_field_type(gchan->caChid);
}

long gate_native_count(void* handle) {
    if (is_stat_handle(handle)) return 1;
    GateChannel* gchan = ((GateView*)handle)->chan.get();
    if (!gchan->caChid || ca_state(gchan->caChid) != cs_conn) return 1;
    long count = ca_element_count(gchan->caChid);
    return count > 0 ? count : 1;
}

// Called by gateShim.c's dbChannelDelete(), 1:1 paired with dbChannel_create()'s
// gate_channel_claim() -- see that function's comment. A no-op for statistics PVs, which
// aren't claim-counted (they're never removed and don't drive their own "active" state).
void gate_delete_channel(void* channel) {
    if (is_stat_handle(channel)) return;
    GateView* view = (GateView*)channel;
    GateChannel* gchan = view->chan.get();
    {
        std::lock_guard<std::mutex> lock(channelsMutex);
        view->claims--;
        if (view->cacheCounted) gchan->cacheRefs.fetch_sub(1);
        if (gchan->downstreamRefs.fetch_sub(1) == 1)
            gchan->idleSince = std::chrono::steady_clock::now(); // for g_inactiveTimeout
    }
    notify_stats_changed();
}

void gate_cancel_claim(void* handle) {
    if (is_stat_handle(handle)) return;
    std::lock_guard<std::mutex> lock(channelsMutex);
    ((GateView*)handle)->chan->pendingClaims--;
}

int gate_handle_on_upstream(void* handle, void* upstream) {
    if (is_stat_handle(handle)) return 0;
    return ((GateView*)handle)->chan.get() == (GateChannel*)upstream;
}

// Marks a real channel as claimed by one more downstream dbChannel (see gate_delete_channel()
// above for the release side), and creates its data subscription and property watcher if they
// don't exist (yet, or any more -- see sweep_idle_subscriptions()). A no-op for statistics PVs.
void gate_channel_claim(void* handle) {
    if (is_stat_handle(handle)) return;
    GateView* view = (GateView*)handle;
    GateChannel* gchan = view->chan.get();
    {
        // Counted now: the view is safe from the sweep without the pending claim. Before
        // taking maskMutex -- see sweep_idle_subscriptions().
        std::lock_guard<std::mutex> lock(channelsMutex);
        gchan->downstreamRefs.fetch_add(1);
        if (view->claims++ == 0) view->cacheCounted = view->server->getCache.load();
        if (view->cacheCounted) gchan->cacheRefs.fetch_add(1);
        gchan->pendingClaims--;
    }
    {
        std::lock_guard<std::mutex> lock(gchan->maskMutex);
        ensure_subscriptions_locked(gchan);
    }
    notify_stats_changed();
}

// A view or statistics entry made while access security was inactive has no asLib member
// (asAddMember() makes none then); it gets one here, once access security is active. Without it,
// asAddClient() fails, and rsrv refuses the claim and drops the client's circuit.
void* gate_get_as_member(void* handle) {
    static std::mutex mtx;
    bool stat = is_stat_handle(handle);
    ASMEMBERPVT* member = stat ? &((GateStatEntry*)handle)->asMember : &((GateView*)handle)->asMember;
    const std::string& asg = stat ? ((GateStatEntry*)handle)->asg : ((GateView*)handle)->asg;
    std::lock_guard<std::mutex> lock(mtx);
    if (!*member && asActive) {
        long status = asAddMember(member, asg.c_str());
        if (status && status != S_asLib_asNotActive)
            errlogPrintf("gateway: asAddMember(as_group='%s') failed (status=%ld)\n", asg.c_str(), status);
    }
    return (void*)*member;
}

// Whether downstream clients may write a channel: never for statistics PVs, nor with the
// configuration's "readOnly". gateShim.c marks other channels SPC_NOMOD, which the vendored
// rsrv's rsrvCheckPut() treats as unwritable: clients are told they have no write access, and
// a put is refused before rsrv's asTrapWrite hook, so caPutLog never logs it.
int gate_channel_writable(void* handle) {
    if (is_stat_handle(handle)) return 0;
    return !g_readOnly.load();
}

// The access security level of the route a channel was claimed through (pvlist ALLOW/ALIAS
// <asg> <asl>); rsrv passes it to asAddClient() via gateShim.c's asDbGetAsl().
int gate_get_asl(void* handle) {
    if (is_stat_handle(handle)) return 0;
    return ((GateView*)handle)->asl;
}

// `pfl` mirrors real EPICS Base's db_field_log mechanism: when a monitor event's own
// read_reply() call flows through here (see ca_event_cb()/ca_meta_cb()'s comments), it's a
// GateData* snapshot of exactly the event that triggered this delivery, and must be used
// as-is -- falling back to "whatever's cached for the default mask" (as this function used to
// do unconditionally) silently serves stale/wrong status-severity for any event delivered on
// a non-default mask that never itself touches the default DBE_VALUE|DBE_PROPERTY
// subscription's own cache (e.g. a DBE_ALARM-only severity transition with no value change).
// `pfl` is NULL for plain (non-monitor) gets (e.g. read_notify_action's call, camessage.c),
// which keeps the previous "prefer the eager default subscription" behavior.
int gate_get_count(void* handle, int buffer_type, void* pbuffer, long* nRequest, void* pfl) {
    if (is_stat_handle(handle)) {
        // No cached event data at all -- a statistics PV's value is always computed fresh,
        // live, from current gateway state (or, for a rate entry, from the last periodic
        // RateStatsTimer tick), whether this call came from a plain get or from a monitor
        // delivery (pfl is always NULL for these; see gate_add_event()/notify_stats_changed()
        // below).
        GateStatEntry* stat = (GateStatEntry*)handle;
        double v = stat->getter();
        epicsTimeStamp stamp;
        epicsTimeGetCurrent(&stamp);
        GateStaticMeta meta;
        meta.precision = stat->precision;
        strncpy(meta.units, stat->units.c_str(), sizeof(meta.units) - 1);
        if (stat->isString) {
            char value[MAX_STRING_SIZE] = {};
            strncpy(value, stat->text.c_str(), sizeof(value) - 1);
            return gate_format_response(G_S_DBF_STRING, buffer_type, pbuffer, nRequest, 1,
                                         0, 0, stamp, value, meta);
        }
        if (stat->isDouble) {
            epicsFloat64 value = v;
            return gate_format_response(G_S_DBF_DOUBLE, buffer_type, pbuffer, nRequest, 1,
                                         0, 0, stamp, &value, meta);
        }
        epicsInt32 value = (epicsInt32)v;
        return gate_format_response(G_S_DBF_LONG, buffer_type, pbuffer, nRequest, 1,
                                     0, 0, stamp, &value, meta);
    }
    GateChannel* gchan = ((GateView*)handle)->chan.get();
    std::shared_ptr<GateData> data;
    if (pfl) {
        // Non-owning: the caller (ca_event_cb/ca_meta_cb) keeps its own shared_ptr alive for
        // the full, synchronous duration of this call chain.
        data = std::shared_ptr<GateData>((GateData*)pfl, [](GateData*){});
    } else {
        std::shared_ptr<GateChannel::MaskSub> msub;
        {
            std::lock_guard<std::mutex> lock(gchan->maskMutex);
            if (gchan->maskSubs.empty()) return -1;
            // Prefer the data subscription for plain gets, since e.g. a DBE_LOG-only
            // subscription may have staler data.
            auto it = gchan->maskSubs.find(GATE_DATA_MASK);
            if (it == gchan->maskSubs.end()) it = gchan->maskSubs.begin();
            // Not a DBR_STSACK_STRING subscription's data: STSACK keys sort last.
            if (it == gchan->maskSubs.end() || it->second->stsack) return -1;
            msub = it->second;
        }
        {
            std::lock_guard<std::mutex> lock(msub->mtx);
            if (!msub->lastData) return -1;
            data = msub->lastData;
        }
    }
    if (data->failed) return -1;
    if (data->exact) {
        // A forwarded get's result, or a DBR_STSACK_STRING event: already a complete reply,
        // of the type the client asked for (an event of another type can't be converted).
        if (buffer_type != data->dbrType) return -1;
        long n = data->count;
        if (*nRequest > 0 && n > *nRequest) n = *nRequest;
        size_t sz = std::min((size_t)dbr_size_n(buffer_type, n), data->data.size());
        memcpy(pbuffer, data->data.data(), sz);
        *nRequest = n;
        return 0;
    }
    GateStaticMeta meta;
    {
        std::lock_guard<std::mutex> lock(gchan->metaMutex);
        meta = gchan->meta;
    }
    int dbf = gate_dbr_to_dbf(data->dbrType);
    const void* rawValue = (const void*)((const char*)data->data.data() + dbr_size[data->dbrType] - dbr_value_size[data->dbrType]);
    return gate_format_response(dbf, buffer_type, pbuffer, nRequest, data->count,
                                 data->status, data->severity, data->stamp, rawValue, meta);
}

int gate_put(void* channel, int src_type, const void* psrc, long no_elements) {
    if (is_stat_handle(channel)) return -1; // statistics PVs are read-only
    if (g_readOnly.load()) return -1;       // "readOnly": true in the configuration
    GateChannel* gchan = ((GateView*)channel)->chan.get();
    CaContextGuard guard(gchan->caCtx);
    int rc = GATE_CA(F_PUT, ca_array_put(src_type, no_elements, gchan->caChid, psrc));
    ca_flush_io();
    // rsrv's write_action() reports ECA_PUTFAIL for a negative status only, and all ECA_*
    // codes are positive: e.g. ECA_DISCONNCHID or ECA_NOWTACCESS used to pass as success.
    return rc == ECA_NORMAL ? 0 : -1;
}

struct PutNotifyCtx {
    gate_put_notify_callback* cb;
    void* user_arg;
    bool cancelled; // gate_put_notify_cancel() detached it: don't call cb
};

// Pending upstream put-notifies by user_arg (rsrv's processNotify), and the user_args whose
// callback is running. rsrv frees a processNotify after dbNotifyCancel() (a client going
// away, or a new put while one is pending), but the upstream completion may still arrive
// later: it must then neither call cb nor touch user_arg (V2 gateway issue #71).
static std::mutex g_putNotifyMutex;
static std::condition_variable g_putNotifyCv;
static std::unordered_map<void*, PutNotifyCtx*> g_putNotifyPending;
static std::multiset<void*> g_putNotifyActive;

// Runs on the upstream client's own libca callback-dispatch thread (a per-CA-context
// thread, separate from whatever rsrv server thread called gate_put_notify below) --
// i.e. genuinely once the upstream IOC has acknowledged the write, not merely once
// ca_array_put_callback()'s request was queued.
static void ca_put_notify_cb(struct event_handler_args args) {
    std::unique_ptr<PutNotifyCtx> ctx((PutNotifyCtx*)args.usr);
    {
        std::lock_guard<std::mutex> lock(g_putNotifyMutex);
        if (ctx->cancelled) return;
        auto it = g_putNotifyPending.find(ctx->user_arg);
        if (it != g_putNotifyPending.end() && it->second == ctx.get())
            g_putNotifyPending.erase(it);
        g_putNotifyActive.insert(ctx->user_arg);
    }
    ctx->cb(ctx->user_arg, args.status == ECA_NORMAL ? 0 : -1);
    {
        std::lock_guard<std::mutex> lock(g_putNotifyMutex);
        g_putNotifyActive.erase(g_putNotifyActive.find(ctx->user_arg));
    }
    g_putNotifyCv.notify_all();
}

// Asynchronous put-with-completion-notification: forwards to the upstream IOC via
// ca_array_put_callback() and invokes `cb` only once that upstream put-notify actually
// completes (or fails), rather than replying to the downstream client as soon as the
// write is merely queued. Used for downstream CA_PROTO_WRITE_NOTIFY (wait=True / put
// callback) requests, which real CA clients rely on to mean "the write has actually
// taken effect", not just "was accepted for delivery".
void gate_put_notify(void* channel, int src_type, const void* psrc, long no_elements,
                      gate_put_notify_callback* cb, void* user_arg) {
    if (is_stat_handle(channel) || g_readOnly.load()) { cb(user_arg, -1); return; } // read-only
    GateChannel* gchan = ((GateView*)channel)->chan.get();
    CaContextGuard guard(gchan->caCtx);
    auto* ctx = new PutNotifyCtx{cb, user_arg, false};
    {
        std::lock_guard<std::mutex> lock(g_putNotifyMutex);
        g_putNotifyPending[user_arg] = ctx;
    }
    int rc = GATE_CA(F_PUT_CALLBACK, ca_array_put_callback(src_type, no_elements, gchan->caChid, psrc,
                                                           ca_put_notify_cb, ctx));
    if (rc != ECA_NORMAL) {
        {
            std::lock_guard<std::mutex> lock(g_putNotifyMutex);
            auto it = g_putNotifyPending.find(user_arg);
            if (it != g_putNotifyPending.end() && it->second == ctx)
                g_putNotifyPending.erase(it);
        }
        delete ctx;
        cb(user_arg, -1);
        return;
    }
    ca_flush_io();
}

// dbNotifyCancel() for a put-notify started by gate_put_notify(): once this returns, its
// callback won't be called. A pending one is detached (libca still calls back, then only
// frees the context); one already running is waited for, as Base's dbNotifyCancel() does.
// Must not be called with a lock the callback takes; rsrv calls it with none held.
void gate_put_notify_cancel(void* user_arg) {
    std::unique_lock<std::mutex> lock(g_putNotifyMutex);
    auto it = g_putNotifyPending.find(user_arg);
    if (it != g_putNotifyPending.end()) {
        it->second->cancelled = true;
        g_putNotifyPending.erase(it);
    }
    g_putNotifyCv.wait(lock, [user_arg] { return g_putNotifyActive.count(user_arg) == 0; });
}

// --- Gets forwarded to the upstream IOC ---------------------------------------------------
//
// As in p4p's gateway, a get from a client is forwarded to the IOC by default: a monitor --
// the gateway's own subscription included -- only receives what the record posts, and a
// record doesn't post value changes within its monitor deadband (MDEL, ADEL for DBE_LOG), so
// a cached value can differ from the IOC's current one for as long as the PV changes slowly.
// No event mask avoids that; only a get reads the field. (A server with "getcache" answers
// from the cache, as the classic Gateway did without -no_cache.)
//
// The vendored rsrv answers a forwarded READ_NOTIFY asynchronously (rsrv_gate_read_notify()),
// so a client's other requests go on meanwhile. The get asks the IOC for the client's own
// type and count, so the reply is exactly the IOC's -- DBR_STSACK_STRING and DBR_CLASS_NAME
// included, which the cache can't serve: those are forwarded even with "getcache". Gets of the
// same PV, type and count that arrive while one is pending share it, as in p4p and the
// classic Gateway's -no_cache. With "getholdoff", one sent sooner than that after the
// previous one for the same PV waits until the hold-off time has passed (p4p's rule).
struct PendingGet {
    std::shared_ptr<GateChannel> chan;
    int type = 0;
    unsigned long count = 0;
    struct Waiter {
        gate_get_notify_callback* cb;
        void* arg;
    };
    std::vector<Waiter> waiters;
};
static std::mutex g_getMutex; // guards PendingGet, GateChannel::pendingGets/lastGet/anyGet, below
static std::condition_variable g_getCv;
static std::unordered_map<void*, std::shared_ptr<PendingGet>> g_getWaiters; // by waiter arg
static std::multiset<void*> g_getActive; // waiter args whose callback is running

// Hands the result (null: failed) to every waiter, outside g_getMutex; each gets its own copy,
// which the reply releases (gate_get_notify_release()).
static void complete_get(const std::shared_ptr<PendingGet>& pg, const std::shared_ptr<GateData>& data) {
    std::vector<PendingGet::Waiter> waiters;
    {
        std::lock_guard<std::mutex> lock(g_getMutex);
        auto& pending = pg->chan->pendingGets;
        auto it = pending.find(std::make_pair(pg->type, pg->count));
        if (it != pending.end() && it->second == pg) pending.erase(it);
        waiters.swap(pg->waiters);
        for (const auto& w : waiters) {
            g_getWaiters.erase(w.arg);
            g_getActive.insert(w.arg);
        }
    }
    for (const auto& w : waiters) {
        GateData* result;
        if (data) {
            result = new GateData(*data);
        } else {
            result = new GateData();
            result->dbrType = pg->type;
            result->count = 0;
            result->failed = true;
        }
        w.cb(w.arg, result);
    }
    {
        std::lock_guard<std::mutex> lock(g_getMutex);
        for (const auto& w : waiters) g_getActive.erase(g_getActive.find(w.arg));
    }
    g_getCv.notify_all();
}

static void forwarded_get_cb(struct event_handler_args args) {
    std::unique_ptr<std::shared_ptr<PendingGet>> pg((std::shared_ptr<PendingGet>*)args.usr);
    std::shared_ptr<GateData> data;
    if (args.status == ECA_NORMAL && args.dbr) {
        data = std::make_shared<GateData>();
        data->dbrType = args.type;
        data->count = args.count;
        size_t sz = dbr_size_n(args.type, args.count);
        data->data.assign((const char*)args.dbr, (const char*)args.dbr + sz);
        data->exact = true;
    }
    complete_get(*pg, data);
}

// Sends the get (the caller holds no gateway mutex). A failure completes it at once.
static void send_get(const std::shared_ptr<PendingGet>& pg) {
    GateChannel* gchan = pg->chan.get();
    int rc = ECA_DISCONN;
    if (gchan->caChid && ca_state(gchan->caChid) == cs_conn) {
        CaContextGuard guard(gchan->caCtx);
        auto* token = new std::shared_ptr<PendingGet>(pg);
        rc = GATE_CA(F_GET, ca_array_get_callback(pg->type, pg->count, gchan->caChid, forwarded_get_cb, token));
        if (rc == ECA_NORMAL) ca_flush_io();
        else delete token;
    }
    if (rc != ECA_NORMAL) complete_get(pg, nullptr);
}

// Gets waiting for their server's getholdoff: a thread sends each when its time has come.
static std::mutex g_holdoffMutex;
static std::condition_variable g_holdoffCv;
static std::multimap<std::chrono::steady_clock::time_point, std::shared_ptr<PendingGet>> g_holdoffQueue;
static std::once_flag g_holdoffThreadOnce;

static void holdoff_thread(void*) {
    std::unique_lock<std::mutex> lock(g_holdoffMutex);
    for (;;) {
        if (g_holdoffQueue.empty()) {
            g_holdoffCv.wait(lock);
            continue;
        }
        auto first = g_holdoffQueue.begin();
        if (std::chrono::steady_clock::now() < first->first) {
            g_holdoffCv.wait_until(lock, first->first);
            continue;
        }
        auto pg = first->second;
        g_holdoffQueue.erase(first);
        lock.unlock();
        send_get(pg);
        lock.lock();
    }
}

static void send_get_at(const std::shared_ptr<PendingGet>& pg, std::chrono::steady_clock::time_point when) {
    std::call_once(g_holdoffThreadOnce, []{
        epicsThreadCreate("gateGetHoldoff", epicsThreadPriorityMedium,
                          epicsThreadGetStackSize(epicsThreadStackSmall), holdoff_thread, NULL);
    });
    {
        std::lock_guard<std::mutex> lock(g_holdoffMutex);
        g_holdoffQueue.emplace(when, pg);
    }
    g_holdoffCv.notify_one();
}

int gate_get_notify(void* handle, int dbr_type, unsigned long count, gate_get_notify_callback* cb,
                    void* user_arg) {
    if (is_stat_handle(handle)) return 0;
    GateView* view = (GateView*)handle;
    GateServer* srv = view->server;
    // DBR_STSACK_STRING, DBR_CLASS_NAME: not in the cache, always from the IOC.
    bool cacheable = dbr_type >= 0 && dbr_type <= DBR_CTRL_DOUBLE;
    if (srv->getCache.load() && cacheable) return 0;
    GateChannel* gchan = view->chan.get();
    if (!gchan->caChid || ca_state(gchan->caChid) != cs_conn) return 0;

    auto holdoff = std::chrono::duration<double>(srv->getHoldoff.load());
    std::shared_ptr<PendingGet> send;
    std::chrono::steady_clock::time_point when;
    {
        std::lock_guard<std::mutex> lock(g_getMutex);
        auto& pg = gchan->pendingGets[std::make_pair(dbr_type, count)];
        if (!pg) {
            pg = std::make_shared<PendingGet>();
            pg->chan = view->chan;
            pg->type = dbr_type;
            pg->count = count;
            auto now = std::chrono::steady_clock::now();
            when = now;
            if (gchan->anyGet && holdoff.count() > 0 && now - gchan->lastGet < holdoff)
                when = gchan->lastGet + std::chrono::duration_cast<std::chrono::steady_clock::duration>(holdoff);
            gchan->lastGet = when;
            gchan->anyGet = true;
            send = pg;
        }
        pg->waiters.push_back(PendingGet::Waiter{cb, user_arg});
        g_getWaiters[user_arg] = pg;
    }
    if (send) {
        if (when > std::chrono::steady_clock::now()) send_get_at(send, when);
        else send_get(send);
    }
    return 1;
}

void gate_get_notify_cancel(void* user_arg) {
    std::unique_lock<std::mutex> lock(g_getMutex);
    auto it = g_getWaiters.find(user_arg);
    if (it != g_getWaiters.end()) {
        auto& waiters = it->second->waiters;
        waiters.erase(std::remove_if(waiters.begin(), waiters.end(),
                                     [user_arg](const PendingGet::Waiter& w) { return w.arg == user_arg; }),
                      waiters.end());
        g_getWaiters.erase(it);
    }
    g_getCv.wait(lock, [user_arg] { return g_getActive.count(user_arg) == 0; });
}

void gate_get_notify_release(void* result) {
    delete (GateData*)result;
}

void* gate_add_event(void* channel, gate_event_callback* cb, void* user_arg, void* real_dbchan,
                      unsigned int select, void* queue, int dbr_type) {
    GateClientQueue* q = (GateClientQueue*)queue;
    if (is_stat_handle(channel)) {
        GateStatEntry* stat = (GateStatEntry*)channel;
        auto* sub = new GateStatEntry::Sub{(void (*)(void*, void*, int, void*))cb, user_arg, real_dbchan, stat, q, true, true};
        {
            std::lock_guard<std::mutex> lock(statHandlesMutex);
            statSubHandles.insert(sub);
        }
        {
            std::lock_guard<std::mutex> lock(stat->mtx);
            stat->subs.push_back(sub);
        }
        // Same convention as a real channel's first subscription delivery: every new monitor
        // gets one immediate value, regardless of any other subscriber.
        gate_deliver(sub->queue, sub, sub->cb, sub->user_arg, sub->dbchan, nullptr);
        return (void*)sub;
    }
    GateChannel* gchan = ((GateView*)channel)->chan.get();
    auto* usub = new GateChannel::MaskSub::UserSub{(void (*)(void*, void*, int, void*))cb, user_arg, real_dbchan, nullptr, q, true, true};
    // Every new CA monitor subscription gets one immediate delivery of the channel's current
    // value, regardless of whether other subscribers already exist for the same upstream mask
    // (e.g. this downstream client happens to request the same mask as the data subscription
    // created on claim). Without this, a subscriber joining after that first
    // upstream event already fired and got cached would never see an initial value at all --
    // it'd be one event permanently short, since ca_event_cb() only notifies subscribers
    // present in userSubs *at delivery time*.
    //
    // Registering usub and snapshotting lastData must happen as one atomic step (same mutex
    // ca_event_cb() uses for "set lastData, deliver to current userSubs") -- otherwise a
    // concurrent event landing between the two would be delivered twice: once by
    // ca_event_cb()'s loop, which would already see usub in userSubs, and once by the
    // immediate-delivery fallback below, which would see that same event's data as lastData.
    // Looking up the MaskSub and registering with it also happen under maskMutex, so the idle
    // sweep can't remove a MaskSub that is just gaining its first subscriber.
    //
    // The initial value is queued under msub->mtx too, as ca_event_cb() queues its events:
    // queued after releasing it, a newer event could get into the client's queue first, and
    // the client would keep the older value until the next change.
    //
    // A channel claimed only through servers forwarding gets has no property watcher until its
    // first monitor: made here, before the monitor's own subscription, and waited for, so that
    // the monitor's first event (from the IOC's event task, in no fixed order with the
    // watcher's) already has units, limits, precision and enum strings.
    bool made = false;
    if (dbr_type != DBR_STSACK_STRING) {
        {
            std::lock_guard<std::mutex> lock(gchan->maskMutex);
            made = ensure_watcher_locked(gchan);
            if (made) gchan->pendingMonitors++;
        }
        if (made) {
            std::unique_lock<std::mutex> lock(gchan->readyMutex);
            gchan->readyCv.wait_for(lock, std::chrono::seconds(10), [&]{ return gchan->metaReady; });
        }
    }
    std::unique_lock<std::mutex> maskLock(gchan->maskMutex);
    if (made) gchan->pendingMonitors--;
    // A DBR_STSACK_STRING monitor needs that type from the IOC: its own subscription.
    auto msub = get_or_create_mask_sub_locked(gchan, select, dbr_type == DBR_STSACK_STRING);
    usub->owner = msub.get();
    std::lock_guard<std::mutex> lock(msub->mtx);
    maskLock.unlock(); // registered below before the sweep can see msub's subscribers
    msub->userSubs.push_back(usub);
    if (std::shared_ptr<GateData> data = msub->lastData) {
        // The initial delivery on subscribe is a real downstream post too.
        g_downstreamRate.record(data->data.size());
        // See ca_event_cb()'s comment: hand data itself over as the "db_field_log" argument.
        gate_deliver(usub->queue, usub, usub->cb, usub->user_arg, usub->dbchan, data);
    }
    return (void*)usub;
}

// A no-op here (as it was before) would leave a dangling GateChannel::MaskSub::UserSub in
// msub->userSubs after the downstream client unsubscribes/disconnects and rsrv frees its own
// per-subscription state -- the next upstream event delivered to that channel would then call
// back into freed memory (usub->cb/usub->user_arg), corrupting the process. Must actually
// remove and free the entry.
// Each branch must, in this order: (1) unregister so no *new* event can be queued for this
// subscription, (2) drop whatever is already sitting in the client's queue for it and wait out
// any delivery of it currently in progress on the reader thread, and only then (3) free it.
// Skipping (2) would let the reader dereference a freed UserSub/Sub -- rsrv cancels
// subscriptions (event_cancel_reply, destroyAllChannels) from the client's own TCP thread,
// concurrently with that same client's reader thread draining the queue.
void gate_event_enable(void* event_id, int enable) {
    if (!event_id) return;
    if (is_stat_sub(event_id)) {
        auto* sub = (GateStatEntry::Sub*)event_id;
        std::lock_guard<std::mutex> lock(sub->owner->mtx);
        sub->enabled = enable != 0;
        return;
    }
    auto* usub = (GateChannel::MaskSub::UserSub*)event_id;
    std::lock_guard<std::mutex> lock(usub->owner->mtx);
    usub->enabled = enable != 0;
}

// Whether the client gets the value or ECA_NORDACCESS is up to read_reply(), which checks its
// read access when the event is delivered.
void gate_post_single_event(void* event_id) {
    if (!event_id) return;
    if (is_stat_sub(event_id)) {
        auto* sub = (GateStatEntry::Sub*)event_id;
        std::lock_guard<std::mutex> lock(sub->owner->mtx);
        if (!sub->fresh) gate_deliver(sub->queue, sub, sub->cb, sub->user_arg, sub->dbchan, nullptr);
        sub->fresh = false;
        return;
    }
    auto* usub = (GateChannel::MaskSub::UserSub*)event_id;
    // Queued under the mutex, in order with ca_event_cb()'s events: see gate_add_event().
    std::lock_guard<std::mutex> lock(usub->owner->mtx);
    bool fresh = usub->fresh;
    usub->fresh = false;
    std::shared_ptr<GateData> data = usub->owner->lastData;
    if (fresh || !data) return;
    g_downstreamRate.record(data->data.size());
    gate_deliver(usub->queue, usub, usub->cb, usub->user_arg, usub->dbchan, data);
}

void gate_cancel_event(void* event_id) {
    if (!event_id) return;
    if (is_stat_sub(event_id)) {
        auto* sub = (GateStatEntry::Sub*)event_id;
        GateStatEntry* stat = sub->owner;
        {
            std::lock_guard<std::mutex> lock(stat->mtx);
            auto& v = stat->subs;
            v.erase(std::remove(v.begin(), v.end(), sub), v.end());
        }
        {
            std::lock_guard<std::mutex> lock(statHandlesMutex);
            statSubHandles.erase(sub);
        }
        if (sub->queue) gate_queue_purge_owner(sub->queue, sub);
        delete sub;
        return;
    }
    auto* usub = (GateChannel::MaskSub::UserSub*)event_id;
    GateChannel::MaskSub* msub = usub->owner;
    if (msub) {
        std::lock_guard<std::mutex> lock(msub->mtx);
        auto& v = msub->userSubs;
        v.erase(std::remove(v.begin(), v.end(), usub), v.end());
    }
    if (usub->queue) gate_queue_purge_owner(usub->queue, usub);
    delete usub;
    // The MaskSub and its upstream subscription stay for now: sweep_idle_subscriptions()
    // cancels them once they've gone unused for g_unsubscribeDelay.
}

// The gateSet*Timeout/gateSetReconnectInhibit commands: a time in seconds, 0 = never/none.
static void set_seconds(std::atomic<double>& var, const char* cmd, double seconds,
                        const char* what, const char* never) {
    if (seconds < 0) {
        errlogPrintf("%s: time must be >= 0 (got %g), ignoring\n", cmd, seconds);
        return;
    }
    var.store(seconds);
    if (seconds > 0)
        errlogPrintf("%s: %s %g s\n", cmd, what, seconds);
    else
        errlogPrintf("%s: %s\n", cmd, never);
}

// gateSetDeadTimeout <seconds>: how long an unclaimed upstream channel that has never
// connected is kept -- see g_deadTimeout.
void gate_set_dead_timeout_cmd(double seconds) {
    set_seconds(g_deadTimeout, "gateSetDeadTimeout", seconds,
                "unclaimed upstream channels that haven't connected are removed after",
                "unclaimed upstream channels that haven't connected are kept");
}

// gateSetInactiveTimeout, gateSetDisconnectTimeout, gateSetReconnectInhibit <seconds>: see
// g_inactiveTimeout & co.
void gate_set_inactive_timeout_cmd(double seconds) {
    set_seconds(g_inactiveTimeout, "gateSetInactiveTimeout", seconds,
                "connected upstream channels no client uses are removed after",
                "connected upstream channels no client uses are kept");
}

void gate_set_disconnect_timeout_cmd(double seconds) {
    set_seconds(g_disconnectTimeout, "gateSetDisconnectTimeout", seconds,
                "disconnected upstream channels no client uses are removed after",
                "disconnected upstream channels no client uses are kept");
}

void gate_set_reconnect_inhibit_cmd(double seconds) {
    set_seconds(g_reconnectInhibit, "gateSetReconnectInhibit", seconds,
                "beacon anomalies for reconnected upstream channels at most every",
                "a beacon anomaly for every reconnected upstream channel");
}

// gateSetUnsubscribeDelay <seconds>: how long an upstream subscription nothing uses any more
// is kept before being cancelled -- see sweep_idle_subscriptions(). Keeping it for a while
// avoids resubscribing (and waiting for fresh data) when clients come and go in quick
// succession; for large, fast-updating arrays (images) a short delay saves upstream bandwidth.
void gate_set_unsubscribe_delay_cmd(double seconds) {
    if (seconds < 0) {
        errlogPrintf("gateSetUnsubscribeDelay: delay must be >= 0 (got %g), ignoring\n", seconds);
        return;
    }
    g_unsubscribeDelay.store(seconds);
    errlogPrintf("gateSetUnsubscribeDelay: idle upstream subscriptions are cancelled after %g s\n", seconds);
}

#ifdef GATE_FAULT_INJECT
// gateInjectFault <site> <count>: see GATE_CA().
void gate_inject_fault_cmd(const char* site, int count) {
    for (int i = 0; i < F_COUNT; ++i) {
        if (site && strcmp(site, g_faultNames[i]) == 0) {
            g_faults[i].store(count);
            errlogPrintf("gateInjectFault: '%s' fails %s\n", site,
                         count < 0 ? "always" : count == 0 ? "never" :
                         (std::to_string(count) + " time(s)").c_str());
            return;
        }
    }
    std::string sites;
    for (int i = 0; i < F_COUNT; ++i) sites += std::string(i ? ", " : "") + g_faultNames[i];
    errlogPrintf("gateInjectFault: unknown site '%s' (sites: %s)\n", site ? site : "", sites.c_str());
}
#endif

// --- Upstream clients, downstream servers and their routes -------------------------------

static std::vector<std::string> split_list(const char* text) {
    std::vector<std::string> out;
    if (!text) return out;
    std::string t(text);
    std::replace(t.begin(), t.end(), ',', ' ');
    std::istringstream iss(t);
    std::string token;
    while (iss >> token) out.push_back(token);
    return out;
}

static std::string join(const std::vector<std::string>& v, const char* sep = " ") {
    std::string out;
    for (size_t i = 0; i < v.size(); ++i) {
        if (i) out += sep;
        out += v[i];
    }
    return out;
}

// Resolves a host name or dotted address to an IPv4 address in network byte order.
static bool resolve_ipv4(const std::string& host, unsigned int& addr) {
    struct sockaddr_in sa;
    if (aToIPAddr(host.c_str(), 0, &sa) != 0) return false;
    addr = sa.sin_addr.s_addr;
    return true;
}

extern "C++" bool gate_client_defined(const std::string& name) {
    std::lock_guard<std::mutex> lock(channelsMutex);
    return clients.count(name) != 0;
}

extern "C++" bool gate_server_defined(const std::string& name) {
    return find_server(name) != nullptr;
}

extern "C++" bool gate_is_started() {
    return g_started.load();
}

extern "C++" void gate_set_read_only(bool readOnly) {
    g_readOnly.store(readOnly);
    if (readOnly) errlogPrintf("gateway: read-only, every put is refused\n");
}

extern "C++" bool gate_create_client(const GateClientSpec& spec, std::string& err) {
    if (spec.name.empty()) { err = "client without a name"; return false; }
    std::lock_guard<std::mutex> lock(channelsMutex);
    // Existing channels hold on to their client's CA context, so a client can't be replaced.
    if (clients.count(spec.name)) { err = "client '" + spec.name + "' already exists"; return false; }
    auto client = std::make_shared<GateClient>(spec.name, spec.addrlist, spec.autoaddrlist, spec.port,
                                               spec.env);
    if (!client->getCtx()) { err = "failed to create a CA context for client '" + spec.name + "'"; return false; }
    clients[spec.name] = client;
    std::string env;
    for (const auto& kv : spec.env) env += " " + kv.first + "='" + kv.second + "'";
    errlogPrintf("gateway: client '%s' created (addrlist='%s' autoaddrlist=%d serverport=%d%s)\n",
                 spec.name.c_str(), spec.addrlist.c_str(), spec.autoaddrlist ? 1 : 0, spec.port,
                 env.c_str());
    return true;
}

void gate_create_client_cmd(const char* name, const char* addr_list, int auto_addr, int port) {
    GateClientSpec spec;
    spec.name = name ? name : "";
    spec.addrlist = addr_list ? addr_list : "";
    spec.autoaddrlist = auto_addr != 0;
    spec.port = port;
    std::string err;
    if (!gate_create_client(spec, err)) errlogPrintf("gateCreateClient: %s\n", err.c_str());
}

// Builds a GateServer from its spec (resolving the interfaces), without registering it.
static std::unique_ptr<GateServer> build_server(const GateServerSpec& spec, std::string& err) {
    std::unique_ptr<GateServer> srv(new GateServer());
    srv->name = spec.name;
    if (srv->name.empty()) { err = "server without a name"; return nullptr; }
    srv->interfaces = spec.interfaces;
    if (srv->interfaces.empty()) srv->interfaces.push_back("0.0.0.0");
    for (const auto& iface : srv->interfaces) {
        unsigned int a;
        if (!resolve_ipv4(iface, a)) {
            err = "server '" + spec.name + "': can't resolve interface '" + iface + "'";
            return nullptr;
        }
        if (std::find(srv->ifaceAddrs.begin(), srv->ifaceAddrs.end(), a) == srv->ifaceAddrs.end())
            srv->ifaceAddrs.push_back(a);
    }
    srv->clients = spec.clients;
    srv->beaconAddrList = spec.addrlist;
    srv->autoBeacon = spec.autoaddrlist;
    srv->ignoreAddrs = spec.ignoreaddr;
    srv->port = spec.port;
    srv->rsrvEnv = spec.env;
    srv->getCache = spec.getcache;
    srv->getHoldoff = spec.getholdoff;
    return srv;
}

// Checks a new server against others. rsrv binds one TCP and UDP socket per interface, each on
// its server's port, so no two servers may share an address *and* port. rsrv refuses the
// wildcard address next to any other interface address, whatever the ports, so a server on
// 0.0.0.0 must be the only one (and can't have other interfaces).
static bool check_server(const GateServer& srv, const std::vector<const GateServer*>& others,
                         std::string& err) {
    bool wildcard = std::find(srv.ifaceAddrs.begin(), srv.ifaceAddrs.end(), 0u) != srv.ifaceAddrs.end();
    if (wildcard && srv.ifaceAddrs.size() > 1) {
        err = "server '" + srv.name + "': the wildcard interface 0.0.0.0 can't be combined with others";
        return false;
    }
    for (const GateServer* op : others) {
        const GateServer& o = *op;
        if (o.name == srv.name) { err = "server '" + srv.name + "' already exists"; return false; }
        for (const auto& kv : srv.rsrvEnv) {
            auto it = o.rsrvEnv.find(kv.first);
            if (it != o.rsrvEnv.end() && it->second != kv.second) {
                err = "server '" + srv.name + "' and server '" + o.name + "': different " + kv.first +
                      " ('" + kv.second + "', '" + it->second + "'), which the CA server has once "
                      "for all servers";
                return false;
            }
        }
        bool oWildcard = std::find(o.ifaceAddrs.begin(), o.ifaceAddrs.end(), 0u) != o.ifaceAddrs.end();
        if (wildcard || oWildcard) {
            err = "server '" + srv.name + "' and server '" + o.name +
                  "': a server on the wildcard interface 0.0.0.0 must be the only server";
            return false;
        }
        if (effective_port(srv) != effective_port(o)) continue;
        for (unsigned int a : srv.ifaceAddrs) {
            if (std::find(o.ifaceAddrs.begin(), o.ifaceAddrs.end(), a) != o.ifaceAddrs.end()) {
                err = "server '" + srv.name + "': an interface is already used by server '" + o.name +
                      "' on the same port (" + std::to_string(effective_port(srv)) + ")";
                return false;
            }
        }
    }
    return true;
}

// Dry run of gate_create_server() for a whole list of new servers (gateLoadConfig checks them
// all before creating any): each against the existing servers and the ones before it.
extern "C++" bool gate_check_servers(const std::vector<GateServerSpec>& specs, std::vector<std::string>& errors) {
    std::lock_guard<std::mutex> lock(serversMutex);
    std::vector<std::unique_ptr<GateServer>> built;
    std::vector<const GateServer*> others;
    for (const auto& kv : servers) others.push_back(kv.second.get());
    bool ok = true;
    for (const auto& spec : specs) {
        std::string err;
        auto srv = build_server(spec, err);
        if (!srv || !check_server(*srv, others, err)) {
            errors.push_back(err);
            ok = false;
            continue;
        }
        others.push_back(srv.get());
        built.push_back(std::move(srv));
    }
    return ok;
}

extern "C++" bool gate_create_server(const GateServerSpec& spec, std::string& err) {
    if (g_started.load()) { err = "server '" + spec.name + "': servers can't be added after gateStart"; return false; }
    auto srv = build_server(spec, err);
    if (!srv) return false;
    std::lock_guard<std::mutex> lock(serversMutex);
    std::vector<const GateServer*> others;
    for (const auto& kv : servers) others.push_back(kv.second.get());
    if (!check_server(*srv, others, err)) return false;
    for (const auto& c : srv->clients)
        if (!gate_client_defined(c))
            errlogPrintf("gateway: warning: server '%s' uses client '%s', which doesn't exist (yet)\n",
                         spec.name.c_str(), c.c_str());
    errlogPrintf("gateway: server '%s' created (interface='%s' clients='%s' serverport=%d)\n",
                 spec.name.c_str(), join(srv->interfaces).c_str(), join(srv->clients).c_str(), spec.port);
    servers[spec.name] = std::move(srv);
    return true;
}

void gate_create_server_cmd(const char* name, const char* interfaces, const char* client_list,
                            const char* addr_list, int auto_addr, int port) {
    GateServerSpec spec;
    spec.name = name ? name : "";
    spec.interfaces = split_list(interfaces);
    spec.clients = split_list(client_list);
    spec.addrlist = addr_list ? addr_list : "";
    spec.autoaddrlist = auto_addr != 0;
    spec.port = port;
    std::string err;
    if (!gate_create_server(spec, err)) errlogPrintf("gateCreateServer: %s\n", err.c_str());
}

// Compiles a route pattern to match whole names only, as p4p does ("^(?:pattern)$").
// Returns null and sets `err` if it doesn't compile; `captures` receives its group count.
extern "C++" pcre2_code* gate_compile_pattern(const std::string& pattern, int* captures, std::string& err) {
    int error;
    PCRE2_SIZE offset;
    // The pattern on its own first: its errors (e.g. an unclosed '[') would otherwise be
    // reported against the wrapper.
    pcre2_code* re = pcre2_compile((PCRE2_SPTR)pattern.c_str(), PCRE2_ZERO_TERMINATED, 0,
                                   &error, &offset, NULL);
    if (re) {
        pcre2_code_free(re);
        std::string full = "(?:" + pattern + ")\\z";
        re = pcre2_compile((PCRE2_SPTR)full.c_str(), PCRE2_ZERO_TERMINATED, PCRE2_ANCHORED,
                           &error, &offset, NULL);
    }
    if (!re) {
        PCRE2_UCHAR msg[128];
        pcre2_get_error_message(error, msg, sizeof(msg));
        err = "bad pattern '" + pattern + "': " + (const char*)msg;
        return NULL;
    }
    if (captures) {
        uint32_t n = 0;
        pcre2_pattern_info(re, PCRE2_INFO_CAPTURECOUNT, &n);
        *captures = (int)n;
    }
    return re;
}

// Checks an ALIAS target against its (valid) pattern: its syntax, and that the groups it refers to
// exist. pcre2_substitute() reads the target only on a match, so the pattern is made optional:
// that always matches the empty string, with the same groups (unset ones are empty, as when
// resolving a name).
extern "C++" bool gate_check_target(const std::string& pattern, const std::string& target, std::string& err) {
    if (target.empty()) return true;
    int error;
    PCRE2_SIZE offset;
    std::string optional = "(?:(?:" + pattern + ")\\z)?";
    pcre2_code* re = pcre2_compile((PCRE2_SPTR)optional.c_str(), PCRE2_ZERO_TERMINATED, PCRE2_ANCHORED,
                                   &error, &offset, NULL);
    if (!re) return true; // not decidable here: resolving a name still checks
    PCRE2_UCHAR outbuf[512]; // as resolving a name
    PCRE2_SIZE outlen = sizeof(outbuf) / sizeof(PCRE2_UCHAR);
    int rc = pcre2_substitute(re, (PCRE2_SPTR)"", 0, 0, PCRE2_SUBSTITUTE_UNSET_EMPTY, NULL, NULL,
                              (PCRE2_SPTR)target.c_str(), target.size(), outbuf, &outlen);
    pcre2_code_free(re);
    if (rc >= 0) return true;
    PCRE2_UCHAR msg[128];
    pcre2_get_error_message(rc, msg, sizeof(msg));
    err = "bad target '" + target + "' for pattern '" + pattern + "': " + (const char*)msg;
    return false;
}

static std::shared_ptr<Route> make_route(const GateRouteSpec& spec, std::string& err) {
    std::shared_ptr<Route> route(new Route());
    route->pattern = spec.pattern;
    route->re = gate_compile_pattern(spec.pattern, NULL, err);
    if (!route->re) return nullptr;
    route->deny = spec.deny;
    if (spec.deny) {
        for (const auto& h : spec.hosts) {
            unsigned int a;
            if (!resolve_ipv4(h, a)) {
                err = "DENY FROM: can't resolve host '" + h + "'";
                return nullptr;
            }
            route->denyAddrs.push_back(a);
            route->denyHosts.push_back(h);
        }
    } else {
        route->client = spec.client;
        route->asg = spec.asg.empty() ? "DEFAULT" : spec.asg;
        route->asl = spec.asl;
        if (!gate_check_target(spec.pattern, spec.target, err)) return nullptr;
        route->target = spec.target;
    }
    return route;
}

static void describe_route(const Route& r, std::string& out) {
    out = r.pattern;
    if (r.deny) {
        out += " DENY";
        if (!r.denyHosts.empty()) out += " FROM " + join(r.denyHosts);
        return;
    }
    out += r.target.empty() ? " ALLOW" : " ALIAS " + r.target;
    out += " " + r.asg + " " + std::to_string(r.asl);
    if (!r.client.empty()) out += " (client " + r.client + ")";
}

// Appends routes to a server, all or none: every route is checked (pattern, target, DENY
// FROM hosts) before any is added. Takes effect for the next search or claim.
extern "C++" bool gate_add_routes(const std::string& server, const std::vector<GateRouteSpec>& specs, std::string& err) {
    GateServer* srv = find_server(server);
    if (!srv) { err = "unknown server '" + server + "'"; return false; }
    std::vector<std::shared_ptr<Route>> built;
    for (const auto& spec : specs) {
        auto r = make_route(spec, err);
        if (!r) return false;
        if (!r->deny && !r->client.empty() && !gate_client_defined(r->client))
            errlogPrintf("gateway: warning: route '%s' on server '%s' uses client '%s', which doesn't exist (yet)\n",
                         spec.pattern.c_str(), server.c_str(), r->client.c_str());
        built.push_back(r);
    }
    std::lock_guard<std::mutex> lock(routesMutex);
    for (auto& r : built) srv->routes.push_back(r);
    srv->explicitRoutes = true;
    config_changed();
    return true;
}

void gate_add_pv_cmd(const char* server, const char* pattern, const char* client,
                     const char* as_group, int asl, const char* target) {
    GateRouteSpec spec;
    spec.pattern = pattern ? pattern : "";
    spec.client = client ? client : "";
    spec.asg = (as_group && as_group[0]) ? as_group : "DEFAULT";
    spec.asl = asl;
    spec.target = target ? target : "";
    std::string err;
    if (spec.pattern.empty()) err = "empty pattern";
    if (!err.empty() || !gate_add_routes(server ? server : "", {spec}, err)) {
        errlogPrintf("gateAddPV: %s\n", err.c_str());
        return;
    }
    errlogPrintf("gateAddPV: server '%s': route '%s' added\n", server, spec.pattern.c_str());
}

void gate_add_deny_cmd(const char* server, const char* pattern, const char* hosts) {
    GateRouteSpec spec;
    spec.deny = true;
    spec.pattern = pattern ? pattern : "";
    spec.hosts = split_list(hosts);
    std::string err;
    if (spec.pattern.empty()) err = "empty pattern";
    if (!err.empty() || !gate_add_routes(server ? server : "", {spec}, err)) {
        errlogPrintf("gateAddDeny: %s\n", err.c_str());
        return;
    }
    errlogPrintf("gateAddDeny: server '%s': deny route '%s' added\n", server, spec.pattern.c_str());
}

void gate_load_pvlist_cmd(const char* server, const char* filename) {
    std::string text, err;
    if (!gate_read_file(filename ? filename : "", text)) {
        errlogPrintf("gateLoadPVList: can't read '%s'\n", filename ? filename : "");
        return;
    }
    std::vector<GateRouteSpec> specs;
    std::vector<std::string> errors;
    if (!gate_parse_pvlist(text, filename, specs, errors)) {
        for (const auto& e : errors) errlogPrintf("gateLoadPVList: %s\n", e.c_str());
        errlogPrintf("gateLoadPVList: '%s' not loaded\n", filename);
        return;
    }
    if (text.empty()) {
        // p4p treats an empty pvlist like none at all: the server's default stays.
        errlogPrintf("gateLoadPVList: '%s' is empty, nothing loaded\n", filename);
        return;
    }
    if (!gate_add_routes(server ? server : "", specs, err)) {
        errlogPrintf("gateLoadPVList: %s; '%s' not loaded\n", err.c_str(), filename);
        return;
    }
    errlogPrintf("gateLoadPVList: server '%s': %zu routes loaded from '%s'\n",
                 server, specs.size(), filename);
}

void gate_clear_routes_cmd(const char* server) {
    GateServer* srv = find_server(server ? server : "");
    if (!srv) {
        errlogPrintf("gateClearRoutes: unknown server '%s'\n", server ? server : "");
        return;
    }
    std::lock_guard<std::mutex> lock(routesMutex);
    srv->routes.clear();
    srv->explicitRoutes = true;
    config_changed();
    errlogPrintf("gateClearRoutes: server '%s' has no routes, every name is denied\n", server);
}

void gate_set_get_mode_cmd(const char* server, const char* mode, double holdoff) {
    GateServer* srv = find_server(server ? server : "");
    std::string m = mode ? mode : "";
    if (!srv) {
        errlogPrintf("gateSetGetMode: unknown server '%s'\n", server ? server : "");
    } else if (m != "upstream" && m != "cache") {
        errlogPrintf("gateSetGetMode: mode must be \"upstream\" or \"cache\"\n");
    } else if (holdoff < 0) {
        errlogPrintf("gateSetGetMode: holdoff can't be negative\n");
    } else {
        // Existing claims through the server follow: their channels gain or lose the need for
        // the data subscription (gained now, lost through the sweep).
        std::vector<std::shared_ptr<GateChannel>> gained;
        {
            std::lock_guard<std::mutex> lock(channelsMutex);
            bool cache = (m == "cache");
            srv->getCache = cache;
            for (auto& kv : views) {
                GateView* v = kv.second.get();
                if (v->server != srv || v->cacheCounted == cache) continue;
                v->cacheCounted = cache;
                if (cache) {
                    v->chan->cacheRefs.fetch_add(v->claims);
                    if (v->claims) gained.push_back(v->chan);
                } else {
                    v->chan->cacheRefs.fetch_sub(v->claims);
                }
            }
        }
        for (auto& gchan : gained) {
            std::lock_guard<std::mutex> lock(gchan->maskMutex);
            ensure_subscriptions_locked(gchan.get());
        }
        srv->getHoldoff = holdoff;
        errlogPrintf("gateSetGetMode: server '%s' answers gets %s\n", server,
                     m == "cache" ? "from its cache" : "from the IOCs");
    }
}

static void report_server(const GateServer& srv) {
    printf("server '%s': interface %s, clients %s, serverport %d\n", srv.name.c_str(),
           join(srv.interfaces).c_str(), srv.clients.empty() ? "(none)" : join(srv.clients).c_str(),
           (int)effective_port(srv));
    if (srv.getCache.load()) printf("  gets: from the cache\n");
    else if (srv.getHoldoff.load() > 0) printf("  gets: from the IOCs, at most one per PV and %g s\n", srv.getHoldoff.load());
    else printf("  gets: from the IOCs\n");
    for (const auto& kv : srv.rsrvEnv)
        printf("  %s=%s (for all servers)\n", kv.first.c_str(), kv.second.c_str());
    std::lock_guard<std::mutex> lock(routesMutex);
    if (!srv.explicitRoutes) {
        printf("  (no routes configured: .* ALLOW DEFAULT 0)\n");
        return;
    }
    if (srv.routes.empty()) printf("  (no routes: everything denied)\n");
    for (size_t i = 0; i < srv.routes.size(); ++i) {
        std::string line;
        describe_route(*srv.routes[i], line);
        printf("  %3zu: %s\n", i + 1, line.c_str());
    }
}

// The rights asLib grants `user` on `host` through `member` at level `asl` -- what rsrv's claim
// computes with asAddClient(). Without an access security file, everything is allowed.
static const char* as_rights(ASMEMBERPVT member, int asl, const char* user, const char* host,
                             bool& read, bool& write) {
    read = write = true;
    if (!asActive) return " (no access security file loaded)";
    if (!member) {
        read = write = false;
        return " (no access security group: loaded after the channel was first claimed)";
    }
    ASCLIENTPVT client = NULL;
    long status = asAddClient(&client, member, asl, (char*)user, (char*)host);
    if (status) {
        read = write = false;
        return " (asAddClient failed)";
    }
    read = asCheckGet(client);
    write = asCheckPut(client);
    asRemoveClient(&client);
    return "";
}

static const char* rights_name(bool read, bool write) {
    return read ? (write ? "READ WRITE" : "READ") : (write ? "WRITE" : "NONE");
}

// gateAsTest <server> <pv> <user> <peer> <roles>: what a client would get, like p4p's
// <statusprefix>asTest: the route the name takes on `server` for the client at `peer` (host name
// or IPv4 address, for DENY FROM and HAG), and the access asLib grants `user` there. As in
// rsrv's claim, HAGs see the host name as given, or the peer's address if asCheckClientIP is
// set. `roles` is accepted for p4p compatibility only: CA has no roles. Whether an IOC serves the
// name isn't checked.
void gate_as_test_cmd(const char* server, const char* pv, const char* user, const char* peer,
                      const char* roles) {
    if (!server || !*server || !pv || !*pv || !user || !peer || !*peer) {
        printf("Usage: gateAsTest <server> <pv> <user> <peer> <roles>\n");
        return;
    }
    GateServer* srv = find_server(server);
    if (!srv) {
        printf("gateAsTest: no server '%s'\n", server);
        return;
    }
    struct sockaddr_in addr;
    unsigned int peerIp = 0;
    if (aToIPAddr(peer, 0, &addr) == 0) peerIp = addr.sin_addr.s_addr;
    char ipbuf[32] = "";
    if (peerIp) {
        addr.sin_port = 0;
        ipAddrToDottedIP(&addr, ipbuf, sizeof(ipbuf));
        char* colon = strchr(ipbuf, ':');
        if (colon) *colon = '\0';
    }
    // The host string rsrv passes to asAddClient().
    std::string host = asCheckClientIP ? std::string(ipbuf) : std::string(peer);

    printf("gateAsTest: server '%s', PV '%s', user '%s', peer '%s'", server, pv, user, peer);
    if (peerIp) printf(" (%s)", ipbuf);
    else printf(" (doesn't resolve: DENY FROM can't match)");
    printf(", host '%s'%s\n", host.c_str(), asCheckClientIP ? " (asCheckClientIP)" : "");
    if (roles && *roles) printf("  roles '%s' ignored: Channel Access has no roles\n", roles);

    bool read, write;
    if (GateStatEntry* stat = find_stat(srv, pv)) {
        const char* note = as_rights((ASMEMBERPVT)gate_get_as_member(stat), 0, user, host.c_str(),
                                     read, write);
        printf("  statistics PV (never writable)\n");
        printf("  access: %s%s\n", rights_name(read, false), note);
        return;
    }
    RouteMatch m;
    std::vector<std::string> candidates;
    if (!resolve_route(srv, pv, peerIp, m, candidates)) {
        if (m.allowed)
            printf("  route: allowed, but the server has no client to search with\n");
        else
            printf("  route: denied (a DENY route matches, or no ALLOW/ALIAS route does)\n");
        printf("  access: NONE (not found)\n");
        return;
    }
    std::string clientList;
    for (const auto& c : candidates) clientList += (clientList.empty() ? "" : ",") + c;
    printf("  route: allowed, upstream '%s' through client%s '%s', as_group '%s', asl %d\n",
           m.upstream.c_str(), candidates.size() > 1 ? "s" : "", clientList.c_str(),
           m.asg.c_str(), m.asl);
    ASMEMBERPVT member = NULL;
    if (asActive) asAddMember(&member, m.asg.c_str());
    const char* note = as_rights(member, m.asl, user, host.c_str(), read, write);
    if (member) asRemoveMember(&member);
    if (write && g_readOnly.load()) {
        write = false;
        note = " (the configuration is readOnly)";
    }
    printf("  access: %s%s\n", rights_name(read, write), note);
}

void gate_route_report_cmd(const char* server) {
    std::vector<const GateServer*> list;
    {
        std::lock_guard<std::mutex> lock(serversMutex);
        for (const auto& kv : servers)
            if (!server || !server[0] || kv.first == server) list.push_back(kv.second.get());
    }
    if (list.empty()) {
        printf(server && server[0] ? "no server '%s'\n" : "no servers\n", server);
        return;
    }
    // Servers are never destroyed, so the pointers stay valid without serversMutex.
    for (const auto* srv : list) report_server(*srv);
}

// gateStart: configures rsrv from all servers -- their interfaces, each as "address:port" with
// the server's port, become EPICS_CAS_INTF_ADDR_LIST (an interface on a port other than rsrv's
// default gets that port for its TCP and UDP sockets, search replies and beacons: a GATEWAY
// PATCH in the vendored rsrv); their beacon address lists, auto-beacon flags and ignore lists
// are merged (rsrv has one of each) -- and fixes the interface-to-server table. GateMain.cpp
// then starts rsrv. Returns 0 on success.
int gate_start(void) {
    if (g_started.load()) {
        errlogPrintf("gateStart: already started\n");
        return -1;
    }
    std::lock_guard<std::mutex> lock(serversMutex);
    if (servers.empty()) {
        errlogPrintf("gateStart: no servers defined (gateLoadConfig or gateCreateServer first)\n");
        return -1;
    }
    std::vector<std::string> ifaces, beacons, ignores;
    bool autoBeacon = false;
    unsigned short defaultPort = default_server_port();
    for (const auto& kv : servers) {
        GateServer* srv = kv.second.get();
        unsigned short port = effective_port(*srv);
        for (unsigned int a : srv->ifaceAddrs) {
            struct sockaddr_in sa;
            char buf[64];
            memset(&sa, 0, sizeof(sa));
            sa.sin_family = AF_INET;
            sa.sin_addr.s_addr = a;
            sa.sin_port = htons(port);
            ipAddrToDottedIP(&sa, buf, sizeof(buf)); // "a.b.c.d:port"
            ifaces.push_back(buf);
            g_ifaceServers[IfaceKey(a, port == defaultPort ? 0 : port)] = srv;
        }
        if (!srv->beaconAddrList.empty()) beacons.push_back(srv->beaconAddrList);
        ignores.insert(ignores.end(), srv->ignoreAddrs.begin(), srv->ignoreAddrs.end());
        autoBeacon = autoBeacon || srv->autoBeacon;
    }
    epicsEnvSet("EPICS_CAS_INTF_ADDR_LIST", join(ifaces).c_str());
    epicsEnvSet("EPICS_CAS_BEACON_ADDR_LIST", join(beacons).c_str());
    epicsEnvSet("EPICS_CAS_AUTO_BEACON_ADDR_LIST", autoBeacon ? "YES" : "NO");
    epicsEnvSet("EPICS_CAS_IGNORE_ADDR_LIST", join(ignores).c_str());
    // The servers' "EPICS_CA*" settings rsrv has once for all of them (beacon period and port,
    // array sizes): check_server() made sure the servers agree. Left set, as rsrv's beacon task
    // reads EPICS_CAS_BEACON_PERIOD only once it runs.
    for (const auto& kv : servers)
        for (const auto& e : kv.second->rsrvEnv) {
            epicsEnvSet(e.first.c_str(), e.second.c_str());
            errlogPrintf("gateStart: %s=%s\n", e.first.c_str(), e.second.c_str());
        }
    g_started.store(true, std::memory_order_release);
    errlogPrintf("gateStart: starting the CA server on %s\n", join(ifaces).c_str());
    return 0;
}

int gate_report_skipped_interfaces(void) {
    int skipped = 0;
    for (const auto& kv : g_ifaceServers) {
        if (rsrv_gate_listening(kv.first.first, kv.first.second)) continue;
        struct sockaddr_in sa;
        char buf[64];
        memset(&sa, 0, sizeof(sa));
        sa.sin_family = AF_INET;
        sa.sin_addr.s_addr = kv.first.first;
        sa.sin_port = htons(effective_port(*kv.second));
        ipAddrToDottedIP(&sa, buf, sizeof(buf));
        errlogPrintf("gateStart: error: server '%s' is not served on %s\n", kv.second->name.c_str(), buf);
        skipped++;
    }
    return skipped;
}

// Registers the statistics PVs (gateInitStats, or a server's "statusprefix") as "<prefix><name>",
// visible on server `server` -- the prefix is used verbatim, as p4p's "statusprefix" (so it
// normally ends in a separator, e.g. "GW:STS:"). Several servers may use the same prefix and
// then share the entries; their values are always gateway-wide. See the
// GateStatEntry/RateCounters comments above. Comparable to the old PCAS-based Gateway's
// STAT_PVS (vctotal/pvtotal/connected/active/inactive) and RATE_STATS (clientEventRate/
// clientPostRate, here as an upstream/downstream x update/volume 2x2); CAS_DIAGNOSTICS
// (a PCAS-library-native diagnostic with no rsrv equivalent), CONTROL_PVS (report/reload/quit
// flags -- iocsh commands already cover that role here) and HEARTBEAT_PV (dead code even in
// the old implementation -- never actually updated) have no sensible equivalent in this
// architecture and are skipped.
extern "C++" bool gate_init_stats(const std::string& server, const std::string& prefix,
                     const std::string& as_group, std::string& err) {
    GateServer* srv = find_server(server);
    if (!srv) { err = "unknown server '" + server + "'"; return false; }
    if (prefix.empty()) { err = "empty statistics prefix"; return false; }
    std::string ag = as_group.empty() ? "DEFAULT" : as_group;
    // Registers (or, for a prefix another server already uses, shares) one entry.
    auto reg = [&](const std::string& full, std::function<void(GateStatEntry&)> init) {
        {
            std::lock_guard<std::mutex> lock(statEntriesMutex);
            auto it = statEntries.find(full);
            if (it != statEntries.end()) {
                it->second->servers.insert(srv);
                return;
            }
        }
        // Not std::make_unique: that is C++14, and CI builds this with -std=c++11.
        std::unique_ptr<GateStatEntry> entry(new GateStatEntry());
        entry->name = full;
        init(*entry);
        entry->servers.insert(srv);
        entry->asg = ag;
        // The entry's own copy (asLib keeps the pointer, see claim_view_locked()), not `ag`,
        // a local of this function.
        long as_status = asAddMember(&entry->asMember, entry->asg.c_str());
        if (as_status && as_status != S_asLib_asNotActive)
            errlogPrintf("gateInitStats: asAddMember('%s', as_group='%s') failed (status=%ld)\n",
                         full.c_str(), ag.c_str(), as_status);
        GateStatEntry* raw = entry.get();
        {
            std::lock_guard<std::mutex> lock(statHandlesMutex);
            statHandles.insert(raw);
        }
        std::lock_guard<std::mutex> lock(statEntriesMutex);
        statEntries[full] = std::move(entry);
    };
    // A statistics PV "<prefix><suffix>", plus its "<prefix><suffix>.DESC" (`desc`, at most
    // 39 characters, as a record's DESC field), which the old Gateway served too, and its
    // "<prefix><suffix>.EGU" (`units`, empty for a plain count, as a record's EGU field).
    auto add = [&](const char* suffix, const char* desc, std::function<double()> getter,
                    bool isDouble = false, const char* units = "", short precision = 0) {
        std::string full = prefix + suffix;
        reg(full, [&](GateStatEntry& e) {
            e.getter = std::move(getter);
            e.isDouble = isDouble;
            e.units = units;
            e.precision = precision;
        });
        auto field = [&](const char* fieldName, const char* text) {
            reg(full + "." + fieldName, [&](GateStatEntry& e) {
                e.getter = []{ return 0.0; };
                e.lastValue = 0; // constant: notify_stats_changed() never sees a change
                e.isString = true;
                e.text = text;
            });
        };
        field("DESC", desc);
        field("EGU", units);
    };
    // "vctotal" is a count of Virtual Connection *objects* (one per downstream client's claim
    // on one PV), not of raw TCP connections -- it equals "active" (the PV-count) except when
    // more than one client claims the same PV, in which case vctotal > active. See
    // docs/Gateway.html's own description of the old PCAS-based Gateway's vctotal for this
    // same distinction. Deliberately excludes any client's connections to the statistics PVs
    // themselves (GateStatEntry has no downstreamRefs at all), so merely querying
    // gwtest:vctotal never perturbs its own answer.
    // The descriptions of the old Gateway's PVs are the old Gateway's.
    add("vctotal", "Total VCs", []{ return (double)sum_channels([](GateChannel* c){
        return (long)c->downstreamRefs.load(std::memory_order_relaxed);
    }); });
    add("pvtotal", "Total PVs", []{ return (double)count_channels([](GateChannel*){ return true; }); });
    add("connected", "Connected PVs", []{ return (double)count_channels([](GateChannel* c){
        return c->caChid && ca_state(c->caChid) == cs_conn;
    }); });
    add("active", "Active PVs", []{ return (double)count_channels([](GateChannel* c){
        return c->caChid && ca_state(c->caChid) == cs_conn && c->downstreamRefs.load(std::memory_order_relaxed) > 0;
    }); });
    add("inactive", "Inactive PVs", []{ return (double)count_channels([](GateChannel* c){
        return c->caChid && ca_state(c->caChid) == cs_conn && c->downstreamRefs.load(std::memory_order_relaxed) == 0;
    }); });
    // Two pairs, each upstream (gateway<-IOC) + downstream (gateway->client): one pair counts
    // updates (events/sec), the other counts volume (bytes/sec of each event's raw
    // DBR_TIME_<native> payload) -- see RateCounters' comment for exactly what's counted where.
    add("upstreamEventRate", "Upstream Event Rate",
        []{ return g_upstreamRate.eventRate.load(std::memory_order_relaxed); }, true, "Hz", 2);
    add("downstreamEventRate", "Downstream Event Rate",
        []{ return g_downstreamRate.eventRate.load(std::memory_order_relaxed); }, true, "Hz", 2);
    add("upstreamVolumeRate", "Upstream Volume Rate",
        []{ return g_upstreamRate.byteRate.load(std::memory_order_relaxed); }, true, "B/s", 1);
    add("downstreamVolumeRate", "Downstream Volume Rate",
        []{ return g_downstreamRate.byteRate.load(std::memory_order_relaxed); }, true, "B/s", 1);
    // Searches from clients, the old Gateway's existTestRate.
    add("searchRate", "Search Rate",
        []{ return g_searchRate.eventRate.load(std::memory_order_relaxed); }, true, "Hz", 2);
    // Downstream delivery queues (see GateClientQueue): depth/bytes are the live totals summed
    // over every connected client's queue, dropped is cumulative since startup. A persistently
    // non-zero depth or a climbing "queueDropped" is the signal that some client can't keep up.
    add("queueDepth", "Queued Updates", []{ return (double)g_qDepth.load(std::memory_order_relaxed); });
    add("queueBytes", "Queued Bytes", []{ return (double)g_qBytes.load(std::memory_order_relaxed); },
        false, "B");
    add("queueMaxDepth", "Max. Queued Updates",
        []{ return (double)g_qDepthHigh.load(std::memory_order_relaxed); });
    add("queueMaxBytes", "Max. Queued Bytes",
        []{ return (double)g_qBytesHigh.load(std::memory_order_relaxed); }, false, "B");
    add("queueDropped", "Dropped Updates", []{
        return (double)(g_qDroppedOldest.load(std::memory_order_relaxed) +
                        g_qDroppedNewest.load(std::memory_order_relaxed));
    });
    // Started lazily, once, on the first gateInitStats call -- a gateway that never enables
    // statistics never spins up the background rate-ticking timer thread.
    std::call_once(g_rateStatsTimerOnce, []{
        epicsTimerQueueActive& queue = epicsTimerQueueActive::allocate(true);
        g_rateStatsTimer = new RateStatsTimer(queue);
    });
    errlogPrintf("gateInitStats: statistics PVs '%s*' on server '%s' (as_group='%s')\n",
                 prefix.c_str(), server.c_str(), ag.c_str());
    return true;
}

void gate_init_stats_cmd(const char* server, const char* prefix, const char* as_group) {
    std::string err;
    if (!gate_init_stats(server ? server : "", prefix ? prefix : "", as_group ? as_group : "", err))
        errlogPrintf("gateInitStats: %s\n", err.c_str());
}

// Loads an EPICS access security (ACF) file via the real libCom asLib, flipping on
// asActive -- until this is called, asCheckGet/asCheckPut/asAddClient/asAddMember (all
// vendored, unmodified rsrv/asLib code, already wired to GateView::asMember via
// asDbGetMemberPvt() in gateShim.c) short-circuit to "allow everything" (see CLAUDE.md).
// asLib is process-wide, so there is one ACF for all servers.
//
// The first file loaded while channels exist activates access security for them: their views
// and statistics entries get their asLib members on their next use (gate_get_as_member()), and
// rsrv adds the asLib clients of the downstream channels already claimed, as their claims
// couldn't (rsrv_gate_as_activated(), a GATEWAY PATCH).
extern "C++" bool gate_load_access_file(const std::string& filename, std::string& err) {
    bool wasActive = asActive;
    long status = asInitFile(filename.c_str(), "");
    if (status) {
        err = "asInitFile('" + filename + "') failed (status=" + std::to_string(status) + ")";
        return false;
    }
    errlogPrintf("gateway: access security file '%s' loaded\n", filename.c_str());
    if (!wasActive && asActive) rsrv_gate_as_activated();
    config_changed();
    return true;
}

void gate_load_access(const char* filename) {
    std::string err;
    if (!gate_load_access_file(filename ? filename : "", err))
        errlogPrintf("gateLoadAccess: %s\n", err.c_str());
}

#ifdef WITH_CAPUTLOG
// Shared implementation for gateLoadPutLogText/gateLoadPutLogJson (see the architecture
// comment above gate_trap_write_cb() for why neither sink can use any of caPutLog's own
// runtime code). addr: whitespace-separated "host[:port]" list of log-server destinations
// (default port 7011, matching both caPutLogClient.c's and CaPutJsonLogTask::default_port's
// own default). config: -1 disable / 0 on-change / 1 log-all / 2 log-all-no-filter
// (caPutLogNone/OnChange/All/AllNoFilter; 1 and 2 are equivalent here -- see above).
static void gate_load_put_log_cmd(const char* label, PutLogSink& sink, const char* addr, int config) {
    if (!addr || !addr[0]) {
        errlogPrintf("%s: no address given\n", label);
        return;
    }
    std::istringstream iss(addr);
    std::string token;
    int added = 0;
    {
        std::lock_guard<std::mutex> lock(sink.mutex);
        while (iss >> token) {
            struct sockaddr_in saddr;
            if (aToIPAddr(token.c_str(), 7011, &saddr) < 0) {
                errlogPrintf("%s: bad address '%s'\n", label, token.c_str());
                continue;
            }
            bool dup = false;
            for (auto& c : sink.clients) if (c.second == token) { dup = true; break; }
            if (dup) continue;
            logClientId id = logClientCreate(saddr.sin_addr, ntohs(saddr.sin_port));
            if (!id) {
                errlogPrintf("%s: logClientCreate('%s') failed\n", label, token.c_str());
                continue;
            }
            sink.clients.push_back({id, token});
            added++;
        }
        if (!added && sink.clients.empty()) {
            errlogPrintf("%s: no valid addresses configured\n", label);
            return;
        }
    }
    sink.config = (config >= caPutLogNone && config <= caPutLogAllNoFilter) ? config : caPutLogAll;
    g_putLogActive = true; // claims from now on keep the data subscription, for the old values
    std::call_once(g_trapWriteListenerOnce, []{
        g_trapWriteListenerId = asTrapWriteRegisterListener(gate_trap_write_cb);
    });
    errlogPrintf("%s: configured (addr='%s', config=%d)\n", label, addr, config);
}

void gate_load_put_log_text_cmd(const char* addr, int config, double timeout) {
    (void)timeout; // no burst coalescing (see architecture comment above)
    gate_load_put_log_cmd("gate_load_put_log_text_cmd", g_textSink, addr, config);
}

void gate_load_put_log_json_cmd(const char* addr, int config, double timeout) {
    (void)timeout;
    gate_load_put_log_cmd("gate_load_put_log_json_cmd", g_jsonSink, addr, config);
}

// gateLoadPutLogFile <filename>: a drop-in replacement for the old PCAS-based Gateway's
// "-putlog <file>" (see the PutLogFileSink/gate_send_put_log_file() comments above for the
// exact format match). Opens (truncating, matching the old gateway.cc's fopen(...,"w"))
// `filename` and writes the same header shape: a couple of startup-info lines, then a literal
// "Attempted Writes:" line -- testTop's test_logging.py parses up to that marker as a header
// (content not otherwise checked) and every line after it as one put each. Always logs every
// trapped write unconditionally (no on-change/burst config -- the old file writer had none;
// that's a caPutLogTask.c-specific feature only ever wired to the network sink).
void gate_load_put_log_file_cmd(const char* filename) {
    if (!filename || !filename[0]) {
        errlogPrintf("gate_load_put_log_file_cmd: no filename given\n");
        return;
    }
    FILE* fp = fopen(filename, "w");
    if (!fp) {
        errlogPrintf("gate_load_put_log_file_cmd: fopen('%s') failed\n", filename);
        return;
    }
    char timebuf[32];
    epicsTimeStamp now;
    epicsTimeGetCurrent(&now);
    epicsTimeToStrftime(timebuf, sizeof(timebuf), "%b %d %H:%M:%S", &now);
    fprintf(fp, "%s CA Gateway " GATEWAY_VERSION_STRING "\n", timebuf);
    fprintf(fp, "Attempted Writes:\n");
    fflush(fp);

    FILE* oldFp;
    {
        std::lock_guard<std::mutex> lock(g_fileSink.mutex);
        oldFp = g_fileSink.fp;
        g_fileSink.fp = fp;
        g_fileSink.enabled = true;
        g_putLogActive = true; // claims from now on keep the data subscription
    }
    if (oldFp) fclose(oldFp);

    std::call_once(g_trapWriteListenerOnce, []{
        g_trapWriteListenerId = asTrapWriteRegisterListener(gate_trap_write_cb);
    });
    errlogPrintf("gate_load_put_log_file_cmd: put-log file configured ('%s')\n", filename);
}
#else // !WITH_CAPUTLOG
// gateLoadPutLogText/gateLoadPutLogJson/gateLoadPutLogFile are still registered as iocsh
// commands (GateMain.cpp) regardless of how this was built, so a config script calling them
// doesn't hit an "unknown command" error either way -- it just gets a clear explanation
// instead of the feature silently doing nothing.
void gate_load_put_log_text_cmd(const char* addr, int config, double timeout) {
    (void)addr; (void)config; (void)timeout;
    errlogPrintf("gate_load_put_log_text_cmd: caPutLog support not built in -- set CAPUTLOG in RELEASE.local and rebuild\n");
}

void gate_load_put_log_json_cmd(const char* addr, int config, double timeout) {
    (void)addr; (void)config; (void)timeout;
    errlogPrintf("gate_load_put_log_json_cmd: caPutLog support not built in -- set CAPUTLOG in RELEASE.local and rebuild\n");
}

void gate_load_put_log_file_cmd(const char* filename) {
    (void)filename;
    errlogPrintf("gate_load_put_log_file_cmd: caPutLog support not built in -- set CAPUTLOG in RELEASE.local and rebuild\n");
}
#endif // WITH_CAPUTLOG
}

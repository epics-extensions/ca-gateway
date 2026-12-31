.. _ref-commands:

Shell commands
==============

The gateway is started as ``gateway [startup-script]``.
Like an IOC, it runs the commands of the startup script, if one is given,
then opens an EPICS shell (``iocsh``) on its standard input, its console;
it is configured and controlled with the commands below.
Of the shell's own commands, ``help``, ``exit``, ``< file`` (read commands from a file),
``iocshLoad``, ``iocshRun``, ``iocshCmd`` and ``on`` are available,
but not those an IOC adds, such as ``epicsEnvSet`` or ``var``:
set environment variables (for example ``EPICS_CA_MAX_ARRAY_BYTES``) before starting the gateway.
If the startup script fails, for example because a file is missing,
the gateway reports it and keeps running, as far as configured.

The gateway ends when the shell ends:
on ``exit``, or when standard input is closed.
SIGTERM, SIGHUP and SIGINT end it in the same orderly way;
if that takes longer than 5 seconds, it ends anyway.
See :doc:`../how-to/run-as-a-service` for running it under procServ,
which keeps its console open and restarts it when it ends.

Arguments containing spaces must be quoted.
Lists of interfaces, Gateway Clients and hosts are separated by spaces or commas, in one quoted argument;
address lists (``<addrlist>``, the put logs' ``<addresses>``) by spaces only.
An empty argument is written ``""``.

Setting up
----------

``gateLoadConfig <file>``
   Load a JSON configuration file:
   GW Clients, Gateway Servers, routes, the access security file and statistics PVs.
   See :doc:`configuration-file`.
   Nothing is applied if the file has any error.

``gateCreateClient <name> <addrlist> <autoaddrlist> <serverport>``
   Create an upstream GW Client, as in the configuration file's ``clients``.
   ``<autoaddrlist>`` is ``0`` or ``1``;
   ``<serverport>`` ``0`` means the default port.

   .. code-block:: text

      gateCreateClient machine "10.0.1.255 10.0.2.17" 0 0

``gateCreateServer <name> <interfaces> <clients> <addrlist> <autoaddrlist> <serverport>``
   Create a GW Server, as in the configuration file's ``servers``
   (except ``ignoreaddr``, which only the configuration file can set).
   ``<interfaces>`` and ``<clients>`` are lists;
   ``<addrlist>`` and ``<autoaddrlist>`` are the beacon destinations;
   ``<serverport>`` ``0`` means the default port.
   Only possible before ``gateStart``.

   .. code-block:: text

      gateCreateServer office "192.168.10.5" "machine" "192.168.10.255" 0 0

``gateLoadAccess <file>``
   Load the access security file (ACF) for the whole gateway.
   Running it again replaces the rules;
   if the new file doesn't parse, the previous rules stay in force.
   The rules apply to existing channels too, also when the first file is loaded while the gateway runs.
   Once the gateway serves, loading a file sends a beacon anomaly, as a route change does (below).

``gateInitStats <server> <prefix> [<as_group>]``
   Create the statistics PVs on a GW Server, named ``<prefix>`` followed by the statistic's name.
   ``<as_group>`` is their access security group, default ``DEFAULT``.
   See :doc:`statistics-pvs`.

``gateStart``
   Start serving on all GW Servers' interfaces.
   Prints ``gateStart: CA server running`` when done.
   An interface that can't be used, for example because its port is taken, is skipped:
   ``gateStart`` then names the GW Server and the address it is not served on.
   If no interface is left, the gateway exits with status 1.
   Can be run only once.

Routes
------

Routes can be changed at any time, before and after ``gateStart``.
New routes are appended after the existing ones.
They take effect for new searches and channels at once.

Once the gateway serves, a change sends a beacon anomaly within a second
(one for all changes made in a row, and subject to ``gateSetReconnectInhibit``),
as the |v2| did after rereading its pvlist:
clients still searching for names that were hidden then search again, and find them at once.

``gateAddPV <server> <pattern> <client> <as_group> <asl> <target>``
   Add an ``ALLOW`` route, or an ``ALIAS`` route if ``<target>`` is not empty.
   ``<client>`` ``""`` means any of the GW Server's GW Clients;
   ``<as_group>`` ``""`` means ``DEFAULT``.
   ``<target>`` uses PCRE2 substitution syntax (``$1``, ``${1}``).
   A target with a syntax error, or using a group the pattern doesn't have, is refused.

   .. code-block:: text

      gateAddPV office "SR:.*" "" READONLY 0 ""
      gateAddPV office "OLD:(.*)" machine READONLY 0 "SR:$1"

``gateAddDeny <server> <pattern> <hosts>``
   Add a ``DENY`` route.
   With ``<hosts>`` ``""``, the names are denied to everybody;
   otherwise only to clients on the listed hosts (names are resolved now).

``gateLoadPVList <server> <file>``
   Append the routes of a pvlist file, see :doc:`pvlist`.
   Nothing is added if the file has any error.

``gateClearRoutes <server>``
   Remove all routes of a GW Server.
   The GW Server then denies every name.

Tuning
------

``gateSetUnsubscribeDelay <seconds>``
   How long an upstream subscription, or a searched-for channel, may stay unused before the gateway cancels it.
   Default 30 seconds.
   See :doc:`../explanation/channel-lifecycle`.

``gateSetDeadTimeout <seconds>``
   How long the gateway keeps trying to connect a searched-for PV that no client has claimed, counted from the first search.
   Default 120 seconds;
   ``0`` means forever.

``gateSetInactiveTimeout <seconds>``
   How long a connected channel that no client uses is kept before the gateway removes it,
   closing its connection to the PV.
   Default 7200 seconds;
   ``0`` means forever.

``gateSetDisconnectTimeout <seconds>``
   How long a channel whose IOC has disconnected is kept, if no client uses it.
   Until then, the gateway notices when the PV comes back.
   Default 7200 seconds;
   ``0`` means forever.

``gateSetReconnectInhibit <seconds>``
   The minimum time between two beacon anomalies the gateway sends when PVs reconnect
   or the configuration changes.
   One requested within that time is sent once the time has passed.
   Default 300 seconds;
   ``0`` means a beacon anomaly for every reconnect.

``gateSetGetMode <server> <mode> <holdoff>``
   How a GW Server answers reads:
   ``upstream`` forwards them to the IOC (the default),
   at most one per PV and ``<holdoff>`` seconds (``0``: no limit);
   ``cache`` answers them from the gateway's cache.
   The same as the GW Server's ``getcache`` and ``getholdoff`` in the configuration file;
   applies to reads from then on.

``gateSetQueueLimits <maxElements> <maxBytes> <policy>``
   Limit the queue of updates waiting to be sent to each client.
   ``<maxElements>`` is the number of updates (default 2000),
   ``<maxBytes>`` the size of their data (default 16 MiB);
   ``0`` means no limit.
   ``<policy>`` is what happens to an update of a subscription (monitor) when a limit is reached:
   ``oldest`` drops the subscription's oldest queued update (the default),
   ``newest`` replaces its newest queued update with it.
   Either way only updates that a later one of the same subscription supersedes are dropped,
   so a client always gets each subscription's latest value.
   Applies to existing queues at once.
   See :doc:`../explanation/event-delivery`.

Put logging
-----------

These commands work only if the gateway was built with caPutLog support
(see :doc:`build-options`);
otherwise they print that the feature is not built in.
Puts are logged only for PVs whose access security group has a rule with ``TRAPWRITE``.
See :doc:`../how-to/log-puts` and :doc:`put-log-formats`.

``gateLoadPutLogText <addresses> <config> <timeout>``
   Send put logs in caPutLog's text format to log servers.
   ``<addresses>`` is a space-separated list of ``host[:port]`` (default port 7011).
   Running the command again adds its servers to those already configured;
   they can't be removed, but the log can be switched off.
   ``<config>``:
   ``-1`` switches this log off (still with a valid address as first argument),
   ``0`` logs only puts that change the value,
   ``1`` and ``2`` log every put (as does any other value).
   ``<timeout>`` is accepted for compatibility and ignored.

``gateLoadPutLogJson <addresses> <config> <timeout>``
   The same, in caPutLog's JSON format.

``gateLoadPutLogFile <file>``
   Write every put to a local file, in the format of the |v2|'s ``-putlog`` option.
   The file is emptied each time the command runs,
   so also at every start of the gateway (under procServ, at every restart);
   for a record that survives restarts, log to a log server.

Reports
-------

``gateVersion``
   Show the version of the gateway, and that of the EPICS Base it was built with.
   The gateway also prints its version when it starts.

``gateRouteReport [<server>]``
   List all GW Servers, or one, with their interfaces, ports, GW Clients, how they answer reads, and routes.

``gateAsTest <server> <pv> <user> <peer> <roles>``
   Show what a client would get for ``<pv>`` on ``<server>``,
   like the ``asTest`` PV of the p4p gateway:
   the route the name takes (or that it is denied),
   with its upstream name, GW Clients, access security group and level,
   and the access the client gets: ``READ WRITE``, ``READ`` or ``NONE``.
   Useful when a PV isn't found or a write is refused (see :doc:`../how-to/troubleshoot`).
   ``<user>`` is the client's user name,
   ``<peer>`` its host, as a name or an IPv4 address:
   ``DENY FROM`` routes match its address,
   host access groups (``HAG``) the name as given,
   as they match the host name a real client reports.
   ``<roles>`` is accepted for compatibility with p4p and ignored:
   Channel Access has no roles.
   Whether an IOC serves the PV isn't checked.

   .. code-block:: text

      epics> gateAsTest gw ops:temp alice ws1 ""
      gateAsTest: server 'gw', PV 'ops:temp', user 'alice', peer 'ws1' ..., host 'ws1'
        route: allowed, upstream 'ops:temp' through client 'default', as_group 'OPS', asl 0
        access: READ WRITE

``gateQueueReport <level>``
   Print the totals of the client queues;
   with ``<level>`` greater than 0, also each queue,
   identified by its address only, not by the client's host or user.

``casr [<level>]``
   The report of the Channel Access server, as on an IOC:
   the connected clients, and with higher levels their channels.

``casmatch <pattern> [<level>]``
   The clients that have channels whose names match ``<pattern>``
   (``*`` and ``?``, case-sensitive, on the name the client asked for):
   level 0 counts them, 1 adds the clients, 2 the channel names,
   3 their access rights, 4 connection details.
   It holds the server's locks while reporting, which can delay Channel Access traffic.

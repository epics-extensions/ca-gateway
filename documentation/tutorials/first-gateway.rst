.. _tutorial-first-gateway:

Your first gateway
==================

In this lesson you build the gateway, start a small IOC, put the gateway in front of it, and read, monitor and write a PV through the gateway.

At the end you will have this setup, all on your computer:

.. graph:: tutorial
   :caption: The tutorial setup, all on one computer

   rankdir="LR";
   cli [shape=box,label="caget / camonitor / caput\n(search 127.0.0.1:5070)"];
   subgraph clustergw {
       label="Gateway";
       gws [label="GW Server \"gw\"\n127.0.0.1:5070"];
       gwc [label="GW Client \"ioc\""];
   }
   ioc [shape=box,label="softIoc\nport 5064"];
   cli -- gws;
   gws -- gwc [style=invis];
   gwc -- ioc;

The IOC uses the standard Channel Access port 5064.
The gateway serves its clients on port 5070, so that you can tell the two apart:
a client that searches port 5070 can only ever reach the IOC through the gateway.

Build the gateway
-----------------

Tell the build where EPICS Base is.
In the top directory of the gateway sources, create a file ``configure/RELEASE.local`` with one line (use your own path):

.. code-block:: make

   EPICS_BASE = /opt/epics/base

Then build:

.. code-block:: console

   $ make

The program is ``bin/<arch>/gateway``, for example ``bin/linux-x86_64/gateway``.
Create a working directory for this tutorial, and from now on work in it:

.. code-block:: console

   $ mkdir ~/gw-tutorial
   $ cd ~/gw-tutorial
   $ export GATEWAY=/path/to/ca-gateway/bin/linux-x86_64/gateway

Start an IOC
------------

Create a file ``tut.db`` with two records:
a counter that counts up once a second, and a temperature set point:

.. code-block:: text

   record(calc, "tut:counter") {
       field(DESC, "Counts once a second")
       field(SCAN, "1 second")
       field(INPA, "tut:counter NPP")
       field(CALC, "A<999?A+1:0")
   }
   record(ao, "tut:setpoint") {
       field(DESC, "Temperature set point")
       field(EGU,  "degC")
       field(PREC, "1")
       field(DRVL, "10")
       field(DRVH, "30")
       field(VAL,  "21")
       field(PINI, "YES")
   }

Start the IOC in the first terminal:

.. code-block:: console

   $ softIoc -d tut.db

Leave it running.
In the second terminal, check that the IOC works:

.. code-block:: console

   $ caget tut:counter tut:setpoint
   tut:counter                    42
   tut:setpoint                   21

Configure the gateway
---------------------

The gateway reads its configuration from a JSON file.
It names the *Gateway Clients* (where to find IOCs) and *Gateway Servers* (where to accept connections from Channel Access clients).
Create ``gw.json``:

.. code-block:: json

   {
       "version": 2,
       "clients": [
           {
               "name": "ioc",
               "addrlist": "127.0.0.1",
               "autoaddrlist": false
           }
       ],
       "servers": [
           {
               "name": "gw",
               "clients": ["ioc"],
               "interface": ["127.0.0.1"],
               "serverport": 5070,
               "autoaddrlist": false
           }
       ]
   }

GW Client ``ioc`` searches for PVs only on ``127.0.0.1``, on the default port 5064, where your IOC is.
GW Server ``gw`` accepts clients on ``127.0.0.1``, port 5070, and finds the PVs they ask for through GW Client ``ioc``.
The GW Server's ``autoaddrlist`` switches off beacons to the broadcast addresses of your network:
you don't want this tutorial gateway to announce itself on your real network.

Start the gateway
-----------------

Started without arguments, the gateway opens an interactive EPICS shell (``iocsh``),
as an IOC does, and you configure it with commands.
(For a gateway in service, these commands go into a startup script, as for an IOC.)
In the third terminal:

.. code-block:: console

   $ $GATEWAY
   epics> gateLoadConfig gw.json
   ...
   gateLoadConfig: 'gw.json' loaded
   epics> gateStart
   ...
   gateStart: CA server running
   epics>

The gateway is running.
(``...`` stands for more messages, about the GW Clients, GW Servers and interfaces it set up.)
Leave this terminal open:
when its shell ends (``exit`` or :kbd:`Ctrl-D`), the gateway ends.

Read through the gateway
------------------------

In the second terminal, point the Channel Access tools at the gateway instead of the IOC:

.. code-block:: console

   $ export EPICS_CA_ADDR_LIST=127.0.0.1:5070
   $ export EPICS_CA_AUTO_ADDR_LIST=NO
   $ caget tut:counter
   tut:counter                    97

The value came through the gateway.
Ask for more than the value:

.. code-block:: console

   $ caget -d DBR_CTRL_DOUBLE tut:setpoint
   tut:setpoint
       Native data type: DBF_DOUBLE
       Request type:     DBR_CTRL_DOUBLE
       Element count:    1
       Value:            21
       Status:           NO_ALARM
       Severity:         NO_ALARM
       Units:            degC
       Precision:        1
       ...

Units, precision and limits are the IOC's:
the gateway passes them on.

Monitor and write
-----------------

Start a monitor:

.. code-block:: console

   $ camonitor tut:counter
   tut:counter                    2026-12-13 10:15:02.123456 101
   tut:counter                    2026-12-13 10:15:03.123456 102
   ...

Stop it with :kbd:`Ctrl-C`.
Now write the set point through the gateway, and read it from the IOC directly to see that the write arrived:

.. code-block:: console

   $ caput tut:setpoint 22.5
   Old : tut:setpoint                   21
   New : tut:setpoint                   22.5
   $ EPICS_CA_ADDR_LIST=127.0.0.1:5064 caget tut:setpoint
   tut:setpoint                   22.5

Look inside
-----------

Back in the gateway's shell, ask what it is doing:

.. code-block:: console

   epics> gateRouteReport
   epics> casr 1

``gateRouteReport`` lists the GW Servers with their interfaces, GW Clients and routes.
Your GW Server has no routes, so it allows every name.
``casr`` is the report of the Channel Access server inside the gateway, the same command an IOC has;
it lists the connected clients.

What you have learned
---------------------

* The gateway is configured with a JSON file of GW Clients and GW Servers, loaded with ``gateLoadConfig``, and started with ``gateStart``.
* Channel Access clients use the gateway like any IOC;
  only their address list changes.
* Values, alarms, time stamps and properties (units, limits, precision) pass through.

In the next lesson, :doc:`restricting-access`, you decide which PVs the gateway shows and who may write them.

Stop the gateway with ``exit`` if you are not continuing now.

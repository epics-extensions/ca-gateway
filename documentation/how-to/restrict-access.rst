Restrict access to PVs
======================

The gateway controls access at two levels:

* **Routes** (the pvlist and ``pvs``) decide which PV names a Gateway Server shows at all.
  A hidden PV doesn't exist for the Channel Access clients of that GW Server.
* **Access security** (the ACF file) decides who may read and write the PVs that are shown.

The IOCs' own access security still applies on top of this:
the gateway connects to IOCs as one client,
so IOC rules about users and hosts see the gateway's user and host, not the client's.
The gateway can restrict access further, never extend it.

See :doc:`../explanation/access-control` for how the two levels fit together.

Hide PVs
--------

Allow only the names you want to show, and deny exceptions:

.. code-block:: text

   # Show the storage ring and the beamline,
   SR:.*                 ALLOW
   BL1:.*                ALLOW
   # but not the IOCs' internal PVs.
   .*:iocStats:.*        DENY

A name that no ``ALLOW`` route matches is hidden;
a name that any ``DENY`` route matches is hidden too.

Patterns must match the whole name the client asks for, including a field or a channel filter.
To hide a single record, also deny these, or clients can still read it as ``SR:secret.VAL``:

.. code-block:: text

   SR:secret(?:\..*)?     DENY

See :ref:`ref-pvlist-fields`.

Hide PVs from some hosts only
-----------------------------

.. code-block:: text

   BL1:.*                DENY FROM opi-guest1 opi-guest2

Host names are resolved when the routes are loaded,
and the client's IP address is compared.
To hide *all* PVs from some hosts, use the GW Server's ``ignoreaddr`` instead.

Make everything read-only
-------------------------

Add ``"readOnly": true`` at the top level of the configuration file.
No PV of the gateway can then be written, whatever the access security file says.

Allow writes for some users and hosts
-------------------------------------

Assign the PVs to access security groups in the pvlist
(for a single record, with all its fields, as above):

.. code-block:: text

   .*                    ALLOW   READONLY
   BL1:.*                ALLOW   BL1
   BL1:.*:calib.*        ALLOW   BL1EXPERT

and define the groups in the access security file:

.. code-block:: text

   UAG(bl1staff)   { alice, bob }
   UAG(bl1experts) { alice }
   HAG(bl1consoles) { bl1-opi1, bl1-opi2 }

   ASG(DEFAULT) {
       RULE(1, READ)
   }
   ASG(READONLY) {
       RULE(1, READ)
   }
   ASG(BL1) {
       RULE(1, READ)
       RULE(1, WRITE) {
           UAG(bl1staff)
           HAG(bl1consoles)
       }
   }
   ASG(BL1EXPERT) {
       RULE(1, READ)
       RULE(1, WRITE) {
           UAG(bl1experts)
       }
   }

Name the file as the GW Server's ``access`` in the configuration file,
or load it with ``gateLoadAccess``.
The rules are the same as for an IOC;
see the access security chapter of the EPICS Application Developer's Guide.

.. important::

   User names and host names in ``UAG`` and ``HAG`` are those the client *reports*.
   Anybody can make a client report any name.
   Access security keeps honest people from making mistakes;
   it is no protection against attacks.

Things to know:

* Without an access security file, everybody may read and write everything that is shown.
  Once a file is loaded, a PV whose group isn't defined in it gets the rules of ``DEFAULT``,
  and without a ``DEFAULT`` group, no access at all.
* A route's access security level (``asl``, default ``0``) selects which rules apply:
  rules with level 1 apply to PVs of level 0 and 1,
  rules with level 0 only to PVs of level 0.
* There is one access security file for the whole gateway, shared by all GW Servers.

To check what a client gets, use ``gateAsTest`` on the gateway's console:
it shows the route a PV takes for a client and the access the client gets there.

.. code-block:: text

   epics> gateAsTest office ops:temp bob ws1 ""

Change the rules while the gateway runs
---------------------------------------

Edit the file and load it again:

.. code-block:: text

   epics> gateLoadAccess /etc/gateway/gateway.acf

The new rules apply at once, also to existing channels:
clients see their access rights change.
This holds for the first file loaded while the gateway runs, too.
If the file has an error, the old rules stay in force.

Routes can be added with ``gateAddPV``, ``gateAddDeny`` and ``gateLoadPVList``,
or all removed with ``gateClearRoutes``;
see :doc:`../reference/commands`.
Changed routes apply to new channels only.

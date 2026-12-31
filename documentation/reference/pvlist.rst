.. _ref-pvlist:

pvlist file
===========

A pvlist file lists the routes of a Gateway Server:
which PV names the GW Server serves, under which upstream names, through which access security group, and which names it hides.
It is given as a GW Server's ``pvlist`` in the :doc:`configuration file <configuration-file>` or loaded with the ``gateLoadPVList`` command.

The format is that of the |v2|'s ``GATEWAY.pvlist``, as interpreted by the pvAccess gateway of p4p.
The differences to the |v2| are listed in :ref:`ref-pvlist-v2`.

Syntax
------

The file is read line by line.
Words are separated by spaces or tabs.

* Empty lines are ignored.
* A line whose first word starts with ``#`` is a comment.
  Comments at the end of a line are **not** supported.
* Commands (``ALLOW``, ``ALIAS``, ``DENY``, ``FROM``) are not case sensitive.
  ``EVALUATION ORDER`` must be in capitals.

Each other line has one of these forms:

.. code-block:: text

   EVALUATION ORDER ALLOW, DENY
   <pattern>  ALLOW  [<asg> [<asl>]]
   <pattern>  ALIAS  <target>  [<asg> [<asl>]]
   <pattern>  DENY   [[FROM] <host> ...]

``<pattern>``
   A Perl-compatible regular expression (PCRE2) that must match the **whole** PV name the client asks for.
   ``SR:.*`` matches ``SR:current``, but ``SR:`` does not.

``<asg>``
   The access security group of the PV, as defined in the access security file.
   Default ``DEFAULT``.

``<asl>``
   The access security level of the PV, ``0`` or ``1``.
   Default ``0``.

``<target>``
   The name of the upstream PV.
   ``\1`` to ``\9`` (and higher) insert the groups matched by ``<pattern>``.
   A reference to a group the pattern doesn't have is an error.

``<host>``
   A host name or IPv4 address.
   Names are resolved when the file is loaded;
   a name that can't be resolved is an error.

Commands
--------

``EVALUATION ORDER ALLOW, DENY``
   Accepted for compatibility;
   this is the only evaluation order.
   ``EVALUATION ORDER DENY, ALLOW`` is ignored with a warning.
   Anything else is an error.

``ALLOW``
   Serve the names matching ``<pattern>`` under their own name.
   The pattern must not contain capture groups:
   use non-capturing groups ``(?:...)``, or ``ALIAS``.

``ALIAS``
   Serve the names matching ``<pattern>``, connecting to the upstream PV named by ``<target>``.

``DENY``
   Hide the names matching ``<pattern>``.
   With hosts, hide them only from clients on those hosts.

.. _ref-pvlist-evaluation:

Evaluation
----------

For each search and each connection request, the routes of the GW Server the request came in through are evaluated against the requested name:

#. If any ``DENY`` route matches the name, without hosts or with the requesting client's address among its hosts, the name is **denied**.
#. Otherwise, the **last** matching ``ALLOW`` or ``ALIAS`` route decides:
   its target, Gateway Client, access security group and level are used.
#. If no route matches, the name is **denied**.

Routes are taken in the order they were added:
the lines of a pvlist file in file order, then any JSON ``pvs`` entries, then any routes added by commands.
Put general rules first and special rules after them.

A denied name is treated as if it didn't exist:
the gateway doesn't answer searches for it and refuses to create a channel for it.

A GW Server whose routes were never configured allows every name (as if it had the single route ``.* ALLOW``).
Once routes have been configured, even an empty list denies everything.
An empty pvlist file counts as no pvlist.

Routes are evaluated on each request, so changes apply at once to new searches and new channels.
Existing channels are not affected.

.. _ref-pvlist-fields:

Fields and channel filters
--------------------------

A client can ask for a field of a record (``SR:current.EGU``),
and add a channel filter (``SR:image.{"arr":{"s":0,"e":99}}``).
To the gateway, both are simply part of the PV name:

* Patterns are matched against the whole name, including the field and the filter.
  A pattern for the record's name alone doesn't match them.
* The whole name, or the ``ALIAS`` target, is passed to the IOC, which does the filtering.
* Each spelling of a name is a PV of its own, with its own connection to the IOC.

.. warning::

   A ``DENY`` route for a record's name alone doesn't hide the record.
   With

   .. code-block:: text

      .*                    ALLOW
      SR:secret             DENY

   clients still get the same value as ``SR:secret.VAL`` or ``SR:secret.{}``.
   Let the pattern match these names too:

   .. code-block:: text

      SR:secret(?:\..*)?     DENY

The same holds for ``ALLOW`` routes that assign an access security group:
a more general route may apply to the record's other names, with another group.
To rename a record with all its fields and filters, pass them on:

.. code-block:: text

   ID1:gap(\..*)?         ALIAS   BL1:ID:gap\1

**Known limitation:**
filters that depend on earlier updates, such as ``dbnd`` (deadband) and ``dec`` (decimation),
can lose updates if clients monitor the same name with different event masks.
The IOC keeps the filter's state for each channel,
and these clients share the gateway's channel:
an update sent for one mask counts as sent for the others.
In the worst case, a client gets no updates after the first.
With ``getcache``, and for channels created while put logging is configured,
the gateway itself monitors the PV for value and alarm changes,
so then a single client using any other mask is affected.
Clients monitoring value and alarm changes (``DBE_VALUE | DBE_ALARM``), the default of most, are not affected
as long as no client uses another mask.

Example
-------

.. code-block:: text

   EVALUATION ORDER ALLOW, DENY

   # Everything is readable.
   .*                    ALLOW   READONLY

   # Operators may write the beamline PVs.
   BL1:.*                ALLOW   BEAMLINE   1

   # Old names of the undulator PVs.
   ID1:(.*)              ALIAS   BL1:ID:\1   BEAMLINE   1

   # Never show the internal PVs of the IOCs.
   .*:(?:iocStats|asyn):.* DENY

   # The other gateway must not see what it serves itself (loop prevention).
   SR:.*                 DENY    FROM 192.168.10.6

.. _ref-pvlist-v2:

Differences to the |v2|
-----------------------

* Regular expressions are PCRE2 in all cases.
  The |v2|'s default flavour (GNU regex in Emacs syntax, with ``\(...\)`` groups) is not supported,
  nor are negated patterns (``!pattern``).
  :doc:`gateway-v2` converts both.
* The |v2| searched each list from the bottom up and used the first match;
  here the last match is used.
  The result is the same.
* Only the evaluation order ``ALLOW, DENY`` exists:
  a matching ``DENY`` always wins.
  (With ``DENY, ALLOW``, the |v2| ignored ``DENY`` lines without hosts.)
* Comments at the end of a line, which the |v2| allowed, are not supported.
* ``PATTERN`` and ``PV``, which the |v2| took as ``ALLOW``, are not supported.
* The default access security level is ``0`` (the |v2|:
  ``1``).
* ``ALLOW`` patterns can't have capture groups.
* Host names in ``DENY FROM`` are resolved once, when the file is loaded, not for every request.
* Comments at the end of a line are not supported.
* If several routes with different access security groups lead to the same upstream PV, each name keeps its own group.
  (In the |v2|, which group applied was undefined.)

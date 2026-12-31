EPICS Channel Access Gateway v3
===============================

The Channel Access Gateway is a Channel Access server and client in one program.
Clients on one network connect to the gateway as if it were an IOC;
the gateway connects, once per PV, to the IOCs on another network and shares that connection among all its clients.
On the way it decides which PV names are visible, renames PVs, enforces access security and logs writes.

**This documentation applies to version 3**,
which is built on EPICS Base's own Channel Access server, ``rsrv``.
It replaces the |v2| (versions 1 and 2, based on the Portable Channel Access Server), which is configured differently.
Users of the |v2| should start with :doc:`how-to/migrate-from-v2`.

.. warning::

   Version 3 is an alpha version, for testing, not for production use.
   Its configuration format and commands may still change.

Links
-----

* `Source Code <https://github.com/epics-extensions/ca-gateway/tree/v3>`_ -
  the ``v3`` branch
* `Issue Tracker <https://github.com/epics-extensions/ca-gateway/issues>`_ -
  when things don't work (please mention the version)
* `Releases <https://github.com/epics-extensions/ca-gateway/releases>`_ -
  the latest of version 3 is `3.0.0~a1 <https://github.com/epics-extensions/ca-gateway/releases/tag/v3.0.0-a1>`_, an alpha version
* `Classic Gateway <https://github.com/epics-extensions/ca-gateway/tree/master>`_ -
  versions 1 and 2, on the ``master`` branch
* `EPICS <https://epics-controls.org>`_ -
  the control system toolkit the gateway belongs to

How this documentation is organized
-----------------------------------

The documentation has four parts, each written for a different need. [#diataxis]_

:doc:`tutorials/index`
   Lessons that take you through setting up a working gateway, step by step.
   Start here if you have never run this gateway.

:doc:`how-to/index`
   Recipes for specific tasks:
   connecting two networks, restricting access, logging puts, monitoring the gateway, migrating a |v2| setup.

:doc:`reference/index`
   Exact descriptions of the configuration file, the pvlist format, the shell commands, the statistics PVs and the log formats.

:doc:`explanation/index`
   Background:
   what a gateway is for, how this one is built, how it handles connections, subscriptions and access control, and why.

.. toctree::
   :maxdepth: 2
   :hidden:

   tutorials/index
   how-to/index
   reference/index
   explanation/index

.. [#diataxis] This structure follows the `Diátaxis <https://diataxis.fr/>`_ framework.

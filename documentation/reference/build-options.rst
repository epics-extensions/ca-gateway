.. _ref-build:

Build options
=============

The gateway is built with the EPICS build system, like any EPICS module.
How to build it is described in :doc:`../how-to/build-and-install`.

Requirements
------------

EPICS Base
   3.15 or 7.0.
   Base 3.14 is not supported:
   the gateway contains a copy of Base's Channel Access server, which needs Base 3.15's database channel interface.

PCRE2
   The 8-bit PCRE2 library, ``libpcre2-8``:
   at build time the development package
   (``libpcre2-dev`` on Debian and Ubuntu, ``pcre2-devel`` on RHEL and Fedora),
   at run time the library.

caPutLog (optional)
   Version 4.1 or later, for the network put logs.
   Only its header files are used;
   no caPutLog library is linked.

Settings
--------

Set these in ``configure/RELEASE.local``, or in a ``RELEASE.local`` file in the directory above the gateway's top directory.

``EPICS_BASE`` (required)
   The path of EPICS Base.

``CAPUTLOG`` (optional)
   The path of caPutLog.
   If set, the gateway is built with put-logging support
   (the ``gateLoadPutLogText``, ``gateLoadPutLogJson`` and ``gateLoadPutLogFile`` commands);
   otherwise these commands only print that the feature is not built in.

The |v2|'s build options
(``USE_PCRE2``, ``USE_DENY_FROM``, ``STAT_PVS``, ``RATE_STATS`` and others)
don't exist here:
the features they selected are always built in, or no longer exist.

Result
------

The build produces one program, ``bin/<EPICS_HOST_ARCH>/gateway``.
It is linked against Base's libraries as configured for Base
(shared or static).

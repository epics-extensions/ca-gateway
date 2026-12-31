Build and install the gateway
=============================

Install the requirements
------------------------

You need a built EPICS Base 3.15 or 7.0 and the PCRE2 development package:

.. code-block:: console

   $ sudo apt install libpcre2-dev        # Debian, Ubuntu
   $ sudo dnf install pcre2-devel         # RHEL, Fedora

For put logging to a log server, you also need the sources of caPutLog 4.1 or later.
It doesn't need to be built:
the gateway uses only its header files.

Configure the build
-------------------

Create ``configure/RELEASE.local`` in the gateway's top directory:

.. code-block:: make

   EPICS_BASE = /opt/epics/base
   # Optional, for put logging:
   CAPUTLOG = /opt/epics/modules/caPutLog

Build
-----

.. code-block:: console

   $ make

The program is ``bin/<EPICS_HOST_ARCH>/gateway``.
Next to it is ``gateway-v2`` (a Python 3 script),
which runs it with the command line of the |v2|, see :doc:`../reference/gateway-v2`.

To check a build without put logging, even if ``CAPUTLOG`` is set:

.. code-block:: console

   $ make -C src CAPUTLOG=

Check that it runs
------------------

.. code-block:: console

   $ bin/linux-x86_64/gateway
   CA Gateway 3.0.0~a1: configure, then gateStart
   epics> help gateLoadConfig
   epics> exit

Install
-------

Copy the program wherever you keep EPICS programs.
If Base was built with shared libraries, the program finds them through its run-time path,
so Base must stay where it was when the gateway was built.

Run the tests (optional)
------------------------

The test suite in ``testTop`` runs real IOCs and gateways and takes about ten minutes.
See ``testTop/README.md``.

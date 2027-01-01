.. _ref-gateway-v2:

gateway-v2: the classic command line
====================================

``gateway-v2`` runs this gateway with the command line and the environment of the |v2|.
It converts them, and the |v2|'s pvlist,
into a configuration of this gateway:
a configuration file, a pvlist and a startup script.
Then it runs the gateway with that configuration.

Use it to replace the |v2| without changing how it's started,
or, with ``--convert-only``, to write a configuration once
and run the gateway with it from then on
(see :doc:`../how-to/migrate-from-v2`).

It's installed next to the gateway, as ``bin/<EPICS_HOST_ARCH>/gateway-v2``,
and needs Python 3.

Usage
-----

.. code-block:: text

   gateway-v2 [<classic options>] [<wrapper options>]

The classic options are those of the |v2| (``gateway -help``),
with the same rules:
an option may be followed by more characters (``-sportX`` is ``-sport``),
a value can't start with ``-``,
and numbers are read up to the first character that isn't a digit.

The wrapper's own options start with two dashes:

``--convert-only``
   Write the configuration and stop.

``--config-dir <directory>``
   Where to write the configuration.
   Default: ``gateway-v3`` in the home directory.
   An existing configuration there is overwritten.

``--gateway <path>``
   The gateway executable.
   Default: ``gateway`` in the directory of ``gateway-v2``.

``--pcre``
   The |v2| was built with ``USE_PCRE2`` (or ``USE_PCRE``):
   its patterns are already Perl-compatible regular expressions.
   If you don't know, try ``ldd <v2 gateway> | grep pcre``
   (this finds nothing if the library was linked statically).

``--neg-regexp``
   The |v2| was built with ``USE_NEG_REGEXP``:
   a pattern starting with ``!`` matches the names that the rest of it doesn't match.

``--shell``
   Run the gateway in the foreground, with its interactive shell on the terminal.
   Not with ``-server`` or ``-log``.

The configuration
-----------------

``gateway-v2`` writes three files into the configuration directory:

``gateway.json``
   The configuration file, with one Gateway Client, ``upstream``,
   and one Gateway Server, ``downstream``.
   Paths in it are absolute.

``gateway.pvlist``
   The converted pvlist.
   Each route is below its original line, given as a comment.

``st.cmd``
   The startup script: ``gateLoadConfig``, the commands for the options below, ``gateStart``.
   Comments at its top give the original command line and the notes of the conversion.

The notes are also printed when ``gateway-v2`` starts:
options that have no equivalent,
and settings that work as in the |v2| but are probably not what you want,
such as beacons sent to the IOCs' networks.

Options
-------

.. list-table::
   :header-rows: 1
   :widths: 35 65

   * - Classic option
     - Converted to
   * - ``-home <dir>``, ``GATEWAY_HOME``
     - The directory that relative file names refer to, and where the log,
       ``gateway.killer``, ``gateway.restart`` and the configuration directory are written.
       Default: the current directory.
   * - ``-pvlist <file>``
     - The converted pvlist, see below.
       Default: ``gateway.pvlist`` in the home directory, if it exists;
       without a pvlist, all names are allowed with level 1, as in the |v2|.
   * - ``-access <file>``
     - GW Server ``access``.
       Default: ``gateway.access`` in the home directory, if it exists.
       A missing file is left out, with a note: the |v2| then allowed everything.
   * - ``-sip <address>``
     - GW Server ``interface``.
   * - ``-sport <port>``
     - GW Server ``serverport``.
   * - ``-signore <addresses>``
     - GW Server ``ignoreaddr``.
   * - ``-cip <addresses>``
     - Gateway Client ``addrlist``, with ``"autoaddrlist": false``.
   * - ``-cport <port>``
     - GW Client ``serverport``;
       also the GW Server's, without ``-sport`` or ``EPICS_CAS_SERVER_PORT``
       (as in the |v2|).
   * - ``-prefix <prefix>``
     - GW Server ``statusprefix``, ``<prefix>:``.
       Default: the host name, as in the |v2|.
   * - ``-ro``
     - ``readOnly``.
   * - ``-inactive_timeout``, ``-dead_timeout``, ``-disconnect_timeout``, ``-reconnect_inhibit``
     - ``gateSetInactiveTimeout``, ``gateSetDeadTimeout``, ``gateSetDisconnectTimeout``, ``gateSetReconnectInhibit``.
   * - ``-putlog <file>``
     - ``gateLoadPutLogFile``.
   * - ``-caputlog <address>``, ``-caputlogjson <address>``
     - ``gateLoadPutLogText``, ``gateLoadPutLogJson``, logging all puts, as the |v2| did.
   * - ``-log <file>``
     - The output of ``gateway-v2`` and the gateway goes to the file.
       A non-empty file of that name is first renamed to ``<file>.<seconds since 1970>``,
       and so is the ``-putlog`` file, as in the |v2|.
   * - ``-server``
     - ``gateway-v2`` returns at once and runs in the background,
       starting the gateway again whenever it ends:
       not sooner than 10 seconds after the last start,
       and at most 10 times in 10 minutes, as in the |v2|.
       The log goes to ``gateway.log`` without ``-log``.
   * - ``-uid <id>``, ``-gid <id>``
     - ``gateway-v2`` changes to this user and group before anything else.
   * - ``-no_scripts``
     - No ``gateway.killer`` and ``gateway.restart``.
   * - ``-help``
     - Prints the usage.
   * - ``-no_cache``
     - Reads forwarded to the IOC, this gateway's default.
       Without it, the GW Server gets ``"getcache": true``, with a note:
       reads from the cache, as the |v2| answered them.
   * - ``-connect_timeout``, ``-mask``, ``-archive``, ``-command``, ``-report``, ``-debug``
     - Ignored, with a note.
       See :doc:`v2-comparison` for why there is no equivalent.

``gateway.killer`` stops ``gateway-v2`` and the gateway,
``gateway.restart`` ends the gateway, which ``-server`` then starts again.

Environment
-----------

``gateway-v2`` reads the environment as the |v2| did,
after ``-cip`` has set ``EPICS_CA_ADDR_LIST`` and ``EPICS_CA_AUTO_ADDR_LIST=NO``,
and ``-cport`` has set ``EPICS_CA_SERVER_PORT``.

.. list-table::
   :header-rows: 1
   :widths: 45 55

   * - Variable
     - Converted to
   * - ``EPICS_CA_ADDR_LIST``, ``EPICS_CA_AUTO_ADDR_LIST``, ``EPICS_CA_SERVER_PORT``
     - GW Client ``addrlist``, ``autoaddrlist``, ``serverport``.
   * - ``EPICS_CAS_INTF_ADDR_LIST``
     - GW Server ``interface``, without ``-sip``.
   * - ``EPICS_CAS_SERVER_PORT``, else ``EPICS_CA_SERVER_PORT``
     - GW Server ``serverport``, without ``-sport``.
   * - ``EPICS_CAS_BEACON_ADDR_LIST``, else ``EPICS_CA_ADDR_LIST``
     - GW Server ``addrlist`` (beacons).
   * - ``EPICS_CAS_AUTO_BEACON_ADDR_LIST``, else ``EPICS_CA_AUTO_ADDR_LIST``
     - GW Server ``autoaddrlist`` (beacons).
   * - ``EPICS_CAS_IGNORE_ADDR_LIST``
     - GW Server ``ignoreaddr``, without ``-signore``.

The fallbacks are those of the |v2|'s server library.
With ``-cip`` and no ``EPICS_CAS_BEACON_ADDR_LIST``,
the |v2| sent its beacons to the IOCs' networks, not to its clients',
and so does the converted configuration.
Set ``EPICS_CAS_BEACON_ADDR_LIST`` to the clients' networks to fix that.

Other variables, such as ``EPICS_CA_MAX_ARRAY_BYTES``, pass through to the gateway.

The pvlist
----------

The pvlist is converted to have the same meaning as in the |v2|:

* Patterns are translated from the |v2|'s default flavour to PCRE2, see below.
  With ``--pcre`` they are taken as they are.
  A pvlist doesn't tell which of the two it was written for:
  ``gateway-v2`` prints a warning if patterns look like the other one.
  Take it seriously:
  most patterns are valid in both, but mean something else,
  so that a ``DENY`` line may no longer hide anything.
* Groups become non-capturing, ``(?:...)``, except in ``ALIAS`` lines.
* ``ALLOW`` and ``ALIAS`` lines get the group ``DEFAULT`` and the level ``1`` if they don't give them,
  as the |v2| did.
  A level that isn't a number is ``1``.
* ``PATTERN`` and ``PV`` lines, which the |v2| took as ``ALLOW``, become ``ALLOW``.
* Comments after a rule are removed.
* With ``EVALUATION ORDER DENY, ALLOW``, the |v2| never used ``DENY`` lines without hosts:
  they are dropped, with a note.
  ``DENY FROM`` lines are kept.
* In ``ALIAS`` targets, ``\1`` to ``\9`` stay group references,
  and a backslash before any other character is removed, as the |v2| did.
  A reference to a group the pattern doesn't have, which gave an empty string, is dropped, with a note.
  ``\0``, and ``\1`` to ``\9`` directly followed by a digit, can't be converted:
  ``gateway-v2`` stops with an error.
* Lines the |v2| ignored with an error message (no command, an unknown command) are dropped, with a note.

Without ``USE_PCRE2``, the |v2| compiled its patterns with the GNU regex library's ``re_compile_pattern()``,
whose default syntax is that of Emacs, not POSIX basic regular expressions:

.. list-table::
   :header-rows: 1
   :widths: 40 60

   * - Classic pattern
     - Meaning
   * - ``\(`` ``\)``, ``\|``
     - A group, alternatives.
   * - ``*``, ``+``, ``?``
     - Repetition.
       Literal at the start of the pattern, a group or an alternative, or after an anchor.
   * - ``(``, ``)``, ``{``, ``}``, ``|``, ``\{``, ``\}``, ``\+``, ``\?``
     - Literal characters.
   * - ``^``, ``$``
     - Anchors only at the start, or the end, of the pattern, a group or an alternative;
       literal elsewhere.
   * - ``[...]``
     - A character set, without classes such as ``[:digit:]``;
       a backslash in it is literal.
   * - ``\w``, ``\W``, ``\s``, ``\S``, ``\<``, ``\>``, ``\b``, ``\B``
     - Word and space characters, word boundaries.
   * - ``\`` and any other character
     - That character, literally (``\.`` is a dot, ``\d`` the letter ``d``).

The conversion is tested by matching random patterns with both libraries,
the |v2|'s and this gateway's.

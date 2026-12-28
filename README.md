<a target="_blank" href="https://github.com/epics-extensions/ca-gateway/actions/workflows/ci-scripts-build.yml?query=branch%3Av3">![GitHub Actions status][badge.gha]</a>


# Channel Access PV Gateway (rsrv-based rewrite)

> [!WARNING]
> **Work in progress.**
> This branch is an experimental rewrite of the CA Gateway.
> It has not been released and is not yet ready for production use:
> configuration and commands may still change.
> The classic Gateway is on the
> [`master` branch](https://github.com/epics-extensions/ca-gateway).
> Feedback from testing is very welcome.

The [EPICS](https://epics-controls.org) Channel Access PV Gateway is both a
Channel Access server and Channel Access client.
It provides a means for many clients to access a process variable,
while making only one connection to the server that owns the process variable.

It also provides additional access security beyond that on the server.
It thus protects critical servers while providing possibly restricted access
to needed process variables.

The Gateway typically runs on a machine with multiple network cards,
and the clients and the server may be on different subnets.

This rewrite is built on `rsrv`, the Channel Access server of an IOC,
instead of the PCAS server library.
Its configuration follows the pvAccess gateway of
[p4p](https://github.com/epics-base/p4p):
one gateway can serve several networks, each through its own Gateway Server,
and find PVs on several networks, each through its own Gateway Client.

## Documentation

The documentation is published at
**<https://epics-extensions.github.io/ca-gateway/>**.
Its sources are in [`documentation/`](documentation/).

- [Your first gateway](https://epics-extensions.github.io/ca-gateway/tutorials/first-gateway.html)
  is a tutorial to start with.
- [Build and install](https://epics-extensions.github.io/ca-gateway/how-to/build-and-install.html)
  lists the requirements and the build steps.
- [Migrate from the classic Gateway](https://epics-extensions.github.io/ca-gateway/how-to/migrate-from-v2.html)
  and the [comparison with the classic Gateway](https://epics-extensions.github.io/ca-gateway/reference/v2-comparison.html)
  cover what changes for an existing installation.

## Dependencies

- EPICS Base 3.15 or 7.0 (3.14 is not supported).
- PCRE2 (`libpcre2-dev` or `pcre2-devel`).
- Optional, for put logging to a log server:
  [caPutLog](https://github.com/epics-modules/caPutLog) 4.1 or later
  (only its header files are used).

The PCAS module is not needed.

## Continuous Integration

The CI jobs for this branch run on
[GitHub Actions](https://github.com/epics-extensions/ca-gateway/actions/workflows/ci-scripts-build.yml?query=branch%3Av3),
building against Base 3.15 and 7.0 and running the test suite in `testTop/`.

<!-- Links -->
[badge.gha]: https://github.com/epics-extensions/ca-gateway/actions/workflows/ci-scripts-build.yml/badge.svg?branch=v3

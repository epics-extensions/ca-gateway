<a target="_blank" href="https://github.com/epics-extensions/ca-gateway/actions/workflows/ci-scripts-build.yml?query=branch%3Av3">![GitHub Actions status][badge.gha]</a>

# EPICS Channel Access Gateway v3

<img src="documentation/_static/ca-gateway-icon.svg" alt="CA Gateway icon" width="128" align="right">

The [EPICS](https://epics-controls.org) Channel Access Gateway
connects Channel Access clients on one network to the IOCs on another,
sharing one connection per PV among all its clients.
It decides which PVs are visible, renames PVs,
enforces access security and logs writes.

Version 3 is a rewrite based on `rsrv`,
the Channel Access server of EPICS Base.

> [!WARNING]
> Version 3 is an alpha version, for testing.
> It is not ready for production use:
> its configuration format and commands may still change.
> Feedback from testing is very welcome.

- [**Documentation**](https://epics-extensions.github.io/ca-gateway/) -
  start here
- [Source Code](https://github.com/epics-extensions/ca-gateway/tree/v3) -
  the `v3` branch
- [Issue Tracker](https://github.com/epics-extensions/ca-gateway/issues) -
  when things don't work (please mention the version)
- [Releases](https://github.com/epics-extensions/ca-gateway/releases) -
  the latest of version 3 is [3.0.0~a1](https://github.com/epics-extensions/ca-gateway/releases/tag/v3.0.0-a1), an alpha version
- [Classic Gateway](https://github.com/epics-extensions/ca-gateway/tree/master) -
  versions 1 and 2, on the `master` branch

## License

The gateway is distributed subject to a Software License Agreement
found in the file [`LICENSE`](LICENSE)
that is included with this distribution.

<!-- Links -->
[badge.gha]: https://github.com/epics-extensions/ca-gateway/actions/workflows/ci-scripts-build.yml/badge.svg?branch=v3

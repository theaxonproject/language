# Packages

`make` builds AXON; these targets pack it for others. All results go to
`build/`.

| Command | Result | Needs |
|---|---|---|
| `make dist` | `axon-<version>-<target>.tar.gz`, which `axup` and `install.sh` can install | nothing else |
| `make deb` | `axon_<version>_<arch>.deb` for Debian and Ubuntu | nothing else |
| `make rpm` | `axon-<version>-<target>.rpm` for Fedora and openSUSE | `rpmbuild` |
| `make pkg` | `axon-<version>-<target>.pkg` for macOS | macOS |
| `windows/build-msi.ps1` | an installer for Windows, from the archive of `make dist` | Windows, WiX 5 |

`dist.ax` and `deb.ax` are AXON programs, which the interpreter that has just
been built runs.

A program needs at least the version of the C library that it was built with.
The releases for Linux are therefore built on an old system, and there are
separate ones for systems with musl, such as Alpine.

## Archives

```text
axon-<version>-<target>/
    bin/axon                 the interpreter with the library and all tools
    bin/axc, axfmt, ...      links to it (not in the archives for Windows)
    share/axon/              license, documentation, examples
```

The targets are `x86_64` or `aarch64`, followed by `-unknown-linux-gnu`,
`-unknown-linux-musl`, `-apple-darwin`, or `-pc-windows-gnu`.

## Releases

A tag such as `v2.0.0` starts `.github/workflows/release.yml`, which tests AXON
on every system, builds the archives, and publishes them together with
`SHA256SUMS`. `axup` and `install.sh` compare every download with this file.

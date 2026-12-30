# Roadmap

Version 2.0 is complete in the sense that everything that is described works.
These are the next steps, the most useful ones first.

1. **A public registry**, so that packages can be shared. The server exists
   (`axpkg serve`); it needs a place, accounts, and a page for searching.
2. **Extensions for editors** that start `axls` and color programs, for a start for
   Visual Studio Code and Neovim.
3. **Speed**: remember the types that an operation has met, and specialize its bytecode
   for them, as CPython does. Read and write JSON in C.
4. **Several processors**: groups of tasks in threads of their own, which exchange values
   by copying them.
5. **WebSocket and HTTP/2** in `axstd.http`.
6. **Functions in C**: structs, and calls from C into AXON.
7. **A debugger** with breakpoints for editors (Debug Adapter Protocol).
8. **Time zones by name** in `axstd.time`.

## Making a release

1. Change `AXON_VERSION` in `src/axon.h`, the version in `axon.toml`, and `CHANGELOG.md`.
2. `make test`
3. Push a tag such as `v2.1.0`. [release.yml](../.github/workflows/release.yml) tests,
   builds, and publishes the archives.

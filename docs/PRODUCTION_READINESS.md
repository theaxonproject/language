# State of AXON

What works, how that is tested, and what the limits are.

## What is tested

`make test` runs over 200 tests, all written in AXON:

- the language: every kind of statement, pattern, and type, and what programs print,
- the type checker: what it has to find, and what it must not complain about; and
  the standard library and all tools have to pass it themselves,
- the standard library, for example compression together with the program `gzip`, signatures
  against published examples, and HTTP, TCP, and TLS with real connections,
- the tools from the outside, as programs: projects are created, built, and run,
  packages are published to a registry and installed from it, and an editor talks to
  the language server,
- all examples, and all programs in the documentation with what they print.

[ci.yml](../.github/workflows/ci.yml) runs them for each change on Linux (x86-64 and
ARM64, with gcc and clang), Alpine Linux, macOS, and Windows, and once more with the
checks of the compiler for wrong memory accesses and undefined behavior.

For version 2.0, the tests were also run while the memory was collected at every
opportunity, which reveals values that the collector does not know about.

## What can be relied on

- A program in AXON cannot damage memory, whatever it does, as long as it does not call
  functions in C with wrong declarations. Mistakes at run time are panics with a trace.
- Codes of errors and warnings keep their meaning.
- Programs that run with a version keep running with later versions that have the same
  first number. Names that start with `_`, and the modules in `lib/axon/`, are not
  included; they can change at any time.

## Limits

- **Speed**: AXON interprets bytecode. Computations take far longer than in compiled
  languages. The README has numbers.
- **One processor**: tasks do not compute at the same time. Programs can start other
  processes for that.
- **Compiled programs** contain the source code. On macOS, they cannot be signed again
  after they have been made, which `codesign` would need for passing them on.
- **Functions in C** cannot take or return structs, and cannot call back into AXON. If a
  function in C waits, the whole program waits.
- **TLS** needs the OpenSSL library on the system.
- **HTTP** means HTTP/1.1; there is no HTTP/2 and no WebSocket.
- **Dates** know differences from UTC, but no time zones by name except that of the system.
- **Regular expressions** have no back references and no looking ahead.
- **Windows**: symbolic links can be made and followed, but `io.read_link` is not
  available, and the watcher looks for changes in intervals on all systems.
- **A public registry** for packages does not exist yet. `axpkg` works with your own
  registries, git repositories, and directories.

## Security

Text from outside is data in all functions of the library: `Command.new` starts
programs without a shell, `tar.extract` never writes outside of its directory, and
regular expressions cannot be made to take endless time. `crypto.constant_time_eq`
compares secrets, and `axlint` points out frequent mistakes (W060 to W065).

The hash functions, HMAC, PBKDF2, and Ed25519 are implementations of our own that pass the
published test values. They have not been reviewed by others, and Ed25519, which is
written in AXON, does not take the same time for all keys: do not sign with it where
others can measure how long it takes.

Please report problems with security privately to the maintainers.

# AXON Tools

All tools are in one program, `axon`. The names `axc`, `axbuild`, and so on are
links to it, and `axon axc …` works as well. They share the parser, the type
checker, and the formatter, so they agree on what a program means. Each tool and
each command explains itself with `--help`.

Exit statuses are the same everywhere: 0 means success, 1 that something was
found or went wrong, and 2 that the arguments make no sense. A running program
decides about its own status; a panic means 101.

## axc: running programs

| Command | What it does |
|---|---|
| `axc run [--release] FILE [args…]` | checks the program and runs it; `axon FILE` is short for it |
| `axc eval TEXT`, `axc -e TEXT` | runs a program from the command line |
| `axc check PATHS…` | checks files and directories without running anything |
| `axc test [PATHS…]` | runs the functions marked with `@test` |
| `axc compile FILE [-o OUTPUT] [--target TARGET]` | makes an executable |
| `axc disassemble FILE` | shows the bytecode |
| `axc explain [CODE]` | explains an error or a warning |

Options for `axc run` stand before the file; everything after it belongs to the
program. A program with mistakes is not run.

`--release` changes one thing: whole numbers that overflow wrap around instead of
being an error.

### Compiled programs

`axc compile` makes one file that runs without AXON being installed. It is a copy
of the interpreter, followed by the modules of the program. It starts and runs as
fast as with `axc run`, not faster: AXON has no compiler to machine code. The
file contains the source code of the program, which others can read.

`--target` makes executables for other systems. `axup target add` installs the
interpreters for them.

### Tests

`axc test` runs each test file in a process of its own, several of them at the
same time. A test passes when it returns, and fails if it panics, returns an
`Err`, or takes too long. Without paths, all files below the current directory
are searched for tests.

`--filter` selects tests by name, `--coverage` shows which lines ran, and
`--bench` measures the functions marked with `@bench`.

## axrepl: interactive sessions

`axon` or `axrepl` starts a session. It evaluates expressions, statements, and
declarations, and shows their values. An open bracket or a line that starts a
block makes it ask for more lines; an empty line ends the block. Tab completes
names.

| Command | What it does |
|---|---|
| `:type EXPRESSION` | shows the type |
| `:doc NAME` | shows the documentation, such as `:doc Vec.map` |
| `:names` | lists what the session has defined |
| `:load FILE` | runs a file in the session |
| `:time EXPRESSION` | measures the time |
| `:code EXPRESSION` | shows the bytecode |
| `:reset` | forgets everything |
| `:quit` | ends the session |

## axbuild: projects

A project is a directory with a file `axon.toml`. Its code is in `src/`:
`src/main.ax` is the program, and `src/lib.ax` is what others get with `use`.

| Command | What it does |
|---|---|
| `axbuild new PATH [--lib]`, `axbuild init` | makes a project |
| `axbuild check` | looks for mistakes |
| `axbuild run [args…]` | runs the program |
| `axbuild test`, `axbuild bench` | runs tests and benchmarks |
| `axbuild build [--release]` | makes an executable in `target/debug/` or `target/release/` |
| `axbuild cross --target TARGET` | the same for another system |
| `axbuild install [--root DIR]` | builds the program and puts it into `bin/` of `~/.axon` |
| `axbuild doc [--std]` | writes web pages from `##` comments, for the project or the standard library |
| `axbuild fmt [--check]`, `axbuild lint [--fix]` | formats and reviews all files |
| `axbuild clean` | removes `target/` |

### axon.toml

```toml
[package]
name = "zoe/colors"             # author/name; the author can be missing
version = "1.0.0"
description = "Names of colors"
authors = ["Zoe"]
license = "MIT"
homepage = "https://example.com"
repository = "https://example.com/colors.git"
keywords = ["color"]
categories = ["graphics"]
main = "src/main.ax"            # the program, if it is somewhere else
include = ["data"]              # more files that belong into the package
axon = ">=2.0"                  # the versions of AXON that it works with

[dependencies]
"ada/shapes" = "1.2"            # from the registry: 1.2 or newer, but below 2.0
"ada/lines" = { git = "https://example.com/lines.git", tag = "v0.3" }
"ada/points" = { path = "../points" }

[dev_dependencies]              # only for tests
"ada/checks" = "0.4"

[lint]
allow = ["W033"]
deny = ["W023"]

[profile.debug]                 # axbuild run, axbuild build
overflow_checks = true

[profile.release]               # with --release
overflow_checks = false
```

Everything but the name is optional. Settings that do not exist are reported.

## axpkg: packages

| Command | What it does |
|---|---|
| `axpkg add NAME[@VERSION]… [--dev]` | adds dependencies; `--git ADDRESS` and `--path DIR` take them from elsewhere |
| `axpkg remove NAME…` | removes them |
| `axpkg install [--locked] [--offline]` | installs what is missing |
| `axpkg update [NAME…]` | uses newer versions |
| `axpkg list`, `axpkg vendor` | shows the dependencies, or copies them to `vendor/` |
| `axpkg audit` | compares them with the registry's list of known problems |
| `axpkg search WORDS…`, `axpkg info NAME` | asks the registry |
| `axpkg login`, `axpkg logout` | stores or removes the token for publishing |
| `axpkg publish [--dry-run]`, `axpkg yank NAME@VERSION` | publishes or withdraws a version |
| `axpkg serve DIR` | runs a registry |

Packages are installed in `.axon/packages/` of the project. `use colors` finds
`zoe/colors` there.

### Versions

Versions follow [semantic versioning](https://semver.org). A requirement like
`"1.2"` or `"^1.2"` allows everything below 2.0 that is at least 1.2; `~1.2.3`,
`=1.2.3`, `>=1.2, <1.5`, and `*` are possible, too. There is one version of each
package in a project. `axpkg` chooses the newest versions that fit together, and
tries older ones if they do not; if there is no solution, it explains the
conflict.

`axon.lock` records the versions that were chosen, where they come from, and the
SHA-256 checksums of their archives. They stay the same until `axpkg update`. The
file belongs into version control.

### Registries

`AXON_REGISTRY`, or `url` below `[registry]` in `~/.axon/config.toml`, is the
address of the registry. The default is the address that is planned for a public
one, `https://m5rcel.neocities.org/axon/api/v1`; this repository does not run it.
`axpkg serve DIR` runs a registry of your own, and `axpkg serve DIR --add-user
NAME` creates a token for a user.

Published versions cannot be changed. They are signed with an Ed25519 key, which
`axpkg publish` creates in `~/.axon/signing.key` the first time. A registry accepts
packages of an author only with the key that was used first, and `axpkg` checks
the signature after each download.

A registry is a web server with these addresses. All answers are JSON, except for
the archives; failures have a status of 400 or more and look like
`{"error": "…"}`.

| Request | Answer |
|---|---|
| `GET /packages/AUTHOR/NAME` | name, description, license, homepage, repository, keywords, `latest`, `versions`, and `releases` |
| `GET /packages/AUTHOR/NAME/VERSION` | one release: `version`, `sha256`, `signature`, `signing_key`, `dependencies`, `axon`, `size`, `published_at`, `yanked` |
| `GET /packages/AUTHOR/NAME/VERSION/download` | the archive (`.tar.gz`) |
| `GET /search?q=WORDS` | `{"results": [{"name", "latest", "description"}, …]}` |
| `GET /advisories` | `{"advisories": [{"id", "package", "affected", "severity", "title"}, …]}` |
| `GET /me` | `{"user": NAME}` for a valid token |
| `POST /packages/publish` | takes the archive, and answers 201 |
| `POST /packages/AUTHOR/NAME/VERSION/yank` | takes `{"yanked": true}` |

The last three need the header `Authorization: Bearer TOKEN`. Publishing also
needs `X-Axon-Key`, the public key, and `X-Axon-Signature`, both in hexadecimal
digits. The signed text consists of the lines `axon package`, the name, the
version, and the checksum of the archive, each with a line break at its end.

## axfmt: formatting

`axfmt PATHS…` writes files in the usual style; `-` formats the standard input.
There is nothing to configure: four spaces for each level, lines of up to 100
characters if possible, sorted imports. Formatting twice changes nothing more,
and files with syntax errors are left alone. `--check` only tells whether files
are formatted, and `--diff` shows what would change.

## axlint: reviewing

`axlint PATHS…` finds code that is correct for the type checker but looks like a
mistake, or could be simpler, faster, or safer. `--list` shows all rules,
`--explain W023` explains one, `--fix` repairs what does not need a decision, and
`--json` is meant for other programs. The rules are listed in
[errors.md](../errors.md), too.

`--allow W033` and `--deny W023` change what is reported, as does `[lint]` in
`axon.toml`. A comment allows something in one place:

```axon
use axstd.crypto

# axlint: allow W062
println(crypto.md5("only a checksum").len())
```

## axls: the language server

Editors start `axls` and talk to it with the Language Server Protocol 3.17 on
its standard input and output. It offers diagnostics from the type checker and
the linter while typing, completion, descriptions, help with arguments, going to
declarations, finding and highlighting uses, renaming, formatting, repairs,
types as hints in the text, outlines, search for names, folding, calls of
functions, and colors by meaning.

## axup: versions of AXON

| Command | What it does |
|---|---|
| `axup install [stable\|nightly\|VERSION]` | installs a version; `--from FILE` takes an archive |
| `axup default NAME` | makes its tools the ones in `~/.axon/bin` |
| `axup update` | updates `stable` and `nightly` |
| `axup list`, `axup show`, `axup uninstall NAME` | shows and removes versions |
| `axup run NAME axc …` | runs a tool of a certain version |
| `axup target add TARGET` | installs what `axc compile --target` needs |

Everything is in `~/.axon`, or the directory in `AXON_DIR`. Archives come from
the releases of this repository, or from the address in `AXUP_SERVER`, and are
compared with the checksums in `SHA256SUMS`.

## Systems

| Target | |
|---|---|
| `x86_64-unknown-linux-gnu`, `aarch64-unknown-linux-gnu` | Linux with glibc |
| `x86_64-unknown-linux-musl`, `aarch64-unknown-linux-musl` | Linux with musl, such as Alpine |
| `x86_64-apple-darwin`, `aarch64-apple-darwin` | macOS |
| `x86_64-pc-windows-gnu` | Windows 10 and newer |

[PRODUCTION_READINESS.md](../PRODUCTION_READINESS.md) tells how each of them is
tested.

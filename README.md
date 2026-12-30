# AXON

AXON is a programming language with the comfort of a scripting language and a type
checker that finds mistakes before a program runs. One small program contains
everything: the interpreter, the standard library, and all tools.

```axon
use axstd.json

@derive(Json)
struct City
    name: str
    people: int
    river: str?

const DATA = """[
    {"name": "Hamburg", "people": 1910000, "river": "Elbe"},
    {"name": "Berlin", "people": 3769000, "river": "Spree"},
    {"name": "Bielefeld", "people": 334000}
]"""

fn load(text: str) -> Vec(City)!str
    return json.parse_as(Vec(City))(text)

fn main() -> void!str
    let cities = try load(DATA)
    for c in cities.sort_by_key(c => -c.people) do
        let place = match c.river do
            case Some(river) then f"on the {river}"
            case None then "without a large river"
        println(f"{c.name:<10} {c.people:>10,}  {place}")
    return Ok(())
```

```output
Berlin      3,769,000  on the Spree
Hamburg     1,910,000  on the Elbe
Bielefeld     334,000  without a large river
```

AXON is built like CPython: **the interpreter is written in C, and everything
else in AXON itself** — the standard library, the type checker, the formatter, the
linter, the build tool, the package manager, the language server, and the tests.

## Getting started

Building needs a C compiler and `make`, and takes less than a minute:

```sh
git clone https://github.com/theaxonproject/language axon
cd axon
make
sudo make install          # or: make install PREFIX=~/.local
```

Try it:

```sh
axon                                 # an interactive session
axon examples/01_hello.ax            # run a program
axc -e 'println((1..=10).sum())'     # run a line

axbuild new hello                    # make a project
cd hello
axbuild run
axbuild test
```

## What is in it

- **A language** with type inference, options and results instead of null and
  exceptions, pattern matching that must cover every case, closures, traits, type
  parameters, tasks, and channels. Types can be left out in most places.
- **A type checker** whose messages show the place, explain the problem, and
  suggest what was probably meant.
- **A standard library** with files, processes, HTTP client and server, TLS, JSON,
  TOML, YAML, CSV, regular expressions, dates, compression, cryptography, command
  lines, logging, and tests with random data.
- **Tools** for everything around it:

| | |
|---|---|
| `axc` | runs, checks, tests, and compiles programs to single files |
| `axrepl` | interactive session with completion and documentation |
| `axbuild` | projects: new, run, test, build, documentation |
| `axpkg` | packages: dependencies, lock file, signatures, registries |
| `axfmt` | formats programs |
| `axlint` | reviews programs, and repairs some findings |
| `axls` | language server for editors |
| `axup` | installs and updates versions of AXON |

## Learning more

- [Language reference](docs/spec/language-reference.md) and
  [grammar](docs/spec/grammar.ebnf)
- [Standard library](docs/spec/standard-library-contract.md); `axbuild doc --std`
  makes web pages with all functions
- [Tools](docs/spec/toolchain-contract.md)
- [Examples](docs/spec/canonical-examples.md), from "Hello, World!" to a web
  service
- [Errors and warnings](docs/errors.md)
- [How it works inside](docs/ARCHITECTURE.md), and
  [why it is like this](docs/spec/design-decisions.md)

## What to expect

**Speed.** AXON is an interpreter: it runs bytecode, and has no compiler to machine
code. In four small programs, it needed between a fifth and four fifths of the time
of CPython 3.13 on the same computer (Linux, x86-64):

| | AXON | CPython |
|---|---:|---:|
| recursive calls, `fib(32)` | 97 ms | 193 ms |
| 50 million turns of a loop | 328 ms | 1687 ms |
| building and walking trees of objects | 73 ms | 229 ms |
| texts, maps, sorting | 206 ms | 244 ms |
| start of an empty program | 14 ms | 12 ms |

Where Python uses libraries written in C, it is faster: reading JSON takes AXON
about five times as long.

**Compiled programs** made with `axc compile` are single files that run without
AXON being installed. They contain the interpreter and the source code of the
program, so they are not faster, and others can read the code.

**Tasks** take turns on one processor. They are made for programs that wait for
many things; computing on several processors needs several processes.

[PRODUCTION_READINESS.md](docs/PRODUCTION_READINESS.md) describes how AXON is
tested, on which systems, and what its limits are.

## Working on AXON

```text
src/          the interpreter, in C
lib/          the standard library, in AXON
lib/axon/     type checker, formatter, linter, and other parts of the tools
tools/        the tools themselves
tests/        the tests
examples/     programs that show the language
packaging/    archives and packages for distributions
docs/         documentation
```

```sh
make test                            # all tests, takes a few seconds
build/bin/axc test tests/core_test.ax
make dist                            # an archive for others
```

Changes in `lib/` and `tools/` need a new `make`, since they are part of the
program. [ARCHITECTURE.md](docs/ARCHITECTURE.md) explains where to find what.

AXON is available under the [MIT License](LICENSE).
[CHANGELOG.md](CHANGELOG.md) lists what has changed.

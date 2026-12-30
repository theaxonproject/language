# How AXON Works Inside

`axon` is one executable. It contains the interpreter, which is written in C, and
as text the standard library and the tools, which are written in AXON. The names
`axc`, `axfmt`, and so on are links to it; the name it is started with selects
the tool.

## Building

The build has two stages, because AXON is needed to build AXON:

1. The C files in `src/` make an interpreter that reads its library from `lib/`.
2. This interpreter runs `tools/embed.ax`, which writes `lib/` and `tools/` into a
   C file. Together with the others, it makes the final executable.

A C compiler is all that is needed. Nothing that has been generated is in the
repository.

## From text to result

```text
text ──lexer.c──► tokens ──parser.c──► syntax tree ──compile.c──► bytecode ──vm.c──► result
                                            │
                                            └─► lib/axon/check.ax: is it correct?
```

| File | Contents |
|---|---|
| `src/lexer.c` | tokens, including those for indentation |
| `src/parser.c`, `ast.h` | the syntax tree, for the interpreter and for all tools |
| `src/module.c` | finds and loads modules, and declares what they contain |
| `src/compile.c`, `code.h` | translates functions into bytecode for registers |
| `src/vm.c` | runs bytecode |
| `src/data.c`, `str.c`, `format.c` | lists, maps, texts, and how values are written |
| `src/gc.c` | memory |
| `src/sched.c` | tasks, channels, and waiting |
| `src/natives*.c`, `deflate.c`, `regex.c`, `ffi.c` | functions for the library |
| `src/main.c` | start of the program, choice of the tool |

### Values

A value has 16 bytes: a tag for its type, and a number or a pointer. `Some`, `Ok`,
and `Err` are bits in the tag, so options and results need no memory. A
`Vec(uint8)` stores one byte for each element.

The interpreter does not rely on the type checker. It checks the types of values at
each operation, and calls that do not fit panic. After `axon --unchecked`, a
program runs without being checked first.

### Memory

The collector marks what can be reached and frees everything else. It never moves
objects, and runs only at certain points of the bytecode, so functions in C can
use pointers without precautions, as long as they do not call back into AXON;
around such calls, they register their values with `gc_root`.

### Tasks

Each task has a stack of its own. They all run on one thread. A function that would
have to wait returns `NR_BLOCK` and says what for; the scheduler continues with
another task and tries again when the system reports that it is ready (`poll`,
on Windows `WSAPoll`). After a number of calls and jumps, a task has to let the
others go on.

### Functions in C

`extern fn` declares a function in the library whose body is in C. The tables at the
end of `src/natives*.c` connect them by name: `{"io.open", io_open}`. Everything
else about a function, including its types and its documentation, is in the
AXON file.

## The type checker

It is written in AXON and works on the syntax tree from the parser in C.

| File | Contents |
|---|---|
| `lib/axon/ast.ax` | the syntax tree |
| `lib/axon/types.ax` | types, and what fits to what |
| `lib/axon/modules.ax` | modules, imports, declarations |
| `lib/axon/check.ax` | expressions and statements |
| `lib/axon/patterns.ax` | does a `match` cover everything? |
| `lib/axon/errors.ax` | the explanations of `axc explain` |

It goes through a program once, and works out types with unification: an empty list
starts with an unknown element type, which is filled in as soon as something is known
about it. Where a number has to become a floating point number, it leaves a hint
for the compiler.

Function bodies of the library are not checked with each program. The test
`the_standard_library_is_correct` does it.

## The tools

| Tool | Main parts |
|---|---|
| `tools/axc.ax` | `driver.ax`, `runner.ax` (tests), `bundle.ax` (compiled programs) |
| `tools/axfmt.ax` | `format.ax` |
| `tools/axlint.ax` | `lint.ax` |
| `tools/axls.ax` | `editor.ax`, `complete.ax`, `rpc.ax` |
| `tools/axbuild.ax` | `project.ax`, `docs.ax`, `pages.ax` |
| `tools/axpkg.ax` | `packages.ax`, `registry.ax` |
| `tools/axup.ax` | `toolchains.ax` |

`axc compile` copies the interpreter and appends the modules of the program, a list of
them, and a mark at the very end. When `axon` starts, it looks for this mark in its
own file.

## Tests

`make test` runs everything in `tests/`:

| File | About |
|---|---|
| `core_test.ax`, `library_test.ax`, `system_test.ax` | the standard library |
| `language_test.ax`, `programs/` | the language |
| `checker_test.ax`, `errors_test.ax`, `lint_test.ax` | messages about programs |
| `tools_test.ax`, `axls_test.ax`, `packages_test.ax`, `toolchains_test.ax` | the tools, used from the outside |
| `examples_test.ax`, `docs_test.ax` | the examples and the documentation |

After changes in the C code, a build with the sanitizers of the compiler finds
mistakes with memory. With `AXON_GC_STRESS=1`, AXON also collects at
every opportunity:

```sh
make BUILD=build-asan OPT="-O1 -g -fsanitize=address,undefined" STRIP=
AXON_GC_STRESS=1 build-asan/bin/axon tests/programs/tasks.ax
```

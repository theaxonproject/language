# Design Decisions

## An interpreter in C, and everything else in AXON

The interpreter in `src/` reads programs, turns them into bytecode, and runs
them. It depends on nothing but a C compiler and the C library. Everything that
can be written in AXON is written in AXON: the standard library, the type
checker, the formatter, the linter, the package manager, the language server, and
the tests. This keeps the part small in which mistakes crash, and makes AXON its
own largest user: what is missing or slow shows up at once.

CPython works in the same way. Like there, programs start at once and run
everywhere, but computations take longer than in compiled languages.

## Types are checked before a program runs

Types find mistakes early, serve as documentation, and let editors help. The
checker is a program of its own that the interpreter does not depend on:
the interpreter knows the types of all values at run time and checks operations
itself. A mistake in the checker can therefore let a wrong program start, but
cannot make it read wrong memory. `any` marks the places where types are only
known at run time.

## Blocks with indentation and words

Indentation shows the structure of a program anyway, so braces would repeat it.
A block also needs a word in front of it, such as `do`, `then`, or `=`: wrong
indentation is an error instead of changing the meaning. One level always is four
spaces, so that programs look the same everywhere.

## Errors are values

Exceptions can come from every call, which nobody sees. With `T!E`, the type of a
function says that it can fail, and `try` marks each place where a failure is
passed on. Panics are for mistakes in programs, which no caller can handle in a
sensible way.

## Automatic memory, visible changes

A garbage collector releases memory. Ownership and borrowing, as earlier drafts
of this language had planned, prevent more mistakes at compile time, but make
ordinary programs harder to write, and pay off most in languages that compile to
machine code.

Two ideas of them stay, because they help readers: variables do not change
without `mut`, and a call shows with `mut ref` that it can change a variable.

## Lists, maps, and structs are shared

Assignments and calls do not copy them, so they are always fast, and no program
is slow because of an invisible copy. `clone` copies where it is needed.

## Traits are declared

A type has a trait only if an `impl` block says so, not because it happens to have
methods with the right names. Changing a method then causes an error where the
promise was made.

## Tasks take turns

Tasks are cheap, and only wait themselves when they wait for the network, a file,
or a time. They run on one thread of the system, so that values can be shared
without crashes and without locks around every access. The price is that a program
does not use several processors by itself; for that, there are processes.

## Tools with one mind

All tools are in one program and use the same parser and checker. There is one
format for programs, and one way to build and test, without configuration.

# Errors

`axc explain E110` shows the explanation of an error on the command line.
This page is made from `lib/axon/errors.ax` by `axc explain --markdown`.

## E001: invalid source text

The text of the program has something that is not a part of the language: a
string without an end, an unknown escape sequence, a number with invalid digits,
or bytes that are not UTF-8. Strings end on the line on which they begin; longer
texts are written between three quotes.

```axon
fn main()
    println("Hello)
```

Correct:

```axon
fn main()
    println("Hello")
```

## E002: invalid indentation

Blocks are indented by four spaces for every level. Tabs are not allowed,
because they look different in every editor. `axfmt` can repair many files.

```axon
fn main()
  println(1)
```

Correct:

```axon
fn main()
    println(1)
```

## E050: syntax error

The text does not follow the grammar. The message says what was expected at the
marked place; often, the mistake is a little before it. Every statement has a
line of its own.

```axon
fn main()
    let = 5
```

Correct:

```axon
fn main()
    let x = 5
    println(x)
```

## E051: unexpected token

A keyword stands where a value is needed. Keywords such as `where` or `type`
cannot be used as names, and a `try` needs parentheses when it is a part of a
larger expression.

```axon
fn main()
    println(10 + try "5".parse(int) or 0)
```

Correct:

```axon
fn main()
    println(10 + (try "5".parse(int) or 0))
```

## E052: expected an indented block

After a line such as `if x then` or `fn f()`, a block with a deeper indentation
has to follow. To do nothing, write `()`.

```axon
fn main()
    if 1 < 2 then
    println(1)
```

Correct:

```axon
fn main()
    if 1 < 2 then
        println(1)
```

## E100: unknown symbol

Nothing with this name is known here. It may be spelled differently, be defined
in a block that has ended, or be in a module that has to be imported with `use`.

```axon
fn main()
    let count = 1
    println(cuont)
```

Correct:

```axon
fn main()
    let count = 1
    println(count)
```

## E101: duplicate definition

Two things of the same kind have the same name: functions of a module, methods
of a type, fields, variants, or parameters. A variable may be defined again with
`let`, though.

```axon
fn area(r: float) -> float = 3.14 * r * r
fn area(w: float, h: float) -> float = w * h

fn main() = println(area(1.0))
```

Correct:

```axon
fn circle_area(r: float) -> float = 3.14 * r * r
fn area(w: float, h: float) -> float = w * h

fn main() = println(circle_area(1.0), area(1.0, 2.0))
```

## E102: unknown type

There is no type or trait with this name, or something else has this name. Type
parameters have to be declared: `fn first[T](items: Vec(T)) -> T?`.

```axon
fn twice(x: integer) -> integer = 2 * x

fn main() = println(twice(2))
```

Correct:

```axon
fn twice(x: int) -> int = 2 * x

fn main() = println(twice(2))
```

## E103: unknown field

The struct has no field with this name, or the enum has no such variant. If the
value is an `Option` or a `Result`, get the value out of it first, for example
with `if let Some(user) = found then`.

```axon
struct User
    name: str

fn main()
    let u = User{ name: "ada" }
    println(u.nme)
```

Correct:

```axon
struct User
    name: str

fn main()
    let u = User{ name: "ada" }
    println(u.name)
```

## E104: unknown method

The type of the value has no method with this name. `axc -e 'println(...)'` and
the documentation of the standard library show what there is; editors list the
methods after a dot.

```axon
fn main() = println("hello".length())
```

Correct:

```axon
fn main() = println("hello".len())
```

## E110: type mismatch

A value has another type than the one needed at this place. Types are never
converted silently, except that whole numbers in the text of a program can be
used as `float`. Convert values with `x as float`, `x.to_string()`, or
`text.parse(int)`.

```axon
fn main()
    let age: int = "36"
    println(age)
```

Correct:

```axon
fn main()
    let age: int = "36".parse(int).unwrap()
    println(age)
```

## E111: wrong number of arguments

A function, a struct, a variant, or a generic type got too many or too few
arguments, or an argument with a name it does not know. Optional parameters are
those with a default value.

```axon
fn greet(name: str, greeting: str = "Hello") = println(greeting, name)

fn main() = greet()
```

Correct:

```axon
fn greet(name: str, greeting: str = "Hello") = println(greeting, name)

fn main() = greet("Ada")
```

## E112: non-exhaustive match

A `match` has to say what happens for every possible value. The message lists
what is missing; `case _ then` stands for everything else.

```axon
fn name(ok: bool?) -> str = match ok do
    case Some(true) then "yes"
    case Some(false) then "no"

fn main() = println(name(none))
```

Correct:

```axon
fn name(ok: bool?) -> str = match ok do
    case Some(true) then "yes"
    case Some(false) then "no"
    case None then "unknown"

fn main() = println(name(none))
```

## E120: missing main function

The program has neither a `main` function nor statements outside of functions,
so there is nothing to run.

```axon
fn start()
    println("Hello")
```

Correct:

```axon
fn main()
    println("Hello")
```

## E121: invalid return

A function without a return type cannot return a value. Declare the type after
`->`.

```axon
fn twice(x: int)
    return 2 * x

fn main() = twice(2)
```

Correct:

```axon
fn twice(x: int) -> int
    return 2 * x

fn main() = println(twice(2))
```

## E122: assignment to immutable binding

Variables, parameters, and `self` only change if they are declared with `mut`.
That holds for a new value as well as for changes inside, such as
`items.push(1)`.

```axon
fn main()
    let total = 0
    total += 5
    println(total)
```

Correct:

```axon
fn main()
    let mut total = 0
    total += 5
    println(total)
```

## E123: missing return

The function declares a result, but it can come to its end without one. Often,
only one branch of an `if` returns something.

```axon
fn sign(x: int) -> int
    if x < 0 then
        return -1

fn main() = println(sign(2))
```

Correct:

```axon
fn sign(x: int) -> int
    if x < 0 then
        return -1
    return 1

fn main() = println(sign(2))
```

## E124: catch block falls through

The block after `catch` of a `try` has no value to go on with, so it has to
leave the function or the loop: with `return`, `break`, `continue`, or `panic`.
To go on with another value, use `try x or value`.

```axon
fn main()
    let n = try "x".parse(int) catch e then
        println(e)
    println(n)
```

Correct:

```axon
fn main()
    let n = try "x".parse(int) catch e then
        println(e)
        return
    println(n)
```

## E125: loop control outside of a loop

`break` and `continue` belong to a loop in the same function. A closure and a
task are functions of their own.

```axon
fn main()
    if 1 < 2 then break
```

Correct:

```axon
fn main()
    loop do
        if 1 < 2 then break
```

## E126: missing trait method

`impl Type as Trait` has to have every method of the trait that comes without a
body, with the same parameters and the same result.

```axon
trait Shape
    fn area(self) -> float

struct Square
    side: float

impl Square as Shape
    fn size(self) -> float = self.side

fn main() = println(Square{ side: 2.0 }.size())
```

Correct:

```axon
trait Shape
    fn area(self) -> float

struct Square
    side: float

impl Square as Shape
    fn area(self) -> float = self.side * self.side

fn main() = println(Square{ side: 2.0 }.area())
```

## E200: unresolved import

The module or the thing in it that `use` names does not exist. `use
shapes.circle` looks for shapes/circle.ax next to the program, then in the
packages of axon.toml; the modules of the standard library begin with `axstd.`.

```axon
use axstd.jason

fn main() = println(jason.stringify([1]))
```

Correct:

```axon
use axstd.json

fn main() = println(json.stringify([1]))
```

## E800: code generation error

The program is correct, but goes beyond a limit of the interpreter: a function
has more than 200 parameters or far too much code, or a function in C has a type
that cannot be passed on.

```axon
extern "C"
    fn puts(names: Vec(str)) -> int32

fn main() = println(puts(["a"]))
```

Correct:

```axon
extern "C"
    fn puts(name: str) -> int32

fn main() = println(puts("a"))
```

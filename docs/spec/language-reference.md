# AXON Language Reference

This document describes the language as the interpreter and the type checker in
this repository implement it. All programs in it are run by the test suite
(`tests/docs_test.ax`), so what it says they print is what they print.

The exact syntax is in [grammar.ebnf](grammar.ebnf), and the reasons behind
the language are in [design-decisions.md](design-decisions.md).

1. [Programs and modules](#1-programs-and-modules)
2. [The text of a program](#2-the-text-of-a-program)
3. [Values and types](#3-values-and-types)
4. [Variables and references](#4-variables-and-references)
5. [Operators](#5-operators)
6. [Control flow](#6-control-flow)
7. [Patterns](#7-patterns)
8. [Functions](#8-functions)
9. [Types of your own](#9-types-of-your-own)
10. [Errors](#10-errors)
11. [Tasks and channels](#11-tasks-and-channels)
12. [Attributes](#12-attributes)
13. [Functions in C](#13-functions-in-c)
14. [What the type checker does](#14-what-the-type-checker-does)

## 1. Programs and modules

A program is a text file whose name ends with `.ax`. When it is run, the
statements at its top level are executed from top to bottom, and then the
function `main` is called, if there is one:

```axon
fn main()
    println("Hello, World!")
```

```output
Hello, World!
```

`main` may take the arguments of the program as a `Vec(str)`. If it returns an
`int`, this is the exit status. If it returns an `Err`, the error is written to
the standard error output, and the exit status is 1.

Short programs do not need a function:

```axon
let names = ["Ada", "Grace"]
for name in names do println(f"Hello, {name}!")
```

```output
Hello, Ada!
Hello, Grace!
```

### Modules

Each file is a module, whose name is the name of the file. `use` makes other
modules available:

```axon
use axstd.math
use axstd.time.{ Duration, Instant }
use axstd.collections.{ Set as Unique }

println(math.gcd(12, 18), Duration.from_secs(90), Unique.new([1, 1, 2]).len())
```

```output
6 1m 30s 2
```

`use name` looks for a module in this order:

1. a file `name.ax`, or `name/…` for `use name.…`, next to the current file, and
   in the directory `src` of the project,
2. an installed package called `name` (see `axpkg`),
3. the standard library. `use axstd.name` always means the standard library, and
   its modules may also be written with a capital letter: `use Http`.

Names that start with `_` are private: other modules cannot use them. The types
and functions of `axstd.core`, such as `Vec`, `println`, and `assert`, are
available everywhere.

A module is executed once, when it is imported for the first time. Modules may
import each other, as long as they do not need each other's variables while
they are being executed.

## 2. The text of a program

Programs are UTF-8 text. Lines end statements, and indentation makes blocks:
the lines of a block are indented by four more spaces than the line before it.
Tabs are not allowed.

A statement can continue on the next line

- inside of parentheses, brackets, and braces,
- if the next line starts with `.name`, `?.name`, `|>`, `and`, or `or`,
- after a `\` at the end of the line.

```axon
let total = [3, 4, 5]
    .filter(x => x > 3)
    .sum()
let is_large = total > 5
    and total < 100
println(total, is_large)
```

```output
9 true
```

### Comments

`#` starts a comment that ends with the line. Comments that start with `##`
describe what follows them; `axbuild doc`, the REPL, and editors show them. A
`##` comment at the start of a file describes the module. `###` starts a comment
that ends with the next `###`.

### Names

Names consist of letters, digits, and `_`. By convention, which `axlint` checks,
functions and variables are written in `snake_case`, types in `PascalCase`, and
constants in `UPPER_CASE`.

These words have a meaning in the language, and cannot be the names of variables:

```text
and as break case catch const continue defer do else enum extern false fn for
if impl in is let loop match mut none not or ref return self struct then trait
true try unsafe use while with
```

These have a meaning only in certain places, and are allowed as names elsewhere:
`capture`, `dyn`, `select`, `task`, `task_group`, `type`, `where`. After a dot,
and for fields and parameters, every word is allowed: `event.type`.

### Numbers

Integers are written as `1_000_000`, `0xff`, `0b101`, or `0o17`, and floating
point numbers as `2.5` or `6.02e23`. A number takes the type that is needed in
its place. Without such a hint, whole numbers are `int`, and others are
`float64`. A suffix chooses the type: `255_u8`, `1_i32`, `1_f32`.

### Text

```axon
let name = "Zoe"
println("tab:\t| quote:\" | backslash:\\ | unicode:\u{1F98A}")
println(r"raw text: \d+\n")
println(f"Hello, {name}! {1 + 1} {{braces}}")
println("""Several
lines""")
println('a')
```

```output
tab:	| quote:" | backslash:\ | unicode:🦊
raw text: \d+\n
Hello, Zoe! 2 {braces}
Several
lines
a
```

An f-string can contain any expression. After a `:` follows a format with the
parts `[[fill]align][sign][#][0][width][,][.precision][type]`:

```axon
let n = 42
let x = 3.14159
println(f"{n:05} {n:x} {n:#b} {n:>6}|{n:<6}|{n:^6}|")
println(f"{x:.2f} {x:8.3f} {x:e} {1234567:,} {0.256:.1%} {"mid":*^9}")
```

```output
00042 2a 0b101010     42|42    |  42  |
3.14    3.142 3.141590e+00 1,234,567 25.6% ***mid***
```

## 3. Values and types

| Type | Values |
|---|---|
| `int`, `int8`, `int16`, `int32`, `int64` | whole numbers with a sign; `int` has 64 bits |
| `uint8`, `uint16`, `uint32`, `uint64`, `uint` | whole numbers without a sign; `uint` has 64 bits |
| `float64`, `float32`, `float` | floating point numbers (IEEE 754); `float` is `float64` |
| `bool` | `true` and `false` |
| `str` | text in UTF-8, which cannot be changed |
| `Vec(T)` | lists: `[1, 2, 3]`, and `[0; 5]` for five zeros |
| `Map(K, V)` | `{ "key": value }`; the entries stay in the order in which they were added |
| `(A, B)` | tuples: `(1, "one")`; `(1,)` has one element, `()` has none |
| `Range(T)` | `1..5` without, and `1..=5` with the last number |
| `T?` or `Option(T)` | `Some(value)` or `none` |
| `T!E` or `Result(T, E)` | `Ok(value)` or `Err(error)`; `T!` is short for `T!str` |
| `fn(A, B) -> R` | functions |
| `any` | values of all types |
| `void` | the result of functions that return nothing |
| `never` | the result of functions that do not return, like `panic` |
| `type` | the types themselves: `type_of(1) == int` |

`byte` is another name for `uint8`, and `rune` for `uint32`. `[T]` is another
way to write `Vec(T)`.

### Whole numbers

If a result does not fit into its type, the program panics with "integer
overflow". With `--release`, `int` and the types of other sizes wrap around
instead. `wrapping_add` and `checked_add`, and the same for `sub` and `mul`, do
not depend on this.

Division cuts off towards zero, and `%` has the sign of the left side, as in C:

```axon
println(-7 / 2, -7 % 3, 7 / 2.0)
let small: uint8 = 200
println(small.wrapping_add(100), small.checked_add(100))
println(catch_panic(() => small + 100))
```

```output
-3 -1 3.5
44 none
Err(integer overflow)
```

Whole numbers become floating point numbers where those are needed. All other
conversions are written with `as`, which panics if the value does not fit. `as`
cuts off the fraction of floating point numbers. `n.wrap(uint8)` keeps the
lowest bits instead of panicking.

```axon
let x: float64 = 3
println(x, 7.9 as int, 200 as uint8, 65 as float32)
println(catch_panic(() => 300 as uint8))
println("42".parse(int), "4x".parse(int), "2.5".parse(float))
```

```output
3.0 7 200 65.0
Err(value 300 does not fit in `uint8`)
Ok(42) Err(parse error) Ok(2.5)
```

### Text

Positions in a `str` count bytes, so that they are found without searching.
`s[i]` is the character that starts at byte `i`. A slice that starts or ends in
the middle of a character panics. Loops go over characters.

```axon
let word = "héllo"
println(word.len(), word.char_count(), word[0], word[0..3], word[-2..])
for c in word do print(c, "")
println()
println("a,b".split(","), " x ".trim(), "ab".to_upper(), "abc".contains("b"))
```

```output
6 5 h hé lo
h é l l o 
[a, b] x AB true
```

There is no type for single characters: they are texts of length one, and
`'a'` is the same as `"a"`. `code()` tells their numbers in Unicode.

### Lists, maps, and slices

```axon
let mut v = [3, 1, 2]
v.push(5)
v[0] = 4
println(v, v.len(), v[-1], v[1..3], v[..2])
println(v.sort(), v.map(x => x * 10), v.contains(5), v.sum())

let mut ages = { "ada": 36, "bob": 20 }
ages["cleo"] = 52
println(ages["ada"], ages.get("dan"), ages.contains_key("bob"))
for (name, age) in ages do println(name, age)
```

```output
[4, 1, 2, 5] 4 5 [1, 2] [4, 1]
[1, 2, 4, 5] [40, 10, 20, 50] true 12
36 none true
ada 36
bob 20
cleo 52
```

Negative positions count from the end. Reading or writing an element that does
not exist panics; `get` returns an option instead. Slices are cut off at the
ends of the list, and are new lists.

All types whose values can be compared with `==` can be the keys of maps.

## 4. Variables and references

`let` makes a variable, which keeps its value. `let mut` makes one that can be
changed. `const` declares a constant of a module, whose type is optional.

```axon
const LIMIT: int = 3

let mut count = 0
while count < LIMIT do count += 1
let (low, high) = (1, 2)
println(count, low, high)
```

```output
3 1 2
```

Numbers, texts, and other values that cannot be changed behave as if every
variable had its own. Lists, maps, and structs are *shared*: an assignment and
a call do not copy them. `clone` makes a copy, including everything inside.

```axon
let mut a = [1, 2]
let b = a
let c = a.clone()
a.push(3)
println(a, b, c)
```

```output
[1, 2, 3] [1, 2, 3] [1, 2]
```

To change a value, there has to be a way to it that allows this: a variable
with `let mut`, or a parameter with `mut`. The checker reports everything else
(E122):

```text
error[E122]: assignment to immutable binding
   = `list` cannot be changed, because it is not declared as `mut`
```

### References

A reference to a place, such as a variable, a field, or an element, is made with
`mut ref`. A function with a parameter `mut ref T` can change that place. `*`
reads or replaces what is there, and calls and fields work without it.

```axon
fn increase(n: mut ref int)
    *n += 1

fn swap(a: mut ref str, b: mut ref str)
    let old = *a
    *a = *b
    *b = old

let mut n = 1
let mut v = [10, 20]
increase(mut ref n)
increase(mut ref v[1])
let mut (x, y) = ("x", "y")
swap(mut ref x, mut ref y)
println(n, v, x, y)
```

```output
2 [10, 21] y x
```

`ref T` is a parameter that is only read. Since values are not copied anyway, it
means the same as `T`.

### Memory

Memory is released automatically when a value cannot be reached any more. A
tracing garbage collector does this, so cycles are not a problem. Files and
connections are closed then, too, but it is better to do it at a certain time:
see [`defer` and `with`](#cleaning-up).

## 5. Operators

From the tightest to the loosest:

| Operators | Meaning |
|---|---|
| `f(x)` `v[i]` `x.name` `x?.name` `x?` `x as T` `T{ … }` | calls, elements, fields, conversions, making structs |
| `-x` `+x` `~x` `*x` `ref x` `mut ref x` | negative numbers, inverted bits, references |
| `*` `/` `%` | |
| `+` `-` | `+` also joins texts |
| `<<` `>>` | shift bits |
| `&` | bits that are set in both |
| `^` | bits that are different |
| `\|` | bits that are set in one of both |
| `==` `!=` `<` `<=` `>` `>=` `is` `is not` | comparisons; they cannot be chained |
| `not x` | |
| `and` | evaluates the right side only if the left one is true |
| `or` | evaluates the right side only if the left one is false |
| `..` `..=` | ranges |
| `\|>` | `x \|> f(y)` is `f(x, y)`, and `x \|> .m(y)` is `x.m(y)` |
| `try` `x => …` `fn(…) = …` | |

The parts of an expression are evaluated from left to right.

`==` compares the contents of values. `same(a, b)` tells whether two values are
the same object. `<` and the other comparisons work for numbers, texts, `bool`,
and for lists and tuples, element by element. `x is T` tests the type of a
value, and `x is none` whether an option is empty.

```axon
let v: any = "text"
println(v is str, v is int, [1, 2] == [1, 2], (1, "b") < (1, "c"))
println([3, 1, 2] |> .sort() |> .map(x => x * 2))
```

```output
true false true true
[2, 4, 6]
```

Types can define operators with methods; see [below](#operators-and-other-special-methods).

## 6. Control flow

`if`, `match`, and blocks are expressions. The value of a block is that of its
last statement. After `then`, `else`, `do`, `=`, and `=>` follows either
something on the same line or an indented block.

```axon
let n = 7
let size = if n > 100 then "large" else if n > 5 then "medium" else "small"
let kind = match n % 2 do
    case 0 then "even"
    case _ then
        let word = "odd"
        word
println(size, kind)

if n == 7 then
    println("seven")
else
    println("something else")
```

```output
medium odd
seven
```

### Loops

```axon
for i in 0..3 do print(i, "")
for (i, c) in "ab".chars().enumerate() do print(f"{i}{c} ")
println()

let mut n = 1
while n < 100 do n *= 3
println(n)

let mut stack = [1, 2, 3]
while let Some(top) = stack.pop() do print(top, "")
println()

loop do
    n -= 1
    if n % 10 == 0 then break
    if n % 2 == 0 then continue
println(n)
```

```output
0 1 2 0a 1b 
243
3 2 1 
240
```

`for` goes over lists, maps, texts, ranges, channels, and every value with a
method `next() -> T?` or `iter()`. The number of elements may change during a
loop over a list; the loop ends after the current last element.

### Cleaning up

`defer` registers something that is done at the end of the block, however it is
left: at its last statement, with `return`, `break`, or `try`, or by a panic.
Several of them run in reverse order.

`with` closes a value at the end of its block: it calls the method `close`.

```axon
use axstd.io.{ File, TempDir }

fn work() -> int!str
    println("start")
    defer println("cleaned up")
    let n = try "oops".parse(int)
    println("never printed")
    return Ok(n)

println(work())

with dir = TempDir.new().unwrap() do
    let path = dir.file("notes.txt")
    with f = File.create(path) do f.write_all("hello").unwrap()
    println(File.open(path).read_all_text())
```

```output
start
cleaned up
Err(parse error)
Ok(hello)
```

## 7. Patterns

`match` compares a value with patterns from top to bottom. Patterns also stand
in `let`, `for`, `if let`, and `while let`.

| Pattern | Matches |
|---|---|
| `_` | everything |
| `name` | everything, and gives it a name |
| `1`, `"text"`, `true`, `none`, `-2.5` | this value |
| `1..10`, `1..=9`, `..0`, `10..` | numbers in a range; also texts |
| `a \| b` | what one of both matches |
| `(a, b)` | tuples |
| `[]`, `[a, b]`, `[first, ..rest]`, `[.., last]` | lists of this length, or with a rest |
| `Some(x)`, `Ok(x)`, `Err(e)`, `None` | options and results |
| `Circle(r)`, `Shape.Circle(r)`, `Dot` | variants of enums |
| `Point{ x: 0, y }`, `Point{ x, .. }` | structs; `y` is short for `y: y` |
| `n: int`, `int` | values of this type, for `any` |

A condition after `if` restricts a case further.

```axon
struct Point
    x: int
    y: int

fn describe(value: any) -> str = match value do
    case 0 then "zero"
    case 1 | 2 | 3 then "a few"
    case n: int if n < 0 then f"{-n} below zero"
    case n: int then f"the number {n}"
    case [] then "nothing"
    case [first, ..rest] then f"{first} and {rest.len()} more"
    case Point{ x: 0, y } then f"on the axis at {y}"
    case (a, b) then f"{a} with {b}"
    case str then "some text"
    case _ then "something else"

let values: Vec(any) = [0, 2, -5, 99, [7, 8, 9], Point{ x: 0, y: 4 }, (1, 2), "hm", 2.5]
for value in values do println(describe(value))
```

```output
zero
a few
5 below zero
the number 99
7 and 2 more
on the axis at 4
1 with 2
some text
something else
```

A `match` has to cover all values of its type. If a case is missing, the
checker names it (E112):

```text
error[E112]: non-exhaustive match
   = `Blue` is not covered
```

A pattern in `let` has to match always. Names that start with a capital letter
are variants or types in patterns, and never new variables.

## 8. Functions

```axon
fn area(width: float64, height: float64 = 1.0) -> float64
    return width * height

fn double(x: int) -> int = x * 2

fn join(separator: str, parts: ...str) -> str = parts.join(separator)

println(area(2, 3), area(2), area(height: 4, width: 0.5))
println(double(4), join("-", "a", "b", "c"))
```

```output
6.0 2.0 2.0
8 a-b-c
```

Parameters need types. The type of the result may be left out if the function
returns nothing, or if its body follows after `=`. Default values are computed
at each call. Arguments with names come in any order. The last parameter may
take any number of arguments with `...`; inside, it is a `Vec`.

### Closures

Functions are values, and can be written inside of expressions. The types of
the parameters may be left out if they are known from the context.

```axon
let add = (a: int, b: int) => a + b
let square = fn(x: int) -> int = x * x
let mut total = 0
[1, 2, 3].for_each(x => total += x)
println(add(2, 3), square(4), total)

let names = ["cleo", "ada"].map(name =>
    let first = name[0..1].to_upper()
    first + name[1..])
println(names, [1, 2].map(square))
```

```output
5 16 6
[Cleo, Ada] [1, 4]
```

A closure uses the variables around it, not copies of them: `total` above
changes. Each turn of a loop has its own variables. `capture(a, b)` in front of
`fn` takes copies of the listed variables at this moment.

`x => …` has exactly one parameter; others are written in parentheses, also none:
`() => …`. `return` and `try` in a closure leave the closure, not the function
around it.

### Type parameters

```axon
fn largest[T: Ord](items: Vec(T)) -> T?
    let mut best: T? = none
    for it in items do
        if best.is_none() or it > best.unwrap() then best = Some(it)
    return best

println(largest([3, 9, 2]), largest(["b", "a"]))
```

```output
Some(9) Some(b)
```

`T: Ord + Printable` lists what the type has to be able to do. `where T: Ord`
after the result is another way to write it, and so is `fn largest(T)(…)`. What
`T` stands for is found out at each call.

## 9. Types of your own

### Structs

```axon
struct Account
    owner: str
    balance: int = 0

impl Account
    ## A function without `self` belongs to the type.
    fn open(owner: str) -> Account = Account{ owner: owner }

    fn is_empty(self) -> bool = self.balance == 0

    ## `mut self`: the method changes the value.
    fn deposit(mut self, amount: int)
        self.balance += amount

    const CURRENCY = "EUR"

let mut a = Account.open("Zoe")
a.deposit(50)
println(a, a.is_empty(), Account.CURRENCY)
println(a == Account{ owner: "Zoe", balance: 50 })
```

```output
Account{ owner: Zoe, balance: 50 } false EUR
true
```

Fields without a default value have to be given. Methods with `mut self` can only
be called on something that may be changed. For objects that many parts of a
program change together, such as a connection or a cache, `@shared` in front of
the struct lifts this restriction.

### Enums

An enum is one of several variants, which can have values:

```axon
enum Shape
    Circle(radius: float64)
    Rect(width: float64, height: float64)
    Dot

impl Shape
    fn area(self) -> float64 = match self do
        case Circle(r) then 3.14 * r * r
        case Rect(w, h) then w * h
        case Dot then 0.0

for s in [Shape.Circle(1.0), Shape.Rect(width: 2.0, height: 3.0), Shape.Dot] do
    println(s, s.area())
```

```output
Circle(1.0) 3.14
Rect(2.0, 3.0) 6.0
Dot 0.0
```

### Traits

A trait is a list of methods. A type has a trait if an `impl … as …` block says
so. Methods with a body in the trait are defaults. A trait can be used like a
type: then each value brings its own methods.

```axon
trait Animal
    fn name(self) -> str
    fn sound(self) -> str = "..."
    fn speak(self) -> str = f"{self.name()} says {self.sound()}"

struct Cat
struct Fish

impl Cat as Animal
    fn name(self) -> str = "the cat"
    fn sound(self) -> str = "meow"

impl Fish as Animal
    fn name(self) -> str = "the fish"

let all: Vec(Animal) = [Cat{}, Fish{}]
for a in all do println(a.speak())
```

```output
the cat says meow
the fish says ...
```

`impl int as Animal` works, too: existing types can get new traits and methods.

### Type parameters of types

```axon
struct Stack[T]
    items: Vec(T) = []

impl[T] Stack(T)
    fn push(mut self, item: T)
        self.items.push(item)

    fn pop(mut self) -> T? = self.items.pop()

type Names = Stack(str)

let mut s: Names = Stack{}
s.push("a")
println(s.pop(), s.pop())
```

```output
Some(a) none
```

`type` gives a type another name.

### Operators and other special methods

These methods have a meaning for the language:

| Method | Used by |
|---|---|
| `add`, `sub`, `mul`, `div`, `rem`, `neg` | `+`, `-`, `*`, `/`, `%`, `-x` |
| `bit_and`, `bit_or`, `bit_xor`, `shl`, `shr`, `bit_not` | `&`, `\|`, `^`, `<<`, `>>`, `~x` |
| `index(i)`, `set_index(i, value)` | `x[i]`, `x[i] = value` |
| `compare(other) -> int` | `<`, `<=`, `>`, `>=`, `sort`; negative means less |
| `eq(other) -> bool`, `hash() -> int` | `==`, `!=`, keys of maps |
| `next() -> T?`, or `iter()` | `for` |
| `close()` | `with` |
| `print() -> str` of the trait `Printable` | `println`, f-strings |

```axon
struct Money
    cents: int

impl Money
    fn add(self, other: Money) -> Money = Money{ cents: self.cents + other.cents }
    fn compare(self, other: Money) -> int = self.cents - other.cents

impl Money as Printable
    fn print(self) -> str = f"{self.cents / 100}.{self.cents % 100:02}"

let (a, b) = (Money{ cents: 250 }, Money{ cents: 105 })
println(a + b, a > b, [a, b].sort())
```

```output
3.55 true [1.05, 2.50]
```

A type with the trait `Iterator(T)` only has to define `next`, and gets `map`,
`filter`, `take`, `zip`, and many others, which work step by step.

## 10. Errors

Functions that can fail return `T!E`: `Ok` with the result, or `Err` with a
description of what went wrong. Values that may be missing are `T?`.

`try` takes the value out of an `Ok` or a `Some`. If there is none, it returns
the `Err` or `none` from the function. `x?` is another way to write `try x`.

```axon
fn port(text: str) -> int!str
    let n = try text.parse(int)
    if n < 1 or n > 65535 then return Err(f"{n} is not a port")
    return Ok(n)

println(port("80"), port("x"), port("0"))

# another value instead of the error
let a = try port("x") or 8080
# something that depends on the error
let b = try port("0") catch e then
    println("warning:", e)
    1
println(a, b)

if let Ok(n) = port("443") then println(n)
println(port("80").map(n => n + 1), port("x").unwrap_or(0))
```

```output
Ok(80) Err(parse error) Err(0 is not a port)
warning: 0 is not a port
8080 1
443
Ok(81) 0
```

If the error of the call has another type than that of the function, `try`
converts it, if the error type of the function is an enum with a variant that
contains it:

```axon
use axstd.io.{ IoError, read_file }

enum ConfigError
    Unreadable(IoError)
    Invalid(str)

fn load(path: str) -> int!ConfigError
    let text = try read_file(path)
    return text.parse(int).map_err(e => Invalid(f"{path}: {e}"))

match load("missing.conf") do
    case Err(Unreadable(e)) then println("cannot read it:", e.kind)
    case other then println(other)
```

```output
cannot read it: not_found
```

`p?.name` is `none` if `p` is `none`, and otherwise the field or the result of
the method as an option.

Ignoring an error is possible, but `axlint` warns about it (W023); `let _ = f()`
shows that it is intended.

### Panics

A panic means that the program itself is wrong: an element that does not exist,
an overflow, a failed `assert`, or a call of `panic`. The program ends with
exit status 101, and shows where it happened:

```axon
fn third(v: Vec(int)) -> int = v[2]

println(third([1, 2]))
```

```output
axon: panic: index out of range
  at third (main.ax:1:32)
  at <module> (main.ax:3:9)
```

`catch_panic(f)` calls a function and returns `Ok` with its result, or `Err`
with the message of the panic. It is meant for programs that have to go on, such
as servers and tools that run tests.

## 11. Tasks and channels

`task do` starts something that runs beside the rest of the program. `join`
waits for its result. Waiting for files, processes, the network, or a time only
stops the task that waits.

```axon
let slow = task do
    sleep(20)
    "slow"
let fast = task do "fast"
println(fast.join(), slow.join())

let numbers: Channel(int) = Channel.new()
task do
    for n in 1..=3 do numbers.send(n * n)
    numbers.close()
for n in numbers do println(n)
```

```output
fast slow
1
4
9
```

A `Channel` hands values from task to task. `send` waits until somebody takes the
value, or until there is space in the buffer (`Channel.new(buffer: 10)`).

`task_group do` waits at its end for all tasks that were started inside of it.
If one of them panics, the others are cancelled, and the panic goes on in the
task with the group. `task.cancel()` ends a single task; what it registered with
`defer` still happens.

`select do` waits for the first of several channels. `timeout(ms)` limits the
time, and `case _` is chosen if nothing is ready:

```axon
let ch: Channel(str) = Channel.new()
select do
    case text = ch.recv() then println(text)
    case timeout(10) then println("nothing came")
```

```output
nothing came
```

All tasks share one thread of the operating system and take turns, also in the
middle of long computations. So there is no parallel computing with tasks:
they make programs that wait for many things simple. For computations on several
processors, start several processes with `axstd.process`.

Values are not copied when they are sent, and tasks can use the variables around
them. A switch to another task can happen at every call and every turn of a loop.
Changes that consist of several steps need a `Mutex` from `axstd.sync`.

## 12. Attributes

| Attribute | On | Meaning |
|---|---|---|
| `@test` | functions | a test, run by `axc test` |
| `@skip`, `@skip("reason")` | tests | is not run |
| `@only` | tests | only tests with it are run |
| `@timeout(ms)` | tests | fails if it takes longer |
| `@should_panic`, `@should_panic("text")` | tests | has to panic, with this text in the message |
| `@property_test` | functions | a test with random arguments; see `axstd.proptest` |
| `@bench` | functions | is measured by `axc test --bench` |
| `@derive(…)` | structs, enums | gets these traits without an `impl`: `Default`, `Json`, `Serialize`, … |
| `@shared` | structs | may be changed through every variable |
| `@transparent` | structs | has the methods of its first field, too, as `Arc` and `Rc` do |

## 13. Functions in C

An `extern` block declares functions of a library in C, which is loaded when one
of them is called first. `"C"` is the standard library of C, and `"m"` means
`libm.so.6`, `libm.dylib`, or `m.dll`.

```axon
extern "C"
    fn strlen(s: str) -> int
    fn abs(x: int32) -> int32

fn main()
    println(strlen("hello"), abs(-5))
```

```output
5 5
```

| AXON | C |
|---|---|
| `int8` … `int64`, `int`, `uint8` … `uint64`, `uint` | `int8_t` … `int64_t`, `uint8_t` … `uint64_t` |
| `float32`, `float64` | `float`, `double` |
| `bool` | `bool` |
| `str` | `const char *`, with a zero at the end |
| `str?` as a result | `const char *`, where `none` stands for `NULL` |
| `Vec(uint8)` | a pointer to the bytes |
| `*T`, `*mut T` | pointers, which are numbers in AXON; see `axstd.ffi` |

Structs cannot be passed directly, and C cannot call functions of AXON.

Wrong declarations can crash the program or damage its memory; there is no way to
check them. `unsafe do` and `unsafe fn` mark code that needs such care. They are
notes for readers, and allow nothing that is not allowed elsewhere.

## 14. What the type checker does

`axc`, `axbuild`, and the other tools check the whole program before it runs, and
refuse to run it if they find a mistake. [errors.md](../errors.md) lists all
mistakes with examples.

The types of variables and of the results of short functions are found from
their values. Information also flows the other way: in `let v: Vec(float64) =
[1, 2]`, the numbers become floating point numbers, and in `xs.map(x => x.len())`,
the type of `x` is known from `xs`. An empty list gets its type from how it is
used later.

`any` turns the checks off for a value: everything is allowed with it, and
mistakes become panics when the program runs. The language still knows the types
of all values at run time, so nothing worse can happen. Data from outside, such as
parsed JSON, has the type `any` until it is converted, for example with
`json.parse_as(Config)(text)`.

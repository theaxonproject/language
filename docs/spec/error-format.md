# Messages About Programs

A message about a mistake in a program has a code that never changes its meaning,
a title, a description, the place with the line of the program, and help if there
is an idea what was meant:

```axon
fn main()
    let count = 5
    println(cuont)
```

```output
error[E100]: unknown symbol
   = unknown name `cuont`
  --> main.ax:3:13
3 |     println(cuont)
                ^^^^^
   = help: did you mean `count`?
   = see: https://m5rcel.neocities.org/axon/errors/E100.xhtml
```

Lines and columns count from 1, and columns count characters. Messages go to the
standard error output, sorted by place, and in color on a terminal (the variable
`NO_COLOR` turns this off).

Warnings of `axlint` look the same and start with `warning[W…]`. `axlint --json`
writes them as JSON.

## Codes

| Codes | About |
|---|---|
| `E001`–`E049` | the text of a program: characters, numbers, indentation |
| `E050`–`E099` | syntax |
| `E100`–`E109` | names |
| `E110`–`E199` | types, and rules for certain statements |
| `E200`–`E299` | modules |
| `E800`–`E899` | limits of the interpreter |
| `W001`–`W009` | formatting |
| `W010`–`W019` | names that are not written as usual |
| `W020`–`W029` | probable mistakes |
| `W030`–`W039` | code that could be simpler |
| `W040`–`W049` | code that could be faster |
| `W060`–`W069` | security |

[errors.md](../errors.md) describes all of them with examples; `axc explain E110`
shows the same on the command line. A code is not used again when its rule is
removed.

## Failures while a program runs

A panic shows its message and the calls that led there, the innermost first:

```axon
fn average(values: Vec(int)) -> int = values.sum() / values.len()

fn main()
    println(average([]))
```

```output
axon: panic: integer division by zero
  at average (main.ax:1:39)
  at main (main.ax:4:13)
```

The exit status is 101 then. If `main` returns an `Err`, the program writes
`error: ` and the error, and ends with status 1.

# AXON Standard Library

The library is written in AXON, in [lib/](../../lib), and is part of the program
`axon`. This page gives an overview. Every function is described where it is
defined; `axbuild doc --std` makes web pages from that, the REPL shows it with
`:doc json.parse`, and editors show it, too.

Its modules are called `axstd.name`; the short `use json` works as well.

| Module | Contents |
|---|---|
| **Basics** | |
| `core` | what every program can use without `use`: `println`, `assert`, `Vec`, `Map`, `str`, … |
| `collections` | `Set`, `Deque`, `Heap`, `LinkedList`, `Counter` |
| `math` | `sin`, `sqrt`, `gcd`, `factorial`, `mean`, `PI`, … |
| `random` | random numbers, choices, and orders |
| `str` | `StringBuilder` for long texts |
| `regex` | regular expressions whose time grows only in proportion to the text |
| `time` | `Duration`, `Instant`, `DateTime` with reading and writing of dates |
| **System** | |
| `io` | files, directories, paths, standard streams, buffers, temporary files |
| `process` | arguments, environment, other programs |
| `watch` | finding out when files change |
| `ffi`, `runtime`, `reflect` | functions in C, the interpreter itself, types at run time |
| **Network** | |
| `net` | TCP, TLS, UDP |
| `http` | client, server, and router |
| `url` | addresses and their parts |
| **Data** | |
| `json`, `toml`, `yaml`, `csv`, `msgpack` | reading and writing these formats |
| `serde` | the rules for converting structs and enums, and how to change them |
| `html`, `markdown` | texts for web pages |
| `gzip`, `tar` | compressed data and archives |
| `crypto`, `ed25519` | checksums, HMAC, PBKDF2, random bytes, Base64, signatures |
| `semver` | versions and requirements |
| **Tasks** | |
| `task` | `join_all`, `parallel_map`, `with_timeout` |
| `sync` | `Mutex`, `RwLock`, `Semaphore`, `WaitGroup`, `Lazy`, `AtomicInt`, `Arc` |
| `concurrency` | all of these in one module |
| **Programs** | |
| `cli` | arguments, options, help texts, colors, questions |
| `readline` | lines from a terminal with editing and history |
| `log` | messages with levels |
| `test`, `proptest` | expectations, and tests with random data |

## Rules

- What can fail for reasons outside of the program returns `T!E`. Files and the
  network use `IoError`, whose `kind` tells what happened, such as `"not_found"`;
  most others use a text. What can be missing is `T?`. Panics are for mistakes in
  the calling program.
- Functions that change something say so with `mut self` or `mut ref`; all others
  return new values: `v.sort()` returns a sorted list and leaves `v` as it is.
- Waiting stops only the task that waits.
- Texts are UTF-8, and `Vec(uint8)` is data. Functions that write accept both.

## Files

`io` has functions for whole files, and `File` for parts of them.

```axon
use axstd.io
use axstd.io.{ BufReader, File, Path }

fn main() -> void!io.IoError
    try io.write_file("poem.txt", "roses\nviolets\n")
    try io.append_file("poem.txt", "sugar\n")
    with file = File.open("poem.txt") do
        for line in BufReader.new(file).lines() do println(line)
    println(try io.list_dir("."), Path.new("a/poem.txt").stem())
    if let Err(e) = io.read_file("missing.txt") then println(e.kind)
    try io.remove_file("poem.txt")
    return Ok(())
```

```output
roses
violets
sugar
[main.ax, poem.txt] poem
not_found
```

## Data formats

All formats work in the same way: `parse` returns maps, lists, and simple values,
`parse_as(T)` structs and enums, and `stringify` turns them back into text.

```axon
use axstd.json
use axstd.toml

@derive(Json)
struct Server
    name: str
    port: uint16 = 80
    tags: Vec(str) = []

fn main() -> void!str
    let s: Server = try json.parse_as(Server)("{\"name\": \"web\", \"tags\": [\"a\"]}")
    println(s.port, json.stringify(s))
    let settings = try toml.parse("[server]\nname = \"db\"\n")
    println(settings["server"]["name"])
    println(json.parse_as(Server)("{\"port\": 80}"))
    println(json.parse("{\"a\": }"))
    return Ok(())
```

```output
80 {"name":"web","port":80,"tags":["a"]}
db
Err(invalid json: missing field `name`)
Err(invalid json: expected a value, but found `}` at line 1, column 7)
```

## Network

```axon
use axstd.http.{ HttpClient, HttpServer, Request, Response, Router }

fn main() -> void!any
    let router = Router.new()
        .get("/hello/:name", req => Response.text(f"Hello, {req.param("name")}!"))
        .post("/sum", req =>
            let numbers = try req.json()
            { "sum": numbers.sum() })
    let server = try HttpServer.new(router).bind("127.0.0.1:0").start()
    let address = f"http://{server.local_addr()}"

    let client = HttpClient.new()
    println((try client.get(address + "/hello/Zoe")).body)
    let answer = try client.send(Request.new("POST", address + "/sum").with_json([1, 2, 3]))
    println(answer.status, try answer.json())
    println((try client.get(address + "/nothing")).status)
    server.stop()
    return Ok(())
```

```output
Hello, Zoe!
200 {sum: 6}
404
```

Encrypted connections use the OpenSSL library (version 1.1 or 3) of the system,
and its list of trusted authorities. Without it, only addresses that start with
`https://` do not work.

## Programs

```axon
use axstd.process.{ Command }

fn main() -> void!any
    let program = if Process.platform() == "windows" then
        Command.shell("echo hello")
    else
        Command.new("echo").arg("hello")
    let out = try program.output()
    println(out.status, out.stdout.trim())
    return Ok(())
```

```output
0 hello
```

`Command.new` starts a program with exactly these arguments, without a shell, so
spaces and quotes in them are harmless. `Command.shell` is for lines that need
one. `spawn` returns while the program is running, with pipes to talk to it.

## Command lines

```axon
use axstd.cli.{ App }

let app = App.new(name: "greet", version: "1.0", about: "Says hello")
    .arg("name", help: "Whom to greet")
    .option("times", short: "n", help: "How often", default: "1")
    .flag("loud", short: "l", help: "In capital letters")

let m = app.parse_from(["Zoe", "-n", "2", "--loud"]).unwrap()
for _i in 0..m.value_as("times", int).unwrap() do
    let text = f"Hello, {m.value("name").unwrap()}!"
    println(if m.flag("loud") then text.to_upper() else text)
if let Err(message) = app.parse_from(["--lout"]) then println(message.lines()[0])
```

```output
HELLO, ZOE!
HELLO, ZOE!
there is no option `--lout`; did you mean `--loud`?
```

## Tests

`assert_eq(a, b)` shows both values if they are different. `expect` reads like a
sentence and explains more. Property tests look for an example that breaks a
rule, and make it as simple as possible.

```axon
use axstd.proptest
use axstd.test.{ expect }

@test
fn words()
    expect("a b c".split()).to_have_len(3)
    expect("hello").not().to_contain("z")
    expect(() => [1][5]).to_panic("out of range")

@property_test
fn reversing_twice_changes_nothing(items: Vec(int))
    assert_eq(items.reverse().reverse(), items)

fn main()
    println(proptest.check((n: int) => assert(n < 100)))
```

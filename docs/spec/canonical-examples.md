# Examples

The programs in [examples/](../../examples) show the language and its library.
The test suite (`tests/examples_test.ax`) runs all of them and compares what they
print, with servers and files where they need them.

| Program | Shows |
|---|---|
| [01_hello.ax](../../examples/01_hello.ax) | the smallest program |
| [02_fizzbuzz.ax](../../examples/02_fizzbuzz.ax) | loops, conditions, and texts |
| [03_fibonacci.ax](../../examples/03_fibonacci.ax) | functions, recursion |
| [04_http_get.ax](../../examples/04_http_get.ax) | an HTTP client |
| [05_json_file.ax](../../examples/05_json_file.ax) | files and JSON |
| [06_concurrent_tasks.ax](../../examples/06_concurrent_tasks.ax) | tasks, task groups, channels |
| [07_cli_tool.ax](../../examples/07_cli_tool.ax) | a program with options and a help text |
| [08_tcp_echo_server.ax](../../examples/08_tcp_echo_server.ax) | a TCP server with a task for each connection |
| [09_struct_trait.ax](../../examples/09_struct_trait.ax) | structs, methods, traits |
| [10_error_chain.ax](../../examples/10_error_chain.ax) | errors with several causes |
| [11_simple_rest_api.ax](../../examples/11_simple_rest_api.ax) | a web service with users, tokens, and a file as database |
| [12_inventory.ax](../../examples/12_inventory.ax) | closures, tuples, type parameters, options and results |
| [13_testing.ax](../../examples/13_testing.ax) | tests |

Larger programs are in this repository, too: [tools/](../../tools) and
[lib/axon/](../../lib/axon) contain the type checker, the language server, and the
package manager.

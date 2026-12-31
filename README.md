# Launcher

A small Windows tool that launches a sequence of programs described in an INI
file. Each program can declare a readiness condition (HTTP health endpoint or
TCP port); the launcher polls until the condition holds, sleeps an extra
delay, and only then launches the next program. Any failure (launch error,
ready timeout, or the child exiting before becoming ready) aborts the whole
sequence.

Typical use: start a model server (e.g. llama-server), wait until its HTTP
health endpoint answers, then start the client application that depends on it.

## Build

Single translation unit, two dependencies beyond the Windows SDK:
- [`buffer.h`](https://github.com/kodukan/buffer) A single header memory buffer implementation.
- [`config.h`](https://github.com/kodukan/config) A single header config file implementation.

Both headers are vendored in this repository exactly as published in the
linked projects (MIT; the license notice is included in each file). When an
upstream project changes, its vendored copy here is refreshed and re-tested.

With clang and the project `compile_flags.txt`

```
clang launcher.c -o launcher.exe "@compile_flags.txt"
```

The windowless subsystem (`/SUBSYSTEM:WINDOWS` with `/ENTRY:mainCRTStartup`)
and `ws2_32.lib` are requested via `#pragma comment` in `launcher.c`, so no
extra linker flags are needed. Because the executable is a windowless (GUI
subsystem) application, running it from a terminal still shows the log output
(logic writes to stdout and to `launcher.log`), but double-clicking it in
Explorer shows no console.

## Usage

```
launcher.exe [config_file]
```

`config_file` defaults to `launcher.ini` beside the executable. The config
file is read as UTF-8 (a leading byte order mark is skipped); binary paths and
arguments inside it support full Unicode.

Exit code 0 means every program was launched; non-zero means the sequence was
aborted.

## Config format

```ini
[General]
console=true
logging=true

[step-one]
binary=cmd.exe
args=/c echo step one
delay=250
```

`[General]`:

| Key     | Default | Meaning                                                        |
|---------|---------|----------------------------------------------------------------|
| console | true    | false starts children with `CREATE_NO_WINDOW`                  |
| logging | true    | append timestamped events to `launcher.log` beside the exe and echo them to stdout |

One section per program (any section name except `General`); sections run in
the order they appear in the file:

| Key           | Default | Meaning                                                        |
|---------------|---------|----------------------------------------------------------------|
| binary        | -       | required; executable path or bare name                         |
| args          | empty   | passed to the program verbatim                                 |
| working_dir   | -       | working directory for the program (see behavior notes)         |
| ready         | none    | readiness condition, polled every 250 ms (see below)           |
| ready_contains | none   | text the HTTP response body must contain (see behavior notes)  |
| ready_timeout | 30000   | milliseconds to wait for `ready`                               |
| delay         | 0       | extra milliseconds to sleep after ready, before the next program |

`ready` forms:

| Form                  | Meaning                                        |
|-----------------------|------------------------------------------------|
| `http://host[:port][/path]` | wait until the URL answers with 2xx/3xx (port defaults to 80) |
| `host:port`           | wait until a TCP connection succeeds           |
| `port`                | shorthand for `127.0.0.1:port`                 |

Unknown keys are ignored with a warning. Values are taken verbatim after the
first `=`; a value wrapped in matching double quotes is unquoted (there are no
escape sequences, so nested quotes can be written without escaping).

## Behavior notes

- **Bare names** (no path separator) are resolved like the shell does:
  executable directory, current directory, system directory, PATH. Paths
  containing a separator are used as given.
- **`.bat`/`.cmd` files** are wrapped in `cmd.exe /d /s /c "<binary> <args>"`
  automatically, since `CreateProcessW` cannot run them directly. Paths with
  spaces and inner quoting are preserved.
- **Early exit detection**: while waiting for `ready`, the launcher notices
  if the child process dies and aborts immediately with its exit code, rather
  than waiting out the full `ready_timeout`.
- **`working_dir`** is passed to `CreateProcessW` as the child's current
  directory. Absolute paths are used as given; relative paths resolve against
  the directory the launcher was started from (same rule as relative `binary`
  paths). The directory is checked before launching, so a bad path produces a
  clear error instead of a generic launch failure.
- **`ready_contains`** narrows the HTTP check: the response must answer
  2xx/3xx *and* its body (everything after the headers) must contain the
  exact text; the response is read up to 64 KiB for the search. Useful when
  a server answers 2xx while it is still working, e.g. a model server whose
  `/health` reports `"loaded": false` until the weights are loaded
  (`ready_contains="loaded": true`). It requires an http `ready` value and
  is rejected with a clear error otherwise. Watch the quoting rule above:
  the value must not both start and end with a double quote, or the parser
  unquotes it. `ready_contains="loaded": true` is safe (the value ends with
  `e`, so no unquoting happens); a text like `"status": "ok"` would lose its
  outer quotes, so write it as `status": "ok` instead.
- **Children are not killed** when the launcher finishes or aborts; they keep
  running (that is the point for server programs).
- The log file `launcher.log` is appended to and flushed after every line.

## Known limitations

- Readiness is HTTP/TCP only - no window-title checks for GUI apps.
- No IPv6 host literals in `ready` values.
- No `--dry-run` mode.

## License

See [LICENSE](LICENSE).

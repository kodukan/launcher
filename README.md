# Launcher

A small CLI tool that starts and stops a sequence of programs described in an INI
file. Each program can declare a readiness condition (HTTP health endpoint or
TCP port); the launcher polls until the condition holds, sleeps an extra
delay, and only then launches the next program. Any failure (launch error,
ready timeout, or the child exiting before becoming ready) aborts the whole
sequence.

The launcher itself never stays resident: `start` launches the sequence and
exits, recording what it started; `stop` terminates everything again, in
reverse order and together with child processes; `status` reports what is
still alive.

Typical use: start a model server (e.g. llama-server), wait until its HTTP
health endpoint answers, then start the client application that depends on it.

Windows, Linux and macOS are supported: one source file, the platform layer
selected at compile time with `#ifdef _WIN32` / `__APPLE__`.

## Build

Single translation unit, two dependencies beyond the standard C library and
the platform SDK:
- [`buffer.h`](https://github.com/kodukan/buffer) A single header memory buffer implementation.
- [`config.h`](https://github.com/kodukan/config) A single header config file implementation.

Both headers are vendored in this repository exactly as published in the
linked projects (MIT; the license notice is included in each file). When an
upstream project changes, its vendored copy here is refreshed and re-tested.

With clang and the project `compile_flags.txt`:

Windows:

```
rc /fo launcher.res launcher.rc
clang launcher.c launcher.res -o launcher.exe "@compile_flags.txt"
```

`rc.exe` (part of the Windows SDK) compiles `launcher.rc`, which embeds both
application icons — the play symbol as icon group 1 (the shell reads group 1
as a file's icon, so that stays the desktop icon) and the stop symbol as
group 2; the resulting `launcher.res` is handed to the linker like any other
object file. Drop the `rc` line and the `launcher.res` argument to build
without the embedded icons.

Linux and macOS:

```
clang launcher.c -o launcher "@compile_flags.txt"
```

On Windows the console subsystem (`/SUBSYSTEM:CONSOLE`) and `ws2_32.lib` are
requested via `#pragma comment` in `launcher.c`, so no extra linker flags are
needed; on Linux and macOS the plain compile needs nothing extra either (the
macOS process layer uses libproc, which is part of the system libraries).
Running it from a terminal shows the log output (logic writes to stdout and
to `launcher.log`) and the shell waits for it and sees its exit code;
double-clicking it in Explorer opens a console window that stays until the
sequence finishes.

## Usage

```
launcher[.exe] <command> [options]

commands:
    start            Launch the programs from the config, in order.
    stop             Terminate the programs started by 'start', in reverse
                     order, together with their child processes.
    status           Report the recorded programs and whether they are alive.

options:
    --config <file>  Config file for 'start' (default: launcher.ini beside
                     the executable). Accepted but ignored by stop/status.
    -h, --help       Show help and exit.
    -v, --version    Show version and exit.
```

Running the launcher with no command prints a short usage hint and exits with
code 1; `start` is never implied.

`start` records every launched program — section name, pid, and process
creation time — in `launcher.state` beside the executable, one line per
program in launch order. `stop` and `status` read that file instead of the
config, so they keep working even if the config was edited or moved in the
meantime; they do not need it.

`start` refuses to run on top of a recorded stack that is still alive (run
`stop` first) and refuses to run at all if the state file is corrupt. A
stale state file (everything recorded has exited) is cleaned up
automatically. `stop` only terminates a recorded pid after re-verifying its
creation time, so a pid the system has recycled for an unrelated process is
never touched; processes that already exited are reported and skipped, not
errors. After a fully successful `stop` the state file is deleted.

The config file is read as UTF-8 (a leading byte order mark is skipped);
binary paths and arguments inside it support full Unicode.

Exit code 0 means the command succeeded; non-zero means it did not.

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
| console | true    | default for sections without their own `console` key           |
| logging | true    | append timestamped events to `launcher.log` beside the exe and echo them to stdout |

One section per program (any section name except `General`); sections run in
the order they appear in the file:

| Key           | Default | Meaning                                                        |
|---------------|---------|----------------------------------------------------------------|
| binary        | -       | required; executable path or bare name                         |
| args          | empty   | passed to the program verbatim                                 |
| console       | from `[General]` | true: own console window (Windows) or inherited terminal (Linux/macOS); false: no console at all |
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
  containing a separator are used as given. On Linux and macOS a bare name is
  resolved through `PATH` only, as `execvp` does.
- **Arguments**: on Windows the args string goes to the child's command line
  and is parsed by the child's own CRT. On Linux and macOS the launcher splits
  it into argv tokens itself: whitespace separates, double quotes group text
  into one token and are removed.
- **`.bat`/`.cmd` files** (Windows) are wrapped in `cmd.exe /d /s /c "<binary> <args>"`
  automatically, since `CreateProcessW` cannot run them directly. Paths with
  spaces and inner quoting are preserved. On Linux and macOS no wrapping is
  needed: shebang scripts run through `execvp` directly.
- **Early exit detection**: while waiting for `ready`, the launcher notices
  if the child process dies and aborts immediately with its exit code, rather
  than waiting out the full `ready_timeout`.
- **`working_dir`** becomes the child's current directory (`CreateProcessW`
  on Windows, `chdir` in the child on Linux and macOS). Absolute paths are
  used as given; relative paths resolve against the directory the launcher
  was started from (same rule as relative `binary` paths). The directory is
  checked before launching, so a bad path produces a clear error instead of a
  generic launch failure.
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
- **Console**: on Windows the launcher owns a console, so a `console=true`
  child gets its own separate window (`CREATE_NEW_CONSOLE`) — its output
  never intertwines with the launcher's log lines, and closing that window
  cannot take the launcher down. `console=false` children get no console at
  all (`CREATE_NO_WINDOW`). On Linux and macOS a `console=true` child
  inherits the terminal; a `console=false` child detaches from it (new
  session, stdio to `/dev/null`) and outlives the launcher. The setting is
  per section; `[General] console` is only the default.
- **Process identity on macOS**: there is no `/proc` there, so the recorded
  start time and the process tree come from libproc (`proc_pidinfo` /
  `proc_listpids`). The recycled-pid guarantee works the same way: `stop`
  re-verifies the start time before signalling anything.
- **Lifecycle**: `start` is one-shot — it launches the sequence and exits;
  the programs keep running. `stop` is the way to bring them down: it walks
  each recorded process tree deepest-child-first, so helper processes
  (Electron renderers, bootloader children) cannot be orphaned, then
  terminates the recorded process itself, in reverse launch order. If the
  ini is edited or gone by the time `stop` runs, nothing breaks: the state
  file is the source of truth for `stop` and `status`.
- The log file `launcher.log` is appended to and flushed after every line.

## Known limitations

- macOS prebuilt binaries are Apple Silicon (arm64); Intel Macs can build
  from source with the command above.
- A macOS binary downloaded from the release page carries the quarantine
  attribute, so Gatekeeper blocks the first run until it is approved
  (right-click → Open in Finder, or `xattr -d com.apple.quarantine <file>`).
- Readiness is HTTP/TCP only - no window-title checks for GUI apps.
- No IPv6 host literals in `ready` values.
- No `--dry-run` mode.

## License

See [LICENSE](LICENSE).

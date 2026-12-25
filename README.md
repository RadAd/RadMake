# radmake

`radmake` is a small, experimental build tool written in C++ that explores how a
`make`-style system could be improved.

It keeps the core idea (declare targets and rules, rebuild incrementally) but
addresses common `make` pain points with:

- **Content-hash rebuilds** (not timestamps): inputs/commands are hashed; outputs
  are rebuilt only when the hash changes.
- **A readable, explicit rule file** (`radmake.rmk`) instead of tab-sensitive recipes.
- **Output references**: use `${out:task}` / `${outs:task}` to reference another task's outputs without duplicating paths (and it adds an implicit dep).
- **Path helpers**: `${stem:path}`, `${base:path}`, `${dir:path}`, `${ext:path}`, `${reext:path=.o}`, `${path:path}` / `${native:path}` derive/normalize names and separators (usable in rules).
- **Rule deps**: `deps` can reference a rule invocation directly, e.g. `clean_dir(path=build)`, and radmake synthesizes a task node for it. Rule invocation args support file globs (`*`, `?`, `**`) like `cc(src=src/**/*.cpp)`.
- **Rule composition**: rules can `call` other rules; tasks/rules expand into the current task (with arg/var substitution).
- **Automatic dependency discovery via OS tracing**: radmake does not parse
  commands or source files. On Windows it injects a small tracing DLL into the
  tool process (IAT hook on `CreateFile*`), on POSIX it uses `strace`. It records
  actual files opened under the project directory and persists them as discovered
  deps for later content-hash rebuilds.
- **A real dependency graph** with cycle detection and safe parallel execution.
- **Truthful dry-run & "why" explanations** based on the same analysis the
  executor uses.
- **Local content-addressed cache** of action results for fast no-op rebuilds.
- **Structured, machine-readable logs** (`--log json`).
- **Cross-platform command execution** with direct process execution by default
  (no implicit shell). Commands that need shell features should invoke a shell
  explicitly (e.g. `cmd /C ...`, `sh -c '...'`).

> Note: this is a compact reference implementation meant to be read and extended,
> not a drop-in replacement for `make`/`ninja`/Bazel.

## Build

### Visual Studio

Open `radmake.sln`, choose a configuration/platform (e.g. `Release|x64`), and
build (Ctrl+Shift+B). Output goes to `Bin\<Platform><Configuration>\radmake.exe`
(e.g. `Bin\x64Debug\radmake.exe`).

The solution/project were generated for Visual Studio 2022 (`v143`) with C++17.
If you use an older VS, change `PlatformToolset` in `radmake.vcxproj` accordingly
(e.g. `v142` for VS2019).

The `radmake_trace.vcxproj` builds `radmake_trace.dll`, which must sit next to
`radmake.exe` for Windows dependency tracing to work.

## Quick start

Create a `radmake.rmk`:

```text
# Variables
var CC = clang
var CFLAGS = -O2 -Wall

# A reusable rule (function-like)
rule cc(out, src) {
  command = ${CC} ${CFLAGS} -c ${src} -o ${out}
  outputs = ${out}
  # inputs = ${src}   # optional: src is discovered by OS tracing when the tool runs
}

task build/main.o { call cc(out=build/main.o, src=src/main.c) }
task build/util.o { call cc(out=build/util.o, src=src/util.c) }

task app {
  deps    = build/main.o build/util.o
  command = ${CC} ${out:build/main.o} ${out:build/util.o} -o ${out:app}
  outputs = build/app
}

task clean {
  phony   = true
  command = rm -rf build
}

default app
```

Then:

```sh
radmake                 # build default target
radmake app -j4         # build with 4 workers
radmake --dry-run app   # show what would run (truthful plan)
radmake --why app       # explain why targets rebuild
radmake --graph app     # print the dependency graph
radmake --log json app  # machine-readable logs
```

### C/C++ headers

No source parsing is involved. When the compiler runs, the tracer records every
file it actually opens under the project directory, including headers found
through `-I` paths. Those paths are stored in `.radmake/state.tsv` and hashed on
the next build, so a changed header rebuilds the task even though `radmake.rmk`
never mentioned it. The same recorded accesses also create implicit ordering
edges: if one task opens a file produced by another task, radmake learns that
ordering from observation rather than from command text.

On Windows, `radmake` launches the command suspended, injects `radmake_trace.dll`
(next to `radmake.exe`), and the DLL hooks `CreateFileW/A` (plus process/library
creation) in that process and its children. **No administrator rights** are
required. On Linux/macOS it uses `strace` (must be installed). If tracing cannot
be enabled, radmake warns and falls back to declared inputs only — use
`--no-trace` to skip the attempt.

## CLI

```
radmake [options] [target...]

Options:
  -f, --file <file>     Build file (default: radmake.rmk)
  -j, --jobs <n>        Parallel jobs (default: hardware concurrency)
  -n, --dry-run         Print commands that would run, do not execute
      --why             Explain why each target is (re)built
      --graph           Print the dependency graph
      --log <text|json> Log format (default: text)
  -C, --dir <dir>       Change working directory before building
      --no-cache        Disable the local action cache
      --no-trace        Disable OS-level file-access tracing
  -v, --verbose         Verbose output
  -h, --help            Show help
```

## .rmk language notes

```text
var NAME = value          # variables (can reference earlier vars as ${NAME})
var NAME = other          # redefinition is allowed; later assignment wins
var NAME += more          # append (space-separated); nice for flags/lists

namespace debug {         # var namespace (flattens to dotted names)
  var CXXFLAGS = /Od /Zi
}
var debug.LDFLAGS = /DEBUG    # equivalent dotted form
${debug.CXXFLAGS}             # explicit
${${config}.CXXFLAGS}         # dynamic (nested expansion resolves ${config} first)

${NAME}                   # var expansion
${out:task} ${outs:task}  # output refs (also add implicit deps)
${stem:p} ${base:p} ${dir:p} ${ext:p} ${reext:p=.o}
${prefix:PFX:list} ${suffix:SFX:list} # map list items to PFXitem / itemSFX
${path:p} ${native:p}     # normalize path separators for the host OS
${env:NAME:-default}      # read environment variable (optional default)
${os}                     # builtin: windows / linux / macos

rule name(args...) { ... }     # reusable template
task name { call name(...) }   # apply rule to this task (rules may also call rules)
deps = name(arg=...)           # synth rule-invocation task as a dependency
deps = cc(src=src/**/*.cpp)    # glob expansion (parse-time, *, ?, **)

# task/rule properties (common)
# command, deps, inputs, outputs, desc, phony, no_trace (or trace = false), env, outside
```

- `var` values are expanded when defined and may reference earlier vars; a later `var` with the same name redefines it.
- `namespace name { ... }` groups vars under a dotted prefix (`name.KEY`). Namespaces can nest and may contain `var` / shorthand `name = value` / nested `namespace` declarations. Dotted names work anywhere a var name works, including dynamic access like `${${config}.CXXFLAGS}`.
- Task properties are expanded when parsed, so a redefinition affects tasks parsed after it. Rule bodies are templates expanded when called/instantiated. Synthesized rule-dep instances (e.g. `deps = cc(...)`) are materialized after parsing and see final var values.
- `${path:...}` is explicit (it only normalizes the value you pass). radmake does not rewrite whole command strings, because blindly changing `/` to `\` would break flag syntax like `/Od` or `/DEBUG`.
- `${env:NAME:-default}` reads an environment variable (useful for detecting toolchain settings like `VSCMD_ARG_TGT_ARCH`). Values expanded this way already affect the command hash.
- `var CXXSTD = c++17` (in `cpphello/cc.rmk`, default `c++17`, overridable by the project or `RADMAKE_CXXSTD`) sets the C++ language standard; `cc_msvc.rmk` emits `/std:${CXXSTD}` and `cc_gnu.rmk` emits `-std=${CXXSTD}`.
- `env = INCLUDE LIB` (or `env_deps`, supports `+=` on tasks/rules) declares environment variables whose values are folded into the action hash, so changing them triggers a rebuild without needing to embed them in the command. Useful for toolchains that read `INCLUDE`, `LIB`, `CC`, etc. implicitly.
- The tool executable itself is also hashed (resolved via `PATH`, including the command inside `cmd /C "..."` or `sh -c '...'`), so compiler upgrades or `PATH` changes that select a different binary invalidate the cache.
- Reads outside the project root are tracked separately (in the `outsideDeps` column of `.radmake/state.tsv`, not in `--graph`) and hashed into the action key. Automatic roots come from compiler search-path variables (`INCLUDE`, `LIB`, `LIBPATH`, `CPATH`, `C_INCLUDE_PATH`, `CPLUS_INCLUDE_PATH`, `LIBRARY_PATH`); add explicit roots with `var TRACK_OUTSIDE = ...`, `RADMAKE_TRACK_OUTSIDE`, or `outside = ...` on a task/rule. Temp dirs are excluded from automatic roots.
- `${os}` is a built-in value (`windows|linux|macos`). User-defined vars override it. (Platform-specific values like executable suffix should be defined in rule files, e.g. `var EXE = .exe` in `fs_windows.rmk`.)
- `${prefix:PFX:list}` / `${suffix:SFX:list}` expand a space/`;`-separated list into prefixed/suffixed items (e.g. `${prefix:-I:${INCLUDES}}`), useful for per-toolchain include and library flags. The `cpphello` example maps `var LIBS = foo bar` to `-lfoo -lbar` (GNU) or `foo.lib bar.lib` (MSVC), with a raw `libs=` parameter as an escape hatch.
- `include "file.rmk"` (or `import`) loads another `.rmk` relative to the including file; includes can be nested and cycles are detected. This is the main mechanism for OS/shell-specific rules (e.g. `include "fs_${os}.rmk"`).
- `no_trace = true` (or `trace = false`) on a task/rule disables filesystem tracing for that task and suppresses tracing-unavailable warnings for it. Use this for shell builtins/commands where tracing is noisy or not useful; `--no-trace` disables tracing globally.

## How it improves on make (mapping to design goals)

| Goal | radmake approach |
|---|---|
| Content-based rebuilds | FNV-1a hash of command + tool binary + declared `env` deps + declared inputs + OS-traced discovered deps (project and separate outside-root deps); compared to cached state |
| Automatic deps | DLL injection (Windows) / `strace` (POSIX) records real file opens under the project root and allowed outside roots, persisted in separate columns of `.radmake/state.tsv` |
| Readable syntax | Explicit `task {}` / `rule {}` blocks, no tab-sensitive recipes |
| Correctness | Declared inputs/outputs + discovered deps captured in state; deterministic ordering |
| Performance | DAG scheduler with parallel workers; local content-addressed action cache |
| Observability | `--why`, `--graph`, `--dry-run`, structured JSON logs |
| Portability | Visual Studio project + system-shell execution, path-normalized hashing |

## Project layout

```
src/
  main.cpp      - CLI
  model.hpp     - core data model
  lexer.*       - tokenizer for .rmk files
  parser.*      - parser + rule expansion
  hash.*        - FNV-1a file/content hashing
  graph.*       - dependency graph & topo sort
  trace.*       - filesystem access tracing
  executor.*    - scheduler, rebuild decisions, execution
  cache.*       - local content-addressed cache
  log.*         - text/json logging
```

## Limitations / next steps

- Windows tracing uses DLL injection + IAT hooking. It needs `radmake_trace.dll`
  next to `radmake.exe` and the same bitness as the traced tool process; tools
  that open files via NT APIs/syscalls without going through hooked Win32 APIs
  may not be fully observed. POSIX tracing requires `strace`. Without tracing,
  radmake falls back to declared inputs only (`--no-trace` skips the attempt).
- Only files under the project root are recorded; external system/SDK files are
  ignored by design.
- No remote cache / distributed execution (the cache interface is designed to allow it).
- Glob dependencies are parsed literally; a fuller implementation would expand and
  fingerprint glob membership.
- The language is intentionally small (no conditionals/modules yet).
- State is stored in `.radmake/`; delete it to force a clean rebuild.

## License

MIT (do whatever you want; no warranty).

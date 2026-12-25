# C++ hello example

Builds all `src/**/*.cpp` files into an exe with debug/release configs. The toolchain and OS shell commands are selected via included `.rmk` files.

## Build

```powershell
cd C:\Users\Adamg\Desktop\radmake\examples\cpphello

# debug (default)
..\..\Bin\x64Debug\radmake.exe

# release / both
..\..\Bin\x64Debug\radmake.exe release
..\..\Bin\x64Debug\radmake.exe all
```

### Toolchain selection

- Default is platform-based (`msvc` on Windows, `gnu` on POSIX) via `TOOLCHAIN_DEFAULT` in `fs_<os>.rmk`.
- Override with env var: `RADMAKE_TOOLCHAIN=gnu ..\..\Bin\x64Debug\radmake.exe` (or `msvc`).
- Or set `var TOOLCHAIN = ...` in `radmake.rmk`.

For MSVC, run from a matching Visual Studio Developer Command Prompt (the arch is detected from `VSCMD_ARG_TGT_ARCH`/`Platform` and used in the output dir, e.g. `build/x64/debug/app.exe`). For GNU, run with `g++` on PATH.

## Notes

- No `inputs` are declared for compile tasks. With tracing enabled (`radmake_trace.dll` next to `radmake.exe`), radmake records the real files the compiler opens (including headers like `util.hpp`) in `.radmake/state.tsv` and uses them for rebuild decisions.
- `cc(src, config)` compiles one source; `${outs:cc(src=src/**/*.cpp, config=...)}` glob-expands to all matching sources and adds implicit deps.
- `link_exe` is a reusable rule; `app(config)` is a rule that calls `link_exe` (rule-to-rule `call`).
- `clean` uses a rule dependency: `deps = clean_dir(path=${OUTDIR})`.
- The build is split into included files: `fs_windows.rmk` / `fs_posix.rmk` (OS-specific mkdir/clean_dir rules, selected via `include "fs_${os}.rmk"`) and `cc.rmk` (compiler/link rules + default flags), included by `radmake.rmk`.

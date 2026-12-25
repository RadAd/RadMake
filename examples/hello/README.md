# Hello example

This is a tiny example that works on Windows without a C compiler.

From this directory, run (after building radmake; adjust path for your configuration):

```powershell
..\..\build\vs\x64\Release\radmake.exe --why
..\..\build\vs\x64\Release\radmake.exe --why      # second run should be up-to-date
..\..\build\vs\x64\Release\radmake.exe --dry-run
```

No administrator rights are needed on Windows. Build both `radmake` and
`radmake_trace` (the VS solution does this), then run from the output directory
so `radmake_trace.dll` is next to `radmake.exe`.

Change the message in `radmake.rmk` and rebuild; the content hash changes. A
no-op rerun stays up-to-date, using file accesses recorded by the tracer on the
previous run. Use `--no-trace` to disable tracing and rely on declared inputs.

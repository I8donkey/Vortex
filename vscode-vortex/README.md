# Vortex for Visual Studio Code

Language support for the **Vortex** programming language (`.vt`) and its build
tool `vmake` (`VmakeLists.txt` / `.vmake`).

## Features

- Syntax highlighting for Vortex sources and `VmakeLists.txt` files.
- Snippets for declarations, functions, classes, containers, `try`/`catch`,
  threads, JSON and other common constructs.
- **Vortex: Run File** — runs the active script with the `vortex` interpreter.
- **Vortex: Compile File** — compiles the active script with `vtcc`.
- **Vortex: vmake Configure Project** / **vmake Build Project** — configure and
  build a project that uses `VmakeLists.txt`.

## Requirements

The extension only drives the toolchain, so the binaries must be available:

- `vortex` — the interpreter (also available as `vortex.exe` on Windows).
- `vtcc` — the native compiler (optional).
- `vmake` — the build tool (optional).

Install them from the [Vortex repository](https://github.com/I8donkey/Vortex)
or point the settings below at a local build.

## Extension settings

| Setting | Default | Description |
| --- | --- | --- |
| `vortex.interpreterPath` | `vortex` | Path to the interpreter (or a command on `PATH`). |
| `vortex.interpreterArgs` | `[]` | Extra arguments passed before the script path. |
| `vortex.compilerPath` | `vtcc` | Path to the native compiler. |
| `vortex.optimization` | `""` | Optimization level passed to `vtcc`. |
| `vortex.runAfterCompile` | `false` | Run the executable after a successful compile. |
| `vortex.vmakePath` | `vmake` | Path to the build tool. |
| `vortex.vmakeBuildDir` | `build` | Build directory, relative to the workspace. |
| `vortex.vmakeJobs` | `0` | Parallel jobs for `vmake`; `0` omits `-j`. |

## Usage

1. Open a `.vt` file.
2. Press the play button in the editor title bar, or run
   `Vortex: Run File` from the Command Palette.

```vortex
int add(int a, int b) {
    return a + b;
}

print("2 + 3 =", add(2, 3));
```

## Links

- [Documentation](https://github.com/I8donkey/Vortex/blob/main/README.md)
- [Usage guide](https://github.com/I8donkey/Vortex/blob/main/USAGE.md)
- [Issue tracker](https://github.com/I8donkey/Vortex/issues)

## License

MIT. See the [project license](https://github.com/I8donkey/Vortex/blob/main/vscode-vortex/LICENSE).

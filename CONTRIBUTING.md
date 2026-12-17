# Contributing to UNHUMAN Engine

Thank you for your interest in contributing! To keep the codebase clean, performant, and easy to maintain, please follow these core guidelines.

## Code Style & Standards

1. **Modern C++**: We strictly target **C++23**. Please utilize modern C++23 features where appropriate to write clean and efficient code.
2. **Formatting**: Always run `clang-format` on your changes before pushing. This ensures a consistent style across the entire engine.
3. **Static Analysis**: We use `clang-tidy` for linting. However, apply **common sense**—do not blindly follow linting rules if they degrade performance, create bloated workarounds, or make the code less readable.

## Headers and Includes

1. **Precompiled Headers**: Always include the precompiled header `uhepch.h` at the very top of your `.cpp` files.
2. **Minimize Header Bloat**: Do **not** include unnecessary headers in `.h` files. Use **forward declarations** (`class MyClass;`) whenever possible. This keeps compilation times fast and prevents massive dependency chains.

## Workflow & Stability

1. **Focused Pull Requests**: Keep Pull Requests focused on a single feature or bug fix. Do not mix unrelated changes.
2. **Never Break the Build**: Always ensure your code compiles locally (both Windows and Linux if possible) before submitting a PR. If CI/CD fails, fix it immediately.
3. **No Untested Code**: If you add a complex system (like a new physics solver or memory allocator), include a sandbox test layer to prove it works and doesn't leak memory.

## Documentation

1. **Design docs live in `docs/`, code lives in `UHE/src/`.** Do not drop `.md` files into source
   directories. Index: `docs/README.md`.
2. **Every architecture doc opens with a status block** (status / related issues / where the code
   lands), using the fixed vocabulary in `docs/ROADMAP.md`. A reader must be able to tell
   "implemented" from "planned" in five seconds.
3. **File names**: kebab-case ASCII, one topic per file, spelled correctly.
4. **New work item?** Open an issue *and* add a row to `docs/ROADMAP.md`; a PR body names the
   roadmap row it closes (e.g. `Roadmap: M1 step 2`).
5. **`file:line` references in docs are snapshots.** Re-verify before acting on one, and update the
   doc's status block when the referenced code changes shape.

## Reporting a crash

The editor, the runtime and `UHE_SERVER` write a report when they crash, and print its path on stderr
(`UHE crashed; report written to ...`). It lands in the `logs/` folder beside `console.log`: the app's folder
(`UHE_EDITOR/logs` in a source checkout, `logs/` in an exported game), or the working directory when the app
finds no assets folder:

- `crash-<UTC time>.txt`: the signal or exception, a backtrace, the machine (OS, CPU, memory, build, GPU and
  driver) and the last 200 log lines. On Windows a `crash-<UTC time>.dmp` minidump sits beside it.
- `console.log` is the session that crashed until the next launch moves it to `console.1.log`. Five files of up
  to 64 MiB each are kept, `console.log` to `console.4.log`: the last five sessions, or fewer when a session
  logged more than 64 MiB and went on in a new file.

Attach the crash report, the minidump if there is one, and the `console*.log` of that session to the issue,
with what you were doing. The `[SYSTEM]` lines at the top of every log describe the machine for a bug that
is not a crash.

## Contributor License Agreement

Before your first pull request can be merged you must accept the
[Contributor License Agreement](CLA.md). It grants the maintainer the rights
needed to keep the project distributable under its current license and under
future ones, and it does not transfer ownership of your work. Corporate
contributions use the entity version, signed by an authorized representative.

## Commit Messages

To keep the git history readable and easy to search, please prefix your commit messages with the subsystem you modified. 

Examples:
- `Vulkan: implement bindless descriptor manager`
- `Renderer: add dynamic rendering pass`
- `AssetSystem: fix memory leak when loading GLTF`
- `Core: update application layer loop`
- `Doc: add contribution guidelines`

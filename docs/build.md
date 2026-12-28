# Build and test

The [Build and test](../README.md#build-and-test) commands use the `just`
recipes. This note records the toolchain, the pinned [Simplx](glossary.md#simplx)
checkout, and the other presets.

## Requirements

Use Linux on x86-64 or AArch64, CMake 3.28 or newer, Ninja, `just`, a C++26
compiler with a standard library that provides `std::flat_map`, Python 3.10 or
newer, and the json-c development package. The CI builds use GCC 16 or Clang 22
with libstdc++ 16. On Ubuntu the packages include `pkg-config` and
`libjson-c-dev`. An AArch64 host needs a [Simplx](glossary.md#simplx) checkout
whose `getTSC` helper reads `CNTVCT_EL0`; the pinned revision still uses the
32-bit ARM cycle-counter instruction.

The recipes default to `g++-16`. Set `CXX` to select another compiler, for
example `CXX=clang++-22 just build`.

## Simplx

The baseline revision is `afe6a481344c21dcd5f30cc3057f22e59406f695`. It places
cache-line-sized allocator slots on a cache-line boundary, and includes the
startup fixes for sparse Linux CPU IDs on [RedZone](glossary.md#redzone) boots.
Keep a sibling checkout or point at one with `-DSIMPLX_SOURCE_DIR=/path/to/simplx`.

```sh
git clone https://github.com/rthickling/simplx.git ../simplx
git -C ../simplx switch --detach afe6a481344c21dcd5f30cc3057f22e59406f695
```

## Recipes

From the repository root:

```sh
just build
just test
```

`just build` configures and builds the debug preset into `build/debug`.
`just test` builds that preset and runs its CTest suite. `just check` runs the
debug and release suites. Pass another preset name to build or test it:

```sh
just build release
just test acceptance
just test sanitizers
```

The `acceptance` preset adds the live Optiq scenarios. The
[acceptance guide](../tests/acceptance/README.md) selects individual cases and
validates run evidence. The `sanitizers` preset builds with ASan and UBSan.
`UBSAN_OPTIONS=print_stacktrace=1` prints a stack for a sanitizer report.

The application needs three allowed CPUs. Automatic ordinary
[placement](glossary.md#cpu-placement) prefers distinct
[physical cores](glossary.md#physical-core) and can fall back to
[logical CPUs](glossary.md#logical-cpu). The tests launch ordinary pinned
workers and [ephemeral loopback sockets](glossary.md#ephemeral-port). For live
tests, CTest uses a private loopback namespace if the caller lacks
packet-socket permission. This requires `unshare`, `ip`, and enabled
unprivileged user namespaces, or a test environment with `CAP_NET_RAW`.

On a [RedZone](redzone.md) boot, `just test` runs the isolation check separately
so the terminal can grant `SCHED_FIFO` priority.

## Direct CMake commands

The recipes call these commands. The [CMake build](../CMakeLists.txt) defines
targets and test registration. [CMakePresets.json](../CMakePresets.json) defines
the Ninja build directories, build types and test selections.

```sh
CXX=g++-16 cmake --preset debug
cmake --build --preset debug --parallel
ctest --preset debug --output-on-failure
```

Replace `debug` with `release`, `acceptance` or `sanitizers`. The acceptance
test preset selects the live cases. `ctest --test-dir build/acceptance` runs
every test registered in that build, including the cases shared with the debug
suite.

To run the live acceptance cases under the sanitizers:

```sh
CXX=g++-16 cmake --preset sanitizers -DCOMPUTE_TRADE_ACCEPTANCE_LIVE=ON
cmake --build --preset sanitizers --parallel
UBSAN_OPTIONS=print_stacktrace=1 ctest --preset sanitizers
```

## Editor

[clangd](../.clangd) uses the debug compile database and
[Pyright](../pyrightconfig.json) resolves the Python acceptance helpers under
`tests`. The [VS Code launch profiles](../.vscode/launch.json) start the debug
exchange with the local config or attach GDB to a running process. The launch
profile uses the debug [build tasks](../.vscode/tasks.json). The
[workspace settings](../.vscode/settings.json) include machine-specific tool
paths.

`just scenario-start sweep` starts a debug exchange with a prepared book and
waits for a single order. The [debugging guide](debug-scenarios.md) describes
the editable scenarios, GDB attachment, and injection command.

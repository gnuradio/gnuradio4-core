<p align="center">
<img src="docs/logo.png" width="30%" />
</p>

[![License](https://img.shields.io/badge/License-MIT-blue.svg)](LICENSE)
[![Main CI](https://github.com/gnuradio/gnuradio4-core/actions/workflows/ci-main.yml/badge.svg?branch=main)](https://github.com/gnuradio/gnuradio4-core/actions/workflows/ci-main.yml)
[![macOS CI](https://github.com/gnuradio/gnuradio4-core/actions/workflows/ci-macos.yml/badge.svg?branch=main)](https://github.com/gnuradio/gnuradio4-core/actions/workflows/ci-macos.yml)
[![SDK Image](https://github.com/gnuradio/gnuradio4-core/actions/workflows/sdk-image.yml/badge.svg?branch=main)](https://github.com/gnuradio/gnuradio4-core/actions/workflows/sdk-image.yml)

# GNU Radio 4.0 Core

`gnuradio4-core` contains the GNU Radio 4 core runtime, scheduler, graph, block
model, plugin support, public core headers, blocklib code-generation SDK, and
installed CMake package surface used by downstream GNU Radio 4 repositories.

GNU Radio is a free and open-source signal processing runtime and signal
processing software development toolkit. Originally developed for use with
software-defined radios and for simulating wireless communications, its runtime
has found use in hobbyist, academic, and commercial environments.

This repository is not the full top-level GNU Radio 4 development tree.
Standard blocks and reusable DSP libraries are maintained in downstream
repositories that build against an installed core SDK:

- `gnuradio4-core`: runtime, scheduler, graph, block model, plugin support, and blocklib SDK
- `gnuradio4-library`: reusable non-block DSP libraries built on core
- `gnuradio4-blocks`: standard GNU Radio 4 blocks built on core and library

## Building

**Upgrading to independent DataSet axes.** Rebuild the host, Blocks and all plugins that
exchange `gr::DataSet` records together against the same Core SDK. The new
`DataSet<T, TAxis = double>` keeps the portable name of `DataSet<T>` and plugin ABI
version 21. An older plugin can load and advertise the same port name, yet fail to
connect because its C++ stream buffer type differs. Replace old plugin binaries
before starting the rebuilt host.

GNU Radio 4 core uses modern C++ (C++23), and is tested for

- CMake (>= 3.27),
- GCC (>=14, recommended: >=15)
- Clang (>=20, recommended), and
- Emscripten (5.0.2).

**To build the core runtime**:

```bash
git clone https://github.com/gnuradio/gnuradio4-core.git
cd gnuradio4-core

# (Optional) If you experience excessive gcc memory usage during builds (needs sudo):
sudo ./enableZRAM.sh

cmake -S . -B build \
  -DCMAKE_BUILD_TYPE=RelWithAssert \
  -DGR_ENABLE_BLOCK_REGISTRY=ON
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

**Cleaning up zram** if used:

```bash
sudo swapoff /dev/zram0
echo 1 | sudo tee /sys/block/zram0/reset
```

### Key CMake Flags `-D...=<ON|OFF>`

- **`GR_ENABLE_BLOCK_REGISTRY`** (default: ON): enables a runtime registry of blocks.
  Turning this off gives fully static builds.
- **`EMBEDDED`** (default: OFF): reduces code size and runtime features for constrained systems.
  Also enabled by `-DCMAKE_BUILD_TYPE=MinSizeRel` with the project's `MinSizeRel` flags.
- **`WARNINGS_AS_ERRORS`** (default: ON): treats all compiler warnings as errors (`-Werror`).
- **`TIMETRACE`** (default: OFF): activates Clang’s `-ftime-trace` for per-file compilation timing.
- **`GR_BLOCKLIB_MAX_REGISTRATIONS_PER_TU`** (default: 16): balanced chunking of generated
  block-registration translation units; bounds per-TU compile time and memory (0 = one TU
  per `GR_REGISTER_BLOCK` line).
- **`GR_BLOCKLIB_PCH`** (default: ON): precompiled headers for the generated registration TUs.
- **`GR_QA_PCH`** (default: ON): one precompiled header shared across the test executables,
  which pay for the same `Block`/`Graph`/`Scheduler` closure. Tests that pin their own
  optimization level keep parsing the headers, since the shared one no longer matches them.
- **`GR_QA_ANALYSIS`** (default: OFF): builds the tests that look for races, load the scheduler or a pool, or time
  wakes, with the ctest label `analysis`; run them with `ctest -L analysis`. CI leaves it off.
- **`GR_BLOCKLIB_BUILD_LIBS`** (default: ON): OFF skips the compiled block-registration libraries
  entirely (headers-only install) — for consumers that instantiate blocks directly and never use
  the runtime `BlockRegistry`, this removes almost the entire block-library build cost.
- **`ADDRESS_SANITIZER`** (default: OFF): enables AddressSanitizer (can’t be combined with the other sanitizer options).
- **`UB_SANITIZER`** (default: OFF): enables 'Undefined Behavior' checks.
- **`THREAD_SANITIZER`** (default: OFF): enables threading checks (N.B. strong impact on performance).

### Per-Build-Type Flags

A value the caller or a toolchain file sets for `CMAKE_CXX_FLAGS_<CONFIG>`, `CMAKE_EXE_LINKER_FLAGS_<CONFIG>` or
`CMAKE_SHARED_LINKER_FLAGS_<CONFIG>` replaces the project's default for that build type, and `CXXFLAGS`, `LDFLAGS`
and `CMAKE_CXX_FLAGS` apply to every build type.
A rules file the caller names in `CMAKE_USER_MAKE_RULES_OVERRIDE` runs before the project's defaults apply, and
the `_INIT` values it changes stay in effect.
A toolchain file that sets `CMAKE_USER_MAKE_RULES_OVERRIDE` replaces the project's rules file, and the built-in
build types then take CMake's defaults.
With GCC and Clang the project's compiler defaults (`cmake/FlagsOverride.cmake`) are `-O2 -DASSERT_ENABLED` for
`RelWithAssert` (the top-level default build type), `-O2 -g0 -DNDEBUG` for `Release`, `-O2 -g1 -gz -DNDEBUG` for
`RelWithDebInfo`, `-Og -g1 -gz -DDEBUG -fno-omit-frame-pointer` for `Debug` and `-Os -g0 -DNDEBUG -DEMBEDDED` for
`MinSizeRel` (with `-s` under GCC), each with `-ffunction-sections -fdata-sections`.
`Debug`, `Release` and `MinSizeRel` link executables and shared libraries with `-Wl,--gc-sections`
(`-Wl,-dead_strip` on macOS), the linker choice (mold or lld where found, with `-Wl,--icf=safe` unless a sanitizer
is on) and `-Wl,-flat_namespace` on macOS.
A per-build-type linker value from the caller replaces the section flags and keeps the linker choice.
Built as a subproject, the tree uses the enclosing project's build type.
Added after the enclosing project enables C++, the tree takes the enclosing project's compiler flags for `Debug`,
`Release`, `RelWithDebInfo` and `MinSizeRel`, CMake's own defaults included: the project's linker defaults apply
there, and its compiler defaults do not.
For `RelWithAssert` the tree uses its own compiler flags where the enclosing project gives none.
An empty build type gives the tree no per-build-type compiler or linker flags: no optimization, no section flags
and no linker choice.
A consumer names a build type to choose these flags.

### Example Combined Command

```bash
cmake -B build -S . \
  -DCMAKE_BUILD_TYPE=RelWithAssert \
  -DGR_ENABLE_BLOCK_REGISTRY=ON \
  -DWARNINGS_AS_ERRORS=ON \
  -DTIMETRACE=OFF \
  -DADDRESS_SANITIZER=OFF \
  -DUB_SANITIZER=OFF \
  -DTHREAD_SANITIZER=OFF
cmake --build build -- -j$(nproc)
```

### Faster downstream builds (precompiled headers)

Projects consuming GNU Radio 4 via `find_package(gnuradio4)` can precompile the umbrella
headers (`Block.hpp`, `Graph.hpp`, `Scheduler.hpp`) once per target instead of re-parsing
them in every translation unit:

```cmake
find_package(gnuradio4 REQUIRED)
add_executable(myapp graph.cpp control.cpp)
target_link_libraries(myapp PRIVATE gnuradio4::gnuradio-core)
gnuradio4_precompile_headers(myapp) # optional: EXTRA_HEADERS <gnuradio-4.0/basic/SignalGenerator.hpp>
```

On a typical graph+scheduler translation unit this is worth 10-20% of the GCC compile time; with
Clang the helper also passes `-fpch-instantiate-templates`, which is worth roughly half the time
and half the peak memory per TU. Note that consumers must use the same compiler family the install
was built with (the compiled `gnuradio-core` library exports explicit instantiations of
constrained templates, whose mangling differs between GCC and Clang). See
`cmake/GnuRadio4PrecompileHeaders.cmake` for details and caveats.

Feel free to tweak these flags based on your needs (embedded targets, debugging, sanitizing, etc.).
For more details, see [DEVELOPMENT.md](DEVELOPMENT.md) or comments in the `CMakeLists.txt` file that
describe how to set up a local development environment.

## Downstream Repositories

Downstream block and library repositories must consume an installed core SDK
rather than source-tree paths from this repository. Core code and public core
headers must not depend on downstream library or block repositories.

In the split layout:

- `gnuradio4-library` may depend on the installed core SDK.
- `gnuradio4-blocks` may depend on the installed core SDK and `gnuradio4-library`.
- External blocklib repositories should use the installed `gnuradio4` and
  `GnuRadioBlockLib` CMake packages, which carry the block-registration
  generator the block-library macros run.

```bash
cmake --install build --prefix "$HOME/gr4-core"
cmake -S /path/to/downstream -B /path/to/downstream/build \
  -DCMAKE_PREFIX_PATH="$HOME/gr4-core"
```

The CI-built SDK image is documented in [docs/ci/sdk-image.md](docs/ci/sdk-image.md).

On pushes to `main`, `.github/workflows/sdk-image.yml` publishes profile-tagged
core SDK images to GHCR:

```text
ghcr.io/<owner>/gnuradio4-core-sdk:<sha-or-main>-<profile>
```

Downstream repositories should consume matching profile tags:

- `gnuradio4-library` builds and tests against `gnuradio4-core-sdk`.
- `gnuradio4-library` publishes `gnuradio4-library-sdk`.
- `gnuradio4-blocks` builds and tests against `gnuradio4-library-sdk`, which
  already contains the matching core SDK.

Use profile-specific tags such as `main-ubuntu-26.04-gcc-release` rather than a
generic `main` tag. The generic tag is intentionally not published because the
SDK workflow runs a matrix and a shared tag would be a race.

Standard-block and library-dependent tests and benchmarks that previously lived
under `core/test` and `core/benchmarks` should live in `gnuradio4-blocks`,
`gnuradio4-library`, or a cross-repository integration test suite as
appropriate.

## What's In Core?

GNU Radio 4.0 is a major modernization of the GNU Radio runtime, block model,
and application architecture. This repository provides the core pieces needed to
build signal-processing systems from reusable blocks and flowgraphs while
keeping standard blocks and reusable DSP libraries in downstream repositories.

- **Runtime and Graph Model**: Blocks, ports, flowgraphs, schedulers, buffers,
  tags, messages, settings, and lifecycle support.

- **Modern C++ Block Development**: C++23 APIs and compile-time reflection make
  block development direct, type-safe, and maintainable.

- **Blocklib SDK**: Installed CMake packages, code-generation macros, and the
  block-registration generator for out-of-tree block libraries.

- **Plugin Infrastructure**: Core plugin loading and block registry support for
  runtime discovery of installed block libraries.

- **High-Performance Runtime Primitives**: Efficient buffers, compile-time
  optimization hooks, SIMD support, and flexible scheduling infrastructure.

- **Portable SDK Surface**: CI validates multiple Linux compiler/container
  profiles plus Emscripten and macOS coverage where supported.

## License and Copyright

Unless otherwise noted: SPDX-License-Identifier: MIT<br>
All code contributions to GNU Radio core and runtime are integrated under the
MIT License, ensuring the core remains free/libre for personal, academic, and
commercial use. Downstream block and library repositories may define their own
compatible licensing policy.
For details on these distinctions and how to contribute, please consult: [CONTRIBUTING.md](CONTRIBUTING.md)

Copyright (C) The GNU Radio Authors<br>
Copyright (C) Contributors to the GNU Radio Project<br>
Copyright (C) FAIR - Facility for Antiproton & Ion Research, Darmstadt, Germany<br>

## Acknowledgements

The GNU Radio project appreciates the contributions from GSI/FAIR in the co-development of GNU Radio 4.0. Their dedicated efforts have played a key role in enhancing the capabilities of our open-source SDR technology.
We also recognize the broader GNU Radio community and all contributors whose
work shaped the core runtime that evolved into GNU Radio 4.0.

## Helpful Links

- [GNU Radio Website](https://gnuradio.org)
- [GNU Radio Wiki](https://wiki.gnuradio.org/)
- [GitHub issue tracker for core bug reports and feature requests](https://github.com/gnuradio/gnuradio4-core/issues)
- [View the GNU Radio Mailing List Archive](https://lists.gnu.org/archive/html/discuss-gnuradio/)
- [Subscribe to the GNU Radio Mailing List](https://lists.gnu.org/mailman/listinfo/discuss-gnuradio)
- [GNU Radio Chatroom on Matrix](https://chat.gnuradio.org/)
  - Specifically for discussions related to GNU Radio 4.0 join the [#architecture channel](https://matrix.to/#/#gr4-technical-users:gnuradio.org)

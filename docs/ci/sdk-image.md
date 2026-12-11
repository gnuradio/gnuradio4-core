# GNU Radio 4 Core SDK Image

The GNU Radio 4 core SDK image is published to GHCR on pushes to `main` by
`.github/workflows/sdk-image.yml`. It is intended for downstream repository CI
and out-of-tree module development, not as a user-facing binary installer.

Each published tag corresponds to one CI profile. The default example uses the
GNU Radio Ubuntu 26.04 CI image:

```text
ghcr.io/gnuradio/ci:ubuntu-26.04-4.0
```

The image installs GNU Radio 4 core under:

```text
/opt/gnuradio4
```

Downstream builds should set `CMAKE_PREFIX_PATH=/opt/gnuradio4`. The image
contains the installed `gnuradio4` and `GnuRadioBlockLib` CMake packages, the
latter carrying both block-registration generators, `parse_registrations.py` and
`GrParseRegistrations.cmake`. Nothing in the image has to be a host-native
program, so the Emscripten profile needs no host compiler.

For reproducible CI, pin the image to a full git SHA plus profile tag. The
`main-<profile>` tags are moving convenience tags and should not be treated as
reproducible.

Published tags:

```text
ghcr.io/<owner>/gnuradio4-core-sdk:<full-git-sha>-ubuntu-24.04-gcc14-release
ghcr.io/<owner>/gnuradio4-core-sdk:main-ubuntu-24.04-gcc14-release
ghcr.io/<owner>/gnuradio4-core-sdk:<full-git-sha>-ubuntu-26.04-gcc-release
ghcr.io/<owner>/gnuradio4-core-sdk:main-ubuntu-26.04-gcc-release
ghcr.io/<owner>/gnuradio4-core-sdk:<full-git-sha>-ubuntu-26.04-gcc-debug
ghcr.io/<owner>/gnuradio4-core-sdk:main-ubuntu-26.04-gcc-debug
ghcr.io/<owner>/gnuradio4-core-sdk:<full-git-sha>-ubuntu-24.04-clang20-release
ghcr.io/<owner>/gnuradio4-core-sdk:main-ubuntu-24.04-clang20-release
ghcr.io/<owner>/gnuradio4-core-sdk:<full-git-sha>-fedora-44-clang-release
ghcr.io/<owner>/gnuradio4-core-sdk:main-fedora-44-clang-release
ghcr.io/<owner>/gnuradio4-core-sdk:<full-git-sha>-fedora-44-clang-debug
ghcr.io/<owner>/gnuradio4-core-sdk:main-fedora-44-clang-debug
ghcr.io/<owner>/gnuradio4-core-sdk:<full-git-sha>-ubuntu-24.04-emscripten-release
ghcr.io/<owner>/gnuradio4-core-sdk:main-ubuntu-24.04-emscripten-release
```

The Ubuntu 26.04 images are built for `x86-64-v3` (AVX2, FMA, BMI2) and run
only on a processor that has them. They set `CFLAGS` and `CXXFLAGS` to
`-march=x86-64-v3`, and a project configured in them compiles for the same
target. A project that passes its own `CMAKE_CXX_FLAGS` replaces that default
and names the target itself.

The Emscripten image carries the target SDK and the native registration parser
in the same prefix. Configure downstream projects with `emcmake`, add the SDK
prefix to both CMake search paths, and use the system Node executable for
CTest:

```sh
system_node="$(command -v node)"
emcmake cmake -S . -B build \
  -DCMAKE_PREFIX_PATH=/opt/gnuradio4 \
  -DCMAKE_FIND_ROOT_PATH=/opt/gnuradio4 \
  -DCMAKE_CROSSCOMPILING_EMULATOR="${system_node}"
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

Example downstream GitHub Actions usage:

```yaml
jobs:
  build:
    runs-on: ubuntu-latest
    container:
      image: ghcr.io/<owner>/gnuradio4-core-sdk:<sha>-ubuntu-26.04-gcc-release

    steps:
      - uses: actions/checkout@v4

      - name: Configure
        run: cmake -S . -B build -DCMAKE_PREFIX_PATH=/opt/gnuradio4

      - name: Build
        run: cmake --build build --parallel
```

Example local container build:

```sh
docker run --rm -it \
  -v "$PWD:/work" \
  -w /work \
  ghcr.io/<owner>/gnuradio4-core-sdk:<sha>-ubuntu-26.04-gcc-release \
  bash -lc 'cmake -S . -B build -DCMAKE_PREFIX_PATH=/opt/gnuradio4 && cmake --build build --parallel'
```

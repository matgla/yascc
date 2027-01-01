# Building

```bash
./configure
make cross -j$(nproc)
```

This builds the ARMv8-M cross compiler `armv8m-yasc`, its runtime library
`armv8m-libtcc1.a` and the floating point libraries in `lib/fp/`.

To build on the YasOS device itself, see [native_build.md](native_build.md).

## Configure options

Frequently used `./configure` options:

| Flag | Description |
|------|-------------|
| `--enable-cross` | Build the ARMv8-M cross compiler (`armv8m-yasc`) |
| `--enable-O0` … `--enable-O3`, `--enable-Os`, `--enable-Og` | Optimization level TCC itself is built with (`-O2` default) |
| `--enable-asan` | Build TinyCC with AddressSanitizer (off by default) |
| `--enable-ubsan`, `--enable-lsan` | Additional sanitizers |
| `--debug` | Include debug info in the resulting binaries |

`./configure --help` prints the full list.

## Make variables

Two build-time knobs affect what ends up in the binary:

| Variable | Effect |
|----------|--------|
| `make cross CONFIG_minimal=yes` | Drops the `-dump-ir` / `-dump-ir-passes` machinery (`CONFIG_TCC_DEBUG`), which is on by default so IR tooling and the golden-IR tests work with a plain `make cross`. Generated code is unaffected either way. |
| `make cross CONFIG_debugenv=no` | Compiles out the getenv-driven debug/bisect knobs (`TCC_DISABLE_PASS`, `TCC_NO_COALESCE`, …); each folds to a compile-time constant. Worth ~17 KB on the device compiler, but disables the host bisect tooling. |

## Native x86_64 compiler

```bash
make cross
make x86_64-runtime     # x86_64-yasc and its runtime library
```

Build it after `make cross`, not at the same time: the two compilers share
generated headers.

## Running from the build tree

The compiler looks for its runtime libraries in the install directory. To link
with a compiler that is not installed, point `-B` at the repository:

```bash
./x86_64-yasc -B. hello.c -o hello
```

Compiling with `-c` needs no `-B`.

A program with more than 2 GB of zero-filled data needs `x86_64-yasc -mcmodel=medium`.

## Container

A Dockerfile provides a reproducible build environment, published as
`ghcr.io/matgla/tinycc-armv8m`. The `run` target pulls it and mounts the repo
(`scripts/run_container.py` does the plumbing; podman by default, or
`CONTAINER_RUNTIME=docker`):

```bash
# Interactive shell in the container
make run

# Run one command inside it
make run CMD='make test -j16'

# Build the multi-arch image locally / push it
make build_container
make push_container
```

`container-build` / `container-pull` / `container-push` / `docker-build` /
`docker-start` remain as aliases.

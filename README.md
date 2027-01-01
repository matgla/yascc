# YasCC: Yet Another Safe C Compiler

A small C compiler for **ARMv8-M** microcontrollers (Cortex-M33, Cortex-M23)
that helps you write safer C.

- **Finds bugs at compile time**: leaks, null dereferences, buffer overflows,
  uninitialized variables and more.
- **Two languages**: regular C, and *yasc*, a C dialect with pointer ownership,
  errors as values, `defer` and modules. yasc uses C headers as they are.
- **Optimizes**: an SSA optimizer and a Thumb-2 code generator with hardware
  floating point.
- **Small enough for the device**: it also runs on the microcontroller itself,
  under YasOS.

It started as a fork of Fabrice Bellard's Tiny C Compiler (TCC).

## Build

You need a Linux host with GCC, GNU make and Python 3.

```bash
./configure
make cross -j$(nproc)
```

The result is the cross compiler, `armv8m-yasc`.

## Use

By default the compiler expects yasc. For regular C, add `-ccompat`:

```bash
./armv8m-yasc -ccompat -Wall -O2 -c main.c -o main.o    # regular C
./armv8m-yasc -O2 -c main.c -o main.o                   # yasc
```

In yasc, a pointer that owns its memory says so, and the compiler checks that
the memory is freed:

```c
#include <stdlib.h>

int main(void)
{
  char *?owned buf = malloc(16);
  if (!buf)
    return 1;
  buf[0] = 'x';
  return 0;
}
```

```
leak.c:9: error: 'buf' leaks: it still owns memory at return
```

`./armv8m-yasc -h` lists the common options, `-hh` the rest.

## Learn more

- [yasc tutorial](examples/yasc/README.md) and
  [cheat sheet](docs/yasc/cheatsheet.md)
- [Compile-time and run-time checks](docs/checks.md), for regular C too
- [Floating point options](docs/guides/float_abi_and_fp_libs.md)
- [Build options, x86_64 and the container](docs/building.md)
- [All documentation](docs/README.md), including how to test and change the
  compiler

## License

GNU Lesser General Public License v2.1, like TinyCC. See [COPYING](COPYING).

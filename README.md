# C++ for Plan 9

Compiles C and C++ on a Mac into programs for 9front on Intel (386) or ARM (arm64), with the standard library.

    ./p9c++ demo.cc                     # makes ./demo, a Plan 9 program
    ./p9c++ -r demo.cc -- hi lola       # makes it, copies it to the VM and runs it there
    ./p9c++ -arm -r demo.cc             # the same for the ARM VM

The VMs are expected at 192.168.64.2 (Intel) and 192.168.64.3 (ARM); set `P9VM` if they move.

`-r` needs these two running in 9front (no password, so only on a private network):

    aux/listen1 -t tcp!*!564 /bin/exportfs -r / >[2]/dev/null &
    aux/listen1 -t tcp!*!1777 /bin/rc >[2]/dev/null &

## Building the libraries

`./build.py 386` and `./build.py arm64` make `sysroot/` from these, each unpacked in `third_party/` under the short name:

| folder | source |
|---|---|
| `musl` | https://musl.libc.org/releases/musl-1.2.6.tar.gz |
| `libcxx`, `libcxxabi`, `libunwind`, `compiler-rt` | `NAME-21.1.8.src.tar.xz` from https://github.com/llvm/llvm-project/releases/tag/llvmorg-21.1.8 |

None of them is modified.

## How it works

- `port/syscall.c` stands in for the Linux kernel: musl makes Linux system calls, this carries them out with Plan 9 ones.
- `port/charconv.cpp` replaces one libc++ file that needs more of LLVM.
- `p9ld.py` links Clang's ELF output into a Plan 9 executable.
- `test/library.cc` prints the same thing on the Mac and on Plan 9.
- `plan9.h`, `runtime.cc`, `hello.cc`: the first, tiny version without the library. Used for files that include `plan9.h`.

## Not there

- Threads (`<thread>`, `<mutex>`, `<future>`), signals, networking, and starting other programs (`system`, `fork`).
- Renaming a file into another directory; Plan 9 can't, so it fails with "cross-device link".
- Local time: everything is UTC.
- Intel processors without SSE2.

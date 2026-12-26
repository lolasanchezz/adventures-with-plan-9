# linux: unmodified Linux programs on Plan 9 (arm64)

    linux /usr/bin/node -p 1+1

`linux` loads an arm64 Linux program and its libraries as they are. Linux programs ask their kernel for things
with the `svc` instruction; as code is loaded, each one is replaced by a jump to a translator that does the job
with Plan 9 system calls.

- `linux.c`: loading, memory, threads, waiting, signals, starting programs
- `files.h`: polling, pipes, background reads and writes
- `net.h`: sockets, on top of `/net`
- `../port/syscall.c`: files, shared with the C++ library
- `linux.rc`: the command itself. Linux files live in `$home/linux` and are overlaid on `/lib`, `/usr` and `/bin`.
- `nextdemo.rc`: serves the Next.js demo

Build with `./p9c++ -arm -O2 -g -o linux/linux linux/linux.c`, and install as `$home/linux/loader`.
`LINUXTRACE=1` shows failed system calls and `LINUXTRACE=2` all of them.

## Kernel

V8 flushes the processor's instruction cache itself, which 9front forbids. In `/sys/src/9/arm64/l.s`, bits 26 (UCI)
and 15 (UCT) move from `SCTLRCLR` to `SCTLRSET`. The original is next to it as `l.s.orig`.

## Not there yet

- Watching files for changes (inotify), which `next dev` relies on
- Symbolic and hard links, which `npm install` uses. Plan 9 has neither.
- Programs that load at a fixed address, unix sockets, writing to files through mmap
- Memory marked off limits is still readable, so WebAssembly has to check its own bounds (`linux.rc` asks Node to)
- Renaming a folder into another folder

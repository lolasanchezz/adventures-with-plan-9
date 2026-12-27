# linux: unmodified Linux programs on Plan 9 (arm64)

    linux /usr/bin/node -p 1+1

`linux` loads an arm64 Linux program and its libraries as they are. Linux programs ask their kernel for things
with the `svc` instruction; as code is loaded, each one is replaced by a jump to a translator that does the job
with Plan 9 system calls.

- `linux.c`: loading, memory, threads, waiting, signals, starting programs
- `files.h`: polling, pipes, background reads and writes
- `net.h`: sockets, on top of `/net`
- `watch.h`: telling programs about changed files (inotify), by comparing folders a few times a second
- `links.h`: symbolic links, kept as specially marked files
- `../port/syscall.c`: files, shared with the C++ library
- `linux.rc`: the command itself. Linux files live in `$home/linux` and are overlaid on `/lib`, `/usr` and `/bin`.
- `nextdemo.rc`, `nextdev.rc`: serve the Next.js demo, built and in development mode
- `claude.rc`: starts Claude Code 2.1.112, the last version that runs on Node
- `console.py`: run on the Mac, to use the VM's serial console as a full terminal
- `certs.js`: gives Linux programs a list of trusted certificates; run once with Node
- `macaccess.rc`, `onlymac.rc`: the network, and file and command access for the host Mac only

Build with `./p9c++ -arm -O2 -g -o linux/linux linux/linux.c`, and install as `$home/linux/loader`.
`LINUXTRACE=1` shows failed system calls and `LINUXTRACE=2` all of them.

## Kernel

V8 flushes the processor's instruction cache itself, which 9front forbids. In `/sys/src/9/arm64/l.s`, bits 26 (UCI)
and 15 (UCT) move from `SCTLRCLR` to `SCTLRSET`. The original is next to it as `l.s.orig`.

## Not there yet

- Hard links are copies, and file locks always succeed
- Symbolic links mean something only to Linux programs; Plan 9's own see a small file
- Folders with more than 4096 entries are only partly watched
- `npm install` hasn't been tried
- Programs that load at a fixed address, unix sockets, writing to files through mmap
- Memory marked off limits is still readable, so WebAssembly has to check its own bounds (`linux.rc` asks Node to)
- Renaming a folder into another folder

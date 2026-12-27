# Kernel changes for 9front (arm64) under UTM on Apple Silicon

- `ramfb.c`: a driver for QEMU's simplest display, so rio works. Goes in `/sys/src/9/arm64`, with `screen.h`
  copied from `../imx8`, and `screen.c` too, using `xspanalloc(size, BY2PG, 0)` instead of `ucalloc(size)`.
  Also needs `extern void ramfbinit(void);` at the end of `fns.h`. The size is 1280x800, or `vgasize=` in the kernel arguments.
- `changes.diff`: the other edits
  - `arm64/l.s`: lets programs manage the instruction cache, which JavaScript engines need
  - `arm64/main.c`, `arm64/qemu`: start the display
  - `port/usbxhci.c`: read a USB register with one plain load; Apple's hypervisor can't emulate memmove's

Build with `mk 'CONF=qemu'` in `/sys/src/9/arm64`. QEMU needs `-device ramfb -device qemu-xhci -device usb-kbd -device usb-tablet`.

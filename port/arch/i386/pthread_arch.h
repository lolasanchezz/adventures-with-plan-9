/* One thread, so the thread pointer is just a variable. */
extern __attribute__((__visibility__("hidden"))) uintptr_t __p9_tp;
static inline uintptr_t __get_tp() { return __p9_tp; }
#define MC_PC gregs[REG_EIP]

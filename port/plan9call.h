// PLAN9(type, name, number, arguments...) declares and defines p9_name, a direct Plan 9 system call.
#ifdef __i386__
// Plan 9 system call: number in AX, arguments on the stack above the return address, INT 64.
#define PLAN9(type, name, num, ...) \
	__asm__(".text\n.local p9_" #name "\np9_" #name ":\n\tmovl $" #num ", %eax\n\tint $64\n\tret\n"); \
	type p9_##name(__VA_ARGS__)
#else
// Number in x0, arguments on the stack above one empty slot. The kernel keeps only x26-x30.
__asm__(".text\n.hidden p9_call\np9_call:\n\tsub sp, sp, #128\n\tstp x0, x1, [sp, #8]\n\tstp x2, x3, [sp, #24]\n\tstp x4, x5, [sp, #40]\n"
	"\tstp x19, x20, [sp, #64]\n\tstp x21, x22, [sp, #80]\n\tstp x23, x24, [sp, #96]\n\tstr x25, [sp, #112]\n\tmov x0, x16\n\tsvc #0\n"
	"\tldp x19, x20, [sp, #64]\n\tldp x21, x22, [sp, #80]\n\tldp x23, x24, [sp, #96]\n\tldr x25, [sp, #112]\n\tadd sp, sp, #128\n\tret\n");
#define PLAN9(type, name, num, ...) \
	__asm__(".text\n.local p9_" #name "\np9_" #name ":\n\tmov x16, #" #num "\n\tb p9_call\n"); \
	type p9_##name(__VA_ARGS__)
#endif

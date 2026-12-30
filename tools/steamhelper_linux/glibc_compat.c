/* glibc_compat.c - lets build/steamhelper_linux_x64 run on old glibc (2.17+: the Steam runtime's era, FEX's root images),
 * though built against a new one: the symbols the new glibc versioned anew are bound to their x86-64 originals
 * (GLIBC_2.2.5, still in every glibc), and the program starts from its own _start (the new crt1.o's calls
 * __libc_start_main@GLIBC_2.34). No constructors are used here (the old __libc_start_main would need init for them). */
__asm__(".symver dlopen,dlopen@GLIBC_2.2.5");
__asm__(".symver dlsym,dlsym@GLIBC_2.2.5");
__asm__(".symver dlerror,dlerror@GLIBC_2.2.5");
__asm__(".symver pthread_create,pthread_create@GLIBC_2.2.5");
__asm__(".symver pthread_detach,pthread_detach@GLIBC_2.2.5");
__asm__(".symver __libc_start_main,__libc_start_main@GLIBC_2.2.5");
__asm__(".text\n.globl _start\n.type _start,@function\n_start:\n"
        "\txor %ebp, %ebp\n\tmov %rdx, %r9\n\tpop %rsi\n\tmov %rsp, %rdx\n\tand $-16, %rsp\n\tpush %rax\n\tpush %rsp\n"
        "\txor %r8d, %r8d\n\txor %ecx, %ecx\n\tlea main(%rip), %rdi\n\tcall *__libc_start_main@GOTPCREL(%rip)\n\thlt\n");

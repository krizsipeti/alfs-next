/*
 * IA32 emulation probe for alfs-next (alfs-ia32-probe).
 *
 * A static 32-bit x86 program without libc that only exits with status 0
 * through the 32-bit system call gate (int $0x80). It runs when the kernel
 * runs 32-bit x86 programs: an x86_64 kernel built with IA32 emulation
 * (CONFIG_IA32_EMULATION) that was not booted with ia32_emulation=0. The
 * chroot steps of a plan for a 32-bit x86 system run the target's 32-bit
 * programs, so `alfs-builder doctor --feature ia32` and the host checks of
 * build and add run it first. It is built together with alfs-builder (no
 * compiler is needed at run time), needs no 32-bit libraries (gcc-multilib),
 * and reads no environment variables.
 */

/// @brief Entry point (the linker's `--entry`): exits with status 0 through `int $0x80`.
void alfs_ia32_probe_start(void);

void alfs_ia32_probe_start(void)
{
    // System call 1 of the i386 table is exit; %ebx holds the status.
    __asm__ volatile("int $0x80" : : "a"(1), "b"(0));
    for (;;)
    {
    }
}

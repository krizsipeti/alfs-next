/*
 * Machine name shim for alfs-next (LD_PRELOAD, 32-bit x86 only).
 *
 * A plan for a 32-bit x86 system is built on an x86_64 host with chroot
 * steps that run under personality(PER_LINUX32), where uname() reports the
 * machine "i686". Configure scripts (config.guess), glibc's choice of its
 * machine directories, Perl, Python, CMake, Meson, and the kernel's Makefile
 * take the machine name from uname(), so the steps of an i586 system would
 * configure everything for the i686. This library intercepts uname() and
 * replaces the machine field with $ALFS_UNAME_MACHINE (such as "i586"):
 * letters, digits, and '_' only, shorter than the field; any other value
 * leaves the field as the kernel reported it. Programs that are linked
 * statically or make the system call themselves still see "i686". It is
 * built together with alfs-builder (no compiler is needed at run time) and
 * bound read-only into the sandbox.
 *
 * The library is loaded into programs linked against the *target* glibc, so
 * it must not require newer glibc symbol versions than necessary.
 */
#define _GNU_SOURCE // NOLINT(bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp)
#include <dlfcn.h>
#include <errno.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <sys/utsname.h>

/// @brief Marks the interposed libc entry point; everything else is hidden.
#define ALFS_EXPORT __attribute__((visibility("default")))

typedef int (*uname_function)(struct utsname *);

/// @brief Lazily resolved address of the real uname().
///
/// Racing threads may both resolve it; dlsym() returns the same address, so
/// the duplicate store is harmless.
static _Atomic(void *) real_uname_symbol;

/// @brief Returns the next definition of uname(), resolving it once.
/// @return Symbol address, or NULL when libc does not provide it.
static void *real_uname(void)
{
    void *symbol = atomic_load_explicit(&real_uname_symbol, memory_order_acquire);
    if (symbol == NULL)
    {
        symbol = dlsym(RTLD_NEXT, "uname");
        atomic_store_explicit(&real_uname_symbol, symbol, memory_order_release);
    }
    return symbol;
}

/// @brief Measures a machine name that fits a utsname field.
/// @param name Candidate machine name.
/// @param capacity Size of the field, terminating NUL included.
/// @return Length of @p name when it is 1 to capacity - 1 letters, digits, or
///         '_', otherwise 0.
static size_t machine_name_length(const char *name, size_t capacity)
{
    size_t length = 0;
    while (name[length] != '\0')
    {
        const char character = name[length];
        const int allowed = (character >= 'a' && character <= 'z') ||
                            (character >= 'A' && character <= 'Z') ||
                            (character >= '0' && character <= '9') || character == '_';
        if (!allowed || length + 1 >= capacity)
        {
            return 0;
        }
        ++length;
    }
    return length;
}

/// @brief Interposed uname(): the kernel's answer with the configured machine name.
/// @param name Destination, as for uname(2).
/// @return What the real uname() returned; errno is that of the real call on
///         failure and unchanged on success.
// NOLINTNEXTLINE(readability-inconsistent-declaration-parameter-name): glibc's names are reserved.
ALFS_EXPORT int uname(struct utsname *name)
{
    const int entry_errno = errno;
    void *symbol = real_uname();
    if (symbol == NULL)
    {
        errno = ENOSYS;
        return -1;
    }
    union
    {
        void *object;
        uname_function function;
    } real = {.object = symbol};
    const int result = real.function(name);
    if (result != 0)
    {
        return result;
    }
    // NOLINTNEXTLINE(concurrency-mt-unsafe): build tools do not change ALFS_UNAME_MACHINE.
    const char *machine = getenv("ALFS_UNAME_MACHINE");
    if (machine != NULL)
    {
        const size_t length = machine_name_length(machine, sizeof(name->machine));
        if (length > 0)
        {
            memcpy(name->machine, machine, length);
            memset(name->machine + length, 0, sizeof(name->machine) - length);
        }
    }
    errno = entry_errno;
    return result;
}

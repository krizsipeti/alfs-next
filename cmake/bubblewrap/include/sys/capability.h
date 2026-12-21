/*
 * Minimal <sys/capability.h> for the bundled Bubblewrap.
 *
 * Bubblewrap only needs the kernel's capability structures and constants,
 * the capget()/capset() system call wrappers, which glibc exports, and
 * cap_from_name(), which cap_from_name.c provides.
 * Providing them here avoids a build dependency on the libcap development
 * package; nothing links against libcap.
 */
#ifndef ALFS_BUNDLED_SYS_CAPABILITY_H
#define ALFS_BUNDLED_SYS_CAPABILITY_H

#include <linux/capability.h>

/* The conventional system-header layout: clang-format's Allman style would
   break `extern "C" {` and indent the declarations it wraps. */
// clang-format off
#ifdef __cplusplus
extern "C" {
#endif

/* A capability number, as in libcap. */
typedef int cap_value_t;

int capget(cap_user_header_t header, cap_user_data_t data);
int capset(cap_user_header_t header, const cap_user_data_t data);

/* Looks up "CAP_SYS_ADMIN", "cap_sys_admin", or a number (cap_from_name.c). */
int cap_from_name(const char *name, cap_value_t *value);

#ifdef __cplusplus
}
#endif
// clang-format on

#endif

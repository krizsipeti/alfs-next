/*
 * cap_from_name() for the bundled Bubblewrap.
 *
 * Bubblewrap's --cap-add/--cap-drop options are the only users of libcap's
 * name lookup. This replacement accepts the same spellings as libcap
 * ("CAP_SYS_ADMIN", "cap_sys_admin", or a number), taking the values from
 * the kernel headers, so no libcap is needed.
 */
#include <ctype.h>
#include <errno.h>
#include <stdlib.h>
#include <strings.h>
#include <sys/capability.h>

static const struct
{
    const char *name;
    int value;
    // NOLINTNEXTLINE(readability-identifier-naming): the C standard uses snake_case, not k.
} alfs_capability_names[] = {
#ifdef CAP_CHOWN
    {"cap_chown", CAP_CHOWN},
#endif
#ifdef CAP_DAC_OVERRIDE
    {"cap_dac_override", CAP_DAC_OVERRIDE},
#endif
#ifdef CAP_DAC_READ_SEARCH
    {"cap_dac_read_search", CAP_DAC_READ_SEARCH},
#endif
#ifdef CAP_FOWNER
    {"cap_fowner", CAP_FOWNER},
#endif
#ifdef CAP_FSETID
    {"cap_fsetid", CAP_FSETID},
#endif
#ifdef CAP_KILL
    {"cap_kill", CAP_KILL},
#endif
#ifdef CAP_SETGID
    {"cap_setgid", CAP_SETGID},
#endif
#ifdef CAP_SETUID
    {"cap_setuid", CAP_SETUID},
#endif
#ifdef CAP_SETPCAP
    {"cap_setpcap", CAP_SETPCAP},
#endif
#ifdef CAP_LINUX_IMMUTABLE
    {"cap_linux_immutable", CAP_LINUX_IMMUTABLE},
#endif
#ifdef CAP_NET_BIND_SERVICE
    {"cap_net_bind_service", CAP_NET_BIND_SERVICE},
#endif
#ifdef CAP_NET_BROADCAST
    {"cap_net_broadcast", CAP_NET_BROADCAST},
#endif
#ifdef CAP_NET_ADMIN
    {"cap_net_admin", CAP_NET_ADMIN},
#endif
#ifdef CAP_NET_RAW
    {"cap_net_raw", CAP_NET_RAW},
#endif
#ifdef CAP_IPC_LOCK
    {"cap_ipc_lock", CAP_IPC_LOCK},
#endif
#ifdef CAP_IPC_OWNER
    {"cap_ipc_owner", CAP_IPC_OWNER},
#endif
#ifdef CAP_SYS_MODULE
    {"cap_sys_module", CAP_SYS_MODULE},
#endif
#ifdef CAP_SYS_RAWIO
    {"cap_sys_rawio", CAP_SYS_RAWIO},
#endif
#ifdef CAP_SYS_CHROOT
    {"cap_sys_chroot", CAP_SYS_CHROOT},
#endif
#ifdef CAP_SYS_PTRACE
    {"cap_sys_ptrace", CAP_SYS_PTRACE},
#endif
#ifdef CAP_SYS_PACCT
    {"cap_sys_pacct", CAP_SYS_PACCT},
#endif
#ifdef CAP_SYS_ADMIN
    {"cap_sys_admin", CAP_SYS_ADMIN},
#endif
#ifdef CAP_SYS_BOOT
    {"cap_sys_boot", CAP_SYS_BOOT},
#endif
#ifdef CAP_SYS_NICE
    {"cap_sys_nice", CAP_SYS_NICE},
#endif
#ifdef CAP_SYS_RESOURCE
    {"cap_sys_resource", CAP_SYS_RESOURCE},
#endif
#ifdef CAP_SYS_TIME
    {"cap_sys_time", CAP_SYS_TIME},
#endif
#ifdef CAP_SYS_TTY_CONFIG
    {"cap_sys_tty_config", CAP_SYS_TTY_CONFIG},
#endif
#ifdef CAP_MKNOD
    {"cap_mknod", CAP_MKNOD},
#endif
#ifdef CAP_LEASE
    {"cap_lease", CAP_LEASE},
#endif
#ifdef CAP_AUDIT_WRITE
    {"cap_audit_write", CAP_AUDIT_WRITE},
#endif
#ifdef CAP_AUDIT_CONTROL
    {"cap_audit_control", CAP_AUDIT_CONTROL},
#endif
#ifdef CAP_SETFCAP
    {"cap_setfcap", CAP_SETFCAP},
#endif
#ifdef CAP_MAC_OVERRIDE
    {"cap_mac_override", CAP_MAC_OVERRIDE},
#endif
#ifdef CAP_MAC_ADMIN
    {"cap_mac_admin", CAP_MAC_ADMIN},
#endif
#ifdef CAP_SYSLOG
    {"cap_syslog", CAP_SYSLOG},
#endif
#ifdef CAP_WAKE_ALARM
    {"cap_wake_alarm", CAP_WAKE_ALARM},
#endif
#ifdef CAP_BLOCK_SUSPEND
    {"cap_block_suspend", CAP_BLOCK_SUSPEND},
#endif
#ifdef CAP_AUDIT_READ
    {"cap_audit_read", CAP_AUDIT_READ},
#endif
#ifdef CAP_PERFMON
    {"cap_perfmon", CAP_PERFMON},
#endif
#ifdef CAP_BPF
    {"cap_bpf", CAP_BPF},
#endif
#ifdef CAP_CHECKPOINT_RESTORE
    {"cap_checkpoint_restore", CAP_CHECKPOINT_RESTORE},
#endif
};

int cap_from_name(const char *name, cap_value_t *value)
{
    char *end = NULL;

    if (name == NULL || value == NULL || *name == '\0')
    {
        errno = EINVAL;
        return -1;
    }
    if (isdigit((unsigned char)*name))
    {
        errno = 0;
        const unsigned long number = strtoul(name, &end, 0);
        if (errno != 0 || *end != '\0' || number > CAP_LAST_CAP)
        {
            errno = EINVAL;
            return -1;
        }
        *value = (cap_value_t)number;
        return 0;
    }
    for (size_t index = 0; index < sizeof(alfs_capability_names) / sizeof(alfs_capability_names[0]);
         ++index)
    {
        if (strcasecmp(name, alfs_capability_names[index].name) == 0)
        {
            *value = alfs_capability_names[index].value;
            return 0;
        }
    }
    errno = EINVAL;
    return -1;
}

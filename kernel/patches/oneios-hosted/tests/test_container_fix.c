/*
 * Host test of hosted 0129 (kernel/tests/host.sh extracts functions directly from
 * 0129-container-map-and-dataprotect.patch into extract.c).
 * Uses fork() per scenario because the kernel helpers cache boot-arg state in
 * function-local statics just like native_dataprotect_emulated().
 */
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#define XNU_HOSTED 1
#define MNT_RDONLY 0x00000001u
#define MNT_ROOTFS 0x00004000u
#define MNT_CPROTECT 0x00000080u
#define MNTK_SYSTEMDATA 0x08000000u
#define os_atomic_inc_orig(p, memorder) __atomic_fetch_add((p), 1, __ATOMIC_RELAXED)

struct vfsstatfs {
	char f_fstypename[16];
};

struct mount {
	uint32_t mnt_flag;
	uint32_t mnt_kern_flag;
	struct vfsstatfs mnt_vfsstat;
};
typedef struct mount *mount_t;

struct proc {
	int pid;
	const char *name;
};
typedef struct proc *proc_t;

static uint32_t g_boot_container_fix = 0;
static uint32_t g_boot_dataprotect = 1;
static int g_has_dataprotect_arg = 0;
static uint32_t g_boot_mac_enotsup = 1;
static int g_has_mac_enotsup_arg = 0;
static int g_print_count = 0;
static char g_last_log[256];

static uint32_t
vfs_flags(mount_t mp)
{
	return mp->mnt_flag;
}

static struct vfsstatfs *
vfs_statfs(mount_t mp)
{
	return &mp->mnt_vfsstat;
}

static const char *
proc_best_name(proc_t p)
{
	return p->name;
}

static int
proc_getpid(proc_t p)
{
	return p->pid;
}

static int
PE_parse_boot_argn(const char *arg_string, void *arg_ptr, int max_len)
{
	uint32_t *out = (uint32_t *)arg_ptr;
	if (max_len < (int)sizeof(uint32_t)) {
		return 0;
	}
	if (strcmp(arg_string, "oneios-container-fix") == 0) {
		*out = g_boot_container_fix;
		return g_boot_container_fix != 0 ? 1 : 0;
	}
	if (strcmp(arg_string, "owner-dataprotect") == 0) {
		if (!g_has_dataprotect_arg) {
			return 0;
		}
		*out = g_boot_dataprotect;
		return 1;
	}
	if (strcmp(arg_string, "oneios-mac-enotsup") == 0) {
		if (!g_has_mac_enotsup_arg) {
			return 0;
		}
		*out = g_boot_mac_enotsup;
		return 1;
	}
	return 0;
}

#define printf(...) test_printf(__VA_ARGS__)
static int
test_printf(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(g_last_log, sizeof(g_last_log), fmt, ap);
	va_end(ap);
	g_print_count++;
	return n;
}

#include "extract.c"
#undef printf

static int failures;
#define CHECK(cond) do { if (!(cond)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

static int
run_child(void (*fn)(void))
{
	pid_t pid = fork();
	if (pid < 0) {
		perror("fork");
		return 1;
	}
	if (pid == 0) {
		fn();
		_exit(failures != 0);
	}
	int status = 0;
	if (waitpid(pid, &status, 0) < 0 || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
		return 1;
	}
	return 0;
}

static void
case_default_off(void)
{
	struct mount apfs_data = { 0, MNTK_SYSTEMDATA, { "apfs" } };
	CHECK(oneios_container_fix_enabled() == 0);
	CHECK(oneios_cp_emul_visflags(&apfs_data) == 0);
	CHECK(apfs_data.mnt_flag == 0);
}

static void
case_fix_enabled_visflags(void)
{
	g_boot_container_fix = 1;
	struct mount apfs_sysdata = { 0, MNTK_SYSTEMDATA, { "apfs" } };
	struct mount apfs_rw = { 0, 0, { "apfs" } };
	struct mount apfs_ro = { MNT_RDONLY, MNTK_SYSTEMDATA, { "apfs" } };
	struct mount apfs_rootfs = { MNT_ROOTFS, 0, { "apfs" } };
	struct mount apfs_cprotect = { MNT_CPROTECT, MNTK_SYSTEMDATA, { "apfs" } };
	struct mount bindfs_rw = { 0, 0, { "bindfs" } };

	CHECK(oneios_container_fix_enabled() == 1);
	CHECK(oneios_cp_emul_visflags(NULL) == 0);
	CHECK(oneios_cp_emul_visflags(&apfs_sysdata) == MNT_CPROTECT);
	CHECK(apfs_sysdata.mnt_flag == 0); /* mp->mnt_flag stays clear so 0127 & apfs.kext stay unaffected */
	CHECK(oneios_cp_emul_visflags(&apfs_rw) == MNT_CPROTECT);
	CHECK(apfs_rw.mnt_flag == 0);
	CHECK(oneios_cp_emul_visflags(&apfs_ro) == 0);
	CHECK(oneios_cp_emul_visflags(&apfs_rootfs) == 0);
	CHECK(oneios_cp_emul_visflags(&apfs_cprotect) == 0);
	CHECK(oneios_cp_emul_visflags(&bindfs_rw) == 0);
}

static void
case_dataprotect_zero_suppresses_visflags(void)
{
	g_boot_container_fix = 1;
	g_has_dataprotect_arg = 1;
	g_boot_dataprotect = 0;
	struct mount apfs_sysdata = { 0, MNTK_SYSTEMDATA, { "apfs" } };
	CHECK(oneios_container_fix_enabled() == 1);
	CHECK(oneios_cp_emul_visflags(&apfs_sysdata) == 0);
}

static void
case_mac_enotsup_cap_and_null_guards(void)
{
	struct proc cm = { 105, "containermanagerd_system" };
	oneios_log_mac_syscall_enotsup(&cm, "Sandbox", 0, "policy", 0);
	oneios_log_mac_syscall_enotsup(&cm, "Sandbox", 2, "check", EPERM);
	CHECK(g_print_count == 0);

	oneios_log_mac_syscall_enotsup(NULL, NULL, 99, NULL, ENOTSUP);
	CHECK(g_print_count == 1);
	CHECK(strstr(g_last_log, "oneios-mac-syscall: ?[-1] __mac_syscall(\"?\", 99) -> ENOTSUP (?)") != NULL);

	oneios_log_mac_syscall_enotsup(&cm, "Sandbox", 6, "policy", ENOTSUP);
	CHECK(g_print_count == 2);
	CHECK(strstr(g_last_log, "containermanagerd_system[105] __mac_syscall(\"Sandbox\", 6) -> ENOTSUP (policy)") != NULL);

	for (int i = 0; i < 40; i++) {
		oneios_log_mac_syscall_enotsup(&cm, "Sandbox", i, "policy", ENOTSUP);
	}
	CHECK(g_print_count == 32);
}

static void
case_mac_enotsup_opt_out(void)
{
	struct proc cm = { 105, "containermanagerd_system" };
	g_has_mac_enotsup_arg = 1;
	g_boot_mac_enotsup = 0;
	oneios_log_mac_syscall_enotsup(&cm, "Sandbox", 6, "policy", ENOTSUP);
	CHECK(g_print_count == 0);
}

int
main(void)
{
	int bad = 0;
	bad += run_child(case_default_off);
	bad += run_child(case_fix_enabled_visflags);
	bad += run_child(case_dataprotect_zero_suppresses_visflags);
	bad += run_child(case_mac_enotsup_cap_and_null_guards);
	bad += run_child(case_mac_enotsup_opt_out);
	if (bad == 0) {
		printf("0129: container fix + CPROTECT visflags + mac ENOTSUP diag: 5 cases\n");
	}
	return bad != 0;
}

/*
 *
 *   Authors:
 *    Robson Pereira		<robsonapwork@gmail.com>
 *
 *   This software is Copyright 2026 by the above mentioned author(s),
 *   All Rights Reserved.
 *
 *   The license which is distributed with this software in the file COPYRIGHT
 *   applies to this software. If your distribution is missing this file, you
 *   may request it from https://github.com/radvd-project/radvd/issues
 *
 */

/*
 * Optional Landlock sandbox (--sandbox).
 *
 * Once radvd has opened its sockets, pid file and log file, neither process
 * needs much of the file system any more:
 *
 *  - the unprivileged main process, which parses packets from the network,
 *    only reads a few /proc/sys/net/ipv6 knobs and the time zone, and
 *    removes the pid file when it exits;
 *  - the privileged privsep helper only writes the four
 *    /proc/sys/net/ipv6/{conf,neigh}/<iface>/ knobs it is asked to set, and
 *    opens the config file (and nothing else) for the main process on SIGHUP.
 *
 * Everything else (other reads, writes, exec, TCP bind/connect, and on newer
 * kernels signals and abstract unix sockets outside the process) is denied,
 * even when radvd runs as root. On kernels without Landlock radvd logs a
 * warning and carries on unsandboxed.
 *
 * The constants and structures are defined here so that the build does not
 * depend on the version of <linux/landlock.h> on the build host.
 */

#include "config.h"
#include "includes.h"
#include "radvd.h"

#include <libgen.h>
#include <stddef.h>
#include <sys/prctl.h>
#include <sys/syscall.h>

#ifndef __NR_landlock_create_ruleset
#define __NR_landlock_create_ruleset 444
#endif
#ifndef __NR_landlock_add_rule
#define __NR_landlock_add_rule 445
#endif
#ifndef __NR_landlock_restrict_self
#define __NR_landlock_restrict_self 446
#endif

#define LL_CREATE_RULESET_VERSION (1U << 0)
#define LL_RULE_PATH_BENEATH 1

#define LL_FS_EXECUTE (1ULL << 0)
#define LL_FS_WRITE_FILE (1ULL << 1)
#define LL_FS_READ_FILE (1ULL << 2)
#define LL_FS_READ_DIR (1ULL << 3)
#define LL_FS_REMOVE_DIR (1ULL << 4)
#define LL_FS_REMOVE_FILE (1ULL << 5)
#define LL_FS_MAKE_CHAR (1ULL << 6)
#define LL_FS_MAKE_DIR (1ULL << 7)
#define LL_FS_MAKE_REG (1ULL << 8)
#define LL_FS_MAKE_SOCK (1ULL << 9)
#define LL_FS_MAKE_FIFO (1ULL << 10)
#define LL_FS_MAKE_BLOCK (1ULL << 11)
#define LL_FS_MAKE_SYM (1ULL << 12)
#define LL_FS_REFER (1ULL << 13)     /* ABI 2 */
#define LL_FS_TRUNCATE (1ULL << 14)  /* ABI 3 */
#define LL_FS_IOCTL_DEV (1ULL << 15) /* ABI 5 */

#define LL_NET_BIND_TCP (1ULL << 0)    /* ABI 4 */
#define LL_NET_CONNECT_TCP (1ULL << 1) /* ABI 4 */

#define LL_SCOPE_ABSTRACT_UNIX_SOCKET (1ULL << 0) /* ABI 6 */
#define LL_SCOPE_SIGNAL (1ULL << 1)		  /* ABI 6 */

struct ll_ruleset_attr {
	uint64_t handled_access_fs;
	uint64_t handled_access_net;
	uint64_t scoped;
};

struct ll_path_beneath_attr {
	uint64_t allowed_access;
	int32_t parent_fd;
} __attribute__((packed));

#define LL_FS_READ (LL_FS_READ_FILE | LL_FS_READ_DIR)

static int ll_abi(void)
{
	long abi = syscall(__NR_landlock_create_ruleset, NULL, 0, LL_CREATE_RULESET_VERSION);
	return abi < 0 ? 0 : (int)abi;
}

/* Allow `access` beneath `path`. A missing path is not an error: the
 * process simply won't be able to reach it.
 *
 * The O_PATH descriptor is deliberately kept open. Landlock rules are tied
 * to inodes, and procfs (/proc/sys) makes a new inode when a dropped
 * dentry is looked up again, which would silently disable the rule. An
 * open descriptor keeps the dentry, and so the inode, in place. */
static int ll_allow(int ruleset_fd, uint64_t handled, char const *path, uint64_t access)
{
	struct ll_path_beneath_attr pb;
	struct stat st;

	int fd = open(path, O_PATH | O_CLOEXEC);
	if (fd < 0) {
		dlog(LOG_DEBUG, 3, "sandbox: skipping %s: %s", path, strerror(errno));
		return 0;
	}

	/* Directory-only rights can't be granted on a file. */
	if (fstat(fd, &st) == 0 && !S_ISDIR(st.st_mode))
		access &= LL_FS_EXECUTE | LL_FS_WRITE_FILE | LL_FS_READ_FILE | LL_FS_TRUNCATE | LL_FS_IOCTL_DEV;

	memset(&pb, 0, sizeof(pb));
	pb.parent_fd = fd;
	pb.allowed_access = access & handled;
	if (syscall(__NR_landlock_add_rule, ruleset_fd, LL_RULE_PATH_BENEATH, &pb, 0) < 0) {
		flog(LOG_ERR, "sandbox: can't add rule for %s: %s", path, strerror(errno));
		close(fd);
		return -1;
	}
	dlog(LOG_DEBUG, 3, "sandbox: allowed %s (0x%llx)", path, (unsigned long long)pb.allowed_access);
	return 0;
}

/* Directory holding `path`, or "." if it has none. Caller frees. */
static char *parent_dir(char const *path)
{
	char *copy = strdup(path);
	if (!copy)
		return NULL;
	char *dir = strdup(dirname(copy));
	free(copy);
	return dir;
}

struct ll_rule {
	char const *path;
	uint64_t access;
};

static int ll_apply(char const *who, struct ll_rule const *rules, size_t nrules)
{
	int abi = ll_abi();
	if (abi < 1) {
		flog(LOG_WARNING, "sandbox: Landlock is not available on this kernel, %s runs unsandboxed", who);
		return 0;
	}

	struct ll_ruleset_attr attr;
	memset(&attr, 0, sizeof(attr));
	attr.handled_access_fs = LL_FS_EXECUTE | LL_FS_WRITE_FILE | LL_FS_READ_FILE | LL_FS_READ_DIR | LL_FS_REMOVE_DIR |
				 LL_FS_REMOVE_FILE | LL_FS_MAKE_CHAR | LL_FS_MAKE_DIR | LL_FS_MAKE_REG | LL_FS_MAKE_SOCK |
				 LL_FS_MAKE_FIFO | LL_FS_MAKE_BLOCK | LL_FS_MAKE_SYM;
	size_t attr_size = sizeof(attr.handled_access_fs);
	if (abi >= 2)
		attr.handled_access_fs |= LL_FS_REFER;
	if (abi >= 3)
		attr.handled_access_fs |= LL_FS_TRUNCATE;
	if (abi >= 4) {
		/* radvd only uses raw ICMPv6 and netlink sockets: no TCP at all. */
		attr.handled_access_net = LL_NET_BIND_TCP | LL_NET_CONNECT_TCP;
		attr_size = offsetof(struct ll_ruleset_attr, scoped);
	}
	if (abi >= 5)
		attr.handled_access_fs |= LL_FS_IOCTL_DEV;
	if (abi >= 6) {
		attr.scoped = LL_SCOPE_ABSTRACT_UNIX_SOCKET | LL_SCOPE_SIGNAL;
		attr_size = sizeof(attr);
	}

	int ruleset_fd = syscall(__NR_landlock_create_ruleset, &attr, attr_size, 0);
	if (ruleset_fd < 0) {
		flog(LOG_ERR, "sandbox: landlock_create_ruleset: %s", strerror(errno));
		return -1;
	}

	for (size_t i = 0; i < nrules; i++) {
		if (rules[i].path && ll_allow(ruleset_fd, attr.handled_access_fs, rules[i].path, rules[i].access) < 0) {
			close(ruleset_fd);
			return -1;
		}
	}

	if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) < 0) {
		flog(LOG_ERR, "sandbox: PR_SET_NO_NEW_PRIVS: %s", strerror(errno));
		close(ruleset_fd);
		return -1;
	}
	if (syscall(__NR_landlock_restrict_self, ruleset_fd, 0) < 0) {
		flog(LOG_ERR, "sandbox: landlock_restrict_self: %s", strerror(errno));
		close(ruleset_fd);
		return -1;
	}
	close(ruleset_fd);
	flog(LOG_INFO, "sandbox: %s restricted with Landlock (ABI %d)", who, abi);
	return 0;
}

/*
 * Main (unprivileged, network-facing) process. Called after the sockets,
 * log and pid file are set up, and after dropping root if -u was given.
 * It gets no access to the config file at all: on SIGHUP the privsep
 * helper opens it and passes the descriptor over (privsep_open_config()).
 * It can't remove the pid file either; the helper does that on exit.
 */
int sandbox_main(void)
{
	struct ll_rule rules[] = {
	    /* forwarding, mtu, ... are read from here */
	    {"/proc/sys/net/ipv6", LL_FS_READ},
	    /* log timestamps */
	    {"/etc/localtime", LL_FS_READ_FILE},
	    {"/usr/share/zoneinfo", LL_FS_READ},
	    {"/dev/null", LL_FS_READ_FILE | LL_FS_WRITE_FILE},
	};

	return ll_apply("radvd", rules, sizeof(rules) / sizeof(rules[0]));
}

/*
 * Privileged privsep helper. It writes the per-interface knobs, opens the
 * config file for the main process on reload, and removes the pid file
 * when the main process is gone. The read rule is on the config file's
 * directory, not the file, so that a config replaced by a rename (editors,
 * config management) can still be opened. Both paths are absolute
 * (checked in main()).
 */
int sandbox_privsep(char const *conf_path, char const *pid_path)
{
	int rc = -1;
	char *conf_dir = parent_dir(conf_path);
	/* If the config is a symlink, open() ends up in the target's directory. */
	char *real_conf = realpath(conf_path, NULL);
	char *real_dir = real_conf ? parent_dir(real_conf) : NULL;
	char *pid_dir = parent_dir(pid_path);

	/* A rule on "/" would cover the whole file system. */
	char const *dirs[] = {conf_dir, real_dir, pid_dir};
	for (size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
		if (dirs[i] && !strcmp(dirs[i], "/")) {
			flog(LOG_ERR, "sandbox: the config and pid files can't be directly in /");
			goto out;
		}
	}

	struct ll_rule rules[] = {
	    {"/proc/sys/net/ipv6/conf", LL_FS_WRITE_FILE},
	    {"/proc/sys/net/ipv6/neigh", LL_FS_WRITE_FILE},
	    {conf_dir, LL_FS_READ_FILE},
	    {real_dir, LL_FS_READ_FILE},
	    {pid_dir, LL_FS_READ_FILE | LL_FS_REMOVE_FILE},
	    {"/etc/localtime", LL_FS_READ_FILE},
	    {"/usr/share/zoneinfo", LL_FS_READ},
	    {"/dev/null", LL_FS_READ_FILE | LL_FS_WRITE_FILE},
	};

	rc = ll_apply("privsep helper", rules, sizeof(rules) / sizeof(rules[0]));
out:
	free(conf_dir);
	free(real_conf);
	free(real_dir);
	free(pid_dir);
	return rc;
}

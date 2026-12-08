// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * upcie env: report what a user-space driver on uPCIe depends on
 * ===============================================================
 *
 * upcie env reads sysfs, procfs, /dev, and modules.dep and modules.builtin in
 * /lib/modules/<release>. upcie env writes nothing and needs no privileges.
 * upcie env prints YAML, with a 'hint' for each missing item that says how to
 * provide the item. A value that cannot be read is printed as null, with three
 * exceptions: the type of an IOMMU group is printed as 'unknown', the kernel
 * release as '' when uname() fails, and upcie env prints no version for a
 * module when /sys/module/<name>/version is missing.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <glob.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <unistd.h>

#include "upcie_cli.h"

static void
env_usage(void)
{
	printf("Usage: upcie env\n");
	printf("\n");
	printf("Print, as YAML, what a user-space driver on uPCIe depends on: the IOMMU and "
	       "its\n");
	printf("groups, iommufd and vfio, the kernel modules uPCIe uses, udmabuf, hugepages "
	       "and\n");
	printf("hugetlbfs mounts, and the memlock limit. For each missing item, upcie env\n");
	printf("prints a 'hint'. upcie env changes nothing and needs no privileges; the exit\n");
	printf("status is 0 whether or not items are missing, and 2 on a usage error.\n");
}

/**
 * Read the first line of 'path' into 'buf', without its newline
 *
 * @return 0 on success, -1 when the file cannot be read
 */
static int
env_read(const char *path, char *buf, size_t buf_len)
{
	FILE *fp = fopen(path, "re");
	int err = -1;

	if (!fp) {
		return -1;
	}
	if (fgets(buf, (int)buf_len, fp)) {
		buf[strcspn(buf, "\n")] = '\0';
		err = 0;
	}
	fclose(fp);

	return err;
}

static void
env_hint(const char *indent, const char *hint)
{
	printf("%shint: ", indent);
	upcie_cli_yaml_str(stdout, hint);
	printf("\n");
}

static void
env_dev(const char *key, const char *path, const char *hint)
{
	int err = access(path, F_OK) ? errno : 0;

	printf("  %s:\n", key);
	printf("    path: ");
	upcie_cli_yaml_str(stdout, path);
	if (err && (err != ENOENT)) {
		printf("\n    present: null\n");
		return;
	}
	printf("\n    present: %s\n", err ? "false" : "true");
	if (err) {
		env_hint("    ", hint);
	}
}

/**
 * Checks whether the file 'path' has a line containing '/<file>.ko' before the
 * line's first ':'
 *
 * @return 1 when the file has such a line, 0 when it has none, -1 when the file
 *         cannot be read
 */
static int
env_modlist_has(const char *path, const char *file)
{
	char line[1024], needle[128];
	FILE *fp = fopen(path, "re");
	int found = 0;

	if (!fp) {
		return -1;
	}
	snprintf(needle, sizeof(needle), "/%s.ko", file);
	while (!found && fgets(line, sizeof(line), fp)) {
		char *colon = strchr(line, ':');

		if (colon) {
			*colon = '\0';
		}
		found = strstr(line, needle) != NULL;
	}
	fclose(fp);

	return found;
}

/**
 * Report a kernel module by its name in /sys/module, and by its file name in modules.dep
 */
static void
env_module(const char *name, const char *file, const char *release, const char *hint)
{
	char path[512], version[128];
	int dep, builtin, err;

	snprintf(path, sizeof(path), "/sys/module/%s", name);
	err = access(path, F_OK) ? errno : 0;
	snprintf(path, sizeof(path), "/lib/modules/%s/modules.dep", release);
	dep = env_modlist_has(path, file);
	snprintf(path, sizeof(path), "/lib/modules/%s/modules.builtin", release);
	builtin = env_modlist_has(path, file);

	printf("    %s:\n", name);
	if (builtin == 1) {
		printf("      available: builtin\n");
	} else if (dep == 1) {
		printf("      available: true\n");
	} else {
		printf("      available: %s\n", ((dep < 0) || (builtin < 0)) ? "null" : "false");
	}
	if (err && (err != ENOENT)) {
		printf("      loaded: null\n");
		return;
	}
	printf("      loaded: %s\n", err ? "false" : "true");
	snprintf(path, sizeof(path), "/sys/module/%s/version", name);
	if (!env_read(path, version, sizeof(version))) {
		printf("      version: ");
		upcie_cli_yaml_str(stdout, version);
		printf("\n");
	}
	if (err && (builtin != 1)) {
		env_hint("      ", hint);
	}
}

static void
env_iommu(void)
{
	char types[8][32] = {{0}}, cmdline[4096] = "", path[512], type[32];
	int counts[8] = {0}, ntypes = 0, ngroups = 0;
	struct dirent *ent;
	bool unreadable;
	DIR *dir;

	dir = opendir("/sys/kernel/iommu_groups");
	unreadable = !dir && (errno != ENOENT);
	while (dir && (ent = readdir(dir))) {
		int t = 0;

		if (ent->d_name[0] == '.') {
			continue;
		}
		ngroups += 1;
		snprintf(path, sizeof(path), "/sys/kernel/iommu_groups/%s/type", ent->d_name);
		if (env_read(path, type, sizeof(type))) {
			snprintf(type, sizeof(type), "unknown");
		}
		while ((t < ntypes) && strcmp(types[t], type)) {
			++t;
		}
		if ((t == ntypes) && (ntypes < 8)) {
			snprintf(types[ntypes++], sizeof(types[0]), "%s", type);
		}
		if (t < ntypes) {
			counts[t] += 1;
		}
	}
	if (dir) {
		closedir(dir);
	}

	printf("  iommu:\n");
	if (unreadable) {
		printf("    groups: null\n");
	} else {
		printf("    groups: %d\n", ngroups);
	}
	printf("    types:");
	if (!ntypes) {
		printf(unreadable ? " null" : " {}");
	}
	printf("\n");
	for (int t = 0; t < ntypes; ++t) {
		printf("      ");
		upcie_cli_yaml_str(stdout, types[t]);
		printf(": %d\n", counts[t]);
	}
	printf("    cmdline:");
	if (env_read("/proc/cmdline", cmdline, sizeof(cmdline))) {
		printf(" null\n");
	} else {
		int n = 0;

		for (char *save, *tok = strtok_r(cmdline, " ", &save); tok;
		     tok = strtok_r(NULL, " ", &save)) {
			if (strncmp(tok, "iommu", 5) && strncmp(tok, "intel_iommu", 11) &&
			    strncmp(tok, "amd_iommu", 9)) {
				continue;
			}
			printf("\n      - ");
			upcie_cli_yaml_str(stdout, tok);
			n += 1;
		}
		printf("%s\n", n ? "" : " []");
	}
	if (!ngroups && !unreadable) {
		env_hint("    ",
			 "no IOMMU groups: enable the IOMMU in the firmware and with "
			 "intel_iommu=on or amd_iommu=on; without an IOMMU, a device can be used "
			 "only through uio_pci_generic or through vfio in no-IOMMU mode");
	}
}

static void
env_noiommu(void)
{
	char val[8];

	printf("  vfio_noiommu: ");
	if (env_read("/sys/module/vfio/parameters/enable_unsafe_noiommu_mode", val, sizeof(val))) {
		printf("null\n");
	} else {
		printf("%s\n", (val[0] == 'Y') ? "true" : "false");
	}
}

static int g_env_glob_err;

/**
 * Called by glob() for a directory that glob() cannot read; returns 0, so that
 * glob() continues
 */
static int
env_glob_err(const char *path, int err)
{
	(void)path;
	if ((err != ENOENT) && (err != ENOTDIR)) {
		g_env_glob_err = err;
	}

	return 0;
}

static void
env_hugepages(void)
{
	glob_t gl = {0};
	int reserved = 0, unreadable = 0;

	printf("  hugepages:\n");
	printf("    pools:");
	if (glob("/sys/devices/system/node/node*/hugepages/hugepages-*kB", 0, env_glob_err, &gl) ||
	    !gl.gl_pathc) {
		globfree(&gl);
		if (glob("/sys/kernel/mm/hugepages/hugepages-*kB", 0, env_glob_err, &gl)) {
			gl.gl_pathc = 0;
		}
	}
	if (!gl.gl_pathc) {
		printf(g_env_glob_err ? " null" : " []");
	}
	printf("\n");
	for (size_t i = 0; i < gl.gl_pathc; ++i) {
		const char *size = strstr(gl.gl_pathv[i], "hugepages-");
		const char *node = strstr(gl.gl_pathv[i], "/node/node");
		char path[512], total[32], free_[32];

		snprintf(path, sizeof(path), "%s/nr_hugepages", gl.gl_pathv[i]);
		if (env_read(path, total, sizeof(total))) {
			snprintf(total, sizeof(total), "null");
			unreadable += 1;
		}
		snprintf(path, sizeof(path), "%s/free_hugepages", gl.gl_pathv[i]);
		if (env_read(path, free_, sizeof(free_))) {
			snprintf(free_, sizeof(free_), "null");
		}
		reserved += atoi(total) > 0;
		printf("      - {size_kib: %ld, node: ", strtol(size + 10, NULL, 10));
		if (node) {
			printf("%ld", strtol(node + 10, NULL, 10));
		} else {
			printf("null");
		}
		printf(", total: %s, free: %s}\n", total, free_);
	}
	if (gl.gl_pathc && !reserved && !unreadable && !g_env_glob_err) {
		env_hint("    ", "no hugepages are reserved: write a count to "
				 "/sys/kernel/mm/hugepages/hugepages-2048kB/nr_hugepages");
	}
	globfree(&gl);
}

/**
 * Decodes in place the "\ooo" escapes that the kernel writes in a path of
 * /proc/self/mounts for a space, a tab, a newline and a backslash
 */
static void
env_mnt_decode(char *s)
{
	char *dst = s;

	while (*s) {
		if (s[0] == '\\' && s[1] >= '0' && s[1] <= '3' && s[2] >= '0' && s[2] <= '7' &&
		    s[3] >= '0' && s[3] <= '7') {
			*dst++ = (char)((s[1] - '0') << 6 | (s[2] - '0') << 3 | (s[3] - '0'));
			s += 4;
			continue;
		}
		*dst++ = *s++;
	}
	*dst = '\0';
}

/**
 * Reads the next hugetlbfs mount from 'fp', which has the format of
 * /proc/self/mounts
 *
 * env_next_hugetlbfs() does not use getmntent_r(), since the one of musl
 * returns NULL for a line longer than its buffer, as at the end of the file.
 *
 * @param line The buffer of getline(); the caller frees it
 * @param cap The size of the buffer
 * @param dir Set to the path of the mount, in 'line'
 * @param opts Set to the options of the mount, in 'line'
 *
 * @return true for a mount, and false at the end of the file
 */
static bool
env_next_hugetlbfs(FILE *fp, char **line, size_t *cap, char **dir, char **opts)
{
	while (getline(line, cap, fp) != -1) {
		char *rest = *line;
		char *type;

		strsep(&rest, " ");
		*dir = strsep(&rest, " ");
		type = strsep(&rest, " ");
		*opts = strsep(&rest, " ");
		if (*opts && !strcmp(type, "hugetlbfs")) {
			env_mnt_decode(*dir);
			return true;
		}
	}

	return false;
}

static void
env_hugetlbfs(void)
{
	FILE *fp = fopen("/proc/self/mounts", "re");
	char *line = NULL, *dir, *opts;
	size_t cap = 0;
	int n = 0;

	printf("  hugetlbfs:\n");
	printf("    mounts:");
	if (!fp) {
		printf(" null\n");
		return;
	}
	while (env_next_hugetlbfs(fp, &line, &cap, &dir, &opts)) {
		const char *size = strstr(opts, "pagesize=");

		printf("\n      - {path: ");
		upcie_cli_yaml_str(stdout, dir);
		printf(", pagesize: ");
		if (size) {
			char ps[32];

			snprintf(ps, sizeof(ps), "%.*s", (int)strcspn(size + 9, ","), size + 9);
			upcie_cli_yaml_str(stdout, ps);
		} else {
			printf("null");
		}
		printf("}");
		n += 1;
	}
	free(line);
	fclose(fp);
	printf("%s\n", n ? "" : " []");
	if (!n) {
		env_hint("    ",
			 "no hugetlbfs is mounted: mount -t hugetlbfs nodev /dev/hugepages");
	}
}

static void
env_rlim(const char *key, rlim_t val)
{
	printf("    %s: ", key);
	if (val == RLIM_INFINITY) {
		printf("unlimited\n");
	} else {
		printf("%llu\n", (unsigned long long)val);
	}
}

static void
env_memlock(void)
{
	struct rlimit rl;

	printf("  memlock:\n");
	if (getrlimit(RLIMIT_MEMLOCK, &rl)) {
		printf("    soft: null\n    hard: null\n");
		return;
	}
	env_rlim("soft", rl.rlim_cur);
	env_rlim("hard", rl.rlim_max);
	if ((rl.rlim_cur != RLIM_INFINITY) && geteuid()) {
		env_hint("    ", "a process without CAP_IPC_LOCK pins at most 'soft' bytes; raise "
				 "memlock in /etc/security/limits.conf");
	}
}

int
upcie_env(int argc, char **argv)
{
	struct utsname uts;
	const char *release;

	for (int i = 0; i < argc; ++i) {
		if (!strcmp(argv[i], "--help") || !strcmp(argv[i], "-h")) {
			env_usage();
			return 0;
		}
		fprintf(stderr, "upcie env: unexpected argument '%s'; see 'upcie env --help'\n",
			argv[i]);
		return 2;
	}

	release = uname(&uts) ? "" : uts.release;

	printf("upcie_env:\n");
	printf("  kernel: ");
	upcie_cli_yaml_str(stdout, release);
	printf("\n");
	printf("  uid: %u\n", (unsigned)getuid());
	env_iommu();
	env_dev("iommufd", "/dev/iommu",
		"load iommufd: modprobe iommufd; on a kernel built without CONFIG_IOMMUFD, "
		"uPCIe uses a vfio type1 container");
	env_dev("vfio", "/dev/vfio/vfio", "load vfio-pci: modprobe vfio-pci");
	env_noiommu();
	env_dev("udmabuf", "/dev/udmabuf",
		"the kernel was built without CONFIG_UDMABUF, which cannot be a module");
	printf("  modules:\n");
	env_module("vfio_pci", "vfio-pci", release, "modprobe vfio-pci");
	env_module("uio_pci_generic", "uio_pci_generic", release, "modprobe uio_pci_generic");
	env_module("dmabuf_import", "dmabuf_import", release,
		   "experimental; install the upcie-experimental-dkms package");
	env_module("iommu_map_pa", "iommu_map_pa", release,
		   "experimental; install the upcie-experimental-dkms package");
	env_hugepages();
	env_hugetlbfs();
	env_memlock();

	return 0;
}

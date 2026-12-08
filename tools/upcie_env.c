// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * upcie env: report what a user-space driver on uPCIe depends on
 * ===============================================================
 *
 * Reads sysfs, procfs and /dev, writes nothing, and needs no privileges. Prints YAML; an item
 * that is missing carries a 'hint' saying what provides it. A value that cannot be read is
 * printed as null.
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
	printf("hugetlbfs mounts, and the memlock limit. An item that is missing carries a\n");
	printf("'hint'. upcie env changes nothing and needs no privileges; the exit status is "
	       "0\n");
	printf("whatever it finds, and 2 on a usage error.\n");
}

/**
 * Print 'str' as a single-quoted YAML scalar
 */
static void
env_str(const char *str)
{
	putchar('\'');
	for (const char *c = str; *c; ++c) {
		if (*c == '\'') {
			putchar('\'');
		}
		putchar(((unsigned char)*c < 0x20) ? '?' : *c);
	}
	putchar('\'');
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
	env_str(hint);
	printf("\n");
}

static void
env_dev(const char *key, const char *path, const char *hint)
{
	bool present = !access(path, F_OK);

	printf("  %s:\n", key);
	printf("    path: ");
	env_str(path);
	printf("\n    present: %s\n", present ? "true" : "false");
	if (!present) {
		env_hint("    ", hint);
	}
}

/**
 * Whether the line-based file 'path' has a line containing '/<file>.ko'
 *
 * @return 1 when it has, 0 when not, -1 when the file cannot be read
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
	int dep, builtin;
	bool loaded;

	snprintf(path, sizeof(path), "/sys/module/%s", name);
	loaded = !access(path, F_OK);
	snprintf(path, sizeof(path), "/lib/modules/%s/modules.dep", release);
	dep = env_modlist_has(path, file);
	snprintf(path, sizeof(path), "/lib/modules/%s/modules.builtin", release);
	builtin = env_modlist_has(path, file);

	printf("    %s:\n", name);
	if (builtin == 1) {
		printf("      available: builtin\n");
	} else if ((dep < 0) && (builtin < 0)) {
		printf("      available: null\n");
	} else {
		printf("      available: %s\n", (dep == 1) ? "true" : "false");
	}
	printf("      loaded: %s\n", loaded ? "true" : "false");
	snprintf(path, sizeof(path), "/sys/module/%s/version", name);
	if (!env_read(path, version, sizeof(version))) {
		printf("      version: ");
		env_str(version);
		printf("\n");
	}
	if (!loaded && (builtin != 1)) {
		env_hint("      ", hint);
	}
}

static void
env_iommu(void)
{
	char types[8][32] = {{0}}, cmdline[4096] = "", path[512], type[32];
	int counts[8] = {0}, ntypes = 0, ngroups = 0;
	struct dirent *ent;
	DIR *dir;

	dir = opendir("/sys/kernel/iommu_groups");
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
	printf("    groups: %d\n", ngroups);
	printf("    types:");
	if (!ntypes) {
		printf(" {}");
	}
	printf("\n");
	for (int t = 0; t < ntypes; ++t) {
		printf("      ");
		env_str(types[t]);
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
			env_str(tok);
			n += 1;
		}
		printf("%s\n", n ? "" : " []");
	}
	if (!ngroups) {
		env_hint("    ",
			 "no IOMMU groups: enable the IOMMU in the firmware and with "
			 "intel_iommu=on or amd_iommu=on; without it only uio_pci_generic, or "
			 "vfio in no-IOMMU mode, serves a device");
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

static void
env_hugepages(void)
{
	glob_t gl = {0};
	int reserved = 0;

	printf("  hugepages:\n");
	printf("    pools:");
	if (glob("/sys/devices/system/node/node*/hugepages/hugepages-*kB", 0, NULL, &gl) ||
	    !gl.gl_pathc) {
		globfree(&gl);
		if (glob("/sys/kernel/mm/hugepages/hugepages-*kB", 0, NULL, &gl)) {
			gl.gl_pathc = 0;
		}
	}
	if (!gl.gl_pathc) {
		printf(" []");
	}
	printf("\n");
	for (size_t i = 0; i < gl.gl_pathc; ++i) {
		const char *size = strstr(gl.gl_pathv[i], "hugepages-");
		const char *node = strstr(gl.gl_pathv[i], "/node/node");
		char path[512], total[32], free_[32];

		snprintf(path, sizeof(path), "%s/nr_hugepages", gl.gl_pathv[i]);
		if (env_read(path, total, sizeof(total))) {
			snprintf(total, sizeof(total), "null");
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
	if (gl.gl_pathc && !reserved) {
		env_hint("    ", "no hugepages are reserved: write a count to "
				 "/sys/kernel/mm/hugepages/hugepages-2048kB/nr_hugepages");
	}
	globfree(&gl);
}

static void
env_hugetlbfs(void)
{
	char line[1024];
	FILE *fp = fopen("/proc/self/mounts", "re");
	int n = 0;

	printf("  hugetlbfs:\n");
	printf("    mounts:");
	while (fp && fgets(line, sizeof(line), fp)) {
		char dev[256], dir[512], type[64], opts[512];
		const char *size;

		if ((sscanf(line, "%255s %511s %63s %511s", dev, dir, type, opts) != 4) ||
		    strcmp(type, "hugetlbfs")) {
			continue;
		}
		size = strstr(opts, "pagesize=");
		printf("\n      - {path: ");
		env_str(dir);
		printf(", pagesize: ");
		if (size) {
			char ps[32];

			snprintf(ps, sizeof(ps), "%.*s", (int)strcspn(size + 9, ","), size + 9);
			env_str(ps);
		} else {
			printf("null");
		}
		printf("}");
		n += 1;
	}
	if (fp) {
		fclose(fp);
	}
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
	env_str(release);
	printf("\n");
	printf("  uid: %u\n", (unsigned)getuid());
	env_iommu();
	env_dev("iommufd", "/dev/iommu",
		"the kernel has no iommufd (CONFIG_IOMMUFD); vfio serves through its type1 "
		"container instead");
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

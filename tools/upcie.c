// SPDX-License-Identifier: BSD-3-Clause
// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * upcie: inspect and measure what a user-space driver on uPCIe depends on
 * ========================================================================
 *
 * The front-end runs its built-in commands itself, and runs a program 'upcie-<name>' from the exec
 * path as 'upcie <name>' when <name> is not a built-in. The exec path is UPCIE_LIBEXECDIR, or the
 * ':'-separated directories in the environment variable UPCIE_EXEC_PATH. A program installed by
 * another project is listed in the overview when a '<name>.extension' file in UPCIE_EXTENSIONDIR,
 * or in the directory UPCIE_EXTENSION_DIR names, holds 'section=<section>' and
 * 'description=<text>'. The front-end is that of xnvme, in tools/xnvme.c of xNVMe.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/xattr.h>
#include <unistd.h>

#include "upcie_cli.h"
#include "upcie_tools_config.h"

#define CLI_PATH_SEP ':'
#define CLI_PROG_PREFIX "upcie-"
#define CLI_TEST_PREFIX "upcie-test-"
#define CLI_EXTENSION_SUFFIX ".extension"
#define CLI_NAMES_MAX 256

struct cli_builtin {
	const char *name;
	const char *descr;
	int (*run)(int argc, char **argv);
};

static int
cli_test(int argc, char **argv);

/**
 * A program on the exec path is never run under one of these names; a test checks that 'upcie
 * --list-cmds' prints these in the order of frontend_builtins in tools/meson.build
 */
static const struct cli_builtin g_cli_builtins[] = {
	{"env", "Report what a user-space driver on uPCIe depends on", upcie_env},
	{"perf", "Time IOMMU mappings, heaps and address lookups", upcie_perf},
	{"test", "Run an installed test program, or list them", cli_test},
};

#define CLI_NBUILTINS (sizeof g_cli_builtins / sizeof(*g_cli_builtins))

static const char *
cli_exec_path(void)
{
	const char *env = getenv("UPCIE_EXEC_PATH");

	return (env && env[0]) ? env : UPCIE_LIBEXECDIR;
}

static const char *
cli_extension_dir(void)
{
	const char *env = getenv("UPCIE_EXTENSION_DIR");

	return (env && env[0]) ? env : UPCIE_EXTENSIONDIR;
}

static const struct cli_builtin *
cli_builtin(const char *name)
{
	for (size_t i = 0; i < CLI_NBUILTINS; ++i) {
		if (!strcmp(g_cli_builtins[i].name, name)) {
			return &g_cli_builtins[i];
		}
	}

	return NULL;
}

static int
cli_find(const char *prog, char *path, size_t path_len)
{
	const char *seg = cli_exec_path();

	while (*seg) {
		const char *end = strchr(seg, CLI_PATH_SEP);
		int seg_len = end ? (int)(end - seg) : (int)strlen(seg);
		struct stat st;

		if (seg_len &&
		    snprintf(path, path_len, "%.*s/%s", seg_len, seg, prog) < (int)path_len &&
		    !stat(path, &st) && S_ISREG(st.st_mode)) {
			return 0;
		}
		if (!end) {
			break;
		}
		seg = end + 1;
	}

	return -ENOENT;
}

/**
 * Find the program for 'name' by the name as --list-cmds prints it, else with each '_' read as '-'
 */
static int
cli_resolve(const char *prefix, const char *name, char *path, size_t path_len)
{
	char prog[256];

	if (snprintf(prog, sizeof(prog), "%s%s", prefix, name) >= (int)sizeof(prog) ||
	    strchr(name, '/')) {
		return -ENOENT;
	}
	if (!cli_find(prog, path, path_len)) {
		return 0;
	}
	if (!strchr(prog, '_')) {
		return -ENOENT;
	}
	for (char *c = prog; *c; ++c) {
		*c = (*c == '_') ? '-' : *c;
	}

	return cli_find(prog, path, path_len);
}

/**
 * Whether 'id' is root, 'self', or, when upcie runs as root, the id that sudo puts in the variable
 * 'sudo_var' for the user who ran it; git trusts the owner of a repository the same way
 */
static bool
cli_trusted_id(unsigned long id, unsigned long self, const char *sudo_var)
{
	const char *env = geteuid() ? NULL : getenv(sudo_var);
	unsigned long sudo_id;
	char *end;

	if (!id || id == self) {
		return true;
	}
	if (!env || !env[0]) {
		return false;
	}
	errno = 0;
	sudo_id = strtoul(env, &end, 10);

	return !errno && !*end && id == sudo_id;
}

/**
 * Checks the owner and the write permissions in 'st' of the file or directory at 'path', reached
 * through 'at'. A symbolic link is checked only for its owner. An 'ancestor', a directory above
 * the one holding the file, may be writable by others when it is sticky, as /tmp is, since then
 * only the owner of an entry, of the directory, or root can rename or remove it. An access ACL
 * can grant write to any user or group, so a file or directory that has one fails.
 */
static int
cli_untrusted_st(const char *path, const char *at, const struct stat *st, bool ancestor, char *why,
		 size_t why_len)
{
	int err;

	if (!cli_trusted_id(st->st_uid, geteuid(), "SUDO_UID")) {
		snprintf(why, why_len,
			 "'%s' is owned by uid %lu, neither root nor the user running upcie", path,
			 (unsigned long)st->st_uid);
		return -EPERM;
	}
	if (S_ISLNK(st->st_mode) || (ancestor && (st->st_mode & S_ISVTX))) {
		return 0;
	}
	if (st->st_mode & S_IWOTH) {
		snprintf(why, why_len, "'%s' is writable by every user", path);
		return -EPERM;
	}
	if ((st->st_mode & S_IWGRP) && !cli_trusted_id(st->st_gid, getegid(), "SUDO_GID")) {
		snprintf(why, why_len, "'%s' is writable by the group %lu", path,
			 (unsigned long)st->st_gid);
		return -EPERM;
	}
	if (getxattr(at, "system.posix_acl_access", NULL, 0) >= 0) {
		snprintf(why, why_len, "'%s' has an access ACL", path);
		return -EPERM;
	}
	err = errno;
	if ((err != ENODATA) && (err != ENOTSUP)) {
		snprintf(why, why_len, "cannot read the ACL of '%s': %s", path, strerror(err));
		return -err;
	}

	return 0;
}

/**
 * Checks, with lstat(), every directory of the absolute 'path' from the one holding the file up
 * to /, so that no user who is not trusted can rename an entry on the way to the file
 */
static int
cli_untrusted_dirs(const char *path, char *why, size_t why_len)
{
	char dir[PATH_MAX];
	char *slash;

	snprintf(dir, sizeof(dir), "%s", path);
	for (bool ancestor = false; (slash = strrchr(dir, '/')); ancestor = true) {
		struct stat st;
		int err;

		slash[slash == dir ? 1 : 0] = '\0';
		for (size_t len = strlen(dir); len > 1 && dir[len - 1] == '/'; --len) {
			dir[len - 1] = '\0';
		}
		if (lstat(dir, &st)) {
			err = errno;
			snprintf(why, why_len, "cannot stat '%s': %s", dir, strerror(err));
			return -err;
		}
		err = cli_untrusted_st(dir, dir, &st, ancestor, why, why_len);
		if (err || !strcmp(dir, "/")) {
			return err;
		}
	}

	return 0;
}

/**
 * upcie often runs as root, so it runs a program, or reads a '<name>.extension', only when the
 * file 'fd' has open, and every directory from it to /, as named by 'path' and as resolved, belong
 * to root or the user running upcie, and only they and their groups can write them, so a build
 * tree made under umask 002 still runs. Since no other user can write a directory on the resolved
 * path, no other user can replace the file at 'real' between the check and its use.
 *
 * @param real Set to the resolved path of the file, PATH_MAX bytes
 *
 * @return 0 when the file passes, otherwise a negative errno, and why in 'why'
 */
static int
cli_untrusted(int fd, const char *path, char *real, char *why, size_t why_len)
{
	char named[PATH_MAX];
	char link[64];
	struct stat st;
	ssize_t len;
	int err;

	if (path[0] == '/') {
		snprintf(named, sizeof(named), "%s", path);
	} else if (!getcwd(named, sizeof(named)) ||
		   strlen(named) + 1 + strlen(path) >= sizeof(named)) {
		snprintf(why, why_len, "cannot resolve '%s'", path);
		return -ENAMETOOLONG;
	} else {
		strcat(named, "/");
		strcat(named, path);
	}

	snprintf(link, sizeof(link), "/proc/self/fd/%d", fd);
	len = readlink(link, real, PATH_MAX - 1);
	if (len < 0 || fstat(fd, &st)) {
		err = errno;
		snprintf(why, why_len, "cannot resolve '%s': %s", path, strerror(err));
		return -err;
	}
	real[len] = '\0';

	err = cli_untrusted_st(path, link, &st, false, why, why_len);
	if (!err) {
		err = cli_untrusted_dirs(named, why, why_len);
	}
	if (!err) {
		err = cli_untrusted_dirs(real, why, why_len);
	}

	return err;
}

static int
cli_run(const char *path, char *argv0, int argc, char **argv)
{
	char why[PATH_MAX + 256];
	char real[PATH_MAX];
	char **nargv;
	int err, fd;

	fd = open(path, O_PATH | O_CLOEXEC);
	if (fd < 0) {
		err = errno;
		fprintf(stderr, "upcie: cannot open '%s': %s\n", path, strerror(err));
		return 1;
	}
	if (cli_untrusted(fd, path, real, why, sizeof(why))) {
		fprintf(stderr, "upcie: not running '%s': %s\n", path, why);
		close(fd);
		return 1;
	}
	nargv = calloc(argc + 2, sizeof(*nargv));
	if (!nargv) {
		fprintf(stderr, "upcie: out of memory\n");
		close(fd);
		return 1;
	}
	nargv[0] = argv0;
	for (int i = 0; i < argc; ++i) {
		nargv[i + 1] = argv[i];
	}

	// By its resolved path, so that a script finds its own files from $0; cli_untrusted()
	// found no directory on that path that another user can write, so the file there is the
	// one checked
	execv(real, nargv);
	err = errno;
	fprintf(stderr, "upcie: cannot run '%s': %s\n", path, strerror(err));
	free(nargv);
	close(fd);

	return 1;
}

static int
cli_dispatch(const char *prefix, const char *words, const char *name, int argc, char **argv)
{
	char path[PATH_MAX];
	char argv0[512];

	if (cli_resolve(prefix, name, path, sizeof(path))) {
		fprintf(stderr, "upcie: no command '%s%s'; see 'upcie'\n", words, name);
		return 1;
	}
	snprintf(argv0, sizeof(argv0), "upcie %s%s", words, name);

	return cli_run(path, argv0, argc, argv);
}

static int
cli_cmp_names(const void *a, const void *b)
{
	return strcmp(*(char *const *)a, *(char *const *)b);
}

static bool
cli_has_ctrl(const char *s)
{
	for (; *s; ++s) {
		if (upcie_cli_ctrl_len(s)) {
			return true;
		}
	}

	return false;
}

/**
 * Removes the control characters from 's', so that text from an extension cannot send an escape
 * sequence to the terminal
 */
static void
cli_strip_ctrl(char *s)
{
	char *dst = s;

	while (*s) {
		size_t len = upcie_cli_ctrl_len(s);

		if (len) {
			s += len;
			continue;
		}
		*dst++ = *s++;
	}
	*dst = '\0';
}

/**
 * Lists the programs on the exec path whose names start with 'prefix', without it; a name with a
 * control character is left out, as cli_strip_ctrl() describes
 */
static int
cli_names(const char *prefix, char **names, int names_max)
{
	const char *seg = cli_exec_path();
	size_t prefix_len = strlen(prefix);
	int count = 0;

	while (*seg) {
		const char *end = strchr(seg, CLI_PATH_SEP);
		int seg_len = end ? (int)(end - seg) : (int)strlen(seg);
		char dpath[PATH_MAX];
		struct dirent *ent;
		DIR *dir;

		snprintf(dpath, sizeof(dpath), "%.*s", seg_len, seg);
		dir = seg_len ? opendir(dpath) : NULL;
		while (dir && (ent = readdir(dir)) && count < names_max) {
			size_t len = strlen(ent->d_name);
			char fpath[PATH_MAX + 256];
			struct stat st;

			if (len <= prefix_len || strncmp(ent->d_name, prefix, prefix_len) ||
			    cli_has_ctrl(ent->d_name)) {
				continue;
			}
			if (snprintf(fpath, sizeof(fpath), "%s/%s", dpath, ent->d_name) >=
				    (int)sizeof(fpath) ||
			    stat(fpath, &st) || !S_ISREG(st.st_mode)) {
				continue;
			}
			names[count] = strdup(ent->d_name + prefix_len);
			if (names[count]) {
				count += 1;
			}
		}
		if (dir) {
			closedir(dir);
		}
		if (!end) {
			break;
		}
		seg = end + 1;
	}

	qsort(names, count, sizeof(*names), cli_cmp_names);
	for (int i = 1; i < count; ++i) {
		if (!strcmp(names[i - 1], names[i])) {
			free(names[i]);
			memmove(&names[i], &names[i + 1], (count - i - 1) * sizeof(*names));
			count -= 1;
			i -= 1;
		}
	}

	return count;
}

static void
cli_names_free(char **names, int count)
{
	for (int i = 0; i < count; ++i) {
		free(names[i]);
	}
}

static void
cli_row(const char *cmd, const char *descr)
{
	printf("  %-24s %s\n", cmd, descr);
}

/**
 * Copies at most 'dst_len' - 1 bytes of 'src' and terminates 'dst'
 */
static void
cli_strlcpy(char *dst, const char *src, size_t dst_len)
{
	size_t len = strnlen(src, dst_len - 1);

	memcpy(dst, src, len);
	dst[len] = '\0';
}

/**
 * Reads the section and the description of an extension from '<name>.extension' in
 * cli_extension_dir(), lines of 'section=<section>' and 'description=<text>'; other lines, such
 * as comments starting with '#', are skipped. A file that cli_untrusted() rejects, or that is not
 * a regular file, is not read.
 *
 * @return 0 when the file names a section, -ENOENT otherwise
 */
static int
cli_extension_read(const char *name, char *section, size_t section_len, char *descr,
		   size_t descr_len)
{
	char why[PATH_MAX + 256];
	char path[PATH_MAX];
	char real[PATH_MAX];
	char link[64];
	char line[512];
	struct stat st;
	int fd, rfd;
	FILE *fp;

	if (snprintf(path, sizeof(path), "%s/%s%s", cli_extension_dir(), name,
		     CLI_EXTENSION_SUFFIX) >= (int)sizeof(path)) {
		return -ENOENT;
	}

	// Opened for reading only once checked, as opening a FIFO or a device node can block or
	// act
	fd = open(path, O_PATH | O_CLOEXEC);
	if (fd < 0) {
		return -ENOENT;
	}
	if (cli_untrusted(fd, path, real, why, sizeof(why))) {
		fprintf(stderr, "upcie: not reading '%s': %s\n", path, why);
		close(fd);
		return -ENOENT;
	}
	if (fstat(fd, &st) || !S_ISREG(st.st_mode)) {
		fprintf(stderr, "upcie: not reading '%s': not a regular file\n", path);
		close(fd);
		return -ENOENT;
	}
	snprintf(link, sizeof(link), "/proc/self/fd/%d", fd);
	rfd = open(link, O_RDONLY | O_CLOEXEC);
	close(fd);
	fp = rfd < 0 ? NULL : fdopen(rfd, "r");
	if (!fp) {
		if (rfd >= 0) {
			close(rfd);
		}
		return -ENOENT;
	}
	section[0] = '\0';
	descr[0] = '\0';
	while (fgets(line, sizeof(line), fp)) {
		line[strcspn(line, "\r\n")] = '\0';
		if (!strncmp(line, "section=", 8)) {
			cli_strlcpy(section, line + 8, section_len);
		} else if (!strncmp(line, "description=", 12)) {
			cli_strlcpy(descr, line + 12, descr_len);
		}
	}
	fclose(fp);
	cli_strip_ctrl(descr);

	return section[0] ? 0 : -ENOENT;
}

static const char *const g_cli_sections[] = {"measure", "host", "serve"};

static bool
cli_section_known(const char *section)
{
	for (size_t i = 0; i < sizeof g_cli_sections / sizeof(*g_cli_sections); ++i) {
		if (!strcmp(g_cli_sections[i], section)) {
			return true;
		}
	}

	return false;
}

struct cli_extension {
	char *name;
	char section[32];
	char descr[256];
};

/**
 * Fills 'exts' with the programs on the exec path that are not test programs or built-ins, each
 * with the section and the description its '<name>.extension' gives, or empty ones without it.
 * Each file is read once, so a rejected file is reported once.
 *
 * @return The number of entries filled; the caller frees each name
 */
static int
cli_extensions_read(struct cli_extension *exts, int exts_max)
{
	char *names[CLI_NAMES_MAX];
	int count = cli_names(CLI_PROG_PREFIX, names, CLI_NAMES_MAX);
	int nexts = 0;

	for (int i = 0; i < count; ++i) {
		struct cli_extension *ext = &exts[nexts];

		if (nexts == exts_max || !strncmp(names[i], "test-", 5) || cli_builtin(names[i])) {
			free(names[i]);
			continue;
		}
		ext->name = names[i];
		if (cli_extension_read(ext->name, ext->section, sizeof(ext->section), ext->descr,
				       sizeof(ext->descr))) {
			ext->section[0] = '\0';
			ext->descr[0] = '\0';
		}
		nexts += 1;
	}

	return nexts;
}

/**
 * Lists the extensions whose '<name>.extension' names 'section', such as 'upcie-foo' as
 * 'upcie foo'. With 'section' NULL, it lists those without a '<name>.extension' or whose section
 * is none of g_cli_sections. The heading is printed before the first row when 'nrows' is zero.
 *
 * @return 'nrows' plus the number of rows printed
 */
static int
cli_extensions_pr(const struct cli_extension *exts, int nexts, const char *section,
		  const char *heading, int nrows)
{
	for (int i = 0; i < nexts; ++i) {
		char cmd[sizeof("upcie ") + NAME_MAX];

		if (section ? strcmp(exts[i].section, section)
			    : cli_section_known(exts[i].section)) {
			continue;
		}
		if (!nrows++ && heading) {
			printf("%s\n", heading);
		}
		snprintf(cmd, sizeof(cmd), "upcie %s", exts[i].name);
		cli_row(cmd, exts[i].descr);
	}

	return nrows;
}

static int
cli_overview(void)
{
	static struct cli_extension exts[CLI_NAMES_MAX];
	int nexts = cli_extensions_read(exts, CLI_NAMES_MAX);

	printf("Usage: upcie <command> [<args>]\n");
	printf("       upcie <option>\n");
	printf("\n");
	printf("Inspect and measure what a user-space driver on uPCIe depends on\n");
	printf("\n");
	printf("Measure:\n");
	cli_row("upcie perf", cli_builtin("perf")->descr);
	cli_extensions_pr(exts, nexts, "measure", NULL, 1);
	printf("\n");
	printf("Set up the host:\n");
	cli_row("upcie env", cli_builtin("env")->descr);
	cli_extensions_pr(exts, nexts, "host", NULL, 1);
	printf("\n");
	if (cli_extensions_pr(exts, nexts, "serve", "Serve devices:", 0)) {
		printf("\n");
	}
	if (cli_extensions_pr(exts, nexts, NULL, "Other commands:", 0)) {
		printf("\n");
	}
	printf("Groups, run one to list its commands:\n");
	cli_row("upcie test", cli_builtin("test")->descr);
	printf("\n");
	printf("Options:\n");
	cli_row("--help", "Print this overview");
	cli_row("--version", "Print the version of upcie");
	cli_row("--exec-path", "Print the directories searched for 'upcie-<name>' programs");
	cli_row("--list-cmds[=test]", "Print the commands, or the test programs, one per line");
	printf("\n");
	printf("See 'upcie <command> --help' for the usage of a command\n");

	for (int i = 0; i < nexts; ++i) {
		free(exts[i].name);
	}

	return 0;
}

static int
cli_group_programs(const char *group, const char *prefix)
{
	char *names[CLI_NAMES_MAX];
	int count = cli_names(prefix, names, CLI_NAMES_MAX);

	if (!count) {
		printf("No %s programs found on the exec path: %s\n", group, cli_exec_path());
		return 0;
	}

	printf("The %s programs:\n", group);
	printf("\n");
	for (int i = 0; i < count; ++i) {
		printf("  upcie %s %s\n", group, names[i]);
	}
	printf("\n");
	printf("See 'upcie %s <name> --help' for the usage of one\n", group);
	cli_names_free(names, count);

	return 0;
}

static int
cli_test(int argc, char **argv)
{
	if (argc > 0 && strcmp(argv[0], "--help") && strcmp(argv[0], "-h")) {
		return cli_dispatch(CLI_TEST_PREFIX, "test ", argv[0], argc - 1, argv + 1);
	}

	return cli_group_programs("test", CLI_TEST_PREFIX);
}

static int
cli_list_cmds(const char *group)
{
	char *names[CLI_NAMES_MAX];
	int count;

	if (!group) {
		for (size_t i = 0; i < CLI_NBUILTINS; ++i) {
			printf("%s\n", g_cli_builtins[i].name);
		}
		count = cli_names(CLI_PROG_PREFIX, names, CLI_NAMES_MAX);
		for (int i = 0; i < count; ++i) {
			if (strncmp(names[i], "test-", 5) && !cli_builtin(names[i])) {
				printf("%s\n", names[i]);
			}
		}
		cli_names_free(names, count);
		return 0;
	}
	if (!strcmp(group, "test")) {
		count = cli_names(CLI_TEST_PREFIX, names, CLI_NAMES_MAX);
		for (int i = 0; i < count; ++i) {
			printf("%s\n", names[i]);
		}
		cli_names_free(names, count);
		return 0;
	}

	fprintf(stderr, "upcie: no group '%s'\n", group);
	return 1;
}

int
main(int argc, char **argv)
{
	const char *cmd = argc > 1 ? argv[1] : NULL;
	const struct cli_builtin *builtin;

	if (!cmd || !strcmp(cmd, "--help") || !strcmp(cmd, "-h")) {
		return cli_overview();
	}
	if (!strcmp(cmd, "--version")) {
		printf("upcie %s\n", UPCIE_VERSION);
		return 0;
	}
	if (!strcmp(cmd, "--exec-path")) {
		printf("%s\n", cli_exec_path());
		return 0;
	}
	if (!strcmp(cmd, "--list-cmds") || !strncmp(cmd, "--list-cmds=", 12)) {
		return cli_list_cmds(cmd[11] == '=' ? cmd + 12 : NULL);
	}
	if (cmd[0] == '-') {
		fprintf(stderr, "upcie: no option '%s'; see 'upcie --help'\n", cmd);
		return 1;
	}

	builtin = cli_builtin(cmd);
	if (builtin) {
		return builtin->run(argc - 2, argv + 2);
	}

	return cli_dispatch(CLI_PROG_PREFIX, "", cmd, argc - 2, argv + 2);
}

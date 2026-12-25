// SPDX-License-Identifier: BSD-3-Clause
// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * upcie: inspect and measure what a user-space driver on uPCIe depends on
 * ========================================================================
 *
 * The front-end runs its built-in commands itself, and runs a program
 * 'upcie-<name>' from the exec path as 'upcie <name>' when <name> is not a
 * built-in. The exec path is UPCIE_LIBEXECDIR, or the ':'-separated directories
 * in the environment variable UPCIE_EXEC_PATH. The overview lists each such
 * program under the section and with the description that the lines
 * 'section=<section>' and 'description=<text>' of its '<name>.extension' file
 * set, in UPCIE_EXTENSIONDIR or in the directory that UPCIE_EXTENSION_DIR
 * names, and under "Other commands" when the file is missing or names no known
 * section. The front-end is
 * modelled on the front-end of the xnvme command, tools/xnvme.c in xNVMe.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <linux/magic.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/xattr.h>
#include <unistd.h>

#include "upcie_cli.h"
#include "upcie_tools_config.h"

#define CLI_PATH_SEP ':'
#define CLI_PROG_PREFIX "upcie-"
#define CLI_TEST_PREFIX "upcie-test-"
#define CLI_EXTENSION_SUFFIX ".extension"

struct cli_builtin {
	const char *name;
	const char *descr;
	int (*run)(int argc, char **argv);
};

static int
cli_test(int argc, char **argv);

/**
 * upcie does not run a program on the exec path under one of these names;
 * tools/tests/test_frontend.py checks that 'upcie --list-cmds' prints the names
 * in the order of frontend_builtins in tools/meson.build
 */
static const struct cli_builtin g_cli_builtins[] = {
	{"env", "Report what a user-space driver on uPCIe depends on", upcie_env},
	{"perf", "Time IOMMU mappings, heaps and address lookups", upcie_perf},
	{"test", "Run an installed test program, or list them", cli_test},
};

#define CLI_NBUILTINS (sizeof g_cli_builtins / sizeof(*g_cli_builtins))

/**
 * Prints "upcie: ", the formatted message and a newline to stderr, with each
 * character of the message that upcie_cli_chr_len() marks as bad replaced by
 * '?', so that upcie does not print an escape sequence from the name of a file
 * or a directory
 */
__attribute__((format(printf, 1, 2))) static void
cli_err_pr(const char *fmt, ...)
{
	char msg[3 * PATH_MAX];
	char *dst = msg;
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(msg, sizeof(msg), fmt, ap);
	va_end(ap);

	for (const char *s = msg; *s;) {
		int bad;
		size_t len = upcie_cli_chr_len(s, &bad);

		if (bad) {
			*dst++ = '?';
		} else {
			memmove(dst, s, len);
			dst += len;
		}
		s += len;
	}
	*dst = '\0';

	fprintf(stderr, "upcie: %s\n", msg);
}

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
 * Find the program '<prefix><name>' on the exec path, or, when there is none,
 * the program whose name has each '_' replaced by '-'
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
 * Checks whether 'id' is 0, 'self', or, when upcie runs as root, the id in the
 * environment variable 'sudo_var', which sudo sets to the id of the user who
 * ran sudo; git applies the same rule to the owner of a repository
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
 * Checks the owner and the write permissions in 'st' of the file or directory
 * at 'path', and reads its access ACL through the path 'at'. A symbolic link is
 * checked only for its owner. An 'ancestor', a directory above the directory
 * containing the file, is checked only for its owner and its file system when
 * it is sticky, as /tmp is, since then only the owner of an entry, the owner of
 * the directory, or root can rename or remove the entry. An access ACL can
 * grant write permission to any user or group, so cli_untrusted_st() returns
 * -EPERM for any other file or directory that has one. A FUSE server reports
 * the owner and permissions of its files, so cli_untrusted_st() returns -EPERM
 * for a file or directory on a FUSE file system. Only POSIX access ACLs are
 * read; an NFSv4 ACL that grants write permission passes the checks.
 */
static int
cli_untrusted_st(const char *path, const char *at, const struct stat *st, bool ancestor, char *why,
		 size_t why_len)
{
	struct statfs fs;
	int err;

	if (!S_ISLNK(st->st_mode)) {
		if (statfs(at, &fs)) {
			err = errno;
			snprintf(why, why_len, "cannot read the file system of '%s': %s", path,
				 strerror(err));
			return -err;
		}
		if (fs.f_type == FUSE_SUPER_MAGIC) {
			snprintf(why, why_len, "'%s' is on a FUSE file system", path);
			return -EPERM;
		}
	}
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
 * Checks, with cli_untrusted_st(), each directory of the absolute 'path', from
 * the directory containing the file up to /, so that only the users and the
 * members of the groups for which cli_trusted_id() returns true can rename an
 * entry of the path. The owner, the file system and the ACL are read through
 * one descriptor per directory, since a mount or an unmount can change the
 * directory that the path names between two lookups.
 */
static int
cli_untrusted_dirs(const char *path, char *why, size_t why_len)
{
	char dir[PATH_MAX];
	char *slash;

	snprintf(dir, sizeof(dir), "%s", path);
	for (bool ancestor = false; (slash = strrchr(dir, '/')); ancestor = true) {
		char at[64];
		struct stat st;
		int err, fd;

		slash[slash == dir ? 1 : 0] = '\0';
		for (size_t len = strlen(dir); len > 1 && dir[len - 1] == '/'; --len) {
			dir[len - 1] = '\0';
		}
		fd = open(dir, O_PATH | O_NOFOLLOW | O_CLOEXEC);
		if ((fd < 0) || fstat(fd, &st)) {
			err = errno;
			snprintf(why, why_len, "cannot stat '%s': %s", dir, strerror(err));
			if (fd >= 0) {
				close(fd);
			}
			return -err;
		}
		snprintf(at, sizeof(at), "/proc/self/fd/%d", fd);
		err = cli_untrusted_st(dir, at, &st, ancestor, why, why_len);
		close(fd);
		if (err || !strcmp(dir, "/")) {
			return err;
		}
	}

	return 0;
}

/**
 * Resolves the absolute 'path' one component at a time, as the kernel does, and
 * checks each symbolic link that the kernel follows when it resolves 'path',
 * and each directory from the link up to /, with cli_untrusted_st() and
 * cli_untrusted_dirs(), so that only the users and the members of the groups
 * for which cli_trusted_id() returns true can replace such a link. Since
 * another user can change an entry of a directory for which
 * cli_untrusted_dirs() then returns an error, between the open() of the file
 * and the checks, the path that the walk resolves must be 'real', the path of
 * the file that was opened.
 */
static int
cli_untrusted_links(const char *path, const char *real, char *why, size_t why_len)
{
	char done[PATH_MAX] = "";
	char todo[PATH_MAX];
	char *rest = todo;
	int nlinks = 0;

	snprintf(todo, sizeof(todo), "%s", path);
	while (*rest) {
		char target[PATH_MAX], next[PATH_MAX], cand[PATH_MAX];
		char *end, *slash;
		struct stat st;
		ssize_t len;
		size_t n;
		int err;

		while (*rest == '/') {
			++rest;
		}
		if (!*rest) {
			break;
		}
		end = strchr(rest, '/');
		if (!end) {
			end = rest + strlen(rest);
		}
		n = (size_t)(end - rest);
		if ((n == 1) && (rest[0] == '.')) {
			rest = end;
			continue;
		}
		if ((n == 2) && (rest[0] == '.') && (rest[1] == '.')) {
			slash = strrchr(done, '/');
			if (slash) {
				*slash = '\0';
			}
			rest = end;
			continue;
		}
		if ((size_t)snprintf(cand, sizeof(cand), "%s/%.*s", done, (int)n, rest) >=
		    sizeof(cand)) {
			snprintf(why, why_len, "cannot resolve '%s'", path);
			return -ENAMETOOLONG;
		}
		if (lstat(cand, &st)) {
			err = errno;
			snprintf(why, why_len, "cannot stat '%s': %s", cand, strerror(err));
			return -err;
		}
		if (!S_ISLNK(st.st_mode)) {
			memcpy(done, cand, strlen(cand) + 1);
			rest = end;
			continue;
		}
		if (++nlinks > 40) {
			snprintf(why, why_len, "too many symbolic links in '%s'", path);
			return -ELOOP;
		}
		err = cli_untrusted_st(cand, cand, &st, false, why, why_len);
		if (!err) {
			err = cli_untrusted_dirs(cand, why, why_len);
		}
		if (err) {
			return err;
		}
		len = readlink(cand, target, sizeof(target) - 1);
		if (len < 0) {
			err = errno;
			snprintf(why, why_len, "cannot read the link '%s': %s", cand, strerror(err));
			return -err;
		}
		target[len] = '\0';
		if ((size_t)snprintf(next, sizeof(next), "%s%s", target, end) >= sizeof(next)) {
			snprintf(why, why_len, "cannot resolve '%s'", path);
			return -ENAMETOOLONG;
		}
		if (target[0] == '/') {
			done[0] = '\0';
		}
		memcpy(todo, next, strlen(next) + 1);
		rest = todo;
	}
	if (strcmp(done, real)) {
		snprintf(why, why_len, "'%s' resolves to '%s', not to the file opened, '%s'", path,
			 done, real);
		return -EPERM;
	}

	return 0;
}

/**
 * Checks the file that 'fd' refers to, and each directory from the file up to
 * /, both along 'path' and along the resolved path: each must be owned by root
 * or by the user running upcie, and, except for a sticky directory above the
 * file's own directory, only those users and their groups may have write
 * permission. Each symbolic link that resolving 'path' passes through must be
 * owned by root or by the user running upcie, and each directory from the link
 * up to / is checked as the directories of the file are. Since upcie can run as
 * root, upcie runs a program, or reads a '<name>.extension' file, only when
 * these checks pass. The checks allow group write permission so that upcie runs
 * the programs of a build tree created under umask 002. Only those users and
 * the members of those groups can rename an entry of a directory on the
 * resolved path, so no one else can replace the file at 'real' between the
 * check and the use of the file. A member of such a group can, so the checks
 * protect a user whose primary group has other members only from users outside
 * the group.
 *
 * @param real Set to the resolved path of the file, PATH_MAX bytes
 *
 * @return 0 when the checks pass, otherwise a negative errno, with the reason
 *         in 'why'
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
	if (!err) {
		err = cli_untrusted_links(named, real, why, why_len);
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
		cli_err_pr("cannot open '%s': %s", path, strerror(err));
		return 1;
	}
	if (cli_untrusted(fd, path, real, why, sizeof(why))) {
		cli_err_pr("not running '%s': %s", path, why);
		close(fd);
		return 1;
	}
	nargv = calloc(argc + 2, sizeof(*nargv));
	if (!nargv) {
		cli_err_pr("out of memory");
		close(fd);
		return 1;
	}
	nargv[0] = argv0;
	for (int i = 0; i < argc; ++i) {
		nargv[i + 1] = argv[i];
	}

	// execv() runs the resolved path, so that a script can locate its own
	// files from $0; cli_untrusted() checked that only the user, root and the
	// members of the user's primary group can write a directory on that path,
	// so no one else can replace the checked file
	execv(real, nargv);
	err = errno;
	cli_err_pr("cannot run '%s': %s", path, strerror(err));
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
		cli_err_pr("no command '%s%s'; see 'upcie'", words, name);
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
cli_has_bad_chr(const char *s)
{
	int bad;

	while (*s) {
		s += upcie_cli_chr_len(s, &bad);
		if (bad) {
			return true;
		}
	}

	return false;
}

/**
 * Removes the characters that upcie_cli_chr_len() marks as bad from 's', so
 * that upcie does not print an escape sequence from the text of an extension to
 * the terminal
 */
static void
cli_strip_bad_chrs(char *s)
{
	char *dst = s;

	while (*s) {
		int bad;
		size_t len = upcie_cli_chr_len(s, &bad);

		if (!bad) {
			memmove(dst, s, len);
			dst += len;
		}
		s += len;
	}
	*dst = '\0';
}

/**
 * Lists the names, without 'prefix', of the programs on the exec path whose
 * names start with 'prefix', sorted and without duplicates. cli_names() omits a
 * name with a character that upcie_cli_chr_len() marks as bad, so that upcie
 * prints no escape sequence from a file name.
 *
 * @return The number of names in '*out'; the caller frees them with cli_names_free()
 */
static int
cli_names(const char *prefix, char ***out)
{
	const char *seg = cli_exec_path();
	size_t prefix_len = strlen(prefix);
	char **names = NULL;
	int names_max = 0;
	int count = 0;

	while (*seg) {
		const char *end = strchr(seg, CLI_PATH_SEP);
		int seg_len = end ? (int)(end - seg) : (int)strlen(seg);
		char dpath[PATH_MAX];
		struct dirent *ent;
		DIR *dir;

		snprintf(dpath, sizeof(dpath), "%.*s", seg_len, seg);
		dir = seg_len ? opendir(dpath) : NULL;
		while (dir && (ent = readdir(dir))) {
			size_t len = strlen(ent->d_name);
			char fpath[PATH_MAX + 256];
			struct stat st;

			if (len <= prefix_len || strncmp(ent->d_name, prefix, prefix_len) ||
			    cli_has_bad_chr(ent->d_name)) {
				continue;
			}
			if (snprintf(fpath, sizeof(fpath), "%s/%s", dpath, ent->d_name) >=
				    (int)sizeof(fpath) ||
			    stat(fpath, &st) || !S_ISREG(st.st_mode)) {
				continue;
			}
			if (count == names_max) {
				int grown = names_max ? 2 * names_max : 64;
				char **tmp = realloc(names, grown * sizeof(*names));

				if (!tmp) {
					continue;
				}
				names = tmp;
				names_max = grown;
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

	if (count > 1) {
		qsort(names, count, sizeof(*names), cli_cmp_names);
	}
	for (int i = 1; i < count; ++i) {
		if (!strcmp(names[i - 1], names[i])) {
			free(names[i]);
			memmove(&names[i], &names[i + 1], (count - i - 1) * sizeof(*names));
			count -= 1;
			i -= 1;
		}
	}

	*out = names;

	return count;
}

static void
cli_names_free(char **names, int count)
{
	for (int i = 0; i < count; ++i) {
		free(names[i]);
	}
	free(names);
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
 * Reads the section and the description of an extension from the lines
 * 'section=<section>' and 'description=<text>' of '<name>.extension' in
 * cli_extension_dir(); other lines, such as comments starting with '#', are
 * skipped. A file for which cli_untrusted() returns an error, or that is not a
 * regular file, is not read.
 *
 * @return 0 when the file has a line 'section=' with a value, -ENOENT otherwise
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

	// The file is opened for reading only after the checks, since opening a
	// FIFO can block, and opening a device node can change the state of the
	// device
	fd = open(path, O_PATH | O_CLOEXEC);
	if (fd < 0) {
		return -ENOENT;
	}
	if (cli_untrusted(fd, path, real, why, sizeof(why))) {
		cli_err_pr("not reading '%s': %s", path, why);
		close(fd);
		return -ENOENT;
	}
	if (fstat(fd, &st) || !S_ISREG(st.st_mode)) {
		cli_err_pr("not reading '%s': not a regular file", path);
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
	cli_strip_bad_chrs(descr);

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
 * Lists in '*out' the programs on the exec path that are not test programs or
 * built-ins, each with the section and the description from its
 * '<name>.extension' file, or with an empty section and description when
 * cli_extension_read() returns an error. Each file is read once, so upcie
 * prints the error for a file that fails the checks once.
 *
 * @return The number of entries in '*out'; the caller frees each name, then '*out'
 */
static int
cli_extensions_read(struct cli_extension **out)
{
	char **names;
	int count = cli_names(CLI_PROG_PREFIX, &names);
	struct cli_extension *exts = calloc(count ? count : 1, sizeof(*exts));
	int nexts = 0;

	if (!exts) {
		cli_names_free(names, count);
		*out = NULL;
		return 0;
	}
	for (int i = 0; i < count; ++i) {
		struct cli_extension *ext = &exts[nexts];

		if (!strncmp(names[i], "test-", 5) || cli_builtin(names[i])) {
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
	free(names);
	*out = exts;

	return nexts;
}

/**
 * Prints a row for each extension whose '<name>.extension' file has the
 * section 'section', with 'upcie-foo' printed as 'upcie foo'. With 'section'
 * NULL, prints a row for each extension without a section or with a section
 * that is not in g_cli_sections. The heading is printed before the first row
 * when 'nrows' is zero.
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
	struct cli_extension *exts;
	int nexts = cli_extensions_read(&exts);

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
	free(exts);

	return 0;
}

static int
cli_group_programs(const char *group, const char *prefix)
{
	char **names;
	int count = cli_names(prefix, &names);

	if (!count) {
		printf("No %s programs found on the exec path: %s\n", group, cli_exec_path());
		cli_names_free(names, count);
		return 0;
	}

	printf("The %s programs:\n", group);
	printf("\n");
	for (int i = 0; i < count; ++i) {
		printf("  upcie %s %s\n", group, names[i]);
	}
	printf("\n");
	printf("See 'upcie %s <name> --help' for the usage of a %s program\n", group, group);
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
	char **names;
	int count;

	if (!group) {
		for (size_t i = 0; i < CLI_NBUILTINS; ++i) {
			printf("%s\n", g_cli_builtins[i].name);
		}
		count = cli_names(CLI_PROG_PREFIX, &names);
		for (int i = 0; i < count; ++i) {
			if (strncmp(names[i], "test-", 5) && !cli_builtin(names[i])) {
				printf("%s\n", names[i]);
			}
		}
		cli_names_free(names, count);
		return 0;
	}
	if (!strcmp(group, "test")) {
		count = cli_names(CLI_TEST_PREFIX, &names);
		for (int i = 0; i < count; ++i) {
			printf("%s\n", names[i]);
		}
		cli_names_free(names, count);
		return 0;
	}

	cli_err_pr("no group '%s'", group);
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
		cli_err_pr("no option '%s'; see 'upcie --help'", cmd);
		return 1;
	}

	builtin = cli_builtin(cmd);
	if (builtin) {
		return builtin->run(argc - 2, argv + 2);
	}

	return cli_dispatch(CLI_PROG_PREFIX, "", cmd, argc - 2, argv + 2);
}

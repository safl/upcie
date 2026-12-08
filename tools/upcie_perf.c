// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * upcie perf: time uPCIe's primitives, with no NVMe code
 * =======================================================
 *
 * Each section times one primitive and prints its rows as YAML:
 *
 * - iommufd: IOMMU_IOAS_MAP and IOMMU_IOAS_UNMAP of anonymous memory, per page size and mapping
 *   size, with the pages faulted in before the map and untouched
 * - type1: VFIO_IOMMU_MAP_DMA and VFIO_IOMMU_UNMAP_DMA of the same memory in a type1 container
 * - map-file: IOMMU_IOAS_MAP_FILE of a memfd, a hugetlb memfd, a udmabuf dma-buf, and a dma-buf of
 *   the device's BAR 0
 * - heap: hostmem_heap_init() with hostmem_heap_term() per heap size, and hostmem_dma_malloc()
 *   with hostmem_dma_free() per allocation size
 * - lookup: dmamem_va_to_iova() in picoseconds per lookup, for a memfd, for caller memory mapped
 * by address, and for hugepages translated through a LUT
 * - ipc: requests to a device server, per client threads, connections and mappings held; only
 *   when --section names it, as it takes longer than the others
 *
 * The mapping sections attach the device, a function on vfio-pci, to the address space before
 * they time, so that the kernel writes the IOMMU page tables. The heap and lookup sections need no
 * device. Each timing is the median and the minimum over --reps repetitions.
 *
 * Each section is a mapping with the list 'rows', empty when the section did not run, and then
 * 'skipped' with the reason. A row that failed holds 'error' in place of its timings.
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <time.h>
#include <upcie/upcie.h>

#include "upcie_cli.h"
#include "upcie_tools_config.h"

#define PERF_REPS_MAX 1000
#define PERF_LOOKUP_BATCH 1024
#define PERF_LOOKUP_BATCHES 4096
#define PERF_MALLOC_COUNT 256
#define PERF_TYPE1_IOVA (1ULL << 32)
#define PERF_IPC_OPS 100 ///< Requests of each kind per client thread and repetition
#define PERF_IPC_MAPS_MAX 65536
#define PERF_IPC_HEAP_NBYTES (16 * MIB)
#define PERF_IPC_IOVA (1ULL << 40)
#define PERF_IPC_PAGE 4096ULL
#define PERF_IPC_REPORT_NPAGES_MAX 512

#define KIB (1024ULL)
#define MIB (1024ULL * KIB)
#define GIB (1024ULL * MIB)

enum perf_section {
	PERF_SECTION_IOMMUFD = 1 << 0,
	PERF_SECTION_TYPE1 = 1 << 1,
	PERF_SECTION_MAP_FILE = 1 << 2,
	PERF_SECTION_HEAP = 1 << 3,
	PERF_SECTION_LOOKUP = 1 << 4,
	PERF_SECTION_IPC = 1 << 5,
};

#define PERF_SECTIONS_ALL ((1U << 5) - 1)
#define PERF_SECTIONS_DEVICE (PERF_SECTION_IOMMUFD | PERF_SECTION_TYPE1 | PERF_SECTION_MAP_FILE)

static const struct {
	const char *name;
	enum perf_section section;
} g_perf_sections[] = {
	{"iommufd", PERF_SECTION_IOMMUFD},   {"type1", PERF_SECTION_TYPE1},
	{"map-file", PERF_SECTION_MAP_FILE}, {"heap", PERF_SECTION_HEAP},
	{"lookup", PERF_SECTION_LOOKUP},     {"ipc", PERF_SECTION_IPC},
};

struct perf_opts {
	const char *bdf;
	size_t max_size;
	int reps;
	unsigned int sections;
	bool named; ///< whether --section chose the sections
	int maps_max;
};

static const struct {
	size_t size;
	int mmap_flags;
	const char *name;
} g_perf_pagesizes[] = {
	{4 * KIB, 0, "4KiB"},
	{2 * MIB, MAP_HUGETLB | MAP_HUGE_2MB, "2MiB"},
	{1 * GIB, MAP_HUGETLB | MAP_HUGE_1GB, "1GiB"},
};

/**
 * The device the mapping sections attach to an IOAS of their own
 */
struct perf_dev {
	struct iommufd iommufd;
	struct vfio_cdev cdev;
};

/**
 * The timings of one row, one per repetition, in nanoseconds, or in picoseconds for a lookup
 */
struct perf_times {
	uint64_t first[PERF_REPS_MAX];
	uint64_t second[PERF_REPS_MAX];
	int count;
};

static uint64_t
perf_now_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);

	return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static int
perf_cmp_u64(const void *a, const void *b)
{
	uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;

	return (x > y) - (x < y);
}

/**
 * Sorts 'vals' and returns its median
 */
static uint64_t
perf_median(uint64_t *vals, int count)
{
	qsort(vals, count, sizeof(*vals), perf_cmp_u64);

	return count % 2 ? vals[count / 2] : (vals[count / 2 - 1] + vals[count / 2]) / 2;
}

/**
 * Prints "<name>_median_ns: <x>, <name>_min_ns: <y>" for the 'count' values of 'vals'
 */
static void
perf_stat_pr(const char *name, uint64_t *vals, int count)
{
	uint64_t median = perf_median(vals, count);

	printf("%s_median_ns: %" PRIu64 ", %s_min_ns: %" PRIu64, name, median, name, vals[0]);
}

/**
 * A section of the output, and the number of its rows and of those that hold timings
 */
struct perf_sect {
	const char *name;
	int nrows;
	int ntimed;
};

static void
perf_sect_begin(struct perf_sect *sect, const char *name)
{
	sect->name = name;
	sect->nrows = 0;
	sect->ntimed = 0;
	printf("  %s:\n    rows:", name);
}

/**
 * Starts a row; the caller prints its fields and the closing '}'
 */
static void
perf_row_begin(struct perf_sect *sect)
{
	printf("\n      - {");
	sect->nrows += 1;
}

static void
perf_sect_end(struct perf_sect *sect)
{
	printf(sect->nrows ? "\n" : " []\n");
}

/**
 * Prints the section without rows and why it did not run, and, when the section needed the device
 * at 'bdf', the same on stderr
 */
static void
perf_sect_skip(struct perf_sect *sect, const char *name, const char *bdf, const char *why, int err)
{
	sect->name = name;
	sect->nrows = 0;
	sect->ntimed = 0;
	printf("  %s:\n", name);
	if (err) {
		printf("    skipped: '%s: %s'\n", why, strerror(-err));
	} else {
		printf("    skipped: '%s'\n", why);
	}
	printf("    rows: []\n");
	if (bdf && err) {
		fprintf(stderr, "upcie perf: %s: %s: %s: %s\n", name, bdf, why, strerror(-err));
	} else if (bdf) {
		fprintf(stderr, "upcie perf: %s: %s: %s\n", name, bdf, why);
	}
}

static void
perf_times_pr(struct perf_sect *sect, const char *first, const char *second,
	      struct perf_times *times)
{
	perf_stat_pr(first, times->first, times->count);
	printf(", ");
	perf_stat_pr(second, times->second, times->count);
	sect->ntimed += 1;
}

static void
perf_err_pr(const char *what, int err)
{
	printf("error: '%s: %s'", what, strerror(-err));
}

/**
 * Parses a size of decimal, octal or hexadecimal digits, as strtoull() with base 0 reads them,
 * followed by an optional K, M or G, a power of 1024, and an optional 'iB' or 'B'
 */
static int
perf_parse_size(const char *arg, size_t *size)
{
	unsigned long long val, unit = 1;
	char *end;

	if (!isdigit((unsigned char)arg[0])) {
		return -EINVAL;
	}
	errno = 0;
	val = strtoull(arg, &end, 0);
	if (errno) {
		return -errno;
	}
	switch (*end) {
	case 'K':
	case 'k':
		unit = KIB;
		break;
	case 'M':
	case 'm':
		unit = MIB;
		break;
	case 'G':
	case 'g':
		unit = GIB;
		break;
	default:
		break;
	}
	if (unit > 1) {
		end += (end[1] == 'i') ? 2 : 1;
	}
	if (*end == 'B') {
		end += 1;
	}
	if (*end || !val) {
		return -EINVAL;
	}
	if (val > SIZE_MAX / unit) {
		return -ERANGE;
	}
	*size = val * unit;

	return 0;
}

/**
 * Parses a decimal integer from 'min' to 'max'
 */
static int
perf_parse_int(const char *arg, long min, long max, int *val)
{
	long num;
	char *end;

	errno = 0;
	num = strtol(arg, &end, 10);
	if (errno || end == arg || *end || num < min || num > max) {
		return -EINVAL;
	}
	*val = (int)num;

	return 0;
}

/**
 * Whether 'bdf' is the address of a PCI function as sysfs names it, dddd:bb:dd.f in hexadecimal
 */
static bool
perf_bdf_valid(const char *bdf)
{
	static const char form[] = "xxxx:xx:xx.x";

	if (strlen(bdf) != sizeof(form) - 1) {
		return false;
	}
	for (size_t i = 0; form[i]; ++i) {
		if (form[i] == 'x' ? !isxdigit((unsigned char)bdf[i]) : bdf[i] != form[i]) {
			return false;
		}
	}

	return strtoul(bdf + 8, NULL, 16) <= 0x1f && bdf[11] <= '7';
}

/**
 * Returns 'size' times 'factor', or 0 when the product is above 'max', so that a loop over sizes
 * up to 'max' ends before the product wraps
 */
static size_t
perf_size_next(size_t size, size_t factor, size_t max)
{
	return size > max / factor ? 0 : size * factor;
}

static void
perf_usage(void)
{
	printf("Usage: upcie perf [--max-size <size>] [--reps <n>] [--section <name>]... [--] "
	       "[<bdf>]\n");
	printf("\n");
	printf("Time uPCIe's primitives and print the timings as YAML. The iommufd, type1 and\n");
	printf("map-file sections attach the function at <bdf>, dddd:bb:dd.f, which must be on\n");
	printf("vfio-pci, to the address space they map into; without <bdf> they are skipped.\n");
	printf("The exit status is 1 when a section named by --section produced no timing, or\n");
	printf("when <bdf> is given and none of the iommufd, type1 and map-file sections that\n");
	printf("ran produced one; it is 2 on a usage error.\n");
	printf("\n");
	printf("Options:\n");
	printf("  --max-size <size>  Largest mapping and heap, 4K or more, e.g. 64M or 1G; K, "
	       "M\n");
	printf("                     and G are powers of 1024 (default 256M)\n");
	printf("  --reps <n>         Repetitions of each timing, 1 to %d (default 5)\n",
	       PERF_REPS_MAX);
	printf("  --section <name>   Run only this section; repeat to run more. The sections "
	       "are\n");
	printf("                     iommufd, type1, map-file, heap and lookup, and ipc, which\n");
	printf("                     runs only when named, and puts its server's socket under\n");
	printf("                     $TMPDIR, or /tmp where that is unset or too long\n");
	printf("  --maps-max <n>     The server's maps_max in the ipc section, 4 to %d\n",
	       PERF_IPC_MAPS_MAX);
	printf("                     (default %d)\n", UPCIE_SERVER_MAPS_MAX);
	printf("  --                 Take every argument after it as <bdf>\n");
}

/**
 * @return 0 to run, 1 when the usage was printed, a negative errno on a usage error
 */
static int
perf_parse(int argc, char **argv, struct perf_opts *opts)
{
	bool options = true;

	opts->bdf = NULL;
	opts->max_size = 256 * MIB;
	opts->reps = 5;
	opts->sections = 0;
	opts->maps_max = UPCIE_SERVER_MAPS_MAX;

	for (int i = 0; i < argc; ++i) {
		const char *arg = argv[i];
		const char *val = i + 1 < argc ? argv[i + 1] : NULL;

		if (options && !strcmp(arg, "--")) {
			options = false;
			continue;
		}
		if (options && (!strcmp(arg, "--help") || !strcmp(arg, "-h"))) {
			perf_usage();
			return 1;
		}
		if (options &&
		    (!strcmp(arg, "--max-size") || !strcmp(arg, "--reps") ||
		     !strcmp(arg, "--section") || !strcmp(arg, "--maps-max")) &&
		    !val) {
			fprintf(stderr, "upcie perf: %s needs a value\n", arg);
			return -EINVAL;
		}
		if (options && !strcmp(arg, "--max-size")) {
			if (perf_parse_size(val, &opts->max_size) || opts->max_size < 4 * KIB) {
				fprintf(stderr,
					"upcie perf: --max-size takes a size of 4K or more, not "
					"'%s'\n",
					val);
				return -EINVAL;
			}
			i += 1;
			continue;
		}
		if (options && !strcmp(arg, "--reps")) {
			if (perf_parse_int(val, 1, PERF_REPS_MAX, &opts->reps)) {
				fprintf(stderr, "upcie perf: --reps takes 1 to %d, not '%s'\n",
					PERF_REPS_MAX, val);
				return -EINVAL;
			}
			i += 1;
			continue;
		}
		if (options && !strcmp(arg, "--maps-max")) {
			if (perf_parse_int(val, 4, PERF_IPC_MAPS_MAX, &opts->maps_max)) {
				fprintf(stderr, "upcie perf: --maps-max takes 4 to %d, not '%s'\n",
					PERF_IPC_MAPS_MAX, val);
				return -EINVAL;
			}
			i += 1;
			continue;
		}
		if (options && !strcmp(arg, "--section")) {
			size_t s;

			for (s = 0; s < sizeof g_perf_sections / sizeof(*g_perf_sections); ++s) {
				if (!strcmp(g_perf_sections[s].name, val)) {
					opts->sections |= g_perf_sections[s].section;
					break;
				}
			}
			if (s == sizeof g_perf_sections / sizeof(*g_perf_sections)) {
				fprintf(stderr, "upcie perf: no section '%s'\n", val);
				return -EINVAL;
			}
			i += 1;
			continue;
		}
		if ((options && arg[0] == '-') || opts->bdf) {
			fprintf(stderr,
				"upcie perf: unexpected argument '%s'; see 'upcie perf --help'\n",
				arg);
			return -EINVAL;
		}
		if (!perf_bdf_valid(arg)) {
			fprintf(stderr, "upcie perf: '%s' is not a PCI address, dddd:bb:dd.f\n",
				arg);
			return -EINVAL;
		}
		opts->bdf = arg;
	}
	if (opts->sections & PERF_SECTION_HEAP) {
		int hugepgsz = 0;

		if (!hostmem_config_get_hugepgsz(&hugepgsz) && opts->max_size < (size_t)hugepgsz) {
			fprintf(stderr,
				"upcie perf: the heap section needs a --max-size of at least the "
				"hugepage size, %d\n",
				hugepgsz);
			return -EINVAL;
		}
	}
	opts->named = opts->sections != 0;
	if (!opts->named) {
		opts->sections = PERF_SECTIONS_ALL;
	}

	return 0;
}

/**
 * Finds the vfio cdev of the function at 'bdf', /dev/vfio/devices/vfioN, from its vfio-dev
 * directory in sysfs, which exists while the function is on vfio-pci
 */
static int
perf_cdev_path(const char *bdf, char *path, size_t path_len)
{
	char sysfs[PATH_MAX];
	struct dirent *ent;
	DIR *dir;

	snprintf(sysfs, sizeof(sysfs), "/sys/bus/pci/devices/%s/vfio-dev", bdf);
	dir = opendir(sysfs);
	if (!dir) {
		return -errno;
	}
	while ((ent = readdir(dir))) {
		if (!strncmp(ent->d_name, "vfio", 4)) {
			snprintf(path, path_len, "/dev/vfio/devices/%s", ent->d_name);
			closedir(dir);
			return 0;
		}
	}
	closedir(dir);

	return -ENOENT;
}

static void
perf_dev_close(struct perf_dev *dev)
{
	if (dev->cdev.fd > 0) {
		iommufd_detach(&dev->cdev);
		vfio_cdev_close(&dev->cdev);
	}
	if (dev->iommufd.fd > 0) {
		if (dev->iommufd.ioas_id) {
			iommufd_destroy(&dev->iommufd, dev->iommufd.ioas_id);
		}
		iommufd_close(&dev->iommufd);
	}
	memset(dev, 0, sizeof(*dev));
}

/**
 * Opens an iommufd with an IOAS and, when 'bdf' is given, attaches the function's vfio cdev to it
 *
 * @return 0 on success, a negative errno on failure, and the step that failed in 'what'
 */
static int
perf_dev_open(const char *bdf, struct perf_dev *dev, const char **what)
{
	char path[PATH_MAX];
	int err;

	memset(dev, 0, sizeof(*dev));

	*what = "iommufd_open()";
	err = iommufd_open(&dev->iommufd);
	if (err) {
		return err;
	}
	*what = "iommufd_ioas_alloc()";
	err = iommufd_ioas_alloc(&dev->iommufd);
	if (err) {
		goto fail;
	}
	if (!bdf) {
		return 0;
	}
	*what = "the vfio cdev of the device; is it on vfio-pci?";
	err = perf_cdev_path(bdf, path, sizeof(path));
	if (err) {
		goto fail;
	}
	*what = "vfio_cdev_open()";
	err = vfio_cdev_open(path, &dev->cdev);
	if (err) {
		goto fail;
	}
	*what = "iommufd_bind()";
	err = iommufd_bind(&dev->iommufd, &dev->cdev);
	if (err) {
		goto fail;
	}
	*what = "iommufd_attach()";
	err = iommufd_attach(&dev->iommufd, &dev->cdev);
	if (err) {
		goto fail;
	}

	return 0;

fail:
	perf_dev_close(dev);
	return err;
}

/**
 * Maps 'size' bytes of anonymous memory of the page size at 'pgsz_idx', and writes to every page
 * when 'fault' is set
 */
static void *
perf_anon(size_t size, int pgsz_idx, bool fault)
{
	void *buf =
		mmap(NULL, size, PROT_READ | PROT_WRITE,
		     MAP_PRIVATE | MAP_ANONYMOUS | g_perf_pagesizes[pgsz_idx].mmap_flags, -1, 0);

	if (buf == MAP_FAILED) {
		return NULL;
	}
	if (fault) {
		memset(buf, 0xa5, size);
	}

	return buf;
}

typedef int (*perf_map_fn)(void *ctx, void *buf, size_t size, uint64_t *iova);
typedef int (*perf_unmap_fn)(void *ctx, uint64_t iova, size_t size);

static int
perf_iommufd_map(void *ctx, void *buf, size_t size, uint64_t *iova)
{
	*iova = 0;

	return iommufd_ioas_map(ctx, (uint64_t)(uintptr_t)buf, size,
				IOMMU_IOAS_MAP_READABLE | IOMMU_IOAS_MAP_WRITEABLE, iova);
}

static int
perf_iommufd_unmap(void *ctx, uint64_t iova, size_t size)
{
	return iommufd_ioas_unmap(ctx, iova, size);
}

static int
perf_type1_map(void *ctx, void *buf, size_t size, uint64_t *iova)
{
	struct vfio_iommu_type1_dma_map map = {0};

	map.argsz = sizeof(map);
	map.flags = VFIO_DMA_MAP_FLAG_READ | VFIO_DMA_MAP_FLAG_WRITE;
	map.vaddr = (uint64_t)(uintptr_t)buf;
	map.iova = PERF_TYPE1_IOVA;
	map.size = size;
	*iova = map.iova;

	return vfio_iommu_map_dma(ctx, &map) ? -errno : 0;
}

static int
perf_type1_unmap(void *ctx, uint64_t iova, size_t size)
{
	struct vfio_iommu_type1_dma_unmap unmap = {0};

	unmap.argsz = sizeof(unmap);
	unmap.iova = iova;
	unmap.size = size;

	return vfio_iommu_unmap_dma(ctx, &unmap) ? -errno : 0;
}

/**
 * Times the map and the unmap of fresh anonymous memory for each page size and mapping size up to
 * opts->max_size, with the pages faulted in and untouched
 */
static void
perf_map_rows(const struct perf_opts *opts, struct perf_sect *sect, void *ctx, perf_map_fn map,
	      perf_unmap_fn unmap)
{
	static struct perf_times times;

	for (int p = 0; p < (int)(sizeof g_perf_pagesizes / sizeof(*g_perf_pagesizes)); ++p) {
		for (size_t size = g_perf_pagesizes[p].size; size && size <= opts->max_size;
		     size = perf_size_next(size, 16, opts->max_size)) {
			for (int fault = 1; fault >= 0; --fault) {
				const char *what = "";
				int err = 0;

				perf_row_begin(sect);
				printf("pagesize: %s, size: %zu, pages: %s, ",
				       g_perf_pagesizes[p].name, size,
				       fault ? "faulted" : "untouched");
				times.count = 0;
				for (int rep = 0; rep < opts->reps && !err; ++rep) {
					void *buf = perf_anon(size, p, fault);
					uint64_t iova, t0, t1, t2;

					what = "mmap()";
					if (!buf) {
						err = -errno;
						break;
					}
					what = "map";
					t0 = perf_now_ns();
					err = map(ctx, buf, size, &iova);
					t1 = perf_now_ns();
					if (!err) {
						what = "unmap";
						err = unmap(ctx, iova, size);
					}
					t2 = perf_now_ns();
					munmap(buf, size);
					times.first[times.count] = t1 - t0;
					times.second[times.count] = t2 - t1;
					times.count += 1;
				}
				if (err) {
					perf_err_pr(what, err);
				} else {
					perf_times_pr(sect, "map", "unmap", &times);
				}
				printf("}");
			}
		}
	}
}

static void
perf_iommufd(const struct perf_opts *opts, struct perf_sect *sect)
{
	struct perf_dev dev;
	const char *what;
	int err;

	if (!opts->bdf) {
		perf_sect_skip(sect, "iommufd", NULL, "no device given", 0);
		return;
	}
	err = perf_dev_open(opts->bdf, &dev, &what);
	if (err) {
		perf_sect_skip(sect, "iommufd", opts->bdf, what, err);
		return;
	}
	perf_sect_begin(sect, "iommufd");
	perf_map_rows(opts, sect, &dev.iommufd, perf_iommufd_map, perf_iommufd_unmap);
	perf_sect_end(sect);
	perf_dev_close(&dev);
}

static void
perf_type1(const struct perf_opts *opts, struct perf_sect *sect)
{
	struct vfio_container container = {.fd = -1};
	struct vfio_group group = {.fd = -1};
	int group_id, err;

	if (!opts->bdf) {
		perf_sect_skip(sect, "type1", NULL, "no device given", 0);
		return;
	}
	err = vfio_device_get_iommu_group_id(opts->bdf, &group_id);
	if (err) {
		perf_sect_skip(sect, "type1", opts->bdf, "the IOMMU group of the device", err);
		return;
	}
	err = vfio_container_open(&container);
	if (err) {
		perf_sect_skip(sect, "type1", opts->bdf, "vfio_container_open()", err);
		return;
	}
	err = vfio_group_open(group_id, &group);
	if (err) {
		perf_sect_skip(sect, "type1", opts->bdf, "vfio_group_open()", err);
		goto out;
	}
	if (vfio_group_get_status(&group)) {
		perf_sect_skip(sect, "type1", opts->bdf, "VFIO_GROUP_GET_STATUS", -errno);
		goto out;
	}
	if (!(group.status.flags & VFIO_GROUP_FLAGS_VIABLE)) {
		perf_sect_skip(sect, "type1", opts->bdf,
			       "the IOMMU group is not viable; are all its devices on vfio-pci?",
			       0);
		goto out;
	}
	if (vfio_group_set_container(&group, &container)) {
		perf_sect_skip(sect, "type1", opts->bdf, "VFIO_GROUP_SET_CONTAINER", -errno);
		goto out;
	}
	if (vfio_set_iommu(&container, VFIO_TYPE1v2_IOMMU)) {
		perf_sect_skip(sect, "type1", opts->bdf, "VFIO_SET_IOMMU(VFIO_TYPE1v2_IOMMU)",
			       -errno);
		goto out;
	}
	perf_sect_begin(sect, "type1");
	perf_map_rows(opts, sect, &container, perf_type1_map, perf_type1_unmap);
	perf_sect_end(sect);

out:
	if (group.fd >= 0) {
		vfio_group_close(&group);
	}
	vfio_container_close(&container);
}

/**
 * Times IOMMU_IOAS_MAP_FILE and IOMMU_IOAS_UNMAP of 'size' bytes of 'fd' and prints the row
 */
static void
perf_map_file_row(const struct perf_opts *opts, struct perf_sect *sect, struct perf_dev *dev,
		  const char *source, int fd, size_t size, const char *what, int err)
{
	static struct perf_times times;

	perf_row_begin(sect);
	printf("source: %s, size: %zu, ", source, size);
	times.count = 0;
	for (int rep = 0; rep < opts->reps && !err; ++rep) {
		uint64_t iova = 0, t0, t1, t2;

		what = "IOMMU_IOAS_MAP_FILE";
		t0 = perf_now_ns();
		err = iommufd_ioas_map_file(&dev->iommufd, fd, 0, size,
					    IOMMU_IOAS_MAP_READABLE | IOMMU_IOAS_MAP_WRITEABLE,
					    &iova);
		t1 = perf_now_ns();
		if (!err) {
			what = "IOMMU_IOAS_UNMAP";
			err = iommufd_ioas_unmap(&dev->iommufd, iova, size);
		}
		t2 = perf_now_ns();
		times.first[times.count] = t1 - t0;
		times.second[times.count] = t2 - t1;
		times.count += 1;
	}
	if (err) {
		perf_err_pr(what, err);
	} else {
		perf_times_pr(sect, "map", "unmap", &times);
	}
	printf("}");
}

/**
 * Creates a memfd of 'size' bytes with its pages allocated, of hugepages when 'hugetlb' is set
 *
 * @return The memfd, or a negative errno
 */
static int
perf_memfd(size_t size, bool hugetlb)
{
	int fd = (int)syscall(SYS_memfd_create, "upcie-perf",
			      hugetlb ? MFD_HUGETLB | MFD_HUGE_2MB : 0);
	int err;

	if (fd < 0) {
		return -errno;
	}
	if (ftruncate(fd, (off_t)size) || fallocate(fd, 0, 0, (off_t)size)) {
		err = -errno;
		close(fd);
		return err;
	}

	return fd;
}

static void
perf_map_file(const struct perf_opts *opts, struct perf_sect *sect)
{
	struct vfio_region_info region = {.index = VFIO_PCI_BAR0_REGION_INDEX};
	struct perf_dev dev;
	const char *what;
	int err;

	if (!opts->bdf) {
		perf_sect_skip(sect, "map-file", NULL, "no device given", 0);
		return;
	}
	err = perf_dev_open(opts->bdf, &dev, &what);
	if (err) {
		perf_sect_skip(sect, "map-file", opts->bdf, what, err);
		return;
	}
	perf_sect_begin(sect, "map-file");

	for (size_t size = 4 * KIB; size && size <= opts->max_size;
	     size = perf_size_next(size, 16, opts->max_size)) {
		int fd = perf_memfd(size, false);

		perf_map_file_row(opts, sect, &dev, "memfd", fd, size, "memfd_create()",
				  fd < 0 ? fd : 0);
		if (fd >= 0) {
			close(fd);
		}
	}
	for (size_t size = 2 * MIB; size && size <= opts->max_size;
	     size = perf_size_next(size, 16, opts->max_size)) {
		int fd = perf_memfd(size, true);

		perf_map_file_row(opts, sect, &dev, "memfd-2MiB", fd, size,
				  "memfd_create(MFD_HUGETLB)", fd < 0 ? fd : 0);
		if (fd >= 0) {
			close(fd);
		}
	}
	for (size_t size = 4 * KIB; size && size <= opts->max_size;
	     size = perf_size_next(size, 16, opts->max_size)) {
		struct dmamem dmem = {0};
		int fd = -1;

		what = "dmamem_from_memfd()";
		err = dmamem_from_memfd(&dmem, NULL, size, 4 * KIB);
		if (!err) {
			what = "dmamem_export_udmabuf()";
			err = dmamem_export_udmabuf(&dmem, 0, size, &fd);
		}
		perf_map_file_row(opts, sect, &dev, "udmabuf", fd, size, what, err);
		if (fd >= 0) {
			close(fd);
		}
		dmamem_destroy(&dmem);
	}

	err = vfio_device_get_region_info(dev.cdev.fd, &region) ? -errno : 0;
	if (!err && !region.size) {
		err = -ENODEV;
	}
	if (!err) {
		int fd = vfio_device_bar_export_dmabuf(dev.cdev.fd, VFIO_PCI_BAR0_REGION_INDEX, 0,
						       region.size);

		err = fd < 0 ? fd : 0;
		perf_map_file_row(opts, sect, &dev, "vfio-bar0", fd, region.size,
				  "vfio_device_bar_export_dmabuf()", err);
		if (fd >= 0) {
			close(fd);
		}
	} else {
		perf_row_begin(sect);
		printf("source: vfio-bar0, ");
		perf_err_pr("VFIO_DEVICE_GET_REGION_INFO(BAR0)", err);
		printf("}");
	}
	perf_sect_end(sect);

	perf_dev_close(&dev);
}

static void
perf_heap(const struct perf_opts *opts, struct perf_sect *sect)
{
	static struct perf_times times;
	struct hostmem_config config = {0};
	struct hostmem_heap heap;
	size_t heap_size;
	int err;

	err = hostmem_config_init(&config);
	if (err) {
		perf_sect_skip(sect, "heap", NULL, "hostmem_config_init()", err);
		return;
	}
	if (opts->max_size < (size_t)config.hugepgsz) {
		perf_sect_skip(sect, "heap", NULL, "--max-size is below the hugepage size", 0);
		return;
	}
	perf_sect_begin(sect, "heap");
	for (size_t size = (size_t)config.hugepgsz; size && size <= opts->max_size;
	     size = perf_size_next(size, 4, opts->max_size)) {
		perf_row_begin(sect);
		printf("op: init, size: %zu, ", size);
		times.count = 0;
		err = 0;
		for (int rep = 0; rep < opts->reps && !err; ++rep) {
			uint64_t t0, t1, t2;

			t0 = perf_now_ns();
			err = hostmem_heap_init(&heap, size, &config);
			t1 = perf_now_ns();
			if (err) {
				break;
			}
			hostmem_heap_term(&heap);
			t2 = perf_now_ns();
			times.first[times.count] = t1 - t0;
			times.second[times.count] = t2 - t1;
			times.count += 1;
		}
		if (err) {
			perf_err_pr("hostmem_heap_init()", err);
		} else {
			perf_times_pr(sect, "init", "term", &times);
		}
		printf("}");
	}

	heap_size = 32 * MIB;
	if (opts->max_size < heap_size || (size_t)config.hugepgsz > heap_size) {
		heap_size = (size_t)config.hugepgsz;
	}
	err = hostmem_heap_init(&heap, heap_size, &config);
	if (err) {
		perf_row_begin(sect);
		printf("op: malloc, heap_size: %zu, ", heap_size);
		perf_err_pr("hostmem_heap_init()", err);
		printf("}");
		perf_sect_end(sect);
		return;
	}
	for (size_t size = 64; size <= 64 * KIB; size *= 16) {
		static void *ptrs[PERF_MALLOC_COUNT];
		int count = PERF_MALLOC_COUNT;

		while ((size_t)count * size > heap_size / 2) {
			count /= 2;
		}
		perf_row_begin(sect);
		printf("op: malloc, heap_size: %zu, size: %zu, count: %d, ", heap_size, size,
		       count);
		times.count = 0;
		err = 0;
		for (int rep = 0; rep < opts->reps && !err; ++rep) {
			uint64_t t0, t1, t2;
			int n = 0;

			t0 = perf_now_ns();
			for (; n < count; ++n) {
				ptrs[n] = hostmem_dma_malloc(&heap, size);
				if (!ptrs[n]) {
					err = -ENOMEM;
					break;
				}
			}
			t1 = perf_now_ns();
			for (int i = 0; i < n; ++i) {
				hostmem_dma_free(&heap, ptrs[i]);
			}
			t2 = perf_now_ns();
			times.first[times.count] = (t1 - t0) / count;
			times.second[times.count] = (t2 - t1) / count;
			times.count += 1;
		}
		if (err) {
			perf_err_pr("hostmem_dma_malloc()", err);
		} else {
			perf_times_pr(sect, "malloc", "free", &times);
		}
		printf("}");
	}
	perf_sect_end(sect);
	hostmem_heap_term(&heap);
}

/**
 * Times dmamem_va_to_iova() on PERF_LOOKUP_BATCHES batches of PERF_LOOKUP_BATCH addresses spread
 * over the dmamem, and prints the time of one lookup in picoseconds, so that a lookup below a
 * nanosecond does not print as zero
 */
static void
perf_lookup_row(const struct perf_opts *opts, struct perf_sect *sect, const char *kind,
		struct dmamem *dmem, const char *what, int err)
{
	static struct perf_times times;
	static void *vas[PERF_LOOKUP_BATCH];
	uint64_t state = 0x9e3779b97f4a7c15ULL;
	volatile uint64_t sink = 0;
	uint64_t median;

	perf_row_begin(sect);
	printf("kind: %s, ", kind);
	if (err) {
		perf_err_pr(what, err);
		printf("}");
		return;
	}
	for (int i = 0; i < PERF_LOOKUP_BATCH; ++i) {
		state ^= state << 13;
		state ^= state >> 7;
		state ^= state << 17;
		vas[i] = (char *)dmem->cpu_va + (state % dmem->size);
	}
	times.count = 0;
	for (int rep = 0; rep < opts->reps; ++rep) {
		uint64_t sum = 0, t0, t1;

		t0 = perf_now_ns();
		for (int b = 0; b < PERF_LOOKUP_BATCHES; ++b) {
			// The barriers make each lookup read the dmamem and its address anew, as
			// a submission does, rather than let the compiler fold the batches into
			// one
			__asm__ volatile("" ::: "memory");
			for (int i = 0; i < PERF_LOOKUP_BATCH; ++i) {
				uint64_t iova = dmamem_va_to_iova(dmem, vas[i]);

				__asm__ volatile("" : "+r"(iova));
				sum += iova;
			}
		}
		t1 = perf_now_ns();
		sink += sum;
		times.first[times.count] =
			(t1 - t0) * 1000 / ((uint64_t)PERF_LOOKUP_BATCHES * PERF_LOOKUP_BATCH);
		times.count += 1;
	}
	median = perf_median(times.first, times.count);
	printf("size: %zu, lookups: %d, ", dmem->size, PERF_LOOKUP_BATCHES * PERF_LOOKUP_BATCH);
	printf("lookup_median_ps: %" PRIu64 ", lookup_min_ps: %" PRIu64 "}", median,
	       times.first[0]);
	sect->ntimed += 1;
	(void)sink;
}

static void
perf_lookup(const struct perf_opts *opts, struct perf_sect *sect)
{
	size_t size = opts->max_size < 16 * MIB ? opts->max_size : 16 * MIB;
	struct hostmem_config config = {0};
	struct hostmem_hugepage hp = {0};
	struct perf_dev dev;
	struct dmamem dmem;
	const char *what;
	void *buf;
	int err;

	perf_sect_begin(sect, "lookup");

	size = size < 4 * KIB ? 4 * KIB : size & ~(4 * KIB - 1);
	err = dmamem_from_memfd(&dmem, NULL, size, 4 * KIB);
	perf_lookup_row(opts, sect, "memfd", &dmem, "dmamem_from_memfd()", err);
	if (!err) {
		dmamem_destroy(&dmem);
	}

	err = perf_dev_open(NULL, &dev, &what);
	if (!err) {
		buf = perf_anon(size, 0, true);
		err = buf ? dmamem_from_vaddr(&dmem, &dev.iommufd, buf, size,
					      IOMMU_IOAS_MAP_READABLE | IOMMU_IOAS_MAP_WRITEABLE,
					      0)
			  : -errno;
		perf_lookup_row(opts, sect, "vaddr", &dmem, "dmamem_from_vaddr()", err);
		if (!err) {
			dmamem_destroy(&dmem);
		}
		if (buf) {
			munmap(buf, size);
		}
		perf_dev_close(&dev);
	} else {
		perf_lookup_row(opts, sect, "vaddr", NULL, what, err);
	}

	what = "hostmem_config_init()";
	err = hostmem_config_init(&config);
	if (!err) {
		size_t hp_size = (size + config.hugepgsz - 1) & ~((size_t)config.hugepgsz - 1);

		what = "hostmem_hugepage_alloc()";
		err = hostmem_hugepage_alloc(hp_size, &hp, &config);
		if (!err) {
			err = dmamem_from_hostmem_registry(&dmem, &hp, 0);
			perf_lookup_row(opts, sect, "hostmem-lut", &dmem,
					"dmamem_from_hostmem_registry()", err);
			if (!err) {
				dmamem_destroy(&dmem);
			}
			hostmem_hugepage_free(&hp);
			perf_sect_end(sect);
			return;
		}
	}
	perf_lookup_row(opts, sect, "hostmem-lut", NULL, what, err);
	perf_sect_end(sect);
}

/**
 * The device server of the ipc section: a heap, device 0 in an IOMMU address space whose mapper
 * maps nothing, and device 1 in an address space without an IOMMU, to which clients report
 * physical addresses
 */
struct perf_ipc_srv {
	struct upcie_server srv;
	struct dmamem dmem;
	struct dmamem_heap heap;
};

static int
perf_ipc_dma_map(void *UPCIE_UNUSED(arg), int UPCIE_UNUSED(fd),
		 const struct upcie_ipc_dma_map *UPCIE_UNUSED(cmd), uint8_t UPCIE_UNUSED(aspace),
		 enum upcie_ipc_iova_policy UPCIE_UNUSED(policy), uint64_t *UPCIE_UNUSED(iova),
		 uint64_t *desc_offset, uint64_t *cookie)
{
	*desc_offset = 0;
	*cookie = 1;

	return 0;
}

static int
perf_ipc_dma_unmap(void *UPCIE_UNUSED(arg), const struct upcie_server_map *UPCIE_UNUSED(map))
{
	return 0;
}

static void
perf_ipc_srv_term(struct perf_ipc_srv *ps)
{
	upcie_server_term(&ps->srv);
	dmamem_heap_term(&ps->heap);
	dmamem_destroy(&ps->dmem);
}

static int
perf_ipc_srv_init(struct perf_ipc_srv *ps, int maps_max, const char **what)
{
	size_t desc_offset = 0;
	uint8_t none;
	int err;

	memset(ps, 0, sizeof(*ps));
	*what = "upcie_server_init()";
	err = upcie_server_init(&ps->srv);
	if (err) {
		return err;
	}
	ps->srv.maps_max = (uint32_t)maps_max;

	*what = "the server's heap";
	err = dmamem_from_memfd(&ps->dmem, NULL, PERF_IPC_HEAP_NBYTES, PERF_IPC_PAGE);
	if (!err) {
		err = dmamem_heap_init(&ps->heap, &ps->dmem, PERF_IPC_PAGE);
		if (err) {
			dmamem_destroy(&ps->dmem);
		}
	}
	if (err) {
		upcie_server_term(&ps->srv);
		return err;
	}
	err = dmamem_heap_alloc(&ps->heap, hostmem_shared_desc_nbytes(0), &desc_offset);
	if (!err) {
		err = hostmem_shared_desc_fill_arithmetic(
			dmamem_heap_at_va(&ps->heap, desc_offset), PERF_IPC_HEAP_NBYTES,
			ps->dmem.base_iova);
	}
	if (err) {
		perf_ipc_srv_term(ps);
		return err;
	}
	ps->srv.heap = &ps->heap;
	ps->srv.heap_desc_offset = desc_offset;

	ps->srv.aspaces[0].kind = UPCIE_IPC_ASPACE_KIND_IOMMUFD;
	ps->srv.aspaces[0].iova_policy = UPCIE_IPC_IOVA_POLICY_VA;
	ps->srv.aspaces[0].ioas_id = 1;
	for (uint32_t d = 0; d < 2; ++d) {
		struct upcie_server_dev *dev = &ps->srv.devs[d];

		snprintf(dev->status.bdf, sizeof(dev->status.bdf), "0000:00:0%u.0", d);
		dev->status.backend = UPCIE_IPC_BACKEND_VFIO_CDEV;
		dev->status.iommu_group = -1;
		dev->info.flags = VFIO_DEVICE_FLAGS_PCI;
		dev->info.num_regions = VFIO_PCI_NUM_REGIONS;
	}
	ps->srv.ndevs = 2;
	*what = "upcie_server_aspace_add()";
	err = upcie_server_aspace_add(&ps->srv, UPCIE_IPC_ASPACE_KIND_NONE,
				      UPCIE_IPC_IOVA_POLICY_PHYS, 0, 0, &none);
	if (!err) {
		err = upcie_server_dev_aspace(&ps->srv, 1, none);
	}
	if (err) {
		perf_ipc_srv_term(ps);
		return err;
	}
	ps->srv.ops = (struct upcie_server_aspace_ops){.dma_map = perf_ipc_dma_map,
						       .dma_unmap = perf_ipc_dma_unmap};
	ps->srv.domain = (struct upcie_server_domain){.name = "upcie-perf 1"};

	return 0;
}

/**
 * Serve at 'path' in a process of its own until it is killed; returns only in the parent
 *
 * @return the server's pid, or a negative errno
 */
static pid_t
perf_ipc_srv_fork(int maps_max, const char *path)
{
	struct perf_ipc_srv ps;
	pid_t pid, parent = getpid();
	const char *what;

	pid = fork();
	if (pid) {
		return pid < 0 ? -errno : pid;
	}
	// The server ends with the tool, also when the tool ended before the prctl()
	if (prctl(PR_SET_PDEATHSIG, SIGKILL) || (getppid() != parent)) {
		_exit(2);
	}
	if (perf_ipc_srv_init(&ps, maps_max, &what) || upcie_server_listen(&ps.srv, path)) {
		_exit(2);
	}
	for (;;) {
		struct pollfd fds[UPCIE_SERVER_CONNS_MAX + 2];
		int n = upcie_server_pollfds(&ps.srv, fds, UPCIE_SERVER_CONNS_MAX + 2);

		if ((poll(fds, (nfds_t)n, -1) < 0) && (errno != EINTR)) {
			_exit(3);
		}
		for (int i = 0; i < n; ++i) {
			if (fds[i].revents) {
				upcie_server_step(&ps.srv, fds[i].fd, fds[i].revents);
			}
		}
	}
}

enum perf_ipc_op {
	PERF_IPC_DEVICE_INFO,
	PERF_IPC_HEAP,
	PERF_IPC_DMA_MAP,
	PERF_IPC_REPORT_1,
	PERF_IPC_REPORT_512,
	PERF_IPC_NOPS,
};

static const struct {
	const char *name;
	const char *first;
	const char *second; ///< NULL for an op of one request
	uint32_t npages;
} g_perf_ipc_ops[PERF_IPC_NOPS] = {
	{"device_info", "request", NULL, 0},
	{"heap", "alloc", "free", 0},
	{"dma_map", "map", "unmap", 0},
	{"map_report", "report", "remove", 1},
	{"map_report", "report", "remove", PERF_IPC_REPORT_NPAGES_MAX},
};

/**
 * One setup of the ipc section: its clients, and what each of their threads timed
 */
struct perf_ipc_run {
	struct perf_ipc_srv *local; ///< The server in this process, or NULL
	const char *path;           ///< The socket of the server in a process of its own
	const char *dir;            ///< The directory of 'path'
	pid_t pid;                  ///< The server in a process of its own
	int nthreads;
	int shared; ///< Whether the threads share one connection under 'lock'
	uint32_t held;
	int reps;
	uint64_t iova; ///< Where the setup's mappings go, apart from those of earlier setups
	pthread_barrier_t barrier;
	pthread_mutex_t lock;
	struct upcie_ipc_conn conn;
	int memfd;
	uint64_t *first[PERF_IPC_NOPS];
	uint64_t *second[PERF_IPC_NOPS];
	int err;
	const char *what;
};

struct perf_ipc_thread {
	struct perf_ipc_run *run;
	int idx;
	struct upcie_ipc_conn conn;
	pthread_t tid;
};

static void
perf_ipc_fail(struct perf_ipc_run *run, const char *what, int err)
{
	pthread_mutex_lock(&run->lock);
	if (!run->err) {
		run->err = err;
		run->what = what;
	}
	pthread_mutex_unlock(&run->lock);
}

static int
perf_ipc_connect(struct perf_ipc_run *run, struct upcie_ipc_conn *conn, const char **what)
{
	struct upcie_ipc_attach attach;
	int err;

	if (run->local) {
		*what = "upcie_server_connect_local()";
		err = upcie_server_connect_local(&run->local->srv, conn, 0);
	} else {
		*what = "upcie_ipc_conn_open()";
		err = upcie_ipc_conn_open(conn, run->path);
	}
	if (err) {
		return err;
	}
	for (uint32_t d = 0; d < 2; ++d) {
		int heap_fd, aspace_fd;

		*what = "upcie_ipc_conn_attach()";
		err = upcie_ipc_conn_attach(conn, d, &attach, &heap_fd, &aspace_fd);
		if (heap_fd >= 0) {
			close(heap_fd);
		}
		if (aspace_fd >= 0) {
			close(aspace_fd);
		}
		if (err) {
			break;
		}
	}

	return err;
}

static void
perf_ipc_disconnect(struct perf_ipc_run *run, struct upcie_ipc_conn *conn)
{
	if (run->local) {
		upcie_server_disconnect_local(&run->local->srv, conn);
	} else {
		upcie_ipc_conn_close(conn);
	}
}

/**
 * Make 'run->held' mappings of the connection numbered 'idx', which the timed requests leave be
 */
static int
perf_ipc_hold(struct perf_ipc_run *run, struct upcie_ipc_conn *conn, int idx)
{
	for (uint32_t i = 0; i < run->held; ++i) {
		struct upcie_ipc_dma_map map = {
			.hdr = {.dev_index = 0},
			.flags = UPCIE_IPC_DMA_MAP_FLAG_READ | UPCIE_IPC_DMA_MAP_FLAG_WRITE,
			.address = run->iova + ((uint64_t)idx << 32) + i * PERF_IPC_PAGE,
			.size = PERF_IPC_PAGE,
		};
		int err = upcie_ipc_conn_dma_map(conn, &map, run->memfd);

		if (err) {
			return err;
		}
	}

	return 0;
}

/**
 * Sends the first, or with 'second' set the second, request of 'op'
 */
static int
perf_ipc_request(struct perf_ipc_run *run, struct upcie_ipc_conn *conn, int idx,
		 enum perf_ipc_op op, int second, struct upcie_ipc_map_report *rep,
		 uint64_t *state)
{
	uint8_t info[1024] = {0};
	int err;

	if (run->shared) {
		pthread_mutex_lock(&run->lock);
	}
	switch (op) {
	case PERF_IPC_DEVICE_INFO:
		err = upcie_ipc_conn_device_info(conn, 0, (struct vfio_device_info *)info,
						 sizeof(info));
		break;
	case PERF_IPC_HEAP:
		err = second ? upcie_ipc_conn_heap_free(conn, *state)
			     : upcie_ipc_conn_heap_alloc(conn, PERF_IPC_PAGE, 0, state, NULL);
		break;
	case PERF_IPC_DMA_MAP:
		if (second) {
			err = upcie_ipc_conn_dma_unmap(conn, *state);
		} else {
			struct upcie_ipc_dma_map map = {
				.flags =
					UPCIE_IPC_DMA_MAP_FLAG_READ | UPCIE_IPC_DMA_MAP_FLAG_WRITE,
				.address = run->iova + ((uint64_t)idx << 32) + (1ULL << 31),
				.size = PERF_IPC_PAGE,
			};

			if (run->shared) {
				map.address += (uint64_t)idx * PERF_IPC_PAGE;
			}
			err = upcie_ipc_conn_dma_map(conn, &map, run->memfd);
			*state = map.region;
		}
		break;
	default: {
		uint64_t *pages = (uint64_t *)(rep + 1);
		uint32_t npages = g_perf_ipc_ops[op].npages;

		memset(rep, 0, sizeof(*rep));
		rep->hdr.dev_index = 1;
		rep->kind = UPCIE_IPC_MAP_KIND_HOST;
		rep->nbytes = npages * PERF_IPC_PAGE;
		rep->iova = run->iova + ((uint64_t)idx << 32);
		if (second) {
			rep->removed = 1;
		} else {
			rep->npages = npages;
			rep->page_nbytes = PERF_IPC_PAGE;
			for (uint32_t i = 0; i < npages; ++i) {
				pages[i] = rep->iova + i * PERF_IPC_PAGE;
			}
		}
		err = upcie_ipc_conn_map_report(conn, rep);
		break;
	}
	}
	if (run->shared) {
		pthread_mutex_unlock(&run->lock);
	}

	return err;
}

static void *
perf_ipc_client(void *arg)
{
	struct perf_ipc_thread *t = arg;
	struct perf_ipc_run *run = t->run;
	struct upcie_ipc_conn *conn = run->shared ? &run->conn : &t->conn;
	struct upcie_ipc_map_report *rep;
	const char *what = "malloc()";
	int err = 0;

	rep = malloc(sizeof(*rep) + PERF_IPC_REPORT_NPAGES_MAX * sizeof(uint64_t));
	if (!rep) {
		err = -ENOMEM;
	}
	if (!err && !run->shared) {
		err = perf_ipc_connect(run, conn, &what);
		if (!err) {
			what = "holding the mappings";
			err = perf_ipc_hold(run, conn, t->idx);
		}
	}
	if (err) {
		perf_ipc_fail(run, what, err);
	}

	for (int op = 0; op < PERF_IPC_NOPS; ++op) {
		for (int r = 0; r < run->reps; ++r) {
			pthread_barrier_wait(&run->barrier);
			for (int k = 0; !run->err && (k < PERF_IPC_OPS); ++k) {
				size_t at = ((size_t)t->idx * run->reps + r) * PERF_IPC_OPS + k;
				uint64_t state = 0, t0, t1, t2;

				t0 = perf_now_ns();
				err = perf_ipc_request(run, conn, t->idx, op, 0, rep, &state);
				t1 = perf_now_ns();
				if (!err && g_perf_ipc_ops[op].second) {
					err = perf_ipc_request(run, conn, t->idx, op, 1, rep,
							       &state);
				}
				t2 = perf_now_ns();
				if (err) {
					perf_ipc_fail(run, g_perf_ipc_ops[op].name, err);
					break;
				}
				run->first[op][at] = t1 - t0;
				run->second[op][at] = t2 - t1;
			}
		}
	}

	if (!run->shared && conn->sock >= 0) {
		perf_ipc_disconnect(run, conn);
	}
	free(rep);

	return NULL;
}

/**
 * Sorts 'vals' and returns the value at 'per' percent of them
 */
static uint64_t
perf_percentile(uint64_t *vals, size_t count, int per)
{
	qsort(vals, count, sizeof(*vals), perf_cmp_u64);

	return vals[(count - 1) * (size_t)per / 100];
}

static void
perf_ipc_row(struct perf_sect *sect, const struct perf_opts *opts, struct perf_ipc_run *run,
	     enum perf_ipc_op op)
{
	size_t count = (size_t)run->nthreads * run->reps * PERF_IPC_OPS;

	perf_row_begin(sect);
	printf("mode: %s, threads: %d, connection: %s, maps_max: %d, held: %u, op: %s, ",
	       run->local ? "local" : "socket", run->nthreads, run->shared ? "shared" : "own",
	       opts->maps_max, run->held, g_perf_ipc_ops[op].name);
	if (g_perf_ipc_ops[op].npages) {
		printf("pages: %u, ", g_perf_ipc_ops[op].npages);
	}
	if (run->err) {
		perf_err_pr(run->what, run->err);
		printf("}");
		return;
	}
	printf("%s_median_ns: %" PRIu64 ", ", g_perf_ipc_ops[op].first,
	       perf_percentile(run->first[op], count, 50));
	printf("%s_p99_ns: %" PRIu64, g_perf_ipc_ops[op].first,
	       perf_percentile(run->first[op], count, 99));
	if (g_perf_ipc_ops[op].second) {
		printf(", %s_median_ns: %" PRIu64 ", ", g_perf_ipc_ops[op].second,
		       perf_percentile(run->second[op], count, 50));
		printf("%s_p99_ns: %" PRIu64, g_perf_ipc_ops[op].second,
		       perf_percentile(run->second[op], count, 99));
	}
	printf("}");
	sect->ntimed += 1;
}

/** What a SIGINT or SIGTERM during the ipc section kills and removes */
static struct {
	volatile pid_t pid;
	char path[sizeof(((struct sockaddr_un *)0)->sun_path)];
	char dir[sizeof(((struct sockaddr_un *)0)->sun_path)];
} g_perf_ipc_left;

/**
 * Runs one setup and prints a row per op
 */
static void
perf_ipc_setup(const struct perf_opts *opts, struct perf_sect *sect, struct perf_ipc_run *run)
{
	struct perf_ipc_thread threads[16];
	size_t count = (size_t)run->nthreads * run->reps * PERF_IPC_OPS;
	int started = 0, err = 0;

	run->err = 0;
	run->what = NULL;
	for (int op = 0; op < PERF_IPC_NOPS; ++op) {
		run->first[op] = calloc(count, sizeof(uint64_t));
		run->second[op] = calloc(count, sizeof(uint64_t));
		if (!run->first[op] || !run->second[op]) {
			err = -ENOMEM;
			run->what = "calloc()";
		}
	}
	if (!err && run->shared) {
		err = perf_ipc_connect(run, &run->conn, &run->what);
		if (!err) {
			run->what = "holding the mappings";
			err = perf_ipc_hold(run, &run->conn, 0);
		}
	}
	if (!err) {
		err = -pthread_barrier_init(&run->barrier, NULL, (unsigned int)run->nthreads);
		run->what = err ? "pthread_barrier_init()" : NULL;
	}
	run->err = err;
	for (int i = 0; !err && (i < run->nthreads); ++i) {
		threads[i] = (struct perf_ipc_thread){.run = run, .idx = i};
		threads[i].conn.sock = -1;
		err = -pthread_create(&threads[i].tid, NULL, perf_ipc_client, &threads[i]);
		if (err) {
			// The started threads wait at the barrier for the others; this process
			// cannot release them, so it ends, and takes the server along
			fprintf(stderr, "upcie perf: ipc: pthread_create(): %s\n", strerror(-err));
			// Before waitpid(), after which the kernel may give the pid to another
			// process
			g_perf_ipc_left.pid = 0;
			kill(run->pid, SIGKILL);
			waitpid(run->pid, NULL, 0);
			unlink(run->path);
			rmdir(run->dir);
			exit(1);
		}
		started += 1;
	}
	for (int i = 0; i < started; ++i) {
		pthread_join(threads[i].tid, NULL);
	}
	if (started) {
		pthread_barrier_destroy(&run->barrier);
	}
	if (run->shared && (run->conn.sock >= 0)) {
		perf_ipc_disconnect(run, &run->conn);
	}

	for (int op = 0; op < PERF_IPC_NOPS; ++op) {
		perf_ipc_row(sect, opts, run, op);
		free(run->first[op]);
		free(run->second[op]);
	}
}

static void
perf_ipc_on_signal(int sig)
{
	struct sigaction dfl = {.sa_handler = SIG_DFL};

	if (g_perf_ipc_left.dir[0]) {
		if (g_perf_ipc_left.pid > 0) {
			kill(g_perf_ipc_left.pid, SIGKILL);
		}
		unlink(g_perf_ipc_left.path);
		rmdir(g_perf_ipc_left.dir);
	}
	sigaction(sig, &dfl, NULL);
	raise(sig);
}

/**
 * Times requests to a server in this process, whose clients step it while they wait, as a
 * program that serves itself does, and to a server in a process of its own over a unix socket
 */
static void
perf_ipc(const struct perf_opts *opts, struct perf_sect *sect)
{
	static const struct {
		int nthreads;
		int shared;
	} clients[] = {{1, 0}, {4, 0}, {16, 0}, {4, 1}};
	// Room for "/server.sock" in a sun_path
	char dir[sizeof(((struct sockaddr_un *)0)->sun_path) - 16];
	char path[sizeof(dir) + 16];
	const char *tmp = getenv("TMPDIR");
	struct sigaction on_signal = {.sa_handler = perf_ipc_on_signal}, old_int, old_term;
	struct perf_ipc_srv local;
	struct perf_ipc_run run;
	const char *what;
	int err, memfd, seq = 0;
	pid_t pid = -1;

	memfd = memfd_create("upcie-perf-ipc", MFD_CLOEXEC);
	if ((memfd < 0) || ftruncate(memfd, PERF_IPC_PAGE)) {
		perf_sect_skip(sect, "ipc", NULL, "memfd_create()", -errno);
		if (memfd >= 0) {
			close(memfd);
		}
		return;
	}
	if (!tmp || (tmp[0] != '/') ||
	    (snprintf(dir, sizeof(dir), "%s/upcie-perf-XXXXXX", tmp) >= (int)sizeof(dir))) {
		snprintf(dir, sizeof(dir), "/tmp/upcie-perf-XXXXXX");
	}
	if (!mkdtemp(dir)) {
		perf_sect_skip(sect, "ipc", NULL, "mkdtemp()", -errno);
		close(memfd);
		return;
	}
	snprintf(path, sizeof(path), "%s/server.sock", dir);
	snprintf(g_perf_ipc_left.path, sizeof(g_perf_ipc_left.path), "%s", path);
	snprintf(g_perf_ipc_left.dir, sizeof(g_perf_ipc_left.dir), "%s", dir);
	sigemptyset(&on_signal.sa_mask);
	// A signal ignored at the start, as in a background job of a shell, stays ignored
	sigaction(SIGINT, NULL, &old_int);
	sigaction(SIGTERM, NULL, &old_term);
	if (old_int.sa_handler != SIG_IGN) {
		sigaction(SIGINT, &on_signal, NULL);
	}
	if (old_term.sa_handler != SIG_IGN) {
		sigaction(SIGTERM, &on_signal, NULL);
	}
	fflush(stdout);
	pid = perf_ipc_srv_fork(opts->maps_max, path);
	if (pid < 0) {
		perf_sect_skip(sect, "ipc", NULL, "fork()", pid);
		goto out;
	}
	g_perf_ipc_left.pid = pid;
	// The server makes its socket once it listens
	for (int i = 0; i < 5000; ++i) {
		struct upcie_ipc_conn probe;

		if (!upcie_ipc_conn_open(&probe, path)) {
			upcie_ipc_conn_close(&probe);
			break;
		}
		usleep(1000);
	}
	err = perf_ipc_srv_init(&local, opts->maps_max, &what);
	if (err) {
		perf_sect_skip(sect, "ipc", NULL, what, err);
		goto out;
	}

	perf_sect_begin(sect, "ipc");
	for (int m = 0; m < 2; ++m) {
		for (size_t c = 0; c < sizeof(clients) / sizeof(*clients); ++c) {
			// Each thread on a shared connection holds a slot for its own request
			uint32_t room = clients[c].shared ? (uint32_t)clients[c].nthreads : 1;
			uint32_t helds[] = {0, (uint32_t)opts->maps_max / 2,
					    (uint32_t)opts->maps_max - room};

			for (size_t h = 0; h < sizeof(helds) / sizeof(*helds); ++h) {
				if ((h && (helds[h] <= helds[h - 1])) ||
				    (helds[h] > (uint32_t)opts->maps_max - room)) {
					continue;
				}
				run = (struct perf_ipc_run){
					.local = m ? NULL : &local,
					.path = path,
					.dir = dir,
					.pid = pid,
					.nthreads = clients[c].nthreads,
					.shared = clients[c].shared,
					.held = helds[h],
					.reps = opts->reps,
					// A server releases a closed connection's mappings after
					// the next setup may have started
					.iova = PERF_IPC_IOVA + ((uint64_t)seq++ << 36),
					.memfd = memfd,
				};
				run.conn.sock = -1;
				pthread_mutex_init(&run.lock, NULL);
				perf_ipc_setup(opts, sect, &run);
				pthread_mutex_destroy(&run.lock);
			}
		}
	}
	perf_sect_end(sect);
	perf_ipc_srv_term(&local);

out:
	// Before waitpid(), after which the kernel may give the pid to another process
	g_perf_ipc_left.pid = 0;
	if (pid > 0) {
		kill(pid, SIGKILL);
		waitpid(pid, NULL, 0);
		unlink(path);
	}
	rmdir(dir);
	g_perf_ipc_left.dir[0] = 0;
	sigaction(SIGINT, &old_int, NULL);
	sigaction(SIGTERM, &old_term, NULL);
	close(memfd);
}

/**
 * @return 0 when every section named by --section, and with a device at least one of the iommufd,
 * type1 and map-file sections that ran, produced a timing; 1 otherwise; 2 on a usage error
 */
int
upcie_perf(int argc, char **argv)
{
	const struct {
		enum perf_section section;
		void (*run)(const struct perf_opts *opts, struct perf_sect *sect);
	} runs[] = {
		{PERF_SECTION_IOMMUFD, perf_iommufd},   {PERF_SECTION_TYPE1, perf_type1},
		{PERF_SECTION_MAP_FILE, perf_map_file}, {PERF_SECTION_HEAP, perf_heap},
		{PERF_SECTION_LOOKUP, perf_lookup},     {PERF_SECTION_IPC, perf_ipc},
	};
	int ntimed = 0, ndevice = 0, ntimed_device = 0, status = 0;
	struct perf_opts opts;
	int err = perf_parse(argc, argv, &opts);

	if (err) {
		return err > 0 ? 0 : 2;
	}

	printf("upcie_perf:\n");
	printf("  version: '%s'\n", UPCIE_VERSION);
	if (opts.bdf) {
		printf("  device: '%s'\n", opts.bdf);
	} else {
		printf("  device: ~\n");
	}
	printf("  reps: %d\n", opts.reps);
	printf("  max_size: %zu\n", opts.max_size);

	for (size_t i = 0; i < sizeof runs / sizeof(*runs); ++i) {
		struct perf_sect sect;

		if (!(opts.sections & runs[i].section)) {
			continue;
		}
		runs[i].run(&opts, &sect);
		ntimed += sect.ntimed;
		if (runs[i].section & PERF_SECTIONS_DEVICE) {
			ndevice += 1;
			ntimed_device += sect.ntimed;
		}
		if (opts.named && !sect.ntimed) {
			fprintf(stderr, "upcie perf: the section %s produced no timing\n",
				sect.name);
			status = 1;
		}
	}
	if (!ntimed) {
		fprintf(stderr, "upcie perf: no section produced a timing\n");
		status = 1;
	}
	if (opts.bdf && ndevice && !ntimed_device) {
		fprintf(stderr, "upcie perf: no section produced a timing of the device at %s\n",
			opts.bdf);
		status = 1;
	}

	return status;
}

#include <upcie/upcie.h>

int
main(int argc, char **argv)
{
	struct pci_func func = {0};
	int err, fd;

	if (argc < 2) {
		printf("usage: %s dddd:BB:DD.FF\n", argv[0]);
		return EINVAL;
	}

	err = pci_func_open(argv[1], &func);
	if (err) {
		perror("pci_function_open");
		return -err;
	}

	pci_func_pr(&func);

	for (int id = 0; id < PCI_NBARS; ++id) {
		err = pci_bar_map(func.bdf, id, &func.bars[id]);
		if (err && (errno != ENOENT)) {
			perror("pci_bar_map");
			return errno;
		}
		if (!err && !(fcntl(func.bars[id].fd, F_GETFD) & FD_CLOEXEC)) {
			printf("FAILED: the fd of BAR%d is open without FD_CLOEXEC\n", id);
			pci_func_close(&func);
			return EXIT_FAILURE;
		}

		pci_bar_pr(&func.bars[id]);
	}

	pci_func_close(&func);

	fd = pci_config_open(func.bdf);
	if (fd < 0) {
		printf("FAILED: pci_config_open(%s); err(%d)\n", func.bdf, fd);
		return EXIT_FAILURE;
	}
	if (!(fcntl(fd, F_GETFD) & FD_CLOEXEC)) {
		printf("FAILED: the fd of pci_config_open() is open without FD_CLOEXEC\n");
		close(fd);
		return EXIT_FAILURE;
	}
	close(fd);

	return 0;
}

/*
 * pci.h is included without upcie.h here, after _GNU_SOURCE and the libc headers it uses, as by a
 * consumer that includes pci.h alone; anything else pci.h needs it has to include itself.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <upcie/pci.h>

int
func_printer(struct pci_func *func, void *callback_arg)
{
	(void)callback_arg; ///< For compiler-warnings...

	pci_func_pr(func);

	return PCI_SCAN_ACTION_RELEASE_FUNC;
}

int
main(void)
{
	int err;

	err = pci_scan(func_printer, NULL);
	if (err) {
		perror("pci_scan()");
	}

	return -err;
}

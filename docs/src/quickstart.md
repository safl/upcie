# Quickstart

uPCIe is header-only, so there is nothing to build or link for the library
itself. Add the `include/` directory to your compiler's include path and
include the umbrella header:

```c
#include <upcie/upcie.h>
```

Compile your program against it:

```bash
gcc -std=c11 -Iinclude my_driver.c -o my_driver
```

Include only what you need instead of the umbrella when you want tight control
over which toolchain and UAPI headers are pulled in, for example
`#include <upcie/pci.h>` together with `#include <upcie/mmio.h>`.

uPCIe has no device drivers. xNVMe has the NVMe driver built on uPCIe, and
`tests/nvme_min.h` is the minimal NVMe driver that uPCIe's tests use to make a
controller do DMA.

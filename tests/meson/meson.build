# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

# A consumer of uPCIe, built by check.sh against an installed uPCIe and through a wrap of the checkout
project('upcie-consumer', 'c', default_options: ['c_std=gnu11', 'warning_level=2', 'werror=true'])

upcie_dep = dependency('upcie')
incdir = upcie_dep.get_variable(pkgconfig: 'includedir', internal: 'includedir')
assert(import('fs').is_file(incdir / 'upcie' / 'upcie.h'), 'includedir of upcie holds no upcie/upcie.h')

executable('consumer', 'consumer.c', dependencies: upcie_dep)

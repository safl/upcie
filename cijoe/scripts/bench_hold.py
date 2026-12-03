"""
Take or give back the target's busy marker
==========================================

Lab hosts are shared, and the workflows of other projects mark a host they use
with a file /run/<name>-busy. This fails when any such marker exists, and
otherwise writes upcie.bench.marker. With release set to true it removes
upcie.bench.marker. A claim in dibs is still the operator's to make; this only
keeps two workflows from measuring at once.

Retargetable: True
------------------
"""

import logging as log
from argparse import ArgumentParser


def add_args(parser: ArgumentParser):
    parser.add_argument("--release", default="false", help="true to remove the marker")


def main(args, cijoe):
    marker = cijoe.getconf("upcie.bench.marker", "/run/upcie-bench-busy")

    if str(args.release).lower() == "true":
        err, _ = cijoe.run(f"rm -f {marker}")
        return err

    err, state = cijoe.run("ls /run/*busy 2>/dev/null || true")
    if err:
        return err
    held = state.output().split()
    if held:
        log.error(f"the target is marked busy: {' '.join(held)}")
        return 1

    err, _ = cijoe.run(f"echo upcie-bench > {marker}")
    return err

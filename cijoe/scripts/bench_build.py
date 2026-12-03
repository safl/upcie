"""
Build the benchmarks of docs/design/bench on the target
========================================================

Copies include/, example/ and docs/design/bench/ from the checkout that
upcie.repository.path names, as they are checked out, to upcie.bench.workdir on
the target, and builds mediate_nvme, mediate_bench and ipc_bench there with gcc.
artifacts/build.txt records the commit, how many tracked files differ from it,
and the compiler.

Retargetable: True
------------------
"""

import logging as log
import tempfile
from pathlib import Path

SOURCES = ["include", "example", "docs/design/bench"]
CFLAGS = "-O2 -Wall -Wextra -Werror -Wno-format-overflow -Iinclude"


def main(args, cijoe):
    repo = cijoe.getconf("upcie.repository.path")
    workdir = cijoe.getconf("upcie.bench.workdir", "/tmp/upcie-bench")
    artifacts = Path(cijoe.output_path) / "artifacts"
    artifacts.mkdir(parents=True, exist_ok=True)

    lines = []
    for label, cmd in [
        ("commit", "git rev-parse HEAD"),
        ("describe", "git describe --always --dirty"),
        ("modified", "git status --porcelain --untracked-files=no | wc -l"),
    ]:
        err, state = cijoe.run_local(cmd, cwd=repo)
        if err:
            log.error(f"cmd({cmd}), err({err})")
            return err
        lines.append(f"{label}: {state.output().strip()}")

    with tempfile.TemporaryDirectory() as tmp:
        tgz = Path(tmp) / "upcie-bench-src.tgz"
        err, _ = cijoe.run_local(f"tar czf {tgz} {' '.join(SOURCES)}", cwd=repo)
        if err:
            return err
        err, _ = cijoe.run(f"rm -rf {workdir} && mkdir -p {workdir}")
        if err:
            return err
        if not cijoe.put(str(tgz), f"{workdir}/upcie-bench-src.tgz"):
            log.error("put(upcie-bench-src.tgz) failed")
            return 1

    commands = [
        "tar xzf upcie-bench-src.tgz && rm upcie-bench-src.tgz",
        f"gcc {CFLAGS} -o mediate_nvme docs/design/bench/mediate_nvme.c -lpthread",
        f"gcc {CFLAGS} -o mediate_bench docs/design/bench/mediate_bench.c",
        f"gcc {CFLAGS} -o ipc_bench docs/design/bench/ipc_bench.c",
    ]
    for cmd in commands:
        err, _ = cijoe.run(cmd, cwd=workdir)
        if err:
            log.error(f"cmd({cmd}), err({err})")
            return err

    err, state = cijoe.run("gcc --version | head -1")
    if err:
        return err
    lines.append(f"compiler: {state.output().strip()}")
    lines.append(f"cflags: {CFLAGS}")

    (artifacts / "build.txt").write_text("\n".join(lines) + "\n")

    return 0

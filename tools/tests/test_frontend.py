#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""
Run the upcie front-end against an exec path and an extension directory of its own

Usage: test_frontend.py <upcie> <builtin>...

The built-ins are those tools/meson.build lists, in the order of g_cli_builtins in tools/upcie.c.
"""
import os
import re
import resource
import shutil
import stat
import struct
import subprocess
import sys
import tempfile


def run(upcie, args, env, timeout=None):
    try:
        return subprocess.run(
            [upcie] + args, env=env, capture_output=True, text=True, check=False, timeout=timeout
        )
    except subprocess.TimeoutExpired as exc:
        return subprocess.CompletedProcess(exc.cmd, -1, str(exc.stdout), str(exc.stderr))


def program(directory, name, text):
    path = os.path.join(directory, name)
    with open(path, "w", encoding="utf-8") as prog:
        prog.write(text)
    os.chmod(path, 0o755)
    return path


def check(what, cond, proc=None):
    if cond:
        print(f"PASS: {what}")
        return 0
    print(f"FAIL: {what}")
    if proc is not None:
        print(f"  exit {proc.returncode}\n  stdout: {proc.stdout!r}\n  stderr: {proc.stderr!r}")
    return 1


def env_modlist_has(path, file):
    """Return whether 'file' is in the module list 'path', or None when it cannot be read"""
    try:
        with open(path, encoding="utf-8") as mods:
            return any(f"/{file}.ko" in line.split(":")[0] for line in mods)
    except OSError:
        return None


def env_host_mismatches(doc):
    """Return the items of 'upcie env' that differ from the values Python reads on this host"""
    bad = []

    with open("/proc/cmdline", encoding="utf-8") as cmdline:
        want = [
            t for t in cmdline.read().split() if t.startswith(("iommu", "intel_iommu", "amd_iommu"))
        ]
    if doc["iommu"]["cmdline"] != want:
        bad.append(f"iommu.cmdline {doc['iommu']['cmdline']!r}, want {want!r}")

    want = None
    path = "/sys/module/vfio/parameters/enable_unsafe_noiommu_mode"
    if os.path.exists(path):
        with open(path, encoding="utf-8") as val:
            want = val.read().startswith("Y")
    if doc["vfio_noiommu"] != want:
        bad.append(f"vfio_noiommu {doc['vfio_noiommu']!r}, want {want!r}")

    release = os.uname().release
    for name, file in [
        ("vfio_pci", "vfio-pci"),
        ("uio_pci_generic", "uio_pci_generic"),
        ("dmabuf_import", "dmabuf_import"),
        ("iommu_map_pa", "iommu_map_pa"),
    ]:
        dep = env_modlist_has(f"/lib/modules/{release}/modules.dep", file)
        builtin = env_modlist_has(f"/lib/modules/{release}/modules.builtin", file)
        unreadable = dep is None or builtin is None
        want = "builtin" if builtin else (True if dep else (None if unreadable else False))
        mod = doc["modules"][name]
        if mod["available"] != want:
            bad.append(f"modules.{name}.available {mod['available']!r}, want {want!r}")
        if ("hint" in mod) != (not mod["loaded"] and not builtin):
            bad.append(f"modules.{name}.hint with loaded {mod['loaded']!r}")

    pools = doc["hugepages"]["pools"]
    if ("hint" in doc["hugepages"]) != (bool(pools) and not any(p["total"] for p in pools)):
        bad.append("hugepages.hint")

    with open("/proc/self/mounts", "rb") as mounts:
        mounted = any(line.split(b" ")[2] == b"hugetlbfs" for line in mounts)
    if ("hint" in doc["hugetlbfs"]) == mounted:
        bad.append("hugetlbfs.hint")

    soft, hard = resource.getrlimit(resource.RLIMIT_MEMLOCK)
    for key, val in [("soft", soft), ("hard", hard)]:
        want = "unlimited" if val == resource.RLIM_INFINITY else val
        if doc["memlock"][key] != want:
            bad.append(f"memlock.{key} {doc['memlock'][key]!r}, want {want!r}")
    if ("hint" in doc["memlock"]) != (soft != resource.RLIM_INFINITY and os.geteuid() != 0):
        bad.append("memlock.hint")

    return bad


def perf_sections_ok(stdout):
    """Return whether each section of 'upcie perf' is a mapping of 'rows' and maybe 'skipped'"""
    names = ["iommufd", "type1", "map-file", "heap", "lookup"]
    try:
        import yaml  # pylint: disable=import-outside-toplevel
    except ImportError:
        return all(f"\n  {name}:\n" in stdout for name in names) and "    rows:" in stdout
    doc = yaml.safe_load(stdout)["upcie_perf"]
    for name in names:
        sect = doc.get(name)
        if not isinstance(sect, dict) or not isinstance(sect.get("rows"), list):
            return False
        if set(sect) - {"rows", "skipped"} or ("skipped" in sect and sect["rows"]):
            return False
    return True


def main():
    upcie, builtins = sys.argv[1], sys.argv[2:]
    fails = 0

    doc = os.environ.get("UPCIE_CLI_DOC")
    if doc:
        with open(doc, encoding="utf-8") as page:
            sections = re.findall(r"^## upcie (\S+)$", page.read(), re.MULTILINE)
        fails += check(
            f"{os.path.basename(doc)} has one section for each built-in",
            sorted(sections) == sorted(builtins),
        )

    with tempfile.TemporaryDirectory() as tmp:
        execdir = os.path.join(tmp, "libexec")
        extdir = os.path.join(tmp, "extensions")
        os.mkdir(execdir, 0o755)
        os.mkdir(extdir, 0o755)
        os.chmod(execdir, 0o755)
        os.chmod(extdir, 0o755)
        env = dict(os.environ, UPCIE_EXEC_PATH=execdir, UPCIE_EXTENSION_DIR=extdir)

        proc = run(upcie, ["--list-cmds"], dict(env, UPCIE_EXEC_PATH=os.path.join(tmp, "none")))
        fails += check(
            "--list-cmds prints the built-ins, and only them, without an exec path",
            proc.returncode == 0 and proc.stdout.split() == builtins,
            proc,
        )
        if doc:
            with open(doc, encoding="utf-8") as page:
                shown = re.search(
                    r"`upcie` without arguments prints the overview:\n\n```text\n(.*?)```",
                    page.read(),
                    re.S,
                )
            proc = run(upcie, [], dict(env, UPCIE_EXEC_PATH=os.path.join(tmp, "none")))
            fails += check(
                f"{os.path.basename(doc)} shows the overview that upcie prints without arguments",
                shown is not None and proc.returncode == 0 and proc.stdout == shown.group(1),
                proc,
            )

        version = os.environ.get("UPCIE_VERSION")
        if doc and version:
            with open(doc, encoding="utf-8") as page:
                shown = re.findall(r"^  version: '([^']*)'$", page.read(), re.MULTILINE)
            fails += check(
                f"{os.path.basename(doc)} shows the version of upcie in the upcie perf sample",
                shown == [version],
            )
        if version:
            proc = run(upcie, ["--version"], env)
            fails += check(
                "--version prints the version of upcie",
                proc.returncode == 0 and proc.stdout == f"upcie {version}\n",
                proc,
            )
        overview = run(upcie, [], env)
        for opt in ["--help", "-h"]:
            proc = run(upcie, [opt], env)
            fails += check(
                f"{opt} prints the overview",
                proc.returncode == 0 and proc.stdout == overview.stdout,
                proc,
            )
        proc = run(upcie, ["env", "--help"], env)
        fails += check(
            "'upcie env --help' prints the usage and exits 0",
            proc.returncode == 0 and proc.stdout.startswith("Usage: upcie env"),
            proc,
        )

        program(execdir, "upcie-hello", '#!/bin/sh\necho "hello $*"\n')
        with open(os.path.join(extdir, "hello.extension"), "w", encoding="utf-8") as ext:
            ext.write("# a comment\nsection=host\ndescription=Say hello\x1b[31m\n")
        os.chmod(os.path.join(extdir, "hello.extension"), 0o644)

        proc = run(upcie, ["hello", "a", "b"], env)
        fails += check(
            "a program on the exec path runs as 'upcie <name>' with its arguments",
            proc.returncode == 0 and proc.stdout.strip() == "hello a b",
            proc,
        )

        program(execdir, "upcie-foo_bar", "#!/bin/sh\necho underscore\n")
        program(execdir, "upcie-foo-baz", "#!/bin/sh\necho dash\n")
        listed = run(upcie, ["--list-cmds"], env).stdout.split()
        proc = run(upcie, ["foo_bar"], env)
        dashed = run(upcie, ["foo_baz"], env)
        fails += check(
            "a program runs by the name that --list-cmds prints, and a name with '-' runs with '_'",
            "foo_bar" in listed
            and proc.returncode == 0
            and proc.stdout.strip() == "underscore"
            and dashed.returncode == 0
            and dashed.stdout.strip() == "dash",
            proc,
        )
        os.remove(os.path.join(execdir, "upcie-foo_bar"))
        os.remove(os.path.join(execdir, "upcie-foo-baz"))

        seconddir = os.path.join(tmp, "libexec2")
        os.mkdir(seconddir, 0o755)
        os.chmod(seconddir, 0o755)
        program(seconddir, "upcie-second", "#!/bin/sh\necho second\n")
        program(seconddir, "upcie-hello", "#!/bin/sh\necho shadowed\n")
        two = dict(env, UPCIE_EXEC_PATH=f"{execdir}:{seconddir}")
        proc = run(upcie, ["second"], two)
        hello = run(upcie, ["hello"], two)
        listed = run(upcie, ["--list-cmds"], two).stdout.split()
        fails += check(
            "a program runs from the second directory of the exec path, and a program in both "
            "directories runs from the first and is listed once",
            proc.returncode == 0
            and proc.stdout.strip() == "second"
            and hello.stdout.strip() == "hello"
            and listed.count("hello") == 1
            and "second" in listed,
            proc,
        )

        longname = "n" * 80
        program(execdir, f"upcie-{longname}", "#!/bin/sh\n")
        proc = run(upcie, [], env)
        fails += check(
            "the overview prints a command name of 80 characters in full",
            proc.returncode == 0 and f"upcie {longname} " in proc.stdout,
            proc,
        )
        os.remove(os.path.join(execdir, f"upcie-{longname}"))

        realdir = os.path.join(tmp, "real")
        os.mkdir(realdir, 0o755)
        os.chmod(realdir, 0o755)
        where = program(realdir, "where.sh", '#!/bin/sh\necho "$0"\n')
        os.symlink(where, os.path.join(execdir, "upcie-where"))
        proc = run(upcie, ["where"], env)
        fails += check(
            "a program runs by its resolved path, which a script reads from $0",
            proc.returncode == 0 and proc.stdout.strip() == os.path.realpath(where),
            proc,
        )
        os.remove(os.path.join(execdir, "upcie-where"))

        proc = run(upcie, [], env)
        fails += check(
            "the overview lists an extension under its section, without control characters",
            proc.returncode == 0
            and "Set up the host:" in proc.stdout
            and "upcie hello" in proc.stdout
            and "Say hello[31m" in proc.stdout
            and "\x1b" not in proc.stdout,
            proc,
        )

        proc = run(upcie, ["--list-cmds"], env)
        fails += check(
            "--list-cmds prints the programs on the exec path after the built-ins",
            proc.returncode == 0 and proc.stdout.split() == builtins + ["hello"],
            proc,
        )

        shadow = os.path.join(execdir, f"upcie-{builtins[0]}")
        program(execdir, f"upcie-{builtins[0]}", "#!/bin/sh\necho shadowed\n")
        listed = run(upcie, ["--list-cmds"], env)
        proc = run(upcie, [builtins[0], "--help"], env)
        overview = run(upcie, [], env)
        rows = [
            line
            for line in overview.stdout.splitlines()
            if line.split()[:2] == ["upcie", builtins[0]]
        ]
        fails += check(
            "a program named like a built-in is neither listed nor run",
            listed.stdout.split() == builtins + ["hello"]
            and len(rows) == 1
            and "shadowed" not in proc.stdout,
            overview,
        )
        os.remove(shadow)

        program(execdir, "upcie-plain", "#!/bin/sh\n")
        program(execdir, "upcie-odd", "#!/bin/sh\n")
        with open(os.path.join(extdir, "odd.extension"), "w", encoding="utf-8") as ext:
            ext.write("section=nosuch\ndescription=Odd one\n")
        os.chmod(os.path.join(extdir, "odd.extension"), 0o644)
        names = run(upcie, ["--list-cmds"], env).stdout.split()
        proc = run(upcie, [], env)
        fails += check(
            "the overview lists every command --list-cmds prints",
            proc.returncode == 0
            and names
            and all(f"  upcie {name} " in proc.stdout for name in names),
            proc,
        )
        fails += check(
            "the overview lists a program without a known section under Other commands",
            "\nOther commands:\n" in proc.stdout
            and proc.stdout.index("Other commands:") < proc.stdout.index("upcie odd ")
            and "Odd one" in proc.stdout,
            proc,
        )
        program(execdir, "upcie-srv", "#!/bin/sh\n")
        with open(os.path.join(extdir, "srv.extension"), "w", encoding="utf-8") as ext:
            ext.write("section=serve\ndescription=Serve one\n")
        os.chmod(os.path.join(extdir, "srv.extension"), 0o644)
        proc = run(upcie, [], env)
        other = proc.stdout.find("Other commands:")
        fails += check(
            "the overview lists a serve extension under Serve devices, and a host extension only "
            "under its own section",
            proc.returncode == 0
            and "\nServe devices:\n" in proc.stdout
            and proc.stdout.index("Serve devices:") < proc.stdout.index("upcie srv ")
            and proc.stdout.count("upcie srv ") == 1
            and proc.stdout.index("upcie srv ") < other
            and proc.stdout.count("upcie hello ") == 1
            and proc.stdout.index("Set up the host:")
            < proc.stdout.index("upcie hello ")
            < proc.stdout.index("Serve devices:"),
            proc,
        )
        os.remove(os.path.join(execdir, "upcie-srv"))
        os.remove(os.path.join(extdir, "srv.extension"))

        os.mkdir(os.path.join(execdir, "upcie-dir"), 0o755)
        listed = run(upcie, ["--list-cmds"], env).stdout.split()
        proc = run(upcie, ["dir"], env)
        fails += check(
            "a directory named upcie-<name> on the exec path is neither listed nor run",
            "dir" not in listed and proc.returncode != 0 and "no command 'dir'" in proc.stderr,
            proc,
        )
        os.rmdir(os.path.join(execdir, "upcie-dir"))

        argv0 = os.environ.get("UPCIE_TEST_ARGV0")
        if argv0:
            shutil.copy(argv0, os.path.join(execdir, "upcie-argv0"))
            os.chmod(os.path.join(execdir, "upcie-argv0"), 0o755)
            proc = run(upcie, ["argv0"], env)
            fails += check(
                "a program runs with 'upcie <name>' as its argv[0]",
                proc.returncode == 0 and proc.stdout == "upcie argv0\n",
                proc,
            )
            os.remove(os.path.join(execdir, "upcie-argv0"))

        proc = run(upcie, [], env)
        fails += check(
            "the overview lists the options",
            all(
                f"\n  {opt} " in proc.stdout
                for opt in ["--help", "--version", "--exec-path", "--list-cmds[=test]"]
            ),
            proc,
        )
        os.remove(os.path.join(execdir, "upcie-plain"))
        os.remove(os.path.join(execdir, "upcie-odd"))

        program(execdir, "upcie-test-one", "#!/bin/sh\necho one\n")
        proc = run(upcie, ["test"], env)
        fails += check(
            "'upcie test' lists the test programs",
            proc.returncode == 0 and "upcie test one" in proc.stdout,
            proc,
        )
        proc = run(upcie, ["test", "one"], env)
        fails += check(
            "'upcie test <name>' runs upcie-test-<name>",
            proc.returncode == 0 and proc.stdout.strip() == "one",
            proc,
        )
        proc = run(upcie, ["--list-cmds=test"], env)
        fails += check(
            "--list-cmds=test prints the test programs",
            proc.returncode == 0 and proc.stdout.split() == ["one"],
            proc,
        )
        proc = run(upcie, ["--list-cmds"], env)
        overview = run(upcie, [], env)
        fails += check(
            "--list-cmds and the overview do not print the test programs",
            proc.returncode == 0
            and "test-one" not in proc.stdout.split()
            and "test-one" not in overview.stdout,
            overview,
        )
        manydir = os.path.join(tmp, "many")
        os.mkdir(manydir, 0o755)
        os.chmod(manydir, 0o755)
        tests = [f"t{i:03}" for i in range(300)]
        progs = [f"p{i:03}" for i in range(300)]
        for name in tests:
            program(manydir, f"upcie-test-{name}", "#!/bin/sh\n")
        for name in progs:
            program(manydir, f"upcie-{name}", "#!/bin/sh\n")
        many = dict(env, UPCIE_EXEC_PATH=manydir)
        listed = run(upcie, ["--list-cmds"], many)
        listed_tests = run(upcie, ["--list-cmds=test"], many)
        proc = run(upcie, [], many)
        fails += check(
            "--list-cmds, --list-cmds=test and the overview list 300 programs and 300 tests",
            listed.stdout.split() == builtins + progs
            and listed_tests.stdout.split() == tests
            and all(f"upcie {name} " in proc.stdout for name in progs),
            proc,
        )
        for opt in ["--help", "-h"]:
            proc = run(upcie, ["test", opt], env)
            fails += check(
                f"'upcie test {opt}' lists the test programs",
                proc.returncode == 0 and "upcie test one" in proc.stdout,
                proc,
            )

        os.chmod(execdir, 0o777 | stat.S_ISVTX)
        proc = run(upcie, ["hello"], env)
        fails += check(
            "a program in a directory every user can write is not run",
            proc.returncode == 1 and "writable by every user" in proc.stderr,
            proc,
        )
        os.chmod(execdir, 0o755)

        shared = os.path.join(tmp, "shared")
        os.mkdir(shared)
        os.chmod(shared, 0o777)
        shared_exec = os.path.join(shared, "libexec")
        os.mkdir(shared_exec, 0o755)
        os.chmod(shared_exec, 0o755)
        program(shared_exec, "upcie-hello", '#!/bin/sh\necho "hello $*"\n')
        proc = run(upcie, ["hello"], dict(env, UPCIE_EXEC_PATH=shared_exec))
        fails += check(
            "a program under a directory every user can write is not run",
            proc.returncode == 1 and f"'{shared}' is writable by every user" in proc.stderr,
            proc,
        )
        os.symlink(execdir, os.path.join(shared, "link"))
        proc = run(upcie, ["hello"], dict(env, UPCIE_EXEC_PATH=os.path.join(shared, "link")))
        fails += check(
            "a program named through a directory every user can write is not run",
            proc.returncode == 1 and f"'{shared}' is writable by every user" in proc.stderr,
            proc,
        )
        os.chmod(shared, 0o777 | stat.S_ISVTX)
        proc = run(upcie, ["hello", "a"], dict(env, UPCIE_EXEC_PATH=shared_exec))
        fails += check(
            "a program under a sticky directory every user can write runs",
            proc.returncode == 0 and proc.stdout.strip() == "hello a",
            proc,
        )
        os.chmod(shared, 0o755)

        os.chmod(os.path.join(execdir, "upcie-hello"), 0o757)
        proc = run(upcie, ["hello"], env)
        fails += check(
            "a program every user can write is not run",
            proc.returncode == 1 and "writable by every user" in proc.stderr,
            proc,
        )
        os.chmod(os.path.join(execdir, "upcie-hello"), 0o755)

        open_dir = os.path.join(tmp, "open")
        os.mkdir(open_dir)
        os.chmod(open_dir, 0o777)
        os.symlink(
            program(open_dir, "target", "#!/bin/sh\necho linked\n"),
            os.path.join(execdir, "upcie-linked"),
        )
        proc = run(upcie, ["linked"], env)
        fails += check(
            "a symbolic link to a program in a directory every user can write is not run",
            proc.returncode == 1 and f"'{open_dir}' is writable by every user" in proc.stderr,
            proc,
        )
        os.remove(os.path.join(execdir, "upcie-linked"))

        chained = program(realdir, "chained.sh", "#!/bin/sh\necho chained\n")
        os.symlink(chained, os.path.join(open_dir, "mid"))
        os.symlink(os.path.join(open_dir, "mid"), os.path.join(execdir, "upcie-chain"))
        proc = run(upcie, ["chain"], env)
        fails += check(
            "a program behind a symbolic link in a directory every user can write is not run",
            proc.returncode == 1 and f"'{open_dir}' is writable by every user" in proc.stderr,
            proc,
        )
        os.remove(os.path.join(execdir, "upcie-chain"))
        os.symlink(realdir, os.path.join(open_dir, "sub"))
        os.symlink(
            os.path.join(open_dir, "sub", "chained.sh"), os.path.join(execdir, "upcie-chain")
        )
        proc = run(upcie, ["chain"], env)
        fails += check(
            "a program named through a symbolic link in a directory every user can write is not"
            " run",
            proc.returncode == 1 and f"'{open_dir}' is writable by every user" in proc.stderr,
            proc,
        )
        os.remove(os.path.join(execdir, "upcie-chain"))
        os.symlink(chained, os.path.join(realdir, "mid"))
        os.symlink(os.path.join(realdir, "mid"), os.path.join(execdir, "upcie-chain"))
        proc = run(upcie, ["chain"], env)
        fails += check(
            "a program behind two symbolic links in directories of the user runs",
            proc.returncode == 0 and proc.stdout.strip() == "chained",
            proc,
        )
        os.remove(os.path.join(execdir, "upcie-chain"))

        esc_dir = os.path.join(tmp, "esc\x1b[31m\u009b\udc9bdir")
        os.mkdir(esc_dir)
        os.symlink(
            program(esc_dir, "prog", "#!/bin/sh\necho escaped\n"),
            os.path.join(execdir, "upcie-esc"),
        )
        os.chmod(esc_dir, 0o777)
        proc = run(upcie, ["esc"], env)
        fails += check(
            "the reason for not running a program has no control character of a directory's name",
            proc.returncode == 1
            and "esc?[31m??dir' is writable by every user" in proc.stderr
            and "\x1b" not in proc.stderr
            and "\u009b" not in proc.stderr,
            proc,
        )
        os.remove(os.path.join(execdir, "upcie-esc"))

        # fuse-overlayfs mounts without root where /dev/fuse is usable; build-linux's
        # containers have no /dev/fuse
        fuse = shutil.which("fuse-overlayfs")
        fusermount = shutil.which("fusermount3") or shutil.which("fusermount")
        if fuse and fusermount and os.access("/dev/fuse", os.R_OK | os.W_OK):
            lower = os.path.join(tmp, "fuse-lower")
            mnt = os.path.join(tmp, "fuse-mnt")
            for d in [lower, mnt, os.path.join(tmp, "fuse-upper"), os.path.join(tmp, "fuse-work")]:
                os.mkdir(d, 0o755)
                os.chmod(d, 0o755)
            program(lower, "upcie-onfuse", "#!/bin/sh\necho on-fuse\n")
            mounted = subprocess.run(
                [
                    fuse,
                    "-o",
                    f"lowerdir={lower},upperdir={tmp}/fuse-upper,workdir={tmp}/fuse-work",
                    mnt,
                ],
                capture_output=True,
            )
            if mounted.returncode == 0:
                proc = run(upcie, ["onfuse"], dict(env, UPCIE_EXEC_PATH=mnt))
                subprocess.run([fusermount, "-u", mnt], capture_output=True)
                fails += check(
                    "a program on a FUSE file system is not run",
                    proc.returncode == 1 and "is on a FUSE file system" in proc.stderr,
                    proc,
                )
            else:
                print("SKIP: a program on a FUSE file system: fuse-overlayfs did not mount")
        else:
            print("SKIP: a program on a FUSE file system: no fuse-overlayfs or /dev/fuse")

        os.mkdir(os.path.join(execdir, "upcie-.."), 0o755)
        program(os.path.join(execdir, "upcie-.."), "x", "#!/bin/sh\necho escaped\n")
        proc = run(upcie, ["../x"], env)
        fails += check(
            "a command with a '/' in its name is not run",
            proc.returncode == 1 and "escaped" not in proc.stdout,
            proc,
        )
        shutil.rmtree(os.path.join(execdir, "upcie-.."))

        program(execdir, "upcie-esc\x1bname", "#!/bin/sh\n")
        proc = run(upcie, ["--list-cmds"], env)
        fails += check(
            "--list-cmds does not print a program with a control character in its name",
            proc.returncode == 0 and "esc" not in proc.stdout,
            proc,
        )
        os.remove(os.path.join(execdir, "upcie-esc\x1bname"))

        program(execdir, "upcie-raw\udc9bname", "#!/bin/sh\n")
        proc = subprocess.run([upcie, "--list-cmds"], env=env, capture_output=True, check=False)
        fails += check(
            "--list-cmds does not print a program with a raw C1 byte in its name",
            proc.returncode == 0 and b"raw" not in proc.stdout,
            proc,
        )
        os.remove(os.path.join(execdir, "upcie-raw\udc9bname"))

        hello_ext = os.path.join(extdir, "hello.extension")
        with open(hello_ext, "w", encoding="utf-8") as ext:
            ext.write("section=host\ndescription=Say\u009b2Jhello\n")
        proc = subprocess.run([upcie], env=env, capture_output=True, check=False)
        fails += check(
            "the overview prints a description without its C1 control character",
            proc.returncode == 0
            and b"Say2Jhello" in proc.stdout
            and b"\xc2\x9b" not in proc.stdout,
            proc,
        )
        os.chmod(hello_ext, 0o666)
        proc = run(upcie, [], env)
        fails += check(
            "an extension file every user can write is not read",
            proc.returncode == 0
            and "Say" not in proc.stdout
            and proc.stderr.count(f"not reading '{hello_ext}'") == 1,
            proc,
        )
        os.chmod(hello_ext, 0o644)

        with open(hello_ext, encoding="utf-8") as ext:
            hello_text = ext.read()
        os.remove(hello_ext)
        os.mkfifo(hello_ext, 0o644)
        proc = run(upcie, [], env, timeout=10)
        fails += check(
            "an extension file that is a FIFO is not opened for reading",
            proc.returncode == 0
            and proc.stderr.count(f"not reading '{hello_ext}': not a regular file") == 1,
            proc,
        )
        os.remove(hello_ext)
        with open(hello_ext, "w", encoding="utf-8") as ext:
            ext.write(hello_text)
        os.chmod(hello_ext, 0o644)

        other_gid = None
        if os.geteuid() == 0:
            other_gid = 54321
        else:
            other_gid = next((g for g in os.getgroups() if g != os.getegid()), None)
        if other_gid is not None:
            group_env = {k: v for k, v in env.items() if k not in ("SUDO_UID", "SUDO_GID")}
            hello = os.path.join(execdir, "upcie-hello")
            os.chmod(hello, 0o775)
            proc = run(upcie, ["hello"], group_env)
            fails += check(
                "a program its owner's group can write runs",
                proc.returncode == 0 and proc.stdout.strip() == "hello",
                proc,
            )
            os.chown(hello, -1, other_gid)
            os.chmod(hello, 0o775)
            proc = run(upcie, ["hello"], group_env)
            fails += check(
                "a program another group can write is not run",
                proc.returncode == 1 and f"is writable by the group {other_gid}" in proc.stderr,
                proc,
            )
            os.chown(hello, -1, os.getegid())
            os.chmod(hello, 0o755)
        else:
            print("SKIP: the user is in no group other than the user's own group")

        # An access ACL that grants uid 54321 write permission, in the format of
        # <linux/posix_acl_xattr.h>
        acl = struct.pack("<I", 2) + b"".join(
            struct.pack("<HHI", tag, perm, uid)
            for tag, perm, uid in (
                (0x01, 7, 0xFFFFFFFF),
                (0x02, 6, 54321),
                (0x04, 5, 0xFFFFFFFF),
                (0x10, 7, 0xFFFFFFFF),
                (0x20, 5, 0xFFFFFFFF),
            )
        )
        hello = os.path.join(execdir, "upcie-hello")
        for path, what in ((hello, "program"), (execdir, "directory containing a program")):
            try:
                os.setxattr(path, "system.posix_acl_access", acl)
            except OSError as exc:
                print(f"SKIP: cannot set an ACL on the {what}: {exc}")
                continue
            proc = run(upcie, ["hello"], env)
            os.removexattr(path, "system.posix_acl_access")
            os.chmod(path, 0o755)
            fails += check(
                f"a {what} with an access ACL is not run",
                proc.returncode == 1 and f"'{path}' has an access ACL" in proc.stderr,
                proc,
            )

        if os.geteuid() == 0:
            owner_env = {k: v for k, v in env.items() if k not in ("SUDO_UID", "SUDO_GID")}
            hello = os.path.join(execdir, "upcie-hello")
            os.chown(hello, 54321, -1)
            proc = run(upcie, ["hello"], owner_env)
            fails += check(
                "a program another user owns is not run",
                proc.returncode == 1
                and "is owned by uid 54321, neither root nor the user running upcie" in proc.stderr,
                proc,
            )
            proc = run(upcie, ["hello"], dict(owner_env, SUDO_UID="54321"))
            fails += check(
                "a program the user who ran sudo owns runs",
                proc.returncode == 0 and proc.stdout.strip() == "hello",
                proc,
            )

            def as_other_user():
                os.setgroups([])
                os.setgid(54322)
                os.setuid(54322)

            os.chmod(tmp, 0o755)
            user_upcie = shutil.copy(upcie, os.path.join(tmp, "upcie"))
            proc = subprocess.run(
                [user_upcie, "hello"],
                env=dict(owner_env, SUDO_UID="54321"),
                capture_output=True,
                text=True,
                check=False,
                preexec_fn=as_other_user,
            )
            fails += check(
                "a program owned by the uid in SUDO_UID runs only when upcie runs as root",
                proc.returncode == 1 and "is owned by uid 54321" in proc.stderr,
                proc,
            )
            os.chown(hello, 0, -1)
        else:
            print("SKIP: only root can change the owner of a program to another user")

        for args, what in [
            (["nosuch"], "an unknown command fails"),
            (["--nosuch"], "an unknown option fails"),
            (["test", "nosuch"], "an unknown test program fails"),
            (["--list-cmds=nosuch"], "an unknown group fails"),
        ]:
            proc = run(upcie, args, env)
            fails += check(what, proc.returncode == 1, proc)

        proc = run(upcie, ["env"], env)
        ok = proc.returncode == 0
        keys = ["kernel", "uid", "iommu", "iommufd", "vfio", "vfio_noiommu", "udmabuf"]
        keys += ["modules", "hugepages", "hugetlbfs", "memlock"]
        try:
            import yaml  # pylint: disable=import-outside-toplevel

            doc = yaml.safe_load(proc.stdout)["upcie_env"]
            ok = ok and list(doc) == keys
            ok = ok and all(("hint" in doc[k]) != doc[k]["present"] for k in ["iommufd", "vfio"])
            bad = env_host_mismatches(doc)
            ok = ok and not bad
            for item in bad:
                print(f"  {item}")
        except ImportError:
            ok = ok and all(f"\n  {key}:" in proc.stdout for key in keys)
        except (KeyError, TypeError, ValueError) as exc:
            print(f"  {exc!r}")
            ok = False
        fails += check("'upcie env' exits 0 and prints every item as YAML", ok, proc)

        proc = run(upcie, ["env", "--nosuch"], env)
        fails += check("'upcie env' with an argument is a usage error", proc.returncode == 2, proc)

        for args, what in [
            (["perf", "--reps", "0"], "'upcie perf' with --reps 0 is a usage error"),
            (
                ["perf", "--reps", "4294967297"],
                "'upcie perf' with a --reps above INT_MAX is a usage error",
            ),
            (["perf", "--reps", "1001"], "'upcie perf' with a --reps above 1000 is a usage error"),
            (
                ["perf", "--section", "lookup", "--reps", "1x"],
                "'upcie perf' with a --reps with a suffix is a usage error",
            ),
            (
                ["perf", "--section", "nosuch"],
                "'upcie perf' with an unknown section is a usage error",
            ),
            (
                ["perf", "0000:01:00.0", "0000:02:00.0"],
                "'upcie perf' with two devices is a usage error",
            ),
            (
                ["perf", "../../x"],
                "'upcie perf' with a device that is not a PCI address is a usage error",
            ),
            (["perf", "0000:00:1f.8"], "'upcie perf' with a function above 7 is a usage error"),
            (["perf", "0000:00:20.0"], "'upcie perf' with a device above 1f is a usage error"),
            (
                ["perf", "0000:01:00.0x"],
                "'upcie perf' with a PCI address with a suffix is a usage error",
            ),
            (
                ["perf", "--max-size", "-1"],
                "'upcie perf' with a negative --max-size is a usage error",
            ),
            (
                ["perf", "--max-size", "17179869185G"],
                "'upcie perf' with a --max-size that overflows a size_t is a usage error",
            ),
            (
                ["perf", "--max-size", "1K"],
                "'upcie perf' with a --max-size below 4K is a usage error",
            ),
            (
                ["perf", "--max-size", "8Ki"],
                "'upcie perf' with a --max-size with 'i' but no 'B' is a usage error",
            ),
            (
                ["perf", "--section", "heap", "--max-size", "1M"],
                "'upcie perf --section heap --max-size 1M' is a usage error",
            ),
        ]:
            proc = run(upcie, args, env)
            fails += check(f"{what}, with exit status 2", proc.returncode == 2, proc)

        for size, want in [("8MiB", 8 << 20), ("5000", 4096)]:
            args = ["perf", "--section", "lookup", "--reps", "1", "--max-size", size]
            proc = run(upcie, args, env)
            fails += check(
                f"'upcie perf --max-size {size}' times a memfd of {want} bytes",
                proc.returncode == 0 and f"{{kind: memfd, size: {want}, lookups:" in proc.stdout,
                proc,
            )

        proc = run(upcie, ["perf", "--reps"], env)
        fails += check(
            "'upcie perf' prints that --reps needs a value for --reps without a value",
            proc.returncode == 2 and "--reps needs a value" in proc.stderr,
            proc,
        )

        proc = run(upcie, ["perf", "--", "--help"], env)
        fails += check(
            "'upcie perf' reads --help after -- as the device, not as an option",
            proc.returncode == 2 and "is not a PCI address" in proc.stderr,
            proc,
        )

        proc = run(upcie, ["perf", "--section", "lookup", "--reps", "1", "--", "0000:01:00.0"], env)
        fails += check(
            "'upcie perf' reads the argument after -- as the device",
            proc.returncode == 0 and "device: '0000:01:00.0'" in proc.stdout,
            proc,
        )

        proc = run(
            upcie,
            ["perf", "--section", "heap", "--max-size", "17179869183G", "--reps", "1"],
            env,
            timeout=120,
        )
        fails += check(
            "'upcie perf --section heap' exits within 120 seconds with a --max-size near SIZE_MAX",
            proc.returncode in (0, 1) and "upcie_perf:" in proc.stdout,
            proc,
        )

        proc = run(
            upcie, ["perf", "--section", "lookup", "--section", "iommufd", "--reps", "1"], env
        )
        fails += check(
            "'upcie perf' exits with 1 when a section named by --section produced no timing",
            proc.returncode == 1 and "the section iommufd produced no timing" in proc.stderr,
            proc,
        )
        every = []
        for name in ["iommufd", "type1", "map-file", "heap", "lookup"]:
            every += ["--section", name]
        proc = run(upcie, ["perf", "--reps", "1", "--max-size", "2M"] + every, env)
        fails += check(
            "'upcie perf' exits with 1 when --section names every section and one has no timing",
            proc.returncode == 1 and "the section iommufd produced no timing" in proc.stderr,
            proc,
        )

        proc = run(upcie, ["perf", "--section", "lookup", "--reps", "1", "ffff:ff:1f.7"], env)
        fails += check(
            "'upcie perf' exits with 0 when the named sections need no device and produced timings",
            proc.returncode == 0,
            proc,
        )

        proc = run(upcie, ["perf", "--reps", "1", "--max-size", "1M", "ffff:ff:1f.7"], env)
        fails += check(
            "'upcie perf' exits with 1, and prints the device on stderr, when no section timed "
            "the device",
            proc.returncode == 1
            and "iommufd: ffff:ff:1f.7: " in proc.stderr
            and "no section produced a timing of the device at ffff:ff:1f.7" in proc.stderr,
            proc,
        )
        fails += check(
            "'upcie perf' prints every section as a mapping with rows, [] when skipped",
            perf_sections_ok(proc.stdout),
            proc,
        )
        fails += check(
            "'upcie perf' skips the heap section with a --max-size below the hugepage size",
            "  heap:\n    skipped: '--max-size is below the hugepage size'\n    rows: []\n"
            in proc.stdout,
            proc,
        )

        proc = run(upcie, ["--exec-path"], env)
        fails += check(
            "--exec-path prints UPCIE_EXEC_PATH",
            proc.returncode == 0 and proc.stdout.strip() == execdir,
            proc,
        )

        proc = run(upcie, ["perf", "--help"], env)
        fails += check(
            "'upcie perf --help' prints the usage",
            proc.returncode == 0
            and proc.stdout.startswith("Usage: upcie perf")
            and "powers of 1024" in proc.stdout
            and "The exit status is 1" in proc.stdout,
            proc,
        )

        proc = run(upcie, ["perf", "--section", "lookup", "--reps", "1"], env)
        ok = proc.returncode == 0
        try:
            import yaml  # pylint: disable=import-outside-toplevel

            doc = yaml.safe_load(proc.stdout)
            rows = doc["upcie_perf"]["lookup"]["rows"]
            ok = ok and any(r.get("kind") == "memfd" and r["lookup_median_ps"] > 0 for r in rows)
        except ImportError:
            ok = ok and "kind: memfd" in proc.stdout
        except (KeyError, TypeError, ValueError) as exc:
            print(f"  {exc!r}")
            ok = False
        fails += check(
            "'upcie perf --section lookup' times a memfd lookup without a device", ok, proc
        )

    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())

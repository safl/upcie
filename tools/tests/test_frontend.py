#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""
Run the upcie front-end against an exec path and an extension directory of its own

Usage: test_frontend.py <upcie> <builtin>...

The built-ins are those tools/meson.build lists, in the order of g_cli_builtins in tools/upcie.c.
"""
import os
import re
import socket
import stat
import subprocess
import sys
import tempfile
import threading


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


def perf_sections_ok(stdout):
    """Whether each section of 'upcie perf' is a mapping with a list 'rows' and maybe 'skipped'"""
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


def perf_ipc_rows(stdout):
    """The rows of the ipc section of 'upcie perf', each a dict of its fields"""
    rows = []
    for line in stdout.split("\n  ipc:\n    rows:\n", 1)[-1].splitlines():
        if not line.startswith("      - {"):
            break
        fields = line.strip()[3:-1].split(", ")
        rows.append(dict(field.split(": ", 1) for field in fields))
    return rows


def perf_ipc_ok(rows, maps_max):
    """Whether every row of the ipc section timed its requests, in both modes and every setup"""
    setups = {(r["mode"], r["threads"], r["connection"], r["held"]) for r in rows}
    want = set()
    for mode in ["local", "socket"]:
        for threads in ["1", "4", "16"]:
            for held in [0, maps_max // 2, maps_max - 1]:
                want.add((mode, threads, "own", str(held)))
        want.add((mode, "4", "shared", "0"))
    timed = all(
        "error" not in r
        and len([k for k in r if k.endswith("_ns")]) in (2, 4)
        and all(int(v) > 0 for k, v in r.items() if k.endswith("_ns"))
        for r in rows
    )
    return timed and setups == want and len(rows) == 5 * len(want)


def closing_server(path):
    """A SOCK_SEQPACKET server that closes every connection unanswered"""
    sock = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)
    sock.bind(path)
    sock.listen(16)

    def serve():
        while True:
            try:
                conn, _ = sock.accept()
            except OSError:
                return
            conn.close()

    threading.Thread(target=serve, daemon=True).start()
    return sock


def main():
    upcie, builtins = sys.argv[1], sys.argv[2:]
    fails = 0

    doc = os.environ.get("UPCIE_COMMAND_DOC")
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

        program(execdir, "upcie-where", '#!/bin/sh\necho "$0"\n')
        proc = run(upcie, ["where"], env)
        fails += check(
            "a program runs by its resolved path, so that a script finds its own files from $0",
            proc.returncode == 0
            and proc.stdout.strip() == os.path.realpath(os.path.join(execdir, "upcie-where")),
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
            "--list-cmds adds the programs on the exec path",
            proc.returncode == 0 and proc.stdout.split() == builtins + ["hello"],
            proc,
        )

        shadow = os.path.join(execdir, f"upcie-{builtins[0]}")
        program(execdir, f"upcie-{builtins[0]}", "#!/bin/sh\necho shadowed\n")
        listed = run(upcie, ["--list-cmds"], env)
        proc = run(upcie, [builtins[0], "--help"], env)
        fails += check(
            "a program named like a built-in is neither listed nor run",
            listed.stdout.split() == builtins + ["hello"] and "shadowed" not in proc.stdout,
            proc,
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

        for args, what in [
            (["nosuch"], "an unknown command fails"),
            (["--nosuch"], "an unknown option fails"),
            (["test", "nosuch"], "an unknown test program fails"),
            (["--list-cmds=nosuch"], "an unknown group fails"),
        ]:
            proc = run(upcie, args, env)
            fails += check(what, proc.returncode == 1, proc)

        for args, what in [
            (["conform"], "'upcie conform' needs a socket"),
            (["conform", "a", "b"], "'upcie conform' takes one socket"),
            (["conform", "a", "--timeout-ms", "0"], "'upcie conform' refuses --timeout-ms 0"),
            (
                ["conform", "a", "--timeout-ms", "4294967297"],
                "'upcie conform' refuses a --timeout-ms above an int",
            ),
        ]:
            proc = run(upcie, args, env)
            fails += check(f"{what}, with exit status 2", proc.returncode == 2, proc)

        proc = run(upcie, ["conform", "a", "--check", "nosuch"], env)
        fails += check(
            "'upcie conform --check' of an unknown check is a usage error",
            proc.returncode == 2 and "no check named 'nosuch'" in proc.stderr,
            proc,
        )

        proc = run(upcie, ["env"], env)
        ok = proc.returncode == 0
        keys = ["kernel", "uid", "iommu", "iommufd", "vfio", "vfio_noiommu", "udmabuf"]
        keys += ["modules", "hugepages", "hugetlbfs", "memlock"]
        try:
            import yaml  # pylint: disable=import-outside-toplevel

            doc = yaml.safe_load(proc.stdout)["upcie_env"]
            ok = ok and list(doc) == keys
            ok = ok and all(("hint" in doc[k]) != doc[k]["present"] for k in ["iommufd", "vfio"])
        except ImportError:
            ok = ok and all(f"\n  {key}:" in proc.stdout for key in keys)
        except (KeyError, TypeError, ValueError) as exc:
            print(f"  {exc!r}")
            ok = False
        fails += check("'upcie env' exits 0 and prints every item as YAML", ok, proc)

        proc = run(upcie, ["env", "--nosuch"], env)
        fails += check("'upcie env' with an argument is a usage error", proc.returncode == 2, proc)

        proc = run(upcie, ["conform", "--list-checks"], env)
        names = proc.stdout.split()
        fails += check(
            "'upcie conform --list-checks' prints the checks in the order they run",
            proc.returncode == 0
            and names[:2] == ["version", "version_as_observer"]
            and names[-1] == "posted_before_version"
            and len(names) == len(set(names)),
            proc,
        )

        proc = run(upcie, ["conform", "a", "--timeout-ms"], env)
        fails += check(
            "'upcie conform' says that an option without a value needs one",
            proc.returncode == 2 and "--timeout-ms needs a value" in proc.stderr,
            proc,
        )

        proc = run(upcie, ["conform", os.path.join(tmp, "nosuch.sock")], env)
        fails += check(
            "'upcie conform' bails out with the reason when it cannot connect",
            proc.returncode == 1
            and proc.stdout.startswith("Bail out! cannot connect to ")
            and "No such file or directory" in proc.stdout,
            proc,
        )

        for args, what in [
            (["perf", "--reps", "0"], "'upcie perf' refuses --reps 0"),
            (["perf", "--reps", "4294967297"], "'upcie perf' refuses a --reps above an int"),
            (["perf", "--section", "nosuch"], "'upcie perf' refuses an unknown section"),
            (["perf", "0000:01:00.0", "0000:02:00.0"], "'upcie perf' takes one device"),
            (["perf", "../../x"], "'upcie perf' refuses a device that is not a PCI address"),
            (["perf", "0000:00:1f.8"], "'upcie perf' refuses a function above 7"),
            (["perf", "--max-size", "-1"], "'upcie perf' refuses a negative --max-size"),
            (
                ["perf", "--max-size", "17179869185G"],
                "'upcie perf' refuses a --max-size that wraps",
            ),
            (["perf", "--max-size", "1K"], "'upcie perf' refuses a --max-size below 4K"),
            (["perf", "--maps-max", "3"], "'upcie perf' refuses a --maps-max below 4"),
            (
                ["perf", "--section", "heap", "--max-size", "1M"],
                "'upcie perf' refuses a --max-size below the hugepage size for the heap section",
            ),
        ]:
            proc = run(upcie, args, env)
            fails += check(f"{what}, with exit status 2", proc.returncode == 2, proc)

        proc = run(upcie, ["perf", "--reps"], env)
        fails += check(
            "'upcie perf' says that an option without a value needs one",
            proc.returncode == 2 and "--reps needs a value" in proc.stderr,
            proc,
        )

        proc = run(upcie, ["perf", "--section", "lookup", "--reps", "1", "--", "0000:01:00.0"], env)
        fails += check(
            "'upcie perf' takes the argument after -- as the device",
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
            "'upcie perf' ends the heap sizes below a --max-size near the largest size",
            proc.returncode in (0, 1) and "upcie_perf:" in proc.stdout,
            proc,
        )

        proc = run(
            upcie, ["perf", "--section", "lookup", "--section", "iommufd", "--reps", "1"], env
        )
        fails += check(
            "'upcie perf' fails when a named section produced no timing",
            proc.returncode == 1 and "the section iommufd produced no timing" in proc.stderr,
            proc,
        )

        proc = run(upcie, ["perf", "--section", "lookup", "--reps", "1", "ffff:ff:1f.7"], env)
        fails += check(
            "'upcie perf' passes when the named sections produced timings without the device",
            proc.returncode == 0,
            proc,
        )

        proc = run(upcie, ["perf", "--reps", "1", "--max-size", "1M", "ffff:ff:1f.7"], env)
        fails += check(
            "'upcie perf' fails, and names the device on stderr, when no section timed it",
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
            "'upcie perf' runs the ipc section only when --section names it",
            "\n  ipc:\n" not in proc.stdout,
            proc,
        )
        fails += check(
            "'upcie perf' skips the heap section below the hugepage size",
            "  heap:\n    skipped: '--max-size is below the hugepage size'\n    rows: []\n"
            in proc.stdout,
            proc,
        )

        proc = run(upcie, ["perf", "--section", "ipc", "--reps", "1", "--maps-max", "4"], env)
        fails += check(
            "'upcie perf' times every request of the ipc section, local and over a socket",
            proc.returncode == 0 and perf_ipc_ok(perf_ipc_rows(proc.stdout), 4),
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

        proc = run(upcie, ["conform", "--help"], env)
        fails += check(
            "'upcie conform --help' prints the usage",
            proc.returncode == 0
            and proc.stdout.startswith("Usage: upcie conform")
            and "2 on a usage error" in proc.stdout,
            proc,
        )

        # Against a server that closes every connection, "version" fails and
        # "posted_before_version" passes, as a posted command ends the connection
        sock_path = os.path.join(tmp, "closing.sock")
        server = closing_server(sock_path)
        conform = ["conform", sock_path, "--timeout-ms", "200"]
        proc = run(upcie, conform + ["--expect-fail", "version"], env)
        fails += check(
            "'upcie conform --expect-fail' marks the expected failure TODO",
            proc.returncode == 1
            and "\nnot ok 1 - version # TODO " in "\n" + proc.stdout
            and "posted_before_version\n" in proc.stdout,
            proc,
        )
        proc = run(upcie, conform + ["--expect-fail", "posted_before_version"], env)
        fails += check(
            "'upcie conform --expect-fail' on a check that passes fails",
            proc.returncode == 1 and "posted_before_version # TODO passed" in proc.stdout,
            proc,
        )
        proc = run(upcie, conform + ["--expect-fail", "version", "--expect-fail", "version"], env)
        fails += check(
            "'upcie conform' takes the same --expect-fail twice",
            "\nnot ok 1 - version # TODO " in "\n" + proc.stdout
            and "no check named" not in proc.stderr,
            proc,
        )
        proc = run(upcie, ["conform", "--timeout-ms", "200", "--", sock_path], env)
        fails += check(
            "'upcie conform' takes the argument after -- as the socket",
            proc.returncode == 1 and "\nnot ok 1 - version" in "\n" + proc.stdout,
            proc,
        )
        proc = run(upcie, conform + ["--expect-fail", "nosuch"], env)
        fails += check(
            "'upcie conform --expect-fail' of an unknown check fails",
            proc.returncode == 1 and "no check named 'nosuch'" in proc.stderr,
            proc,
        )
        proc = run(upcie, conform + ["--check", "observer", "--check", "version"], env)
        fails += check(
            "'upcie conform --check' runs only the named checks, in the order they run",
            proc.returncode == 1
            and [line.split(" - ")[-1].split(" #")[0] for line in proc.stdout.splitlines()][:2]
            == ["version", "observer"]
            and proc.stdout.splitlines()[-1] == "1..2",
            proc,
        )
        proc = run(
            upcie, conform + ["--check", "version", "--expect-fail", "posted_before_version"], env
        )
        fails += check(
            "'upcie conform --expect-fail' of a check --check did not select is not missing",
            "no check named" not in proc.stderr and proc.stdout.splitlines()[-1] == "1..1",
            proc,
        )
        server.close()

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

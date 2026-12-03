"""
Measure direct and mediated NVMe reads with mediate_nvme
========================================================

Runs every entry of upcie.bench.runs upcie.bench.repeat times, the whole list
once per repetition, with the binary bench_build built in upcie.bench.workdir.
An entry names its mode, clients, queue depth, read size, controllers (the
first nctrlrs of upcie.bench.bdfs), pace and, where it differs from the
defaults, its CPUs. Client i runs on client_cpus[i] and the server on
server_cpu.

Each run's JSON line goes to artifacts/bench_nvme_mediation.json with the
entry's name, the repetition and the CPUs; artifacts/bench_nvme_mediation.md
gives the median, minimum and maximum of each entry. The step fails when a run
fails or reports an error, after running the rest, and runs nothing unless
bench_hold wrote upcie.bench.marker.

Retargetable: True
------------------
"""

import json
import logging as log
import statistics
from pathlib import Path


def result_of(output):
    for line in output.splitlines():
        if line.startswith("json: "):
            return json.loads(line[len("json: ") :])
    return None


def spread(values, fmt):
    return f"{fmt(statistics.median(values))} ({fmt(min(values))} to {fmt(max(values))})"


def summary(results):
    rows = [
        "| Run | Mode | Clients x depth | Controllers | Read | Pace | IOPS | ns per I/O |"
        " Completions per pass | Doorbells per I/O |",
        "|---|---|---|---|---|---|---|---|---|---|",
    ]
    names = list(dict.fromkeys(r["name"] for r in results))
    for name in names:
        runs = [r for r in results if r["name"] == name and "iops" in r]
        if not runs:
            rows.append(f"| {name} | failed | | | | | | | | |")
            continue
        r = runs[0]
        rows.append(
            f"| {name} | {r['mode']} | {r['nclients']} x {r['qdepth']} | {r['nctrlrs']} |"
            f" {r['io_nbytes']} B | {r['pace_ns'] / 1000:g} us |"
            f" {spread([x['iops'] / 1e6 for x in runs], lambda v: f'{v:.2f}M')} |"
            f" {spread([x['ns_per_io'] for x in runs], lambda v: f'{v:.0f}')} |"
            f" {spread([x['cpl_per_pass'] for x in runs], lambda v: f'{v:.1f}')} |"
            f" {spread([x['db_per_io'] for x in runs], lambda v: f'{v:.2f}')} |"
        )
    rows.append("")
    rows.append(
        f"Median (minimum to maximum) of {max(r['repeat'] for r in results) + 1} runs each."
        " ns per I/O is the server's time in mediated mode and the clients' in direct mode."
    )
    return "\n".join(rows) + "\n"


def main(args, cijoe):
    workdir = cijoe.getconf("upcie.bench.workdir", "/tmp/upcie-bench")
    bdfs = cijoe.getconf("upcie.bench.bdfs")
    server_cpu = cijoe.getconf("upcie.bench.server_cpu")
    client_cpus = cijoe.getconf("upcie.bench.client_cpus")
    seconds = int(cijoe.getconf("upcie.bench.seconds", 3))
    repeat = int(cijoe.getconf("upcie.bench.repeat", 3))
    entries = cijoe.getconf("upcie.bench.runs")
    artifacts = Path(cijoe.output_path) / "artifacts"
    artifacts.mkdir(parents=True, exist_ok=True)

    marker = cijoe.getconf("upcie.bench.marker", "/run/upcie-bench-busy")
    err, _ = cijoe.run(f"grep -qx upcie-bench {marker}")
    if err:
        log.error(f"the target is not held by this workflow ({marker}); not measuring")
        return err

    results = []
    first_err = 0
    for rep in range(repeat):
        for entry in entries:
            cpus = entry.get("client_cpus", client_cpus)[: entry["nclients"]]
            scpu = entry.get("server_cpu", server_cpu)
            env = {"MEDIATE_IO_NBYTES": str(entry["io_nbytes"])}
            if entry.get("pace_ns"):
                env["MEDIATE_PACE_NS"] = str(entry["pace_ns"])
            cmd = " ".join(
                [
                    "./mediate_nvme",
                    entry["mode"],
                    str(entry["nclients"]),
                    str(entry["qdepth"]),
                    str(seconds),
                    str(scpu),
                    ",".join(str(c) for c in cpus),
                    " ".join(bdfs[: entry["nctrlrs"]]),
                ]
            )
            err, state = cijoe.run(cmd, cwd=workdir, env=env)
            result = result_of(state.output()) if not err else None
            record = {"name": entry["name"], "repeat": rep, "server_cpu": scpu, "client_cpus": cpus}
            if result is None or result.get("errors"):
                log.error(f"run({entry['name']}), repeat({rep}), err({err})")
                first_err = first_err or err or 1
            if result is not None:
                record.update(result)
            results.append(record)

    (artifacts / "bench_nvme_mediation.json").write_text(json.dumps(results, indent=1) + "\n")
    (artifacts / "bench_nvme_mediation.md").write_text(summary(results))

    return first_err

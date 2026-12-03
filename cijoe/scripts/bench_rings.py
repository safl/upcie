"""
Measure the socket, the rings and a stand-in mediation without a device
=======================================================================

Runs ipc_bench and mediate_bench, built by bench_build in upcie.bench.workdir,
upcie.bench.repeat times each. mediate_bench pins its processes to CPUs 2 to 14
as its source says. Their JSON lines go to artifacts/bench_rings.json with the
repetition, and artifacts/bench_rings.md gives the median, minimum and maximum
of each measurement.

Retargetable: True
------------------
"""

import json
import logging as log
import statistics
from pathlib import Path


def results_of(output):
    return [json.loads(line[len("json: ") :]) for line in output.splitlines() if line.startswith("json: ")]


def key_of(r):
    return " ".join(f"{k}={r[k]}" for k in ("bench", "mode", "nclients", "batch", "io_nbytes") if k in r)


def main(args, cijoe):
    workdir = cijoe.getconf("upcie.bench.workdir", "/tmp/upcie-bench")
    repeat = int(cijoe.getconf("upcie.bench.repeat", 3))
    artifacts = Path(cijoe.output_path) / "artifacts"
    artifacts.mkdir(parents=True, exist_ok=True)

    results = []
    first_err = 0
    for rep in range(repeat):
        for cmd in ["./ipc_bench", "./mediate_bench"]:
            err, state = cijoe.run(cmd, cwd=workdir)
            if err:
                log.error(f"cmd({cmd}), repeat({rep}), err({err})")
                first_err = first_err or err
                continue
            for r in results_of(state.output()):
                r["repeat"] = rep
                results.append(r)

    rows = ["| Measurement | Value |", "|---|---|"]
    for key in dict.fromkeys(key_of(r) for r in results):
        runs = [r for r in results if key_of(r) == key]
        field = "ns_per_request" if "ns_per_request" in runs[0] else "rate"
        vals = [r[field] for r in runs]
        unit, fmt = ("ns per request", ",.2f") if field == "ns_per_request" else ("per s", ",.0f")
        rows.append(
            f"| {key} | {statistics.median(vals):{fmt}} ({min(vals):{fmt}} to {max(vals):{fmt}}) {unit} |"
        )
    rows.append("")
    rows.append(f"Median (minimum to maximum) of {repeat} runs each.")

    (artifacts / "bench_rings.json").write_text(json.dumps(results, indent=1) + "\n")
    (artifacts / "bench_rings.md").write_text("\n".join(rows) + "\n")

    return first_err

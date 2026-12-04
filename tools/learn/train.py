import subprocess
import sys
import tempfile
from dataclasses import dataclass
from pathlib import Path

import numpy as np

HIDDEN = 16
WEIGHT_MAX = 32767.0
DIR_CHURN = [3, 4, 14, 15, 16, 22, 23, 24]
DIR_GREW = 25
DIR_GREW_SHOWN = 24
KINDS = ("f", "d")
SOURCE = "source"
ROOT = Path(__file__).resolve().parents[2]
REPLAY = ROOT / "logs/build/tools/tlfs-replay"
WEIGHTS = ROOT / "fs/tlfs/core/weights.c"


@dataclass
class Rows:
    workload: list[str]
    x: np.ndarray
    y: np.ndarray
    source: np.ndarray


@dataclass
class Net:
    w1: np.ndarray
    b1: np.ndarray
    w2: np.ndarray
    b2: float
    on: float
    off: float


@dataclass
class Quantized:
    w1: np.ndarray
    b1: np.ndarray
    w2: np.ndarray
    b2: int
    on: int
    off: int


def replay(dataset: Path, *args: str) -> str:
    return subprocess.run([str(REPLAY), *args, str(dataset)], check=True, capture_output=True, text=True).stdout


def targets(path: Path) -> dict[tuple[str, str], tuple[str, int]]:
    out: dict[tuple[str, str], tuple[str, int]] = {}
    for line in path.read_text().splitlines():
        workload, ino, _, label, target = line.split("\t")
        out[(workload, ino)] = (label, int(target))
    return out


def teacher_forced(dataset: Path, work: Path) -> tuple[Path, dict[tuple[str, str], tuple[str, int]]]:
    tpath, forced = work / "targets.tsv", work / "forced.tsv"
    replay(dataset, "-p", "none", "-t", str(tpath))
    replay(dataset, "-p", str(tpath), "-f", str(forced))
    return forced, targets(tpath)


def load(path: Path, known: dict[tuple[str, str], tuple[str, int]], kind: str) -> Rows:
    workload: list[str] = []
    xs: list[list[int]] = []
    ys: list[int] = []
    src: list[bool] = []
    with path.open() as f:
        for line in f:
            cols = line.rstrip("\n").split("\t")
            if cols[3] != kind:
                continue
            label, target = known[(cols[0], cols[2])]
            workload.append(cols[0])
            xs.append([int(v) for v in cols[4:]])
            ys.append(target)
            src.append(label == SOURCE)
    rows = Rows(workload, np.array(xs, dtype=np.float64), np.array(ys, dtype=np.float64), np.array(src))
    if kind != "d":
        return rows
    shown = (rows.x[:, DIR_CHURN].sum(axis=1) > 0) | (rows.x[:, DIR_GREW] >= DIR_GREW_SHOWN)
    return subset(rows, (rows.y == 0) | shown)


def subset(rows: Rows, keep: np.ndarray) -> Rows:
    return Rows([w for w, k in zip(rows.workload, keep) if k], rows.x[keep], rows.y[keep], rows.source[keep])


def held(workload: str, out: list[str]) -> bool:
    return any(workload.startswith(prefix) for prefix in out)


def without(rows: Rows, out: list[str]) -> Rows:
    return subset(rows, np.array([not held(w, out) for w in rows.workload]))


def forward(net: Net, x: np.ndarray) -> tuple[np.ndarray, np.ndarray]:
    h = np.maximum(x @ net.w1.T + net.b1, 0.0)
    return h, h @ net.w2 + net.b2


def fit(rows: Rows, epochs: int, seed: int) -> Net:
    rng = np.random.default_rng(seed)
    x = rows.x / 16.0
    mu, sd = x.mean(axis=0), np.maximum(x.std(axis=0), 1.0)
    z = (x - mu) / sd
    pos = max(rows.y.sum(), 1.0)
    weight = np.where(rows.y > 0, len(rows.y) / (2 * pos), len(rows.y) / (2 * (len(rows.y) - pos)))
    weight = weight * np.where(rows.source, 4.0, 1.0)
    w1 = rng.normal(0, np.sqrt(2 / z.shape[1]), (HIDDEN, z.shape[1]))
    params = [w1, np.zeros(HIDDEN), rng.normal(0, np.sqrt(1 / HIDDEN), HIDDEN), np.zeros(1)]
    moments = [(np.zeros_like(p), np.zeros_like(p)) for p in params]
    step = 0
    for _ in range(epochs):
        order = rng.permutation(len(z))
        for start in range(0, len(z), 2048):
            idx = order[start : start + 2048]
            zb, yb, wb = z[idx], rows.y[idx], weight[idx]
            pre = zb @ params[0].T + params[1]
            h = np.maximum(pre, 0.0)
            logit = h @ params[2] + params[3][0]
            g = wb * (1 / (1 + np.exp(-logit)) - yb) / len(idx)
            gh = np.outer(g, params[2]) * (pre > 0)
            grads = [gh.T @ zb, gh.sum(axis=0), h.T @ g, np.array([g.sum()])]
            step += 1
            for p, gr, (m, v) in zip(params, grads, moments):
                m *= 0.9
                m += 0.1 * gr
                v *= 0.999
                v += 0.001 * gr * gr
                p -= 3e-3 * (m / (1 - 0.9**step)) / (np.sqrt(v / (1 - 0.999**step)) + 1e-8)
    w1f = params[0] / (16.0 * sd)
    b1f = params[1] - params[0] @ (mu / sd)
    return Net(w1f, b1f, params[2], float(params[3][0]), 0.0, 0.0)


def thresholds(net: Net, rows: Rows) -> Net:
    _, logit = forward(net, rows.x)
    other = logit[(rows.y == 0) & ~rows.source]
    positive = logit[rows.y > 0]
    source_max = logit[rows.source].max() if rows.source.any() else -np.inf
    on = max(source_max + 0.5, float(np.quantile(other, 0.99)) if len(other) else -np.inf)
    off = float(min(positive.min(), on)) - 1.0 if len(positive) else on - 1.0
    return Net(net.w1, net.b1, net.w2, net.b2, on, off)


def scales(net: Net) -> tuple[np.ndarray, float]:
    s1 = WEIGHT_MAX / np.maximum(np.abs(net.w1).max(axis=1), 1e-12)
    folded = net.w2 / s1
    return s1, float(WEIGHT_MAX / np.abs(folded).max())


def quantize(net: Net) -> Quantized:
    s1, s2 = scales(net)
    return Quantized(
        np.round(net.w1 * s1[:, None]).astype(int),
        np.round(net.b1 * s1).astype(int),
        np.round(net.w2 / s1 * s2).astype(int),
        int(round(net.b2 * s2)),
        int(round(net.on * s2)),
        int(round(net.off * s2)),
    )


def wrapped(head: str, values: list[str]) -> str:
    lines, line = [], "\t"
    for v in values:
        if len(line) + len(v) + 2 > 112:
            lines.append(line.rstrip())
            line = "\t"
        line += v + ", "
    lines.append(line.rstrip().rstrip(","))
    return head + " = {\n" + "\n".join(lines) + "\n};\n"


def c_array(kind: str, name: str, values: np.ndarray) -> str:
    return wrapped(f"static const {kind} {name}[]", [str(v) for v in values.ravel()])


def c_float(name: str, values: np.ndarray) -> str:
    return wrapped(f"static const double {name}[]", [repr(float(v)) for v in values.ravel()])


def emit(file_net: Net, dir_net: Net) -> None:
    out = ["// SPDX-License-Identifier: GPL-2.0\n", '#include "model.h"\n\n']
    for name, net, inputs in (("file", file_net, "TLFS_FILE_INPUTS"), ("dir", dir_net, "TLFS_DIR_INPUTS")):
        q = quantize(net)
        out += [c_array("s16", f"{name}_w1", q.w1), c_array("s64", f"{name}_b1", q.b1),
                c_array("s16", f"{name}_w2", q.w2)]
        out.append(
            f"const struct tlfs_net tlfs_{name}_net = {{ {inputs}, {name}_w1, {name}_b1, {name}_w2,\n"
            f"\t{q.b2}LL, {q.on}LL, {q.off}LL }};\n\n"
        )
    out.append("#ifndef __KERNEL__\n")
    for name, net in (("file", file_net), ("dir", dir_net)):
        out += [c_float(f"{name}_fw1", net.w1), c_float(f"{name}_fb1", net.b1), c_float(f"{name}_fw2", net.w2)]
        scale = scales(net)[1]
        out.append(
            f"const struct tlfs_float_net tlfs_{name}_float = {{ {name}_fw1, {name}_fb1, {name}_fw2, {net.b2!r}, "
            f"{scale!r} }};\n"
        )
    out.append("#endif\n")
    WEIGHTS.write_text("".join(out))


def train(rows: Rows, epochs: int) -> Net:
    return thresholds(fit(rows, epochs, 1), rows)


def concat(a: Rows, b: Rows) -> Rows:
    return Rows(a.workload + b.workload, np.vstack([a.x, b.x]), np.concatenate([a.y, b.y]),
                np.concatenate([a.source, b.source]))


def aggregated(dataset: Path, out: list[str], epochs: int, rounds: int) -> dict[str, Net]:
    with tempfile.TemporaryDirectory() as tmp:
        work = Path(tmp)
        forced, known = teacher_forced(dataset, work)
        rows = {kind: without(load(forced, known, kind), out) for kind in KINDS}
        for _ in range(rounds):
            nets = {kind: train(r, epochs) for kind, r in rows.items()}
            emit(nets["f"], nets["d"])
            rebuild()
            closed = work / "closed.tsv"
            replay(dataset, "-p", "model", "-f", str(closed))
            rows = {kind: concat(r, without(load(closed, known, kind), out)) for kind, r in rows.items()}
    return {kind: train(r, epochs) for kind, r in rows.items()}


def rebuild() -> None:
    subprocess.run(["make", "-s", "-C", str(ROOT / "tools"), f"OUT={ROOT / 'logs/build/tools'}",
                    str(REPLAY)], check=True)


def held_report(report: str, out: list[str]) -> str:
    keep, lines = False, []
    for line in report.splitlines():
        if not line.startswith(" "):
            keep = held(line.split(":")[0], out)
        if keep:
            lines.append(line)
    return "\n".join(lines)


def main() -> None:
    dataset = Path(sys.argv[1])
    out = sys.argv[2].split(",") if len(sys.argv) > 2 and sys.argv[2] else []
    epochs = int(sys.argv[3]) if len(sys.argv) > 3 else 20
    rounds = int(sys.argv[4]) if len(sys.argv) > 4 else 3
    rebuild()
    if out:
        nets = aggregated(dataset, out, epochs, rounds)
        emit(nets["f"], nets["d"])
        rebuild()
        print(f"== held out: {', '.join(out)}\n" + held_report(replay(dataset, "-p", "model"), out))
    final = aggregated(dataset, [], epochs, rounds)
    emit(final["f"], final["d"])
    rebuild()
    print("== trained on everything\n" + replay(dataset, "-p", "model"))


if __name__ == "__main__":
    main()

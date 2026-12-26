#!/usr/bin/env python3
# contract: a utilization the GPU's driver left out, or gave as 0 although the GPU ran, is reported as unmeasured and
# never as 0, a fraction is not scaled, and an idle GPU's 0 is a measurement (mullion-diag, gpu records)
import importlib.machinery
import importlib.util
import sys
import tempfile
from contextlib import redirect_stdout
from io import StringIO
from pathlib import Path
from unittest.mock import patch

sys.dont_write_bytecode = True
path = Path(__file__).resolve().parents[2] / "tools" / "mullion-diag"
loader = importlib.machinery.SourceFileLoader("mullion_diag", str(path))
tool = importlib.util.module_from_spec(importlib.util.spec_from_loader(loader.name, loader))
loader.exec_module(tool)

DEVICE, RENDERER, TILER = tool.UTILIZATIONS
S, MS = 1_000_000_000, 1_000_000


def report(path):
    output = StringIO()
    with patch.object(sys, "argv", ["mullion-diag", "report", str(path)]), redirect_stdout(output):
        tool.main()
    return output.getvalue()


# four frames a second apart. the GPU runs for half of the first and the second of them, and not in the third; its
# clock is 500 ns behind the frames'
FRAMES = ["frame\tq\t%d\t%d\t%d" % (n, n * S, n * S - 500) for n in range(1, 5)] + [
    "cmdbuf\tq\t1\t%d\t0\t%d\t%d" % (S, S + 100 * MS, S + 600 * MS),
    "cmdbuf\tq\t2\t%d\t0\t%d\t%d" % (2 * S, 2 * S + 100 * MS, 2 * S + 600 * MS),
    "span\tpresent\t\tp\t%d\t20" % S]


def measured(directory, *snapshots):
    path = directory / "mullion-1.diag"
    path.write_text("\n".join(FRAMES + list(snapshots)) + "\n")
    return tool.utilization(tool.Record(path)), report(path)


def snapshot(second, *values, valid=1):
    return "\t".join(["gpu", f"at={second * S}", "took=300000", f"valid={valid}", *values])


def statistics(directory):
    zeros = [f"{name}=0" for name in tool.UTILIZATIONS]
    # the driver's 0 against a GPU that ran for half of each second
    found, text = measured(directory, snapshot(2, *zeros, "recoveryCount=1"), snapshot(3, *zeros, "recoveryCount=3"))
    assert found == {DEVICE: [], RENDERER: [], TILER: []}, found
    for name in tool.UTILIZATIONS:
        assert f"  {name}: unmeasured (0 in 2 of 2 snapshots while the GPU ran)\n" in text, text
    assert "the GPU recovered 2 times" in text
    # nothing ran in the third second, so that 0 is one; the second has all three, of which one is 0 on a busy device
    found, text = measured(directory, snapshot(2, *zeros), snapshot(3, f"{DEVICE}=50", f"{RENDERER}=48", f"{TILER}=0"),
                           snapshot(4, *zeros))
    assert found == {DEVICE: [50, 0], RENDERER: [48, 0], TILER: [0, 0]}, found
    assert f"  {DEVICE}: 25 over 2 of 3 snapshots\n" in text and f"  {TILER}: 0 over 2 of 3 snapshots\n" in text, text
    # a fraction is what the driver said, not a share to scale
    found, text = measured(directory, snapshot(2, f"{DEVICE}=0.5"), snapshot(3, f"{DEVICE}=2.5e-01"))
    assert found == {DEVICE: [0.5, 0.25], RENDERER: [], TILER: []}, found
    assert f"  {DEVICE}: 0.375 over 2 of 2 snapshots\n" in text, text
    assert f"  {RENDERER}: unmeasured (the driver gave none)\n" in text, text
    # a driver that did not answer, and no snapshot at all
    found, text = measured(directory, snapshot(3, valid=0))
    assert found == {DEVICE: [], RENDERER: [], TILER: []}
    assert "1 snapshots, 0 answered; the latest at a frame was at most 1000.000 ms old\n" in text, text
    assert "PerformanceStatistics): unmeasured, the record has no snapshot\n" in measured(directory)[1]


def older(directory):
    # one at each frame, right after it, without a time: the zeros after a second of work are no measurement
    path = directory / "mullion-2.diag"
    lines = []
    for n, line in enumerate(FRAMES):
        lines.append(line)
        if line.startswith("frame"):
            lines.append(f"gpu\t{DEVICE}={[7, 0, 0, 0][n]}")
    path.write_text("\n".join(lines) + "\n")
    record = tool.Record(path)
    assert [at for at, _ in record.statistics] == [S, 2 * S, 3 * S, 4 * S]
    assert tool.utilization(record)[DEVICE] == [7, 0]


with tempfile.TemporaryDirectory() as directory:
    statistics(Path(directory))
    older(Path(directory))
print("passed: host_diag_statistics")

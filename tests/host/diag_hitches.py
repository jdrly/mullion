#!/usr/bin/env python3
# contract: a utilization the GPU's driver left out, or gave as 0 although the GPU ran, is reported as unmeasured and
# never as 0, a fraction is not scaled, and an idle GPU's 0 is a measurement; a hitch record is read with the chunks
# and waits near it, and what it has no time for is reported as unmeasured (mullion-diag, gpu and hitch records)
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


def hitches(directory):
    path = directory / "mullion-3.diag"
    hitch = [
        # 60 ms: converting, compiling and the cache; two chunks submitted in it, one before
        f"hitch\tq\t9\t{S}\t{S + 60 * MS}\t0\t2\t1\t3:{20 * MS}\t4:{10 * MS}\t5:{MS}",
        f"hitch-chunk\tq\t9\t7\t{S - MS}\t{S + MS}\t{S + 9 * MS}\t{S + 2 * MS}:{S + 8 * MS}\t5:{S - 4 * MS}\t3\t100\t1",
        f"hitch-chunk\tq\t9\t8\t{S + 30 * MS}\t{S + 31 * MS}\t{S + 40 * MS}\t-\t-\t1\t20\t0",
        f"hitch-chunk\tq\t9\t9\t{S + 60 * MS}\t{S + 61 * MS}\t{S + 70 * MS}\t{S + 62 * MS}:{S + 69 * MS}\t-\t2\t30\t1",
        f"hitch-wait\tq\t9\tlatency\t44\t{S + 10 * MS}\t{15 * MS}",
        f"hitch\tq\t10\t{2 * S}\t{2 * S + 40 * MS}\t6\t0\t0\t0:0\t0:0\t0:0", "hitch-dropped\t6", "hitch-dropped\t8",
    ]
    path.write_text("\n".join(FRAMES + hitch) + "\n")
    text = report(path)
    expected = """\
2 presented intervals over 33.3 ms, 1 of them over 50 ms; 8 events lost. times are from an interval's start:
  queue q chunk 9: 60.000 ms; 2 chunks submitted, 50 draws and dispatches; converter 3 calls 20.000 ms, \
Metal's compiler 4 calls 10.000 ms, shader cache 5 calls 1.000 ms
    chunk 7: submitted -1.000, committed +1.000, GPU +2.000 to +8.000, completed +9.000, \
last shown frame 5 at -4.000; 3 passes, 100 draws and dispatches, 1 presents
    chunk 8: submitted +30.000, committed +31.000, GPU unmeasured, completed +40.000, \
last shown unmeasured; 1 passes, 20 draws and dispatches, 0 presents
    chunk 9: submitted +60.000, committed +61.000, GPU +62.000 to +69.000, completed +70.000, \
last shown unmeasured; 2 passes, 30 draws and dispatches, 1 presents
    thread 44 waited for latency: +10.000, 15.000 ms
    shorter ones not recorded: 2 chunks, 1 waits
  queue q chunk 10: 40.000 ms; 0 chunks submitted, 0 draws and dispatches; converter 0 calls 0.000 ms, \
Metal's compiler 0 calls 0.000 ms, shader cache 0 calls 0.000 ms; 6 events lost in it, so it may be several frames
"""
    assert expected in text, text


with tempfile.TemporaryDirectory() as directory:
    statistics(Path(directory))
    older(Path(directory))
    hitches(Path(directory))
print("passed: host_diag_hitches")

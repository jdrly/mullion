"""ADR 0007. Each process reads its own mullion.conf and caches its first OPTIONS5 result."""
import re
import subprocess
import sys
import tempfile
from pathlib import Path

probe = Path(sys.argv[1]).resolve()
game = "swtor_RC2.exe"


def check(app, expected, config="", async_archive="off", queue_residency="off", markers=None, uma=None, **env):
    # the profile's own answer, unless the case sets the option
    profile = "off" if re.search(r"(^|[/\\])swtor_RC2\.exe$", app, re.I) else "on"
    markers, uma = markers or profile, uma or profile
    with tempfile.TemporaryDirectory() as directory:
        Path(directory, "mullion.conf").write_text(config)
        cmd = [probe, app, expected, async_archive, queue_residency, markers, uma]
        result = subprocess.run(cmd, cwd=directory, env=env, text=True, stdout=subprocess.PIPE)
        if result.returncode:
            sys.exit(result.stdout or f"probe exited {result.returncode}")
        for option, off in (("raytracing", expected == "off" and not env.get("MULLION_D3D12_RAYTRACING")),
                            ("immediateMarkers", markers == "off"), ("reportUMA", uma == "off")):
            logged = result.stdout.splitlines().count(f"Mullion: d3d12.{option}=False")
            if logged != int(off):
                sys.exit(f"{app} logged {option}=False {logged} times with {env}")


for name in (game, r"C:\Game\SwToR_rc2.EXE", "/games/SWTOR_RC2.exe"):
    check(name, "off", async_archive="on", queue_residency="on")
for name in ("my_swtor_RC2.exe", "swtor.exe", "swtor_RC2xexe", "swtor_RC2.exe.bak", "swtor_RC2.exe/game.exe"):
    check(name, "on", async_archive="off", queue_residency="off")
check(game, "on", "d3d12.raytracing = True", async_archive="on", queue_residency="on")
check(game, "on", "d3d12.raytracing = False", async_archive="on", queue_residency="on", MULLION_D3D12_RAYTRACING="1")
check(game, "off", "d3d12.raytracing = True", async_archive="on", queue_residency="on", MULLION_D3D12_RAYTRACING="0")
check(game, "on", "d3d12.raytracing = False", async_archive="on", queue_residency="on", MULLION_CONFIG="d3d12.raytracing=True")
check("other.exe", "off", "d3d12.raytracing = False", async_archive="off", queue_residency="off")
check("other.exe", "off", async_archive="off", queue_residency="off", MULLION_D3D12_RAYTRACING="0")
check(game, "on", async_archive="on", queue_residency="on", MULLION_D3D12_RAYTRACING="yes")
check(game, "off", "d3d12.asyncArchive = False\nd3d12.queueResidency = False\n", async_archive="off", queue_residency="off")
check(game, "off", "d3d12.asyncArchive = True\nd3d12.queueResidency = True\n", async_archive="off", queue_residency="off",
      MULLION_D3D12_ASYNC_ARCHIVE="0", MULLION_D3D12_QUEUE_RESIDENCY="0")
check(game, "off", "d3d12.asyncArchive = False\nd3d12.queueResidency = False\n", async_archive="on", queue_residency="on",
      MULLION_D3D12_ASYNC_ARCHIVE="1", MULLION_D3D12_QUEUE_RESIDENCY="1")
check(game, "off", "", async_archive="off", queue_residency="off",
      MULLION_CONFIG="d3d12.asyncArchive=False;d3d12.queueResidency=False")
check("other.exe", "on", "d3d12.asyncArchive = True\nd3d12.queueResidency = True\n", async_archive="on", queue_residency="on")
check("other.exe", "on", "", async_archive="on", queue_residency="on",
      MULLION_D3D12_ASYNC_ARCHIVE="1", MULLION_D3D12_QUEUE_RESIDENCY="1")
check(game, "off", "d3d12.immediateMarkers = True", async_archive="on", queue_residency="on", markers="on")
check(game, "off", async_archive="on", queue_residency="on", markers="on", MULLION_CONFIG="d3d12.immediateMarkers=True")
check("other.exe", "on", "d3d12.immediateMarkers = False", markers="off")
check(game, "off", "d3d12.reportUMA = True", async_archive="on", queue_residency="on", uma="on")
check(game, "off", async_archive="on", queue_residency="on", uma="on", MULLION_CONFIG="d3d12.reportUMA=True")
check("other.exe", "on", "d3d12.reportUMA = False", uma="off")

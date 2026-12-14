"""ADR 0007. Each process reads its own mullion.conf and caches its first OPTIONS5 result."""
import subprocess
import sys
import tempfile
from pathlib import Path

probe = Path(sys.argv[1]).resolve()
game = "swtor_RC2.exe"


def check(app, expected, config="", **env):
    with tempfile.TemporaryDirectory() as directory:
        Path(directory, "mullion.conf").write_text(config)
        result = subprocess.run([probe, app, expected], cwd=directory, env=env, text=True, stdout=subprocess.PIPE)
        if result.returncode:
            sys.exit(result.stdout or f"probe exited {result.returncode}")
        logged = result.stdout.splitlines().count("Mullion: d3d12.raytracing=False")
        if logged != int(expected == "off" and not env.get("MULLION_D3D12_RAYTRACING")):
            sys.exit(f"{app} logged the configuration decision {logged} times with {env}")


for name in (game, r"C:\Game\SwToR_rc2.EXE", "/games/SWTOR_RC2.exe"):
    check(name, "off")
for name in ("my_swtor_RC2.exe", "swtor.exe", "swtor_RC2xexe", "swtor_RC2.exe.bak", "swtor_RC2.exe/game.exe"):
    check(name, "on")
check(game, "on", "d3d12.raytracing = True")
check(game, "on", "d3d12.raytracing = False", MULLION_D3D12_RAYTRACING="1")
check(game, "off", "d3d12.raytracing = True", MULLION_D3D12_RAYTRACING="0")
check(game, "on", "d3d12.raytracing = False", MULLION_CONFIG="d3d12.raytracing=True")
check("other.exe", "off", "d3d12.raytracing = False")
check("other.exe", "off", MULLION_D3D12_RAYTRACING="0")
check(game, "on", MULLION_D3D12_RAYTRACING="yes")

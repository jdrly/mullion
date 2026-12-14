#!/usr/bin/env python3
"""Compile the D3D12 container and retained-bytecode functions without a Metal device."""
import os
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[2]
source = (root / 'src/d3d12/d3d12.cpp').read_text()
graphics = (root / 'src/d3d12/d3d12_pipeline_graphics.cpp').read_text()
start = source.index('static std::atomic<bool> experimental_shader_models;')
end = source.index('bool\nShaderFeaturesSupported(', start)
keep = graphics.index('std::shared_ptr<const std::string>\nMTLD3D12Device::KeepShader(')
with tempfile.TemporaryDirectory() as tmp:
    out = Path(tmp)
    (out / 'shader_container.inc').write_text(source[start:end] + graphics[keep:graphics.index('\n}', keep) + 2])
    subprocess.run([os.environ.get('CC', 'cc'), '-c', 'src/util/sha1/sha1.c', '-o', out / 'sha1.o'],
                   cwd=root, check=True)
    subprocess.run([os.environ.get('CXX', 'c++'), '-std=c++20', '-I', tmp, '-Isrc/util', '-Ilibs',
                    '-Iinclude/native/windows', '-Iinclude/native/directx', 'tests/host/shader_container.cpp',
                    'libs/DXBCParser/BlobContainer.cpp', 'libs/DXBCParser/DXBCUtils.cpp',
                    'src/util/util_md5.cpp', 'src/util/sha1/sha1_util.cpp',
                    out / 'sha1.o', '-o', out / 'shader_container'], cwd=root, check=True)
    raise SystemExit(subprocess.run([out / 'shader_container']).returncode)

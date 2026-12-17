"""Runs tests/uevr_loader_tests.lua with lupa's Lua, for a PC without one.

python -m pip install --target build/test-python lupa==2.8
python tests/uevr_loader_tests.py
"""
import os
from pathlib import Path
import sys

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "build/test-python"))
import lupa.lua54

os.chdir(ROOT)
lupa.lua54.LuaRuntime().execute((ROOT / "tests/uevr_loader_tests.lua").read_text())

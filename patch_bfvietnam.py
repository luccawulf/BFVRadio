#!/usr/bin/env python3
"""Patch BfVietnam.exe to load BFVRadio.dll on startup.

A thin wrapper: all the work is in patch_game.py, which serves both games. Only
the default executable and DLL differ, and they come from GAMES['bfvietnam'].
"""

import sys
from patch_game import main

if __name__ == "__main__":
    sys.exit(main('bfvietnam'))

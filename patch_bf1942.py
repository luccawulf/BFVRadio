#!/usr/bin/env python3
"""Patch BF1942.exe to load BF42Radio.dll on startup.

A thin wrapper: all the work is in patch_game.py, which serves both games. Only
the default executable and DLL differ, and they come from GAMES['bf1942'].
"""

import sys
from patch_game import main

if __name__ == "__main__":
    sys.exit(main('bf1942'))

#!/usr/bin/env python3
"""Forward UniXNU archive build to <device>/package/build-iceland-source-storage.py."""
import os
import runpy
from pathlib import Path

device = Path(os.environ.get('UNIXNU_DEVICE') or Path(__file__).resolve().parents[1]).resolve()
runpy.run_path(str(device / 'package' / Path(__file__).name), run_name='__main__')

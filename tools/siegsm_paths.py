# SPDX-License-Identifier: MIT
"""Keep build data in the invoking project, whether standalone or embedded."""
import os
from pathlib import Path

SIEGSM = Path(__file__).resolve().parents[1]
parent = SIEGSM.parents[1]
ROOT = Path(os.environ.get('FW89_ROOT', parent if (parent / 'tools/fw89.py').is_file()
                           else SIEGSM)).resolve()

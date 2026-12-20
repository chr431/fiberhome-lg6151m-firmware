"""Host-side unit tests.

Puts this directory on `sys.path` so tests can import shared helpers whether
loaded as `tests.unit.x` or discovered directly.
"""
import os as _os
import sys as _sys

_here = _os.path.dirname(_os.path.abspath(__file__))
if _here not in _sys.path:
    _sys.path.insert(0, _here)

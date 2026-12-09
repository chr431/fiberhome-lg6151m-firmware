"""Host-side unit tests.

Importing the package bootstraps a usable POSIX userland for the tests that run
device shell scripts (see _posix.py), and puts this directory on `sys.path`, so
a test imports its helpers by name whether it was imported as `tests.unit.x`
(the runner's way) or directly (unittest's discovery path).
"""
import os as _os
import sys as _sys

_here = _os.path.dirname(_os.path.abspath(__file__))
if _here not in _sys.path:
    _sys.path.insert(0, _here)

try:
    from . import _posix

    _posix.bootstrap()
except ImportError:  # imported as a top-level module, not as tests.unit
    pass

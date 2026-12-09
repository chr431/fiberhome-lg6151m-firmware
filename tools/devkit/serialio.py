"""The serial conventions shared by every console tool.

Two things used to be copied into each tool, and both had already drifted:

* **The busybox line editor's cursor query.** It emits `ESC[6n` when it
  redraws a prompt and then blocks until a terminal answers `ESC[1;1R`. A
  client that misses the query leaves the editor swallowing every later
  character - the "the console lost my line" failure behind three lost staging
  kicks on 2026-11-18. The eight-byte reply was written out in five files.
* **The character pacing.** The measured safe rate on this board is 6 ms per
  character (`lk_write`'s note); the copies used 2.5, 3, 4 and 6 ms. Pacing is
  not a per-tool tuning knob: it is one property of one UART, and a correction
  to it must not require editing five constants.

This module has no serial dependency: it takes the port object's `write`
method, so host tests exercise it with a fake.
"""
from __future__ import annotations

import time

CURSOR_QUERY = b"\x1b[6n"
# What a real terminal answers: row 1, column 1. Eight bytes, and an editor
# that is not waiting has no query to match it against.
CURSOR_REPLY = b"\x1b[1;1R"
# Measured safe character rate at 921600 baud on this board (lk_write.py's
# note: a faster blast drops characters with no flow control).
DEFAULT_PACE = 0.006


def answer_cursor(port, chunk: bytes, on_write=None) -> bool:
    """Answer a cursor query inside |chunk|; True when one was answered.

    |port| is anything with write(bytes) and flush() - a pyserial port or a
    test double. |on_write| lets a caller that also logs the wire record the
    reply (serial_cmd's Dev does). Safe to call on every read: a reply with no
    outstanding query is ignored by the editor.
    """
    if CURSOR_QUERY not in chunk:
        return False
    if on_write is not None:
        on_write(CURSOR_REPLY)
    else:
        port.write(CURSOR_REPLY)
        port.flush()
    return True


def send_paced(port, text: str, pace: float = DEFAULT_PACE) -> None:
    """Write a string one character at a time, then flush."""
    for ch in text:
        port.write(ch.encode())
        port.flush()
        time.sleep(pace)

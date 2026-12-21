"""Shared tab-separated table readers for repository tools and checks."""
from __future__ import annotations

import csv
from collections.abc import Sequence
from pathlib import Path


def read_tsv_rows(
    path: str | Path,
    header: Sequence[str] | None = None,
    *,
    strip: bool = True,
    display_name: str | None = None,
) -> list[list[str]]:
    """Read tab-separated data rows, skipping blank and '#' comment lines.

    When ``header`` is given, the first non-comment row must equal it and is
    consumed; otherwise a missing or mismatched header raises ``ValueError``.
    """
    p = Path(path)
    label = p.name if display_name is None else display_name
    rows: list[list[str]] = []
    seen_header = header is None
    expected = tuple(header) if header is not None else None
    for number, line in enumerate(p.read_text(encoding="utf-8").splitlines(), 1):
        if not line.strip() or line.startswith("#"):
            continue
        cells = [cell.strip() for cell in line.split("\t")] if strip else line.split("\t")
        if not seen_header:
            if tuple(cells) != expected:
                raise ValueError(
                    f"{label}:{number}: header must be {'/'.join(expected or ())}, "
                    f"got {'/'.join(cells)}"
                )
            seen_header = True
            continue
        rows.append(cells)
    if not seen_header:
        raise ValueError(f"{label}: no header row")
    return rows


def read_tsv_dicts(
    path: str | Path,
    columns: Sequence[str] | None = None,
    *,
    skip_comments: bool = True,
    include_line: bool = False,
    display_name: str | None = None,
) -> list[dict[str, str]]:
    """Read a TSV file as a list of dicts keyed by the header row.

    When ``columns`` is given, the parsed header must match ``list(columns)``.
    When ``include_line`` is True, each dict records ``_line`` (1-based line
    number in the source file, including blanks and comments).
    """
    p = Path(path)
    label = p.name if display_name is None else display_name
    raw_lines = p.read_text(encoding="utf-8").splitlines()
    if skip_comments:
        kept = [
            (number, line)
            for number, line in enumerate(raw_lines, 1)
            if line.strip() and not line.startswith("#")
        ]
    else:
        kept = [(number, line) for number, line in enumerate(raw_lines, 1) if line]
    if not kept:
        if columns is not None:
            raise ValueError(f"{label}: no header row")
        return []
    reader = csv.DictReader([line for _number, line in kept], delimiter="\t")
    if columns is not None and reader.fieldnames != list(columns):
        raise ValueError(f"{label}: header {reader.fieldnames!r} is not {list(columns)!r}")
    rows: list[dict[str, str]] = []
    for (number, _line), row in zip(kept[1:], reader, strict=True):
        if include_line:
            row["_line"] = str(number)
        rows.append(row)
    return rows

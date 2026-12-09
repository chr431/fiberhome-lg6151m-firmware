"""Read a boot script's statements on the host, and the ones a host can run.

A test judges what a program does (docs/reference/test-discipline.md R1), so a
boot script's test runs the script where it can. Three of these scripts cannot
be run whole on a workstation: rcS mounts /proc, /sys and /dev, and S05v5logd
writes /data and starts a daemon. What a host can still hold is the *shape* of
the script - which statement comes first, and what guard a statement sits under
- and that is read here from the script's own words, so a re-indented or
re-spelled script reads the same.

`Statement.text` is the script's own line, continuations joined and nothing
else rewritten: a caller runs it under `sh` with the commands it names replaced
by stubs in its own venue, so the behaviour under test is the script's and not
a copy's.

The reader knows what these scripts use and no more: one statement per line,
backslash continuations, quotes, and `if`/`for`/`case`/`{` nesting. A statement in an
`else` or `elif` branch carries the header's guard rather than its own, which
is the conservative reading (a guard that holds for the `if` holds there too).
"""
from __future__ import annotations

from dataclasses import dataclass, field

OPENERS = ("if", "for", "while", "until", "case")
CLOSERS = ("fi", "done", "esac", "}")
# Dropped from a statement's words: they are shell grammar, not an argument.
GRAMMAR = (";", "then", "do", "in")


@dataclass
class Statement:
    """One simple or compound statement of a shell script."""

    line: int
    text: str
    words: tuple[str, ...]
    parents: tuple["Statement", ...] = field(default=(), repr=False)
    end: int = 0  # for a compound header: the line of its closing fi/done/}

    @property
    def head(self) -> str:
        return self.words[0] if self.words else ""

    @property
    def condition(self) -> tuple[str, ...]:
        """A header's own test: `if [ ! -c /dev/null ]` -> `[ ! -c /dev/null ]`."""
        return self.words[1:] if self.head == "if" else self.words


def statements(script: str) -> list[Statement]:
    """The script's statements in order, each with the headers it sits under."""
    out: list[Statement] = []
    stack: list[Statement] = []
    buffer, start = "", 0
    for number, raw in enumerate(script.splitlines(), 1):
        line = raw.rstrip()
        if not buffer:
            if not line.strip() or line.lstrip().startswith("#"):
                continue
            start = number
        if line.endswith("\\"):
            buffer += line[:-1] + " "
            continue
        text = (buffer + line).strip()
        buffer = ""
        words = _words(text)
        if not words:
            continue
        if words[0] in CLOSERS:
            if stack:
                stack.pop().end = number
            continue
        statement = Statement(start, text, words, tuple(stack))
        out.append(statement)
        if words[0] in OPENERS or words[-1] == "{":
            stack.append(statement)
    return out


def with_head(steps: list[Statement], head: str, *tokens: str) -> Statement:
    """The first statement that runs `head` and mentions every token."""
    for step in steps:
        if step.head == head and _mentions(step, tokens):
            return step
    raise AssertionError("no statement runs %s %s" % (head, " ".join(tokens)))


def with_words(steps: list[Statement], *tokens: str) -> Statement:
    """The first statement that mentions every token, whatever it runs."""
    for step in steps:
        if _mentions(step, tokens):
            return step
    raise AssertionError("no statement mentions %s" % " ".join(tokens))


def block(script: str, header: Statement) -> str:
    """A compound statement's own lines, header through closer, verbatim."""
    if not header.end:
        raise AssertionError("the statement at line %d is never closed" % header.line)
    return "\n".join(script.splitlines()[header.line - 1:header.end])


def guarded_by_absent_device(step: Statement, path: str) -> bool:
    """True when `step` runs only while `path` is not a character device."""
    return any(path in parent.condition and "-c" in parent.condition
               and "!" in parent.condition for parent in step.parents)


def _mentions(step: Statement, tokens: tuple[str, ...]) -> bool:
    return all(any(token in word for word in step.words) for token in tokens)


def _words(text: str) -> tuple[str, ...]:
    return tuple(word for word in _without_comment(text).replace(";", " ; ").split()
                 if word not in GRAMMAR)


def _without_comment(text: str) -> str:
    """The statement up to a `#` that starts a word, outside quotes."""
    quote = ""
    for index, char in enumerate(text):
        if quote:
            if char == quote:
                quote = ""
        elif char in "\"'":
            quote = char
        elif char == "#" and (index == 0 or text[index - 1] in " \t"):
            return text[:index]
    return text

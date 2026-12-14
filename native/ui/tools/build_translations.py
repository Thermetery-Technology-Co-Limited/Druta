# Copyright (C) 2026 Thermetery Technology Co Limited
# SPDX-License-Identifier: GPL-3.0-or-later
"""Validate the UTF-8 tables and embed the UI translations in the executable."""
import json
import re
import sys
from pathlib import Path

# Match the whole conversion, including width, length, precision and %%.
# A translation may never turn a label into a new printf instruction.
TOKEN = re.compile(r"%(?:%|[-+#0 ']*(?:[0-9]+|\*)?(?:\.(?:[0-9]*|\*))?"
                   r"(?:hh|ll|[hljztL]|I32|I64)?[diouxXfFeEgGaAcCsSpn])|%")
ESCAPES = {r"\n": "\n", r"\t": "\t", r"\\": "\\", r"\s": " "}


def decode(value):
    return re.sub(r"\\[nts\\]", lambda m: ESCAPES[m[0]], value)


def read_catalog(paths):
    rows = {}
    for path in paths:
        for line_number, line in enumerate(path.read_text(encoding="utf-8-sig").split("\n"), 1):
            if not line:
                continue
            columns = [decode(s) for s in line.split("\t")]
            where = f"{path}:{line_number}"
            if len(columns) != 4 or not all(s.strip() for s in columns):
                raise ValueError(f"{where}: expected four nonempty tab-separated columns")
            key, *values = columns
            if key in rows:
                raise ValueError(f"{where}: duplicate English text {key!r}")
            if any("\0" in s or "##" in s for s in columns):
                raise ValueError(f"{where}: control or widget ID in translation")
            for value in values:
                if TOKEN.findall(key) != TOKEN.findall(value):
                    raise ValueError(f"{where}: format mismatch {key!r} -> {value!r}")
            rows[key] = values
    return rows


def generate(paths, output):
    rows = read_catalog(paths)
    def quote(text):
        return json.dumps(text, ensure_ascii=False)
    lines = ["{" + quote(key) + ", {" + ", ".join(map(quote, rows[key])) + "}},\n"
             for key in sorted(rows)]
    output.write_text("".join(lines), encoding="utf-8")


if __name__ == "__main__":
    generate([Path(p) for p in sys.argv[2:]], Path(sys.argv[1]))

# Copyright (C) 2026 Thermetery Technology Co Limited
# SPDX-License-Identifier: GPL-3.0-or-later
from pathlib import Path

import pytest

from native.ui.tools.build_translations import read_catalog


def test_translated_formats(tmp_path):
    table = tmp_path / "test.tsv"
    table.write_text("Power %u%%\tPotência %u%%\t功耗 %u%%\t功耗 %u%%\n", encoding="utf-8-sig")
    rows = read_catalog([table])
    assert rows["Power %u%%"][1] == "功耗 %u%%"
    with pytest.raises(ValueError, match="duplicate"):
        read_catalog([table, table])


@pytest.mark.parametrize("translated", [
    "%s", "%d", "%n", "%g %u", "%u %.0f", "%u %.*f", "%u %.3f ##button", " ", "a\tb"
])
def test_reject_unsafe_or_incomplete_row(tmp_path, translated):
    table = tmp_path / "bad.tsv"
    table.write_text(f"%u %.3f\t%u %.3f\t{translated}\t%u %.3f\n", encoding="utf-8")
    with pytest.raises(ValueError):
        read_catalog([table])


def test_navigation_and_tuning_vocabulary():
    rows = read_catalog((Path(__file__).parents[1] / "translations").glob("*.tsv"))
    for phrase in ["Monitor", "Daily tuning", "Advanced", "Timings", "Power limit", "Shunt mod",
                   "Load custom skin...", "Expert profiles", "Contribute", "Unlock controls", "Cancel"]:
        assert all(value != phrase or i == 0 for i, value in enumerate(rows[phrase]))
    assert all("XBAR" in value for value in rows["XBAR CLOCK"])
    assert "SYS" not in rows and "XBAR" not in rows

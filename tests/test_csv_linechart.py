import csv
import math
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

from scripts.csv_linechart import COLUMNS, create_pdf, read_csv


class CsvLinechartTest(unittest.TestCase):
    def setUp(self):
        self.directory = tempfile.TemporaryDirectory()
        self.addCleanup(self.directory.cleanup)
        self.path = Path(self.directory.name) / "samples.csv"

    def write_rows(self, rows):
        with self.path.open("w", encoding="utf-8", newline="") as file:
            writer = csv.writer(file)
            writer.writerow(COLUMNS)
            writer.writerows(rows)

    def test_numeric_series_errors_and_alarms(self):
        self.write_rows([
            ["2026-12-01 10:00:00", "snmp", "sensor", "1.5", "C", ""],
            ["2026-12-01 10:00:01", "snmp", "sensor", "", "C", "timeout"],
            ["2026-12-01 10:00:02", "snmp", "sensor", "2.5", "C", ""],
            ["2026-12-01 10:00:02", "system", "sensor", "3", "W", ""],
            ["non disponibile", "alarm", "NUOVO", "allarme, testo", "", ""],
        ])
        series, events = read_csv(self.path)
        samples = series[("snmp", "sensor", "C")]
        self.assertEqual([samples[0][1], samples[2][1]], [1.5, 2.5])
        self.assertTrue(math.isnan(samples[1][1]))
        self.assertEqual(len(series), 2)
        self.assertEqual([event["errore"] for event in events], ["timeout", ""])
        self.assertEqual(events[1]["valore"], "allarme, testo")
        destination = self.path.with_suffix(".pdf")
        self.assertEqual(create_pdf(self.path, destination), (2, 2))
        self.assertTrue(destination.read_bytes().startswith(b"%PDF-"))

    def test_rejects_invalid_numeric_value(self):
        self.write_rows([["2026-12-01 10:00:00", "system", "cpu", "testo", "%", ""]])
        with self.assertRaisesRegex(ValueError, "valore non numerico"):
            read_csv(self.path)

    def test_rejects_missing_columns(self):
        self.write_rows([["2026-12-01 10:00:00", "system", "cpu"]])
        with self.assertRaisesRegex(ValueError, "riga 2"):
            read_csv(self.path)

    def test_multiple_inputs_create_separate_reports(self):
        self.write_rows([["2026-12-01 10:00:00", "system", "cpu", "3", "%", ""]])
        other = self.path.with_name("other.csv")
        other.write_bytes(self.path.read_bytes())
        output = self.path.parent / "reports"
        script = Path(__file__).resolve().parents[1] / "scripts" / "csv_linechart.py"
        result = subprocess.run(
            [sys.executable, str(script), "--output-dir", str(output), str(self.path), str(other)],
            capture_output=True, text=True, check=False,
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertTrue((output / "samples_grafici.pdf").is_file())
        self.assertTrue((output / "other_grafici.pdf").is_file())


if __name__ == "__main__":
    unittest.main()

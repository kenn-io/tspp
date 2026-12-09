#!/usr/bin/env python3
"""Tests for bench/dashboard.py. Run: python3 -m unittest discover -s bench -p '*_test.py'"""

import tempfile
import unittest
from pathlib import Path

import dashboard


class MeasuredTrainingTest(unittest.TestCase):
    def test_rejects_training_on_a_measured_checkout_reached_through_a_symlink(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "elsewhere/app/src").mkdir(parents=True)
            (root / "held-out").mkdir()
            work = root / "bench/.work"
            work.mkdir(parents=True)
            (work / "app").symlink_to(root / "elsewhere/app")
            configs = {"app": "src/tsconfig.json"}
            self.assertEqual(dashboard.measured_training(work, configs, [root / "elsewhere/app/src/tsconfig.json"]),
                             [root / "elsewhere/app/src/tsconfig.json"])
            self.assertEqual(dashboard.measured_training(work, configs, [work / "app/src/tsconfig.json"]),
                             [work / "app/src/tsconfig.json"])
            self.assertEqual(dashboard.measured_training(work, configs, [root / "held-out/tsconfig.json"]), [])


if __name__ == "__main__":
    unittest.main()

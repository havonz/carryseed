# SPDX-License-Identifier: GPL-3.0-or-later
import unittest
from unittest.mock import Mock, patch

import batch
import business


@patch("business.time.sleep", lambda _: None)
class Business(unittest.TestCase):
    def test_guard(self):
        row = business.samples()[0]
        device = Mock()
        for expected, screen in [
            ("foreground_changed", dict(app="other")),
            ("unexpected_layout", dict(app=row["bundle"], width=400, height=800))
        ]:
            device.call.return_value = screen
            with self.assertRaisesRegex(batch.Blocked, expected):
                business.run_task(device, row, False, Mock(), batch.Blocked)
        self.assertTrue(all(c.args[0] == "screen" for c in device.call.call_args_list))
        with self.assertRaisesRegex(batch.Blocked, "unverified_recipe"):
            business.run_task(device, dict(row, build="0"), False, Mock(), batch.Blocked)

    def test_reopen(self):
        for row, expected in zip(business.samples(), ("Carryseed Orchard", "Summer Garden", "Your next idea")):
            device = Mock()
            device.call.return_value = dict(app=row["bundle"], width=1078, height=1568, frame=12,
                                            texts=[dict(text=t) for t in ("Untitled.txt", "How it works", "Assets")])
            checks = []
            business.run_task(device, row, True, checks.append, batch.Blocked)
            self.assertEqual(checks[-1], expected)
            for call in device.call.call_args_list:
                if call.args[0] in ("tap", "swipe"):
                    self.assertIn("frame=12", call.args)
                if call.args[0] == "type":
                    self.assertIn(call.args[1], ("text=:", "text=edit orchard.txt"))

    def test_scroll_only_retries_on_start_page(self):
        row = business.samples()[2]
        for extra, count in [(["Widgets"], 3), (["An Empty Widget"], 1), ([], 1)]:
            device = Mock()
            labels = ["How it works", "Assets"] + extra
            device.call.return_value = dict(app=row["bundle"], width=1078, height=1568, frame=1,
                                            texts=[dict(text=t) for t in labels])
            business.run_task(device, row, False, Mock(), batch.Blocked)
            self.assertEqual(sum(c.args[0] == "swipe" for c in device.call.call_args_list), count)

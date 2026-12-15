# SPDX-License-Identifier: GPL-2.0
"""The address-free diagram must reproduce both verified mincore masks."""
from unittest import TestCase
from xml.etree import ElementTree

from plot_resident import render


class PageDiagram(TestCase):
    def setUp(self):
        batch = (1 << 32) - 1
        self.shadow = dict(feed="host-shadow", common=["same"], boot="boot1",
                           hits=[8, 8, 0], masks=[batch, batch << 128, batch << 32])
        self.protect = dict(feed="host-protect", common=["same"], boot="boot2",
                            hits=[0, 0, 0], masks=[batch << 8, batch << 224, batch << 96])

    def test_page_order(self):
        root = ElementTree.fromstring(render(self.shadow, self.protect))
        panels = [g for g in root.findall(".//{*}g") if "transform" in g.attrib]
        self.assertEqual(len(panels), 6)
        for i, panel in enumerate(panels):
            result = (self.shadow, self.protect)[i % 2]
            marks = panel.findall("{*}g")
            self.assertEqual(len(marks), 32)
            tags = panel.findall("{*}rect")[2]
            self.assertEqual(int(tags.get("y")), 52 if i in (2, 3) else 0)
            mask, lost = 0, 0
            for mark in marks:
                label, symbol = list(mark)
                page = int(label.text.split()[1])
                mask |= 1 << page
                if symbol.tag.endswith("path"):
                    lost += 1
                    self.assertLess(page % 128, 8)
                else:
                    self.assertEqual(float(symbol.get("cx")), 13 * (page % 32) + 5.5)
                    self.assertEqual(float(symbol.get("cy")), 13 * (page // 32) + 5.5)
            self.assertEqual(mask, result["masks"][i // 2])
            self.assertEqual(lost, result["hits"][i // 2])

    def test_unmatched_boot_rejected(self):
        self.protect["boot"] = self.shadow["boot"]
        with self.assertRaises(ValueError):
            render(self.shadow, self.protect)

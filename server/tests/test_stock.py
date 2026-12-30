"""python -m unittest discover -s server/tests"""
import json
import queue
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import gamedeck_app as app  # noqa: E402


def branches(**inv):
    return "".join(f'<a class="branch-label" onclick="openBranchModal({k[1:]})">x'
                   f'<span data-inventory="{v}"></span></a>' for k, v in inv.items())


def tile(pid, presale=False):
    return {"id": pid, "title": f"Game {pid} Nintendo Switch 2", "url": f"https://x/brand/{pid}",
            "manufacturer": "Nintendo Switch", "price": 100.0, "presale": presale}


class StockTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        d = Path(self.tmp.name)
        self.cache = app.BranchStockCache(d / "stock.json")
        self.media = app.MediaCache(d / "media.json", d / "img")
        for target, value in (("get_branch_stock_cache", self.cache), ("get_media", self.media)):
            p = mock.patch.object(app, target, return_value=value)
            p.start()
            self.addCleanup(p.stop)
        cfg_path = d / "config.json"
        cfg_path.write_text(json.dumps({"sync": {"stock_source": "allowlist"}, "filters": {
            "exclude_keywords": [], "allow_ids": [1, 2, 3, 4],
            "sap_extras": [{"id": -5, "title": "Extra", "console": "PlayStation 5", "price": 1}],
        }}), encoding="utf-8")
        self.cfg = app.Config(cfg_path)
        self.scraper = app.BugScraper(self.cfg, app.LogBus(queue.Queue(), mock.Mock()))

    def build(self, tiles):
        with mock.patch.object(self.scraper, "fetch_category", return_value=tiles):
            cat = self.scraper.build(["https://x/cat"])
        return cat, sorted(g["id"] for g in cat["games"])

    def test_sap_list_alone_never_publishes(self):
        tiles = [tile(1), tile(2), tile(3), tile(4, presale=True), tile(9)]
        for mode in ("allowlist", "hybrid"):
            self.cfg.data["sync"]["stock_source"] = mode
            self.assertEqual(self.build(tiles)[1], [])
        self.cache.set_result(1, "1", "1")
        self.cache.set_result(2, "0", "1")
        self.cache.set_result(4, "1", "1")   # the site reports pre-orders as in stock
        self.cache.set_result(9, "1", "1")
        self.assertEqual(self.build(tiles)[1], [1, 9])
        self.cfg.data["sync"]["stock_source"] = "allowlist"
        cat, ids = self.build(tiles)
        self.assertEqual(ids, [1])
        self.assertEqual(cat["candidates"], 4)

    def test_extras_need_opt_in(self):
        self.cfg.data["filters"]["show_unverified_extras"] = True
        self.assertEqual(self.build([])[1], [-5])

    def test_parsing(self):
        p = self.scraper.parse_branch_only_stock
        self.assertEqual(p(branches(b12=1, b40=0))[0], "0")
        self.assertEqual(p(branches(b40=1))[0], "1")
        self.assertEqual(p(branches(b12=1))[0], "0")
        self.assertEqual(p("short notice")[0], "?")
        self.assertEqual(p("לא ניתן לבדוק מלאי")[0], "rate_limited")
        delivery_only = 'משלוחים <span data-inventory="1"></span>' + branches(b40=0)
        self.assertEqual(self.scraper.parse_stock(delivery_only), "out")

    def test_misses_expire_in_stock(self):
        self.cache.set_result(1, "1", "1")
        self.assertEqual([self.cache.set_miss(1) for _ in range(3)], [False, False, True])
        self.assertEqual(self.cache.get_b40(1), "?")
        self.cache.set_result(1, "1", "1")
        self.assertFalse(self.cache.set_miss(1))


if __name__ == "__main__":
    unittest.main()

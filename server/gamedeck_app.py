#!/usr/bin/env python3
# -*- coding: utf-8 -*-
r"""
GameDeck Server  v1.0.0
=======================

Portable Windows kiosk backend for the "GameDeck IoT" retail display.

What it does
------------
1. Scrapes Bug.co.il game categories / product pages for 5 consoles and reads the
   *store branch* stock of "חולון - קניון חולון" only (branch id 40).
2. Publishes the result as ``catalog.json`` on a tiny built-in HTTP server (port 8000).
3. Broadcasts ``GAMEDECK_SERVER:<ip>:8000`` over UDP (port 4210) every 3 s and answers
   ``DISCOVER_GAMEDECK`` probes, so the ESP32 finds this PC with zero configuration.
4. Repeats automatically every 45 minutes.

Everything is configurable from ``config.json`` / ``urls.txt`` that are created next to
the .exe on first run. No code edits, no hardcoded IPs.

CLI
---
    GameDeck_Server.exe                  # GUI (default)
    GameDeck_Server.exe --no-gui         # headless server + scheduler
    GameDeck_Server.exe --once           # scrape once, write catalog.json, exit
    GameDeck_Server.exe --once --limit 15
    GameDeck_Server.exe --probe          # dump debug HTML into .\debug\
"""

from __future__ import annotations

import argparse
import ctypes
import json
import logging
import os
import queue
import re
import socket
import sys
import threading
import time
import unicodedata
import webbrowser
from concurrent.futures import ThreadPoolExecutor, as_completed
from datetime import datetime, timezone
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from logging.handlers import RotatingFileHandler
from pathlib import Path
from typing import Any, Callable, Iterable
from urllib.parse import urljoin, urlparse, parse_qs

# Make Hebrew text safe on cp1252 consoles and when frozen with --noconsole
# (in a windowed PyInstaller build sys.stdout / sys.stderr are None).
def _fix_console_streams() -> None:
    for name in ("stdout", "stderr"):
        stream = getattr(sys, name, None)
        if stream is None:
            try:
                setattr(sys, name, open(os.devnull, "w", encoding="utf-8"))
            except Exception:
                pass
            continue
        try:
            stream.reconfigure(encoding="utf-8", errors="replace")
        except Exception:
            pass


_fix_console_streams()

APP_NAME = "GameDeck Server"
APP_VERSION = "1.0.0"
CONFIG_NAME = "config.json"
URLS_NAME = "urls.txt"
CATALOG_NAME = "catalog.json"
LOG_NAME = "gamedeck.log"

# --------------------------------------------------------------------------------------
# Default configuration (written to config.json on first run)
# --------------------------------------------------------------------------------------

DEFAULT_CONFIG: dict[str, Any] = {
    "server": {
        "http_port": 8000,
        "udp_port": 4210,
        "beacon_interval_sec": 3,
        "bind": "0.0.0.0",
    },
    "sync": {
        "interval_minutes": 45,
        "request_timeout_sec": 15,
        "workers": 6,
        "min_request_gap_sec": 0.08,
        "max_pages_per_category": 8,
        "max_products_per_category": 120,
        "retry_count": 2,
        "retry_backoff_sec": 2,
        "sync_on_start": True,
        "enrich": "in_stock",          # "none" | "in_stock" | "all"
    },
    "bug": {
        "base_url": "https://www.bug.co.il",
        "branch_id": 40,               # חולון - קניון חולון
        "branch_name": "חולון - קניון חולון",
        "inventory_url": "https://www.bug.co.il/product/check-inventory?productId={id}",
        "user_agent": (
            "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 "
            "(KHTML, like Gecko) Chrome/131.0.0.0 Safari/537.36"
        ),
        "use_cloudscraper": False,
    },
    "consoles": [
        "PlayStation 5",
        "PlayStation 4",
        "Nintendo Switch",
        "Nintendo Switch 2",
        "Xbox Series X",
    ],
    "filters": {
        "presale_ids": [],
        "exclude_keywords": [
            "controller", "בקר", "שלט", "אוזניות", "headset", "מטען", "charger",
            "כיסוי", "case", "כונן", "ssd", "מנוי", "subscription", "playstation plus",
            "wallet", "ארנק", "כרטיס", "gift card", "מקלדת", "עכבר", "מוניטור",
            "קונסולה", "console", "מסך", "דיסק", "אביזר", "accessory",
        ],
        "min_price": 1,
    },
    "ui": {
        "open_log_on_start": False,
        "window_width": 1240,
        "window_height": 790,
    },
    "media": {
        "download_images": True,
        "image_px": 420,
        "description_chars": 220,
    },
}

DEFAULT_URLS = """\
# GameDeck IoT - target pages (one per line)
# -----------------------------------------
# A *category* URL  -> all games found on that category (pagination is followed).
# A *product* URL   -> that single game (must contain /brand/ in the path).
# Lines starting with # are ignored. The file is re-read on every sync.

https://www.bug.co.il/playstation5
https://www.bug.co.il/playstation/
https://www.bug.co.il/nintendo-switch/
https://www.bug.co.il/xboxseriesx
"""

# --------------------------------------------------------------------------------------
# Paths / first-run files
# --------------------------------------------------------------------------------------


def app_dir() -> Path:
    """Directory of the .exe (frozen) or of this script (development)."""
    if getattr(sys, "frozen", False):
        return Path(sys.executable).resolve().parent
    return Path(__file__).resolve().parent


def _writable(path: Path) -> bool:
    try:
        path.mkdir(parents=True, exist_ok=True)
        probe = path / ".gamedeck_write_test"
        probe.write_text("ok", encoding="utf-8")
        probe.unlink()
        return True
    except Exception:
        return False


def data_dir() -> Path:
    """Where config.json / catalog.json / logs live.

    Normally next to the .exe (drag-and-drop portable). If that folder is read-only
    (e.g. the exe was put in Program Files), fall back to %LOCALAPPDATA%\\GameDeck.
    """
    preferred = app_dir()
    if _writable(preferred):
        return preferred
    fallback = Path(os.environ.get("LOCALAPPDATA", Path.home())) / "GameDeck"
    fallback.mkdir(parents=True, exist_ok=True)
    return fallback


DATA_DIR = data_dir()
CONFIG_PATH = DATA_DIR / CONFIG_NAME
URLS_PATH = DATA_DIR / URLS_NAME
CATALOG_PATH = DATA_DIR / CATALOG_NAME
LOG_PATH = DATA_DIR / LOG_NAME
IMAGES_DIR = DATA_DIR / "images"
THUMBS_DIR = DATA_DIR / "thumbs"
META_PATH = DATA_DIR / "media_cache.json"
STOCK_CACHE_PATH = DATA_DIR / "holon_stock_cache.json"


def ensure_default_files() -> None:
    if not URLS_PATH.exists():
        URLS_PATH.write_text(DEFAULT_URLS, encoding="utf-8")
    if not CONFIG_PATH.exists():
        CONFIG_PATH.write_text(
            json.dumps(DEFAULT_CONFIG, indent=2, ensure_ascii=False), encoding="utf-8"
        )
    IMAGES_DIR.mkdir(parents=True, exist_ok=True)
    THUMBS_DIR.mkdir(parents=True, exist_ok=True)


# --------------------------------------------------------------------------------------
# Text helpers
# --------------------------------------------------------------------------------------

_HE_LETTERS = {
    "א": "a", "ב": "b", "ג": "g", "ד": "d", "ה": "h", "ו": "v", "ז": "z",
    "ח": "h", "ט": "t", "י": "i", "כ": "k", "ך": "k", "ל": "l", "מ": "m",
    "ם": "m", "נ": "n", "ן": "n", "ס": "s", "ע": "a", "פ": "p", "ף": "f",
    "צ": "ts", "ץ": "ts", "ק": "k", "ר": "r", "ש": "sh", "ת": "t",
}
_HEBREW_RE = re.compile(r"[\u0590-\u05FF]")


def transliterate_hebrew(text: str) -> str:
    """Very small Hebrew -> Latin transliteration (consonants only)."""
    if not text:
        return ""
    text = unicodedata.normalize("NFC", text)
    text = "".join(ch for ch in text if not ("\u0591" <= ch <= "\u05C7"))
    return "".join(_HE_LETTERS.get(ch, ch) for ch in text)


def smart_latin(text: str, limit: int = 80) -> str:
    """ASCII-safe display string for the ESP32 (which has no Hebrew font).

    If the title is mostly Latin (typical for game names) the Hebrew words are dropped,
    otherwise the whole string is transliterated.
    """
    if not text:
        return ""
    text = unicodedata.normalize("NFC", text).strip()
    if not text:
        return ""
    ascii_ratio = sum(1 for ch in text if ord(ch) < 128) / len(text)
    if ascii_ratio >= 0.45:
        parts = [p for p in text.split() if not _HEBREW_RE.search(p)]
        candidate = " ".join(parts).strip(" -–|,'\"")
        if len(candidate) >= 5:
            text = candidate
        else:
            text = transliterate_hebrew(text)
    else:
        text = transliterate_hebrew(text)
    text = re.sub(r"\s{2,}", " ", text).strip()
    return text[:limit]


def rtl(text: str) -> str:
    """Reorder Hebrew text for Tk, which has no Unicode BiDi engine of its own."""
    if not text or not _HEBREW_RE.search(text):
        return text
    try:
        from bidi.algorithm import get_display

        return get_display(text)
    except Exception:
        return text


def parse_price(text: str) -> float | None:
    if not text:
        return None
    cleaned = text.replace(",", "").replace("\xa0", " ")
    m = re.search(r"(\d+(?:\.\d+)?)", cleaned)
    if not m:
        return None
    try:
        return float(m.group(1))
    except ValueError:
        return None


def clean_title(title: str, manufacturer: str = "") -> str:
    """Bug's data-fullName appends the manufacturer / console to the product name."""
    t = re.sub(r"\s{2,}", " ", (title or "")).strip(" -–|")
    if not t:
        return ""
    noise = [manufacturer, "Playstation - PS5", "Playstation - PS4",
             "Nintendo Switch", "Xbox Series X", "Xbox"]
    for n in noise:
        if not n:
            continue
        n = n.strip()
        # trailing " - <noise>" / " <noise>"
        for pat in (rf"\s*[-–|]\s*{re.escape(n)}$", rf"\s+{re.escape(n)}$"):
            t2 = re.sub(pat, "", t, flags=re.I).strip()
            if t2 and t2 != t:
                t = t2
        # leading "<x> - <noise> " artefact seen in some pixels/fullName values
        t = re.sub(rf"^[\w\"']{{1,3}}\s*[-–|]\s*{re.escape(n)}\s+", "", t, flags=re.I).strip()
    t = re.sub(r"^(?:5|4)\s*-\s*", "", t).strip()
    return re.sub(r"\s{2,}", " ", t).strip(" -–|.,•")


# --------------------------------------------------------------------------------------
# Logging
# --------------------------------------------------------------------------------------


class LogBus:
    """Fan-out logger: file + (optional) in-memory queue for the GUI."""

    def __init__(self, events: "queue.Queue[tuple]", file_log: logging.Logger):
        self.events = events
        self.file_log = file_log
        self._lock = threading.Lock()

    def __call__(self, level: str, msg: str) -> None:
        ts = datetime.now().strftime("%H:%M:%S")
        line = f"[{ts}] {msg}"
        level = level.lower()
        with self._lock:
            getattr(self.file_log, level if level in ("info", "warning", "error", "debug") else "info")(msg)
        try:
            self.events.put_nowait(("log", level, line))
        except Exception:
            pass


def setup_file_logging() -> logging.Logger:
    logger = logging.getLogger("gamedeck")
    logger.setLevel(logging.DEBUG)
    logger.propagate = False
    if not logger.handlers:
        try:
            handler = RotatingFileHandler(
                LOG_PATH, maxBytes=2 * 1024 * 1024, backupCount=2, encoding="utf-8"
            )
            handler.setFormatter(logging.Formatter("%(asctime)s %(levelname)-7s %(message)s"))
            logger.addHandler(handler)
        except Exception:
            pass
    return logger


# --------------------------------------------------------------------------------------
# Config
# --------------------------------------------------------------------------------------


def deep_merge(base: dict, override: dict) -> dict:
    out = dict(base)
    for k, v in (override or {}).items():
        if isinstance(v, dict) and isinstance(out.get(k), dict):
            out[k] = deep_merge(out[k], v)
        else:
            out[k] = v
    return out


class Config:
    def __init__(self, path: Path = CONFIG_PATH):
        self.path = path
        self._lock = threading.Lock()
        self._mtime = 0.0
        self.data: dict[str, Any] = dict(DEFAULT_CONFIG)
        self.reload(force=True)

    def reload(self, force: bool = False) -> bool:
        try:
            mtime = self.path.stat().st_mtime
        except OSError:
            return False
        with self._lock:
            if not force and mtime == self._mtime:
                return False
            try:
                raw = json.loads(self.path.read_text(encoding="utf-8-sig"))
                self.data = deep_merge(DEFAULT_CONFIG, raw)
                self._mtime = mtime
                return True
            except Exception as exc:
                logging.getLogger("gamedeck").warning("config.json invalid: %s", exc)
                return False

    def get(self, dotted: str, default: Any = None) -> Any:
        node: Any = self.data
        for part in dotted.split("."):
            if not isinstance(node, dict) or part not in node:
                return default
            node = node[part]
        return node


def load_target_urls(path: Path = URLS_PATH) -> list[str]:
    if not path.exists():
        path.write_text(DEFAULT_URLS, encoding="utf-8")
    urls: list[str] = []
    for line in path.read_text(encoding="utf-8-sig").splitlines():
        line = line.strip()
        if not line or line.startswith("#"):
            continue
        if not line.startswith(("http://", "https://")):
            line = "https://" + line
        urls.append(line)
    # de-duplicate, keep order
    seen: set[str] = set()
    out: list[str] = []
    for u in urls:
        key = u.rstrip("/").lower()
        if key not in seen:
            seen.add(key)
            out.append(u)
    return out


# --------------------------------------------------------------------------------------
# Scraper
# --------------------------------------------------------------------------------------


def make_http_session(cfg: Config):
    import requests  # imported lazily so --help works without deps

    ua = cfg.get("bug.user_agent", DEFAULT_CONFIG["bug"]["user_agent"])
    if cfg.get("bug.use_cloudscraper", False):
        try:
            import cloudscraper  # type: ignore

            session = cloudscraper.create_scraper(browser={"browser": "chrome", "platform": "windows"})
        except Exception:
            session = requests.Session()
    else:
        session = requests.Session()
    session.headers.update(
        {
            "User-Agent": ua,
            "Accept": "text/html,application/xhtml+xml,application/xml;q=0.9,*/*;q=0.8",
            "Accept-Language": "he-IL,he;q=0.9,en-US;q=0.8,en;q=0.7",
            "Cache-Control": "no-cache",
        }
    )
    return session


class BugScraper:
    """Scrapes Bug.co.il categories / products and the Holon branch stock."""

    CUBE_ID_ATTRS = ("data-prodid", "data-productid")

    def __init__(self, cfg: Config, log: LogBus, on_progress: Callable[[int, int, str], None] | None = None):
        self.cfg = cfg
        self.log = log
        self.on_progress = on_progress
        self.base = cfg.get("bug.base_url", "https://www.bug.co.il").rstrip("/")
        self.branch_id = int(cfg.get("bug.branch_id", 40))
        self.branch_name = cfg.get("bug.branch_name", "חולון - קניון חולון")
        self.inventory_url = cfg.get(
            "bug.inventory_url",
            "https://www.bug.co.il/product/check-inventory?productId={id}",
        )
        self.timeout = float(cfg.get("sync.request_timeout_sec", 20))
        self.retries = int(cfg.get("sync.retry_count", 3))
        self.backoff = float(cfg.get("sync.retry_backoff_sec", 2))
        self.min_gap = float(cfg.get("sync.min_request_gap_sec", 0.12))
        self.session = make_http_session(cfg)
        self._gap_lock = threading.Lock()
        self._last_request = 0.0
        self._stock_cache: dict[int, str] = {}
        self._cache_lock = threading.Lock()

    # -- low level -----------------------------------------------------------------
    def _throttle(self) -> None:
        with self._gap_lock:
            delta = time.time() - self._last_request
            if delta < self.min_gap:
                time.sleep(self.min_gap - delta)
            self._last_request = time.time()

    def _get(self, url: str) -> "Any":
        last_exc: Exception | None = None
        for attempt in range(1, self.retries + 1):
            try:
                self._throttle()
                resp = self.session.get(url, timeout=self.timeout)
                if resp.status_code in (429, 500, 502, 503, 504):
                    raise RuntimeError(f"HTTP {resp.status_code}")
                return resp
            except Exception as exc:  # noqa: BLE001
                last_exc = exc
                if attempt < self.retries:
                    time.sleep(self.backoff * attempt)
        raise RuntimeError(f"GET {url} failed: {last_exc}")

    # -- category pages ------------------------------------------------------------
    @staticmethod
    def _last_page(soup, url: str) -> int:
        pages = [1]
        for a in soup.find_all("a", href=True):
            m = re.search(r"[?&]page=(\d+)", a["href"])
            if m:
                pages.append(int(m.group(1)))
        return max(pages)

    def _parse_tiles(self, html: str) -> list[dict]:
        from bs4 import BeautifulSoup

        soup = BeautifulSoup(html, "html.parser")
        tiles: list[dict] = []
        for cube in soup.find_all("div", attrs={"class": re.compile(r"product-cube")}):
            pid = None
            for attr in self.CUBE_ID_ATTRS:
                if cube.has_attr(attr):
                    pid = cube[attr]
                    break
            if not pid:
                continue
            link = cube.find("a", href=re.compile(r"/brand/"))
            href = link["href"] if link else ""
            h4 = cube.find("h4")
            title = h4.get_text(" ", strip=True) if h4 else ""
            if not title:
                title = (cube.get("data-fullname") or "").strip()
            manufacturer = (cube.get("data-manufacturer") or "").strip()
            title = clean_title(title, manufacturer)
            price_el = cube.find("div", class_="price")
            price_txt = ""
            if price_el:
                # Sale cards are <del>regular</del><span>sale</span>; the
                # current price is the <ins>/<span>, not the struck-through one.
                current = price_el.find("ins") or price_el.find("span")
                price_txt = (current or price_el).get_text(" ", strip=True)
            badge = " ".join((img.get("alt") or "") for img in cube.find_all("img"))
            presale = ("מכירה מוקדמת" in badge) or ("הזמנה מוקדמת" in badge)
            tiles.append(
                {
                    "id": int(re.sub(r"\D", "", str(pid)) or 0),
                    "title": title,
                    "url": urljoin(self.base + "/", href) if href else "",
                    "manufacturer": manufacturer,
                    "price": parse_price(price_txt),
                    "presale": presale,
                }
            )
        return tiles

    def fetch_category(self, url: str, max_products: int) -> list[dict]:
        from bs4 import BeautifulSoup

        found: dict[int, dict] = {}
        first = self._get(url)
        soup = BeautifulSoup(first.text, "html.parser")
        last_page = min(self._last_page(soup, url), int(self.cfg.get("sync.max_pages_per_category", 12)))
        self.log("info", f"  category {url} -> {last_page} page(s)")
        for tile in self._parse_tiles(first.text):
            if tile["id"]:
                found.setdefault(tile["id"], tile)

        for page in range(2, last_page + 1):
            if len(found) >= max_products:
                break
            sep = "&" if "?" in url else "?"
            try:
                resp = self._get(f"{url}{sep}page={page}")
            except Exception as exc:  # noqa: BLE001
                self.log("warning", f"  page {page} failed: {exc}")
                continue
            new = 0
            for tile in self._parse_tiles(resp.text):
                if tile["id"] and tile["id"] not in found:
                    found[tile["id"]] = tile
                    new += 1
            if new == 0:
                break
        return list(found.values())[:max_products]

    # -- product pages -------------------------------------------------------------
    def fetch_product_page(self, url: str) -> dict:
        from bs4 import BeautifulSoup

        resp = self._get(url)
        html = resp.text
        soup = BeautifulSoup(html, "html.parser")

        pid = 0
        m = re.search(r"var\s+productID\s*=\s*(\d+)", html)
        if m:
            pid = int(m.group(1))

        title = ""
        h1 = soup.find("h1", id="product-page-prodict-title") or soup.find("h1")
        manufacturer = ""
        if h1:
            mfr_el = h1.find(class_="p-manufacturer")
            if mfr_el:
                manufacturer = mfr_el.get_text(" ", strip=True)
            title = h1.get_text(" ", strip=True)
            if manufacturer and title.startswith(manufacturer):
                title = title[len(manufacturer):].strip()
            elif manufacturer and title.endswith(manufacturer):
                title = title[: -len(manufacturer)].strip()
            title = re.sub(r"\s{2,}", " ", title).strip()
        if not title:
            og = soup.find("meta", property="og:title")
            title = (og.get("content") or "").strip() if og else ""

        sku = ""
        bc = soup.find(id="barcode-container")
        if bc:
            digits = re.sub(r"\D", "", bc.get_text(" ", strip=True))
            sku = digits
        if not sku:
            inv = soup.find(id="inventory-check")
            if inv and inv.get("data-barcode"):
                sku = re.sub(r"\D", "", inv["data-barcode"])

        price = None
        pc = soup.find(id="product-price-container")
        if pc:
            ins = pc.find("ins")
            price = parse_price(ins.get_text(" ", strip=True) if ins else pc.get_text(" ", strip=True))

        manufacturer = ""
        mfr = soup.find(class_="p-manufacturer")
        if mfr:
            manufacturer = mfr.get_text(" ", strip=True)
        title = clean_title(title, manufacturer)

        # --- image (prefer the gallery, then og:image) ------------------------------
        candidates: list[str] = []
        gallery = soup.find(id="image-gallery")
        if gallery:
            for img in gallery.find_all("img"):
                for attr in ("data-original", "data-src", "src"):
                    v = (img.get(attr) or "").strip()
                    if v and "lazy" not in v.lower():
                        candidates.append(v)
        og_img = soup.find("meta", property="og:image")
        if og_img and og_img.get("content"):
            candidates.append(og_img["content"].strip())

        images: list[str] = []
        for c in candidates:
            if c.startswith("//"):
                c = "https:" + c
            elif c.startswith("/"):
                c = self.base + c
            if c.startswith("http") and c not in images:
                images.append(c)
        image = images[0] if images else ""

        # --- short description ------------------------------------------------------
        desc = ""
        desc_el = soup.find(id="product-description-inner") or soup.find(id="product-description")
        if desc_el:
            desc = desc_el.get_text(" ", strip=True)
            desc = re.sub(r"\s{2,}", " ", desc).strip()
        if desc and title and desc.lower().startswith(title.lower()):
            desc = desc[len(title):].lstrip(" -–|:.,•")
        limit = int(self.cfg.get("media.description_chars", 220))
        if len(desc) > limit:
            cut = desc[:limit]
            dot = max(cut.rfind(". "), cut.rfind("! "), cut.rfind("? "))
            desc = (cut[: dot + 1] if dot > limit * 0.55 else cut.rstrip() + "…")

        badges = " ".join((img.get("alt") or "") for img in soup.find_all("img"))
        presale = ("מכירה מוקדמת" in badges) or ("הזמנה מוקדמת" in badges)

        return {"id": pid, "title": title, "sku": sku, "price": price,
                "manufacturer": manufacturer, "url": url,
                "image": image, "images": images, "desc": desc, "presale": presale}

    # -- stock ---------------------------------------------------------------------
    _BRANCH_RE = re.compile(
        r"openBranchModal\((?P<id>\d+)\)[^>]*>\s*(?P<name>.*?)\s*"
        r"<span[^>]*data-inventory=['\"]?(?P<inv>[01])",
        re.S,
    )

    def parse_stock(self, html: str) -> str:
        """'in' | 'out' | '?' for the configured branch only. National delivery
        stock does not count: the game is not on the branch's shelf."""
        b40, _ = self.parse_branch_only_stock(html)
        return {"1": "in", "0": "out"}.get(b40, "?")

    def parse_branch_only_stock(self, html: str) -> tuple[str, str]:
        """Strictly parse configured branch (Holon #40) stock and delivery stock.
        Returns (b40, delivery) where b40 is '1', '0', 'rate_limited', or '?'.
        """
        if not html:
            return ("rate_limited", "?")
        if "לא ניתן לבדוק מלאי" in html or "נסו שוב בעוד דקה" in html:
            return ("rate_limited", "?")
        if "חסר זמנית במלאי" in html or "אזל מהמלאי" in html:
            return ("0", "0")
        if "branch-label" not in html:
            # A short notice instead of the branch list is not throttling:
            # treating it as such made the monitor retry one product forever.
            return ("?", "?")
        delivery = re.search(
            r"משלוחים\s*<span[^>]*data-inventory=['\"]?(?P<inv>[01])",
            html, re.S)
        delivery_inv = delivery.group("inv") if delivery else "?"
        branch_inv = "?"
        for m in self._BRANCH_RE.finditer(html):
            if int(m.group("id")) == self.branch_id:
                branch_inv = m.group("inv")
                break
        if branch_inv == "?":
            target = re.sub(r"\s+", " ", self.branch_name).strip()
            for m in self._BRANCH_RE.finditer(html):
                name = re.sub(r"\s+", " ", re.sub(r"<[^>]+>", " ", m.group("name"))).strip()
                if name == target or ("חולון" in name and "קניון" in name):
                    branch_inv = m.group("inv")
                    break
        if (branch_inv == "?" and f"openBranchModal({self.branch_id})" not in html
                and self.branch_name not in html):
            branch_inv = "0"  # a full branch list without ours: not sold there
        return (branch_inv, delivery_inv)

    def fetch_branch_only_stock(self, product_id: int) -> tuple[str, str]:
        if not product_id:
            return ("?", "?")
        try:
            resp = self.session.get(self.inventory_url.format(id=product_id), timeout=self.timeout)
            if resp.status_code in (429, 403, 503):
                return ("rate_limited", "?")
            if resp.status_code != 200:
                return ("?", "?")
            return self.parse_branch_only_stock(resp.text)
        except Exception as exc:  # noqa: BLE001
            # Being offline says nothing about this product: back off and retry.
            self.log("warning", f"  holon stock {product_id} failed: {exc}")
            return ("rate_limited", "?")

    def fetch_stock(self, product_id: int) -> str:
        if not product_id:
            return "?"
        with self._cache_lock:
            if product_id in self._stock_cache:
                return self._stock_cache[product_id]
        try:
            resp = self._get(self.inventory_url.format(id=product_id))
            state = self.parse_stock(resp.text)
        except Exception as exc:  # noqa: BLE001
            self.log("warning", f"  stock {product_id} failed: {exc}")
            state = "?"
        with self._cache_lock:
            self._stock_cache[product_id] = state
        return state

    # -- classification ------------------------------------------------------------
    def classify(self, manufacturer: str, title: str, url: str) -> str | None:
        m = (manufacturer or "").lower()
        t = title or ""
        tl = t.lower()
        u = (url or "").lower()

        if "switch" in m or "switch" in tl or "נינטנדו" in t or "סוויץ" in t:
            if re.search(r"switch\s*2|switch2|\bns\s*2\b|סוויץ[\u05F3'\u2019]?\s*2", tl):
                return "Nintendo Switch 2"
            return "Nintendo Switch"
        if "ps5" in m or "ps5" in u or "playstation 5" in m or "פלייסטיישן 5" in t:
            return "PlayStation 5"
        if "ps4" in m or "ps4" in u or "playstation 4" in m or "פלייסטיישן 4" in t:
            return "PlayStation 4"
        if "xbox" in m or "xbox" in u or "xbox" in tl:
            return "Xbox Series X"
        return None

    def is_excluded(self, title: str) -> bool:
        tl = (title or "").lower()
        for kw in self.cfg.get("filters.exclude_keywords", []) or []:
            if kw.lower() in tl:
                return True
        return False

    # -- main entry ----------------------------------------------------------------
    def build(self, targets: Iterable[str], limit_override: int | None = None) -> dict:
        max_products = limit_override or int(self.cfg.get("sync.max_products_per_category", 150))
        products: dict[int, dict] = {}

        targets = list(targets)
        for idx, url in enumerate(targets, 1):
            self.log("info", f"[{idx}/{len(targets)}] {url}")
            try:
                if "/brand/" in urlparse(url).path:
                    info = self.fetch_product_page(url)
                    if info["id"]:
                        products[info["id"]] = info
                else:
                    for tile in self.fetch_category(url, max_products):
                        products.setdefault(tile["id"], tile)
            except Exception as exc:  # noqa: BLE001
                self.log("warning", f"  skipped: {exc}")

        # filter + classify
        games: list[dict] = []
        for pid, p in products.items():
            title = p.get("title", "")
            if self.is_excluded(title):
                continue
            if not p.get("url"):
                continue
            console = self.classify(p.get("manufacturer", ""), title, p.get("url", ""))
            if not console:
                continue
            games.append({**p, "console": console})

        self.log("info", f"{len(games)} candidate games after filtering")
        update_holon_candidates(games)
        allow_ids = {int(x) for x in (self.cfg.get("filters.allow_ids", []) or [])}
        cfg_stock_source = str(self.cfg.get("sync.stock_source", "branch") or "branch").lower()
        if cfg_stock_source == "hybrid":
            stock_source = "hybrid"
            self.log("info", f"hybrid Holon+SAP mode: {len(games)} site candidates, {len(allow_ids)} SAP allowlist IDs")
        elif cfg_stock_source != "catalog" and allow_ids:
            before = len(games)
            games = [g for g in games if g["id"] in allow_ids]
            stock_source = "allowlist"
            self.log("info", f"SAP allowlist: {len(games)}/{before} site games")
        else:
            stock_source = cfg_stock_source
        total = len(games)
        results: dict[int, str] = {}
        if stock_source in ("hybrid", "allowlist"):
            # The SAP list is a snapshot and goes stale, so it never proves that a
            # game is in stock. Only a branch check does.
            bcache = get_branch_stock_cache()
            presale_ids = {int(x) for x in (self.cfg.get("filters.presale_ids", []) or [])}
            n_in = n_out = n_presale = n_unchecked = 0
            for g in games:
                pid = int(g["id"])
                b40 = bcache.get_b40(pid)
                if g.get("presale") or pid in presale_ids:
                    results[pid] = "out"
                    n_presale += 1
                elif b40 == "1":
                    results[pid] = "in"
                    n_in += 1
                elif b40 == "0":
                    results[pid] = "out"
                    n_out += 1
                else:
                    results[pid] = "?"
                    n_unchecked += 1
            self.log("info", f"branch stock: in={n_in}, out={n_out}, pre-order={n_presale}, "
                             f"not checked yet={n_unchecked}")
        elif stock_source == "catalog":
            results = {g["id"]: "in" for g in games}
            self.log("info", "stock source: catalog (all listed games in stock)")
        else:
            if self.on_progress:
                self.on_progress(0, total, "checking Holon stock")
            # stock, in parallel
            with ThreadPoolExecutor(max_workers=int(self.cfg.get("sync.workers", 4))) as pool:
                futures = {pool.submit(self.fetch_stock, g["id"]): g["id"] for g in games}
                done = 0
                for fut in as_completed(futures):
                    pid = futures[fut]
                    try:
                        results[pid] = fut.result()
                    except Exception:
                        results[pid] = "?"
                    done += 1
                    if self.on_progress and (done % 5 == 0 or done == total):
                        self.on_progress(done, total, "checking Holon stock")

            # Bug's branch feed reports pre-orders as available; a physical store does
            # not have them, so force them to out-of-stock.
            presale_ids = {int(x) for x in (self.cfg.get("filters.presale_ids", []) or [])}
            presale_count = 0
            for g in games:
                if g.get("presale") or int(g["id"]) in presale_ids:
                    results[g["id"]] = "out"
                    presale_count += 1
            if presale_count:
                self.log("info", f"{presale_count} pre-order(s) forced out of stock")

        # Enrichment (SKU, description, image) runs afterwards in MediaEnricher so a
        # sync stays fast; cached values are applied below.

        # final catalogue
        # The kiosk always shows "what is on the shelf": out-of-stock and unknown
        # titles are never published. This keeps the board grid small and fast and
        # removes the need for an in-stock toggle anywhere in the UI.
        media = get_media()
        out_games: list[dict] = []
        for g in games:
            stock = results.get(g["id"], "?")
            price = g.get("price")
            if price is not None and price < float(self.cfg.get("filters.min_price", 0)):
                continue
            if stock != "in":
                continue
            title = clean_title(g.get("title") or "", g.get("manufacturer") or "")
            meta = media.lookup(g["id"])
            out_games.append(
                {
                    "id": g["id"],
                    "title": title,
                    "title_latin": smart_latin(title),
                    "console": g["console"],
                    "sku": g.get("sku") or meta.get("sku", ""),
                    "price": price,
                    "price_text": f"{int(round(price))} ILS" if price is not None else "",
                    "stock": stock,
                    "url": g.get("url", ""),
                    "img": meta.get("img", ""),
                    "desc": meta.get("desc", ""),
                }
            )

        # SAP-only titles that are not present on the public site (no cover/desc).
        # Their stock cannot be checked, so they are published only on request.
        extras = self.cfg.get("filters.sap_extras", []) or []
        if extras and not self.cfg.get("filters.show_unverified_extras", False):
            self.log("info", f"{len(extras)} SAP-only title(s) hidden: stock cannot be verified")
            extras = []
        seen_ids = {g["id"] for g in out_games}
        for e in extras:
            try:
                eid = int(e["id"])
            except Exception:
                continue
            if eid in seen_ids:
                continue
            price = e.get("price")
            title = (e.get("title") or "").strip()
            out_games.append({
                "id": eid,
                "title": title,
                "title_latin": e.get("title_latin") or smart_latin(title),
                "console": e.get("console") or "",
                "sku": e.get("sku") or "",
                "price": price,
                "price_text": e.get("price_text") or (f"{int(round(price))} ILS" if price is not None else ""),
                "stock": "in",
                "url": "",
                "img": "",
                "desc": e.get("desc", "") or "",
            })
            seen_ids.add(eid)

        order = {name: i for i, name in enumerate(self.cfg.get("consoles", []))}
        out_games.sort(key=lambda x: (
            0 if x["stock"] == "in" else (2 if x["stock"] == "?" else 3),
            order.get(x["console"], 9),
            x["title_latin"].lower(),
        ))

        hidden = max(0, len(games) - len(out_games))
        catalog = {
            "schema": 1,
            "server": "GameDeck",
            "v": 0,
            "generated_at": datetime.now(timezone.utc).astimezone().isoformat(timespec="seconds"),
            "generated_ts": int(time.time()),
            "branch": self.branch_name,
            "branch_id": self.branch_id,
            "count": len(out_games),
            "candidates": len(games),
            "in_stock": len(out_games),
            "unknown": 0,
            "games": out_games,
        }
        self.log("info", f"done: {len(out_games)} in-stock games at {self.branch_name} "
                          f"({hidden} out-of-stock/unknown hidden)")
        for g in out_games:
            self.log("ok", f"  IN   {g['console']:<17} {g['title_latin'][:46]:<46} {g['price_text']}")
        return catalog


# --------------------------------------------------------------------------------------
# Media cache (artwork + descriptions + SKU), shared by scanner, GUI and HTTP server
# --------------------------------------------------------------------------------------


class MediaCache:
    """Persistent id -> {img_url, img, desc, sku} map, plus images/<id>.jpg on disk."""

    def __init__(self, path: Path = META_PATH, images_dir: Path = IMAGES_DIR):
        self.path = path
        self.images_dir = images_dir
        self.images_dir.mkdir(parents=True, exist_ok=True)
        self._lock = threading.Lock()
        self._data: dict[str, dict] = {}
        self._dirty = False
        self.load()

    def load(self) -> None:
        try:
            raw = json.loads(self.path.read_text(encoding="utf-8"))
            if isinstance(raw, dict):
                self._data = {str(k): v for k, v in raw.items() if isinstance(v, dict)}
        except Exception:
            self._data = {}

    def save(self, force: bool = False) -> None:
        with self._lock:
            if not self._dirty and not force:
                return
            payload = json.dumps(self._data, ensure_ascii=False)
            self._dirty = False
        try:
            tmp = self.path.with_suffix(".tmp")
            tmp.write_text(payload, encoding="utf-8")
            os.replace(tmp, self.path)
        except Exception:
            pass

    def lookup(self, pid: int) -> dict:
        with self._lock:
            return dict(self._data.get(str(pid), {}))

    def update(self, pid: int, **fields: Any) -> None:
        with self._lock:
            rec = self._data.setdefault(str(pid), {})
            for k, v in fields.items():
                if v:
                    rec[k] = v
            rec["ts"] = int(time.time())
            self._dirty = True

    def image_name(self, pid: int) -> str:
        with self._lock:
            return str(self._data.get(str(pid), {}).get("img", "") or "")

    def image_path(self, pid: int) -> Path | None:
        name = self.image_name(pid)
        if not name or "/" in name or "\\" in name:
            return None
        p = self.images_dir / name
        return p if p.exists() else None


_MEDIA: MediaCache | None = None


def get_media() -> MediaCache:
    global _MEDIA
    if _MEDIA is None:
        _MEDIA = MediaCache()
    return _MEDIA


class MediaEnricher(threading.Thread):
    """Fills SKU / description / artwork for the published catalogue, in background.

    Everything is cached in media_cache.json + images/, so this only does real work
    for games it has never seen before.
    """

    def __init__(self, cfg: Config, store: CatalogStore, log: LogBus,
                 events: "queue.Queue[tuple]", start_version: int):
        super().__init__(daemon=True, name="media-enricher")
        self.cfg = cfg
        self.store = store
        self.log = log
        self.events = events
        self.start_version = start_version
        self.media = get_media()
        self.session = make_http_session(cfg)
        self.timeout = float(cfg.get("sync.request_timeout_sec", 15))
        self.image_px = int(cfg.get("media.image_px", 420))
        self.download_images = bool(cfg.get("media.download_images", True))
        self._stop_ev = threading.Event()

    def stop(self) -> None:
        self._stop_ev.set()

    # -- helpers -------------------------------------------------------------------
    def _needs(self, g: dict) -> bool:
        if not g.get("url"):
            return False
        meta = self.media.lookup(g["id"])
        # in-stock games get one product-page check for the "pre-order" badge
        if g.get("stock") == "in" and "presale" not in meta:
            return True
        if not meta.get("desc") or not meta.get("sku"):
            return True
        if self.download_images:
            name = meta.get("img", "")
            if not name or not (self.media.images_dir / name).exists():
                return True
        return False

    def _download(self, url: str, pid: int) -> str:
        from PIL import Image
        import io

        variants = [url]
        if not re.search(r"\.(jpg|jpeg|png|webp)(\?|$)", url, re.I):
            variants += [url + ".webp", url + ".jpg", url + ".png"]

        for candidate in variants:
            try:
                resp = self.session.get(candidate, timeout=self.timeout,
                                        headers={"Referer": "https://www.bug.co.il/"})
                if resp.status_code != 200 or not resp.content:
                    continue
                im = Image.open(io.BytesIO(resp.content))
                im.load()
                im = im.convert("RGBA")
                bg = Image.new("RGB", im.size, (255, 255, 255))
                bg.paste(im, mask=im.split()[3])
                im = bg
                self._write_thumb(im, pid)
                lanczos = getattr(Image, "Resampling", Image).LANCZOS
                im.thumbnail((self.image_px, self.image_px), lanczos)
                name = f"{pid}.jpg"
                tmp = self.media.images_dir / (name + ".tmp")
                im.save(tmp, "JPEG", quality=84, optimize=True)
                os.replace(tmp, self.media.images_dir / name)
                return name
            except Exception:
                continue
        return ""

    def _write_thumb(self, im, pid: int) -> None:
        """44px and 96px RGB565 (LE) images for the ESP32 - no JPEG decoder needed.

        44x44 = 3872 bytes so each cover occupies exactly one 4 KB LittleFS block.
        """
        try:
            from PIL import Image, ImageOps

            lanczos = getattr(Image, "Resampling", Image).LANCZOS
            rgb = im.convert("RGB")
            for size, suffix in ((44, ".bin"), (96, "_96.bin")):
                # crop to square instead of squashing a portrait cover
                th = ImageOps.fit(rgb, (size, size), method=lanczos, centering=(0.5, 0.35))
                raw = th.tobytes()
                buf = bytearray(size * size * 2)
                j = 0
                for i in range(size * size):
                    r = raw[3 * i]
                    g = raw[3 * i + 1]
                    b = raw[3 * i + 2]
                    v = ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3)
                    buf[j] = v & 0xFF
                    buf[j + 1] = (v >> 8) & 0xFF
                    j += 2
                (THUMBS_DIR / f"{pid}{suffix}").write_bytes(bytes(buf))
        except Exception:
            pass

    def backfill_thumbs(self) -> None:
        """Generate .bin thumbnails for artwork cached by older versions."""
        try:
            from PIL import Image

            for g in self.store.snapshot().get("games", []):
                pid = g.get("id")
                if not pid:
                    continue
                if (THUMBS_DIR / f"{pid}.bin").exists() and \
                   (THUMBS_DIR / f"{pid}_96.bin").exists():
                    continue
                name = self.media.image_name(pid)
                if not name:
                    continue
                p = self.media.images_dir / name
                if p.exists():
                    try:
                        self._write_thumb(Image.open(p), pid)
                    except Exception:
                        pass
        except Exception:
            pass

    def _one(self, scraper: BugScraper, g: dict) -> None:
        if self._stop_ev.is_set():
            return
        info = scraper.fetch_product_page(g["url"])
        fields: dict[str, Any] = {}
        # 1 = pre-order, 2 = checked and normal (MediaCache skips falsy values)
        fields["presale"] = 1 if info.get("presale") else 2
        # The product page is the source of truth for the current price:
        # <ins> is the sale price, otherwise the regular price.
        price = info.get("price")
        if price is not None:
            fields["price"] = float(price)
            fields["price_text"] = f"{int(round(float(price)))} ILS"
        if info.get("sku"):
            fields["sku"] = info["sku"]
        if info.get("desc"):
            fields["desc"] = info["desc"]
        image_url = info.get("image", "")
        candidates = info.get("images") or ([image_url] if image_url else [])
        if candidates:
            if self.download_images:
                for candidate in candidates:
                    name = self._download(candidate, g["id"])
                    if name:
                        fields["img"] = name
                        fields["img_url"] = candidate
                        break
            if "img_url" not in fields:
                fields["img_url"] = candidates[0]
        if not fields:
            return
        self.media.update(g["id"], **fields)

        # live-update the catalogue object that the GUI is already showing
        for item in self.store.snapshot().get("games", []):
            if item.get("id") == g["id"]:
                for key in ("sku", "desc", "img", "price", "price_text"):
                    if fields.get(key):
                        item[key] = fields[key]
                break
        self.events.put(("media", g["id"], fields))

    # -- thread --------------------------------------------------------------------
    def run(self) -> None:
        cat = self.store.snapshot()
        if int(cat.get("v", -1)) != int(self.start_version):
            return
        self.backfill_thumbs()
        todo = [g for g in cat.get("games", []) if self._needs(g)]
        if not todo:
            return
        total = len(todo)
        self.log("info", f"media: fetching artwork/descriptions for {total} game(s)")
        self.events.put(("media_progress", 0, total))
        scraper = BugScraper(self.cfg, self.log)
        done = 0
        try:
            with ThreadPoolExecutor(max_workers=4) as pool:
                futures = {pool.submit(self._one, scraper, g): g for g in todo}
                for fut in as_completed(futures):
                    g = futures[fut]
                    try:
                        fut.result()
                    except Exception as exc:  # noqa: BLE001
                        self.log("warning", f"  media {g.get('id')}: {exc}")
                    done += 1
                    if done % 8 == 0:
                        self.media.save()
                        self.events.put(("media_progress", done, total))
                    if self._stop_ev.is_set():
                        break
        finally:
            self.media.save(force=True)
            self.events.put(("media_progress", done, total))
            if self.store.snapshot().get("v") == self.start_version:
                cat = self.store.snapshot()
                changed = 0
                for g in cat.get("games", []):
                    if (not self.cfg.get("filters.allow_ids") and
                            self.cfg.get("sync.stock_source", "branch") != "catalog" and
                            g.get("stock") == "in" and
                            self.media.lookup(g["id"]).get("presale") == 1):
                        g["stock"] = "out"
                        changed += 1
                if changed:
                    cat["in_stock"] = sum(1 for x in cat["games"] if x.get("stock") == "in")
                    self.log("info", f"presale: {changed} pre-order(s) -> out of stock")
                self.store.publish(cat)
                self.events.put(("catalog", cat))
            self.log("ok", f"media cache updated ({done}/{total})")


# --------------------------------------------------------------------------------------
# Catalog store (thread-safe, atomic on disk)
# --------------------------------------------------------------------------------------


class CatalogStore:
    def __init__(self, path: Path = CATALOG_PATH):
        self.path = path
        self._lock = threading.Lock()
        self._catalog: dict[str, Any] = {
            "schema": 1, "server": "GameDeck", "v": 0,
            "generated_at": "", "generated_ts": 0,
            "branch": "חולון - קניון חולון", "branch_id": 40,
            "count": 0, "in_stock": 0, "unknown": 0, "games": [],
        }
        self._body = self._encode(self._catalog)
        self.load()

    @staticmethod
    def _encode(cat: dict) -> bytes:
        return json.dumps(cat, ensure_ascii=False, separators=(",", ":")).encode("utf-8")

    def load(self) -> None:
        try:
            raw = json.loads(self.path.read_text(encoding="utf-8"))
            if isinstance(raw, dict) and isinstance(raw.get("games"), list):
                with self._lock:
                    self._catalog = raw
                    self._body = self._encode(raw)
        except Exception:
            pass

    def publish(self, catalog: dict) -> dict:
        with self._lock:
            new_v = int(self._catalog.get("v", 0)) + 1
            catalog["v"] = new_v
            body = self._encode(catalog)
            tmp = self.path.with_suffix(".tmp")
            try:
                tmp.write_bytes(body)
                os.replace(tmp, self.path)
            except Exception:
                pass
            self._catalog = catalog
            self._body = body
            return catalog

    def snapshot(self) -> dict:
        with self._lock:
            return self._catalog

    def body(self) -> bytes:
        with self._lock:
            return self._body

    def etag(self) -> str:
        with self._lock:
            return f'W/"gamedeck-{self._catalog.get("v", 0)}"'


# --------------------------------------------------------------------------------------
# Networking helpers
# --------------------------------------------------------------------------------------


def local_ipv4() -> str:
    """Best-effort LAN IP of this PC (the address the ESP32 should use)."""
    try:
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        s.settimeout(0.5)
        s.connect(("8.8.8.8", 80))
        ip = s.getsockname()[0]
        s.close()
        return ip
    except Exception:
        try:
            return socket.gethostbyname(socket.gethostname())
        except Exception:
            return "127.0.0.1"


def broadcast_addresses() -> list[str]:
    """255.255.255.255 plus the /24 directed broadcast of every local IPv4."""
    targets = {"255.255.255.255"}
    ips: set[str] = set()
    try:
        _, _, addrs = socket.gethostbyname_ex(socket.gethostname())
        ips.update(addrs)
    except Exception:
        pass
    ips.add(local_ipv4())
    for ip in list(ips):
        if ip.startswith(("127.", "169.254.")):
            continue
        parts = ip.split(".")
        if len(parts) == 4:
            targets.add(".".join(parts[:3] + ["255"]))
    return sorted(targets)


class BeaconThread(threading.Thread):
    """UDP beacon + DISCOVER_GAMEDECK responder on the same socket."""

    def __init__(self, cfg: Config, log: LogBus):
        super().__init__(daemon=True, name="udp-beacon")
        self.cfg = cfg
        self.log = log
        self.port = int(cfg.get("server.udp_port", 4210))
        self.interval = float(cfg.get("server.beacon_interval_sec", 3))
        self._stop_ev = threading.Event()
        self._sock: socket.socket | None = None

    def stop(self) -> None:
        self._stop_ev.set()

    def _payload(self, ip: str | None = None) -> bytes:
        http_port = int(self.cfg.get("server.http_port", 8000))
        return f"GAMEDECK_SERVER:{ip or local_ipv4()}:{http_port}".encode("ascii")

    def _local_ip_for(self, target: str) -> str:
        """Local address of the interface whose route reaches ``target``.

        The PC can be dual-homed (Ethernet + store Wi-Fi). Advertising the
        primary address would point a Wi-Fi kiosk at an unreachable subnet.
        """
        try:
            probe = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
            probe.connect((target, self.port))
            ip = probe.getsockname()[0]
            probe.close()
            return ip
        except Exception:
            return local_ipv4()

    def run(self) -> None:
        try:
            sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
            sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            sock.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
            sock.bind(("", self.port))
            sock.settimeout(0.5)
            self._sock = sock
        except Exception as exc:  # noqa: BLE001
            self.log("error", f"UDP beacon could not bind port {self.port}: {exc}")
            return

        self.log("ok", f"UDP discovery active on port {self.port}")
        last = 0.0
        while not self._stop_ev.is_set():
            now = time.time()
            if now - last >= self.interval:
                last = now
                for target in broadcast_addresses():
                    try:
                        sock.sendto(self._payload(self._local_ip_for(target)), (target, self.port))
                    except Exception:
                        pass
                try:
                    ip = local_ipv4()
                    sock.sendto(payload, (ip, self.port))
                except Exception:
                    pass
            try:
                data, addr = sock.recvfrom(2048)
                msg = data.strip().upper()
                if msg.startswith(b"DISCOVER_GAMEDECK"):
                    try:
                        reply_ip = self._local_ip_for(addr[0])
                        sock.sendto(self._payload(reply_ip), addr)
                        self.log("info", f"discovery request from {addr[0]} -> {reply_ip}")
                    except Exception:
                        pass
            except socket.timeout:
                continue
            except Exception:
                time.sleep(0.2)
        try:
            sock.close()
        except Exception:
            pass


class _CatalogHandler(BaseHTTPRequestHandler):
    server_version = f"GameDeck/{APP_VERSION}"
    protocol_version = "HTTP/1.1"
    store: CatalogStore
    log_bus: LogBus
    presence: "PresenceTracker"

    def log_message(self, fmt: str, *args) -> None:  # silence default stderr spam
        return

    # -- helpers -------------------------------------------------------------------
    def _send(self, code: int, body: bytes, ctype: str, extra: dict | None = None,
              cache: str = "no-store, max-age=0") -> None:
        try:
            self.send_response(code)
            self.send_header("Content-Type", ctype)
            self.send_header("Content-Length", str(len(body)))
            self.send_header("Cache-Control", cache)
            self.send_header("Access-Control-Allow-Origin", "*")
            self.send_header("Connection", "close")
            for k, v in (extra or {}).items():
                self.send_header(k, v)
            self.end_headers()
            if body:
                self.wfile.write(body)
        except (BrokenPipeError, ConnectionResetError, ConnectionAbortedError):
            pass

    def _json(self, code: int, obj: Any, extra: dict | None = None) -> None:
        self._send(code, json.dumps(obj, ensure_ascii=False).encode("utf-8"),
                   "application/json; charset=utf-8", extra)

    def _note_presence(self) -> None:
        cid = self.headers.get("X-GameDeck-Id", "") or ""
        ua = self.headers.get("User-Agent", "") or ""
        self.presence.note(self.client_address[0], cid, ua, self.path)

    # -- routes --------------------------------------------------------------------
    def _desc_image(self, text: str) -> bytes:
        """Render the Hebrew description to 440x72 RGB565 (LE).

        The panel has no Hebrew font, so the PC draws the text with a real font and
        the board just blits the bitmap.
        """
        from PIL import Image, ImageDraw, ImageFont

        W, H = 440, 72
        img = Image.new("RGB", (W, H), (18, 26, 40))
        d = ImageDraw.Draw(img)
        try:
            font = ImageFont.truetype("segoeui.ttf", 15)
        except Exception:
            font = ImageFont.load_default()

        body = " ".join((text or "").split()) or "No description available."
        lines: list[str] = []
        cur = ""
        for word in body.split():
            test = (cur + " " + word).strip()
            if d.textlength(test, font=font) <= W - 10:
                cur = test
            else:
                if cur:
                    lines.append(cur)
                cur = word
                if len(lines) >= 3:
                    break
        if cur and len(lines) < 3:
            lines.append(cur)

        y = 5
        for line in lines:
            vis = rtl(line)
            d.text((5, y), vis, font=font, fill=(214, 223, 238))
            y += 21

        raw = img.tobytes()
        out = bytearray(W * H * 2)
        j = 0
        for i in range(W * H):
            r, g, b = raw[3 * i], raw[3 * i + 1], raw[3 * i + 2]
            v = ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3)
            out[j] = v & 0xFF
            out[j + 1] = (v >> 8) & 0xFF
            j += 2
        return bytes(out)

    def do_GET(self) -> None:  # noqa: N802
        path = urlparse(self.path).path
        if path in ("/catalog.json", "/catalog", "/api/catalog"):
            self._note_presence()
            etag = self.store.etag()
            if self.headers.get("If-None-Match") == etag:
                self._send(304, b"", "application/json", {"ETag": etag})
                return
            known = self.headers.get("X-GameDeck-Known-Version")
            if known and known.isdigit() and int(known) == int(self.store.snapshot().get("v", 0)):
                self._send(304, b"", "application/json", {"ETag": etag, "X-GameDeck-Version": known})
                return
            self._send(200, self.store.body(), "application/json; charset=utf-8",
                       {"ETag": etag, "X-GameDeck-Version": str(self.store.snapshot().get("v", 0))})
            return
        if path in ("/ping", "/health", "/api/ping"):
            self._note_presence()
            cat = self.store.snapshot()
            self._json(200, {
                "ok": True, "app": APP_NAME, "version": APP_VERSION,
                "v": cat.get("v", 0), "count": cat.get("count", 0),
                "in_stock": cat.get("in_stock", 0), "branch": cat.get("branch", ""),
                "generated_at": cat.get("generated_at", ""),
                "server_ip": local_ipv4(), "http_port": self.server.server_address[1],
                "stock_mode": self.cfg.get("sync.stock_source", "hybrid"),
                "holon_cache": get_branch_stock_cache().stats(),
                "esp32": self.presence.snapshot(),
            })
            return
        if path == "/":
            cat = self.store.snapshot()
            html = f"""<!doctype html><html><head><meta charset="utf-8">
<title>{APP_NAME}</title><style>body{{background:#12161f;color:#e8edf7;font-family:Segoe UI,sans-serif;
padding:32px}}code{{background:#1b2130;padding:2px 6px;border-radius:4px}}a{{color:#38bdf8}}</style></head>
<body><h1>GameDeck Server</h1>
<p>Status: <b>running</b> &middot; catalog v{cat.get('v', 0)} &middot; {cat.get('count', 0)} games
({cat.get('in_stock', 0)} in stock)</p>
<p>Branch: <b>{cat.get('branch', '')}</b><br>Last sync: {cat.get('generated_at', 'never')}</p>
<p>Endpoints: <a href="/catalog.json">/catalog.json</a> &middot;
<a href="/ping">/ping</a> &middot; <a href="/health">/health</a></p>
<p>ESP32: {json.dumps(self.presence.snapshot(), ensure_ascii=False)}</p>
</body></html>"""
            self._send(200, html.encode("utf-8"), "text/html; charset=utf-8")
            return
        m = re.fullmatch(r"/desc/(-?\d+)\.bin", path)
        if m:
            gid = int(m.group(1))
            game = next((x for x in self.store.snapshot().get("games", [])
                         if x.get("id") == gid), None)
            if not game:
                self._json(404, {"ok": False, "error": "unknown game"})
                return
            body = self._desc_image(game.get("desc") or game.get("title") or "")
            self._send(200, body, "application/octet-stream",
                       cache="public, max-age=3600")
            return
        if path == "/thumbs/batch":
            q = parse_qs(urlparse(self.path).query)
            size = q.get("size", ["48"])[0]
            ids = q.get("ids", [""])[0].split(",")
            suffix = "_96.bin" if size == "96" else ".bin"
            nbytes = (96 * 96 * 2) if size == "96" else (44 * 44 * 2)
            blob = bytearray()
            for sid in ids[:8]:
                sid = sid.strip()
                if not re.fullmatch(r"-?\d+", sid or ""):
                    continue
                f = THUMBS_DIR / f"{sid}{suffix}"
                if f.exists():
                    data = f.read_bytes()
                    blob += data if len(data) == nbytes else b"\x00" * nbytes
                else:
                    blob += b"\x00" * nbytes
            self._send(200, bytes(blob), "application/octet-stream",
                       cache="public, max-age=86400")
            return
        if path.startswith("/thumbs/"):
            name = path[len("/thumbs/"):]
            if re.fullmatch(r"-?\d+(_96)?\.bin", name or ""):
                f = THUMBS_DIR / name
                if f.exists():
                    self._send(200, f.read_bytes(), "application/octet-stream",
                               cache="public, max-age=86400")
                    return
            self._json(404, {"ok": False, "error": "thumb not found"})
            return
        if path.startswith("/images/"):
            name = path[len("/images/"):]
            if re.fullmatch(r"[0-9A-Za-z_.-]+", name or "") and name.lower().endswith(".jpg"):
                img = IMAGES_DIR / name
                if img.exists():
                    self._send(200, img.read_bytes(), "image/jpeg",
                               cache="public, max-age=86400")
                    return
            self._json(404, {"ok": False, "error": "image not found"})
            return
        self._json(404, {"ok": False, "error": "not found"})


class CatalogHTTPServer(ThreadingHTTPServer):
    daemon_threads = True
    allow_reuse_address = True


class PresenceTracker:
    """Remembers the last ESP32 request so the GUI can show 'ESP32 connected'."""

    def __init__(self, timeout_sec: float = 75.0):
        self.timeout = timeout_sec
        self._lock = threading.Lock()
        self.ip = ""
        self.chip_id = ""
        self.last_seen = 0.0
        self.requests = 0
        # requests from the PC itself (browser/health checks) must not look like the kiosk
        self._self_ips = {"127.0.0.1", "::1", "localhost", local_ipv4()}
        try:
            _, _, addrs = socket.gethostbyname_ex(socket.gethostname())
            self._self_ips.update(addrs)
        except Exception:
            pass

    def note(self, ip: str, chip_id: str, ua: str, path: str) -> None:
        if not ip or ip in self._self_ips:
            return
        with self._lock:
            self.ip = ip
            if chip_id:
                self.chip_id = chip_id
            self.last_seen = time.time()
            self.requests += 1

    def connected(self) -> bool:
        with self._lock:
            return (time.time() - self.last_seen) < self.timeout if self.last_seen else False

    def snapshot(self) -> dict:
        with self._lock:
            return {
                "connected": (time.time() - self.last_seen) < self.timeout if self.last_seen else False,
                "ip": self.ip,
                "chip_id": self.chip_id,
                "age_sec": round(time.time() - self.last_seen, 1) if self.last_seen else None,
                "requests": self.requests,
            }


def start_http_server(cfg: Config, store: CatalogStore, log: LogBus, presence: PresenceTracker) -> CatalogHTTPServer:
    handler = type("Handler", (_CatalogHandler,), {"cfg": cfg, "store": store, "log_bus": log, "presence": presence})
    bind = cfg.get("server.bind", "0.0.0.0")
    port = int(cfg.get("server.http_port", 8000))
    httpd = CatalogHTTPServer((bind, port), handler)
    threading.Thread(target=httpd.serve_forever, kwargs={"poll_interval": 0.4},
                     daemon=True, name="http-server").start()
    return httpd


# --------------------------------------------------------------------------------------
# Sync engine (scheduler + retry/backoff)
# --------------------------------------------------------------------------------------


class SyncEngine(threading.Thread):
    def __init__(self, cfg: Config, store: CatalogStore, log: LogBus, events: "queue.Queue[tuple]",
                 on_catalog: Callable[[dict], None] | None = None,
                 on_publish: Callable[[dict], None] | None = None):
        super().__init__(daemon=True, name="sync-engine")
        self.cfg = cfg
        self.store = store
        self.log = log
        self.events = events
        self.on_catalog = on_catalog
        self.on_publish = on_publish
        self._stop_ev = threading.Event()
        self._wake = threading.Event()
        self._busy = threading.Lock()
        self.next_sync_at = 0.0
        self.failures = 0
        self.state = "idle"
        self.last_error = ""

    # -- public --------------------------------------------------------------------
    def stop(self) -> None:
        self._stop_ev.set()
        self._wake.set()

    def request_sync(self) -> None:
        self._wake.set()

    def status(self) -> dict:
        return {
            "state": self.state,
            "next_sync_at": self.next_sync_at,
            "failures": self.failures,
            "last_error": self.last_error,
        }

    # -- worker --------------------------------------------------------------------
    def _emit_status(self) -> None:
        self.events.put(("engine", self.status()))

    def _progress(self, done: int, total: int, msg: str) -> None:
        self.events.put(("progress", done, total, msg))

    def sync_once(self) -> bool:
        if not self._busy.acquire(blocking=False):
            return False
        try:
            self.state = "scraping"
            self._emit_status()
            self.cfg.reload()
            targets = load_target_urls()
            if not targets:
                raise RuntimeError("urls.txt has no URLs")
            self.log("info", f"sync started ({len(targets)} target(s))")
            started = time.time()
            scraper = BugScraper(self.cfg, self.log, on_progress=self._progress)
            catalog = scraper.build(targets)
            prev_count = int(self.store.snapshot().get("count", 0))
            new_count = int(catalog.get("count", 0))
            if new_count == 0 and prev_count > 0:
                raise RuntimeError("scrape returned 0 games (site timeout?) - keeping the previous catalog")
            min_ratio = float(self.cfg.get("filters.min_catalog_ratio", 0.8) or 0.8)
            # Compare what the site listed, not what is in stock: a big drop in
            # stock can be real and must reach the kiosk.
            prev_cand = int(self.store.snapshot().get("candidates", 0) or 0)
            new_cand = int(catalog.get("candidates", 0))
            if prev_cand >= 80 and new_cand < int(prev_cand * min_ratio):
                raise RuntimeError(
                    f"scrape listed {new_cand}/{prev_cand} games "
                    f"(below {min_ratio:.0%}) - keeping the previous catalog")
            catalog = self.store.publish(catalog)
            self.failures = 0
            self.last_error = ""
            self.state = "idle"
            elapsed = time.time() - started
            self.log("ok", f"catalog v{catalog['v']} published in {elapsed:.1f}s "
                           f"({catalog['count']} games, {catalog['in_stock']} in stock)")
            self.events.put(("catalog", catalog))
            if self.on_publish:
                try:
                    self.on_publish(catalog)
                except Exception as exc:  # noqa: BLE001
                    self.log("warning", f"post-sync hook failed "
                                        f"({type(self.on_publish).__name__}): {exc}")
            return True
        except Exception as exc:  # noqa: BLE001
            self.failures += 1
            self.last_error = str(exc)
            self.state = "error"
            self.log("error", f"sync failed: {exc}")
            return False
        finally:
            self._busy.release()
            self._emit_status()

    def run(self) -> None:
        interval = max(1.0, float(self.cfg.get("sync.interval_minutes", 45)) * 60.0)
        if bool(self.cfg.get("sync.sync_on_start", True)):
            self.sync_once()
        while not self._stop_ev.is_set():
            backoff = 0.0
            if self.failures:
                backoff = min(15.0 * 60.0, (2 ** min(self.failures, 5)) * 60.0)
            wait = backoff if backoff else interval
            self.next_sync_at = time.time() + wait
            self._emit_status()
            self._wake.wait(timeout=wait)
            self._wake.clear()
            if self._stop_ev.is_set():
                break
            self.sync_once()
            self.cfg.reload()
            interval = max(1.0, float(self.cfg.get("sync.interval_minutes", 45)) * 60.0)


# --------------------------------------------------------------------------------------
# Persistent Holon Branch 40 live stock cache + rate-limited monitor
# --------------------------------------------------------------------------------------

_HOLON_CANDIDATES_LOCK = threading.Lock()
_HOLON_CANDIDATES: list[dict] = []


def update_holon_candidates(games: list[dict]) -> None:
    snap = [{"id": int(g["id"]), "title": g.get("title", ""), "presale": bool(g.get("presale"))}
            for g in games if int(g.get("id", 0)) > 0]
    with _HOLON_CANDIDATES_LOCK:
        _HOLON_CANDIDATES[:] = snap


def get_holon_candidates() -> list[dict]:
    with _HOLON_CANDIDATES_LOCK:
        return list(_HOLON_CANDIDATES)


class BranchStockCache:
    MAX_MISSES = 3

    def __init__(self, path: Path = STOCK_CACHE_PATH):
        self.path = path
        self._lock = threading.Lock()
        self._data: dict[str, dict] = {}
        self._dirty = 0
        self.load()

    def load(self) -> None:
        try:
            if self.path.exists():
                raw = json.loads(self.path.read_text(encoding="utf-8-sig"))
                if isinstance(raw, dict):
                    with self._lock:
                        self._data = raw
        except Exception:
            pass

    def get_entry(self, pid: int) -> dict | None:
        with self._lock:
            return dict(self._data[str(pid)]) if str(pid) in self._data else None

    def get_b40(self, pid: int) -> str | None:
        with self._lock:
            e = self._data.get(str(pid))
            return e.get("b40") if isinstance(e, dict) else None

    def set_result(self, pid: int, b40: str, del_inv: str, title: str = "") -> bool:
        """Returns True if b40 state changed compared to previous cached value."""
        key = str(pid)
        changed = False
        with self._lock:
            prev = self._data.get(key, {})
            prev_b40 = prev.get("b40")
            if prev_b40 != b40:
                changed = True
            self._data[key] = {
                "b40": b40,
                "del": del_inv,
                "ts": round(time.time(), 1),
                "title": title or prev.get("title", ""),
            }
            self._dirty += 1
        if self._dirty >= 5 or changed:
            self.save()
        return changed

    def set_miss(self, pid: int) -> bool:
        """Records an unusable answer, so the monitor moves on to other products.
        After MAX_MISSES in a row the old state no longer counts. Returns True if
        that dropped an in-stock state."""
        with self._lock:
            e = dict(self._data.get(str(pid), {}))
            e["misses"] = int(e.get("misses", 0)) + 1
            e["ts"] = round(time.time(), 1)
            dropped = e["misses"] >= self.MAX_MISSES and e.get("b40") == "1"
            if e["misses"] >= self.MAX_MISSES:
                e["b40"] = "?"
            self._data[str(pid)] = e
            self._dirty += 1
        if self._dirty >= 5 or dropped:
            self.save()
        return dropped

    def save(self, force: bool = False) -> None:
        with self._lock:
            if not force and self._dirty == 0:
                return
            payload = json.dumps(self._data, ensure_ascii=False, indent=2)
            self._dirty = 0
        try:
            tmp = self.path.with_suffix(".tmp")
            tmp.write_text(payload, encoding="utf-8")
            tmp.replace(self.path)
        except Exception:
            pass

    def stats(self) -> dict:
        with self._lock:
            in_cnt = sum(1 for v in self._data.values() if isinstance(v, dict) and v.get("b40") == "1")
            out_cnt = sum(1 for v in self._data.values() if isinstance(v, dict) and v.get("b40") == "0")
            return {"checked": len(self._data), "in": in_cnt, "out": out_cnt}


_BRANCH_STOCK_CACHE: BranchStockCache | None = None


def get_branch_stock_cache() -> BranchStockCache:
    global _BRANCH_STOCK_CACHE
    if _BRANCH_STOCK_CACHE is None:
        _BRANCH_STOCK_CACHE = BranchStockCache()
    return _BRANCH_STOCK_CACHE


class BranchStockMonitor(threading.Thread):
    """Politely polls bug.co.il Branch 40 (Holon) stock at ~14 req/min (below the
    site's 20/min check-inventory ceiling) and triggers catalog republish whenever
    Holon store availability changes."""

    def __init__(self, cfg: Config, engine: SyncEngine, log: LogBus):
        super().__init__(daemon=True, name="holon-stock-monitor")
        self.cfg = cfg
        self.engine = engine
        self.log = log
        self._stop_ev = threading.Event()

    def stop(self) -> None:
        self._stop_ev.set()

    def run(self) -> None:
        cache = get_branch_stock_cache()
        scraper = BugScraper(self.cfg, self.log)
        gap_sec = max(3.5, float(self.cfg.get("sync.branch_check_gap_sec", 4.2) or 4.2))
        ttl_sec = max(600.0, float(self.cfg.get("sync.branch_check_ttl_min", 45) or 45) * 60.0)
        pending_changes = 0
        checks_since_publish = 0

        self.log("info", f"holon live monitor started (1 check/{gap_sec:.1f}s, ttl={int(ttl_sec/60)}m)")
        while not self._stop_ev.is_set():
            mode = str(self.cfg.get("sync.stock_source", "hybrid") or "hybrid").lower()
            if mode not in ("hybrid", "allowlist"):
                self._stop_ev.wait(30.0)
                continue

            cands = get_holon_candidates()
            if not cands:
                self._stop_ev.wait(2.0)
                continue

            allow_ids = {int(x) for x in (self.cfg.get("filters.allow_ids", []) or [])}
            now = time.time()

            # Pick next stale/unchecked item: SAP allowlist items first, then remaining site items.
            def _pick_key(c: dict) -> tuple[int, float]:
                e = cache.get_entry(c["id"])
                ts = float(e.get("ts", 0.0)) if e else 0.0
                prio = 0 if c["id"] in allow_ids else 1
                return (prio, ts)

            stale = []
            for c in cands:
                e = cache.get_entry(c["id"])
                ts = float(e.get("ts", 0.0)) if e else 0.0
                if (now - ts) >= ttl_sec:
                    stale.append(c)

            if not stale:
                if pending_changes > 0:
                    cache.save(force=True)
                    self.log("ok", f"holon live monitor: applying {pending_changes} stock change(s)")
                    pending_changes = 0
                    checks_since_publish = 0
                    self.engine.request_sync()
                self._stop_ev.wait(20.0)
                continue

            stale.sort(key=_pick_key)
            target = stale[0]
            pid = int(target["id"])
            title = target.get("title", "")

            b40, del_inv = scraper.fetch_branch_only_stock(pid)
            if b40 == "rate_limited":
                self.log("warning", f"holon live monitor: bug.co.il rate limit hit on {pid}; backing off 65s")
                self._stop_ev.wait(65.0)
                continue

            if b40 in ("0", "1"):
                prev = cache.get_b40(pid)
                changed = cache.set_result(pid, b40, del_inv, title)
                checks_since_publish += 1
                in_allow = pid in allow_ids
                # Trigger catalog change if:
                # a game was confirmed in stock at Holon, or left stock. SAP or not
                # makes no difference; pre-orders are never published.
                if changed and (b40 == "1" or prev == "1") and not target.get("presale"):
                    pending_changes += 1
                    self.log("info", f"holon stock change ({'SAP' if in_allow else 'NEW'}): "
                                     f"{title} ({pid}) -> b40={b40}")

            else:
                self.log("warning", f"holon live monitor: no usable stock answer for {title} ({pid})")
                checks_since_publish += 1
                if cache.set_miss(pid) and not target.get("presale"):
                    pending_changes += 1

            if pending_changes > 0 and checks_since_publish >= 12:
                cache.save(force=True)
                self.log("ok", f"holon live monitor: republishing catalog ({pending_changes} change(s))")
                pending_changes = 0
                checks_since_publish = 0
                self.engine.request_sync()

            self._stop_ev.wait(gap_sec)


# --------------------------------------------------------------------------------------
# Windows helpers
# --------------------------------------------------------------------------------------


def add_firewall_rules(http_port: int, udp_port: int) -> None:
    """Prompt for UAC elevation and add inbound rules for TCP/HTTP and UDP discovery."""
    if os.name != "nt":
        return
    cmds = [
        f'netsh advfirewall firewall delete rule name="GameDeck Server HTTP" >nul 2>&1',
        f'netsh advfirewall firewall delete rule name="GameDeck Server UDP" >nul 2>&1',
        f'netsh advfirewall firewall add rule name="GameDeck Server HTTP" dir=in action=allow '
        f'protocol=TCP localport={http_port} profile=any',
        f'netsh advfirewall firewall add rule name="GameDeck Server UDP" dir=in action=allow '
        f'protocol=UDP localport={udp_port} profile=any',
        "echo. & echo GameDeck firewall rules installed. & timeout /t 3 >nul",
    ]
    params = "/c " + " & ".join(cmds)
    try:
        ctypes.windll.shell32.ShellExecuteW(None, "runas", "cmd.exe", params, None, 1)
    except Exception:
        pass


def port_in_use(port: int) -> bool:
    s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    try:
        s.settimeout(0.4)
        return s.connect_ex(("127.0.0.1", port)) == 0
    except Exception:
        return False
    finally:
        s.close()


# --------------------------------------------------------------------------------------
# GUI
# --------------------------------------------------------------------------------------

BG = "#0b1018"
PANEL = "#121a28"
PANEL2 = "#1a2436"
BORDER = "#22304a"
FG = "#e9eef8"
MUTED = "#8b97ad"
DIM = "#5d6a80"
ACCENT = "#4cc9f0"
OK = "#22c55e"
WARN = "#f59e0b"
BAD = "#f43f5e"


class GameDeckGUI:
    """Dark, card-style catalogue browser with artwork + descriptions."""

    THUMB = 64
    PREVIEW_W = 330
    PREVIEW_H = 196

    CONSOLE_SHORT = {
        "PlayStation 5": "PS5",
        "PlayStation 4": "PS4",
        "Nintendo Switch": "SW",
        "Nintendo Switch 2": "SW2",
        "Xbox Series X": "XBOX",
    }

    def __init__(self, cfg: Config, store: CatalogStore, engine: SyncEngine,
                 events: "queue.Queue[tuple]", presence: PresenceTracker, log: LogBus):
        import tkinter as tk
        from tkinter import ttk

        self.tk = tk
        self.ttk = ttk
        from PIL import Image, ImageTk  # noqa: F401  (Pillow is a hard dependency)
        self.ImageTk = ImageTk
        self.cfg = cfg
        self.store = store
        self.engine = engine
        self.events = events
        self.presence = presence
        self.log = log

        try:
            ctypes.windll.shcore.SetProcessDpiAwareness(1)
        except Exception:
            pass

        self.root = tk.Tk()
        self.root.title(f"{APP_NAME}  v{APP_VERSION}")
        sw, sh = self.root.winfo_screenwidth(), self.root.winfo_screenheight()
        w = min(int(cfg.get("ui.window_width", 1200)), max(980, sw - 120))
        h = min(int(cfg.get("ui.window_height", 720)), max(640, sh - 160))
        self.root.geometry(f"{w}x{h}+40+40")
        self.root.minsize(1000, 640)
        self.root.configure(bg=BG)
        self.root.protocol("WM_DELETE_WINDOW", self.on_close)

        self._games: list[dict] = []
        self._filtered: list[dict] = []
        self._iid: dict[int, str] = {}
        self._thumbs: dict[Any, Any] = {}
        self._detail_photo = None
        self._selected_pid: int | None = None
        self._filter_job = None
        self._last_catalog: dict = {}
        self._media_done = 0
        self._media_total = 0
        self._status_line = "ready"
        self._last_log = ""

        self._build_style()
        self._build_layout()
        self.root.bind("<F5>", lambda e: self.on_sync())
        self.root.bind("<Control-f>", lambda e: self.search.focus_set())
        self.root.bind("<Escape>", lambda e: (self.search_var.set(""), self.search.focus_set()))

        self._refresh_catalog(self.store.snapshot())
        self.root.after(120, self._drain_events)
        self.root.after(1000, self._tick)

    # ---------------------------------------------------------------------------------
    #  Styling
    # ---------------------------------------------------------------------------------
    def _build_style(self) -> None:
        style = self.ttk.Style(self.root)
        try:
            style.theme_use("clam")
        except Exception:
            pass
        style.configure(".", background=BG, foreground=FG, fieldbackground=PANEL,
                        bordercolor=BORDER, lightcolor=BORDER, darkcolor=BORDER)
        style.configure("Treeview", background=PANEL, foreground=FG, fieldbackground=PANEL,
                        rowheight=72, borderwidth=0, font=("Segoe UI", 10))
        style.configure("Treeview.Heading", background=PANEL2, foreground=MUTED,
                        relief="flat", borderwidth=0, padding=(8, 8),
                        font=("Segoe UI", 8, "bold"))
        style.map("Treeview.Heading", background=[("active", PANEL2)])
        style.map("Treeview", background=[("selected", "#22395c")],
                  foreground=[("selected", "#ffffff")])
        style.configure("Vertical.TScrollbar", background=PANEL2, troughcolor=PANEL,
                        arrowcolor=MUTED, borderwidth=0, width=12)
        style.configure("TCombobox", fieldbackground=PANEL2, background=PANEL2,
                        foreground=FG, arrowcolor=MUTED, borderwidth=0,
                        padding=(6, 5), font=("Segoe UI", 9))
        style.map("TCombobox", fieldbackground=[("readonly", PANEL2)],
                  foreground=[("readonly", FG)])
        style.configure("TCheckbutton", background=PANEL, foreground=FG,
                        font=("Segoe UI", 9), focuscolor=PANEL)
        style.map("TCheckbutton", background=[("active", PANEL)],
                  foreground=[("active", FG)])
        style.configure("Accent.TButton", background=ACCENT, foreground="#04121a",
                        borderwidth=0, padding=(18, 9), font=("Segoe UI", 9, "bold"))
        style.map("Accent.TButton", background=[("active", "#79dcf8")])
        style.configure("Ghost.TButton", background=PANEL2, foreground=FG,
                        borderwidth=0, padding=(12, 7), font=("Segoe UI", 9))
        style.map("Ghost.TButton", background=[("active", "#26344b")])
        self.root.option_add("*TCombobox*Listbox.background", PANEL2)
        self.root.option_add("*TCombobox*Listbox.foreground", FG)
        self.root.option_add("*TCombobox*Listbox.selectBackground", ACCENT)
        self.root.option_add("*TCombobox*Listbox.selectForeground", "#04121a")

    def _chip(self, parent, title: str):
        tk = self.tk
        frame = tk.Frame(parent, bg=PANEL, highlightthickness=1, highlightbackground=BORDER)
        tk.Label(frame, text=title, bg=PANEL, fg=MUTED, font=("Segoe UI", 7, "bold"),
                 anchor="w").pack(fill="x", padx=12, pady=(7, 0))
        value = tk.Label(frame, text="—", bg=PANEL, fg=FG, font=("Segoe UI", 10, "bold"),
                         anchor="w", justify="left")
        value.pack(fill="x", padx=12, pady=(1, 7))
        return frame, value

    # ---------------------------------------------------------------------------------
    #  Layout
    # ---------------------------------------------------------------------------------
    def _build_layout(self) -> None:
        tk, ttk = self.tk, self.ttk

        # ---- top bar -----------------------------------------------------------
        top = tk.Frame(self.root, bg=BG)
        top.pack(fill="x", padx=18, pady=(12, 2))
        word = tk.Frame(top, bg=BG)
        word.pack(side="left")
        tk.Label(word, text="Game", bg=BG, fg=FG, font=("Segoe UI", 20, "bold")).pack(side="left")
        tk.Label(word, text="Deck", bg=BG, fg=ACCENT, font=("Segoe UI", 20, "bold")).pack(side="left")
        tk.Label(word, text=rtl("   Bug.co.il  ·  חולון - קניון חולון"), bg=BG, fg=MUTED,
                 font=("Segoe UI", 9)).pack(side="left", pady=(9, 0))

        self.lbl_live = tk.Label(top, text="●  idle", bg=BG, fg=MUTED, font=("Segoe UI", 9))
        self.lbl_live.pack(side="right", pady=(9, 0))

        # ---- status chips ------------------------------------------------------
        chips = tk.Frame(self.root, bg=BG)
        chips.pack(fill="x", padx=18, pady=(8, 6))
        for i in range(4):
            chips.grid_columnconfigure(i, weight=1, uniform="chip")
        f1, self.v_scraper = self._chip(chips, "SCRAPER")
        f2, self.v_esp32 = self._chip(chips, "KIOSK (ESP32)")
        f3, self.v_sync = self._chip(chips, "CATALOG")
        f4, self.v_net = self._chip(chips, "SERVER")
        f1.grid(row=0, column=0, sticky="nsew", padx=(0, 5))
        f2.grid(row=0, column=1, sticky="nsew", padx=5)
        f3.grid(row=0, column=2, sticky="nsew", padx=5)
        f4.grid(row=0, column=3, sticky="nsew", padx=(5, 0))

        # ---- body --------------------------------------------------------------
        body = tk.Frame(self.root, bg=BG)
        body.pack(fill="both", expand=True, padx=18, pady=(2, 4))
        body.grid_rowconfigure(0, weight=1)
        body.grid_columnconfigure(0, weight=1)
        body.grid_columnconfigure(1, weight=0)

        left = tk.Frame(body, bg=PANEL, highlightthickness=1, highlightbackground=BORDER)
        left.grid(row=0, column=0, sticky="nsew", padx=(0, 10))
        left.grid_rowconfigure(1, weight=1)
        left.grid_columnconfigure(0, weight=1)

        # toolbar
        bar = tk.Frame(left, bg=PANEL)
        bar.grid(row=0, column=0, sticky="ew", padx=10, pady=(10, 6))

        tk.Label(bar, text="SEARCH", bg=PANEL, fg=MUTED,
                 font=("Segoe UI", 7, "bold")).pack(side="left", padx=(0, 6))
        self.search_var = tk.StringVar()
        self.search = tk.Entry(bar, textvariable=self.search_var, bg=PANEL2, fg=FG,
                               insertbackground=ACCENT, relief="flat",
                               font=("Segoe UI", 10), width=19,
                               highlightthickness=1, highlightbackground=BORDER,
                               highlightcolor=ACCENT)
        self.search.pack(side="left", ipady=4)
        self.search_var.trace_add("write", self._schedule_filter)

        self.console_var = tk.StringVar(value="All consoles")
        self.console_box = ttk.Combobox(bar, textvariable=self.console_var, state="readonly",
                                        width=15, font=("Segoe UI", 9))
        self.console_box.pack(side="left", padx=(10, 0))
        self.console_box.bind("<<ComboboxSelected>>", self._schedule_filter)

        self.lbl_count = tk.Label(bar, text="", bg=PANEL, fg=MUTED, font=("Segoe UI", 9))
        self.lbl_count.pack(side="right", padx=(10, 0))

        # list
        cols = ("desc", "console", "price", "stock")
        self.tree = ttk.Treeview(left, columns=cols, show="tree headings",
                                 selectmode="browse", height=6)
        self.tree.heading("#0", text="GAME")
        self.tree.heading("desc", text="DESCRIPTION")
        self.tree.heading("console", text="CONSOLE")
        self.tree.heading("price", text="PRICE")
        self.tree.heading("stock", text="HOLON")
        self.tree.column("#0", width=270, minwidth=220, stretch=False, anchor="w")
        self.tree.column("desc", width=110, minwidth=100, stretch=True, anchor="w")
        self.tree.column("console", width=104, minwidth=96, stretch=False, anchor="w")
        self.tree.column("price", width=72, minwidth=66, stretch=False, anchor="e")
        self.tree.column("stock", width=68, minwidth=62, stretch=False, anchor="center")
        self.tree.tag_configure("in", foreground=FG)
        self.tree.tag_configure("out", foreground="#7d8798")
        self.tree.tag_configure("unknown", foreground="#e0b262")

        sb = ttk.Scrollbar(left, orient="vertical", command=self.tree.yview)
        self.tree.configure(yscrollcommand=sb.set)
        self.tree.grid(row=1, column=0, sticky="nsew", padx=(8, 0), pady=(0, 8))
        sb.grid(row=1, column=1, sticky="ns", padx=(0, 6), pady=(0, 8))

        self.tree.bind("<<TreeviewSelect>>", self._on_select)
        self.tree.bind("<Double-1>", self._open_selected_url)
        self.tree.bind("<Return>", self._open_selected_url)

        # ---- detail pane -------------------------------------------------------
        right = tk.Frame(body, bg=PANEL, width=366, highlightthickness=1,
                         highlightbackground=BORDER)
        right.grid(row=0, column=1, sticky="nsew")
        right.grid_propagate(False)
        right.pack_propagate(False)

        inner = tk.Frame(right, bg=PANEL)
        inner.pack(fill="both", expand=True, padx=17, pady=15)

        self.d_img = tk.Label(inner, bg=PANEL2, bd=0)
        self.d_img.pack(anchor="w")

        self.d_title = tk.Label(inner, text="", bg=PANEL, fg=FG,
                                font=("Segoe UI", 14, "bold"), wraplength=344,
                                justify="left", anchor="w")
        self.d_title.pack(fill="x", pady=(12, 2))

        self.d_meta = tk.Label(inner, text="", bg=PANEL, fg=MUTED,
                               font=("Segoe UI", 9), anchor="w", justify="left")
        self.d_meta.pack(fill="x")

        price_row = tk.Frame(inner, bg=PANEL)
        price_row.pack(fill="x", pady=(8, 0))
        self.d_price = tk.Label(price_row, text="", bg=PANEL, fg=ACCENT,
                                font=("Segoe UI", 22, "bold"), anchor="w")
        self.d_price.pack(side="left")
        self.d_stock = tk.Label(price_row, text="", bg=PANEL, fg=MUTED,
                                font=("Segoe UI", 8, "bold"), padx=10, pady=4)
        self.d_stock.pack(side="right", pady=(8, 0))

        self.d_sku = tk.Label(inner, text="", bg=PANEL, fg=DIM,
                              font=("Consolas", 8), anchor="w")
        self.d_sku.pack(fill="x", pady=(2, 8))

        tk.Frame(inner, bg=BORDER, height=1).pack(fill="x", pady=(0, 8))

        self.d_desc = tk.Label(inner, text="", bg=PANEL, fg="#c6cfe0",
                               font=("Segoe UI", 9), wraplength=344, justify="left",
                               anchor="nw")
        self.d_desc.pack(fill="both", expand=True)

        btns = tk.Frame(inner, bg=PANEL)
        btns.pack(fill="x", pady=(8, 0))
        self.btn_bug = ttk.Button(btns, text="Open on Bug", style="Ghost.TButton",
                                  command=self._open_selected_url)
        self.btn_bug.pack(side="left")
        ttk.Button(btns, text="Copy SKU", style="Ghost.TButton",
                   command=self._copy_sku).pack(side="left", padx=(8, 0))

        # ---- bottom bar --------------------------------------------------------
        bottom = tk.Frame(self.root, bg=BG)
        bottom.pack(fill="x", padx=18, pady=(2, 10))
        ttk.Button(bottom, text="Sync / Scrape Now", style="Accent.TButton",
                   command=self.on_sync).pack(side="left")
        for text, cmd in (
            ("urls.txt", lambda: self._open_file(URLS_PATH)),
            ("config.json", lambda: self._open_file(CONFIG_PATH)),
            ("Log", lambda: self._open_file(LOG_PATH)),
            ("Folder", lambda: os.startfile(DATA_DIR)),
            ("Firewall", self.on_firewall),
        ):
            ttk.Button(bottom, text=text, style="Ghost.TButton",
                       command=cmd).pack(side="left", padx=(7, 0))

        self.lbl_status = tk.Label(bottom, text="", bg=BG, fg=MUTED,
                                   font=("Segoe UI", 8), anchor="e", justify="right")
        self.lbl_status.pack(side="right", fill="x", expand=True)

        self._show_detail(None)

        # pack order matters: the fixed action bar must claim its space before the
        # expanding body, otherwise the list pushes it off-window.
        bottom.pack_forget()
        body.pack_forget()
        bottom.pack(side="top", fill="x", padx=18, pady=(0, 6))
        body.pack(fill="both", expand=True, padx=18, pady=(2, 10))

        if self.cfg.get("ui.open_log_on_start", False):
            self._open_file(LOG_PATH)

    # ---------------------------------------------------------------------------------
    #  Images
    # ---------------------------------------------------------------------------------
    def _pil(self):
        from PIL import Image, ImageDraw, ImageFont, ImageOps
        return Image, ImageDraw, ImageFont, ImageOps

    def _placeholder_thumb(self, label: str):
        key = ("ph", label)
        if key in self._thumbs:
            return self._thumbs[key]
        Image, ImageDraw, ImageFont, _ = self._pil()
        im = Image.new("RGB", (self.THUMB, self.THUMB), (25, 33, 48))
        d = ImageDraw.Draw(im)
        d.rounded_rectangle((1, 1, self.THUMB - 2, self.THUMB - 2), 8,
                            outline=(43, 56, 78), width=1)
        try:
            font = ImageFont.truetype("segoeui.ttf", 15)
        except Exception:
            font = ImageFont.load_default()
        d.text((self.THUMB / 2, self.THUMB / 2), label, fill=(105, 119, 143),
               anchor="mm", font=font)
        ph = self.ImageTk.PhotoImage(im)
        self._thumbs[key] = ph
        return ph

    def _thumb_for(self, g: dict):
        pid = g.get("id")
        if pid in self._thumbs:
            return self._thumbs[pid]
        Image, _, _, ImageOps = self._pil()
        path = get_media().image_path(pid)
        if path:
            try:
                im = Image.open(path).convert("RGB")
                lanczos = getattr(Image, "Resampling", Image).LANCZOS
                im = ImageOps.fit(im, (self.THUMB, self.THUMB), method=lanczos,
                                  centering=(0.5, 0.42))
                ph = self.ImageTk.PhotoImage(im)
                self._thumbs[pid] = ph
                return ph
            except Exception:
                pass
        return self._placeholder_thumb(self.CONSOLE_SHORT.get(g.get("console", ""), "?"))

    def _preview_for(self, g: dict):
        Image, ImageDraw, ImageFont, ImageOps = self._pil()
        W, H = self.PREVIEW_W, self.PREVIEW_H
        canvas = Image.new("RGB", (W, H), (17, 23, 35))
        path = get_media().image_path(g.get("id", 0)) if g else None
        if path:
            try:
                im = Image.open(path).convert("RGB")
                lanczos = getattr(Image, "Resampling", Image).LANCZOS
                im = ImageOps.contain(im, (W - 8, H - 8), method=lanczos)
                canvas.paste(im, ((W - im.width) // 2, (H - im.height) // 2))
            except Exception:
                path = None
        if not path:
            d = ImageDraw.Draw(canvas)
            try:
                font = ImageFont.truetype("segoeui.ttf", 13)
            except Exception:
                font = ImageFont.load_default()
            d.text((W / 2, H / 2 - 8), "artwork loading…" if g else "no game selected",
                   fill=(90, 103, 126), anchor="mm", font=font)
            if g:
                d.text((W / 2, H / 2 + 12),
                       self.CONSOLE_SHORT.get(g.get("console", ""), ""),
                       fill=(70, 82, 104), anchor="mm", font=font)
        ph = self.ImageTk.PhotoImage(canvas)
        self._detail_photo = ph
        return ph

    # ---------------------------------------------------------------------------------
    #  Catalogue / filters
    # ---------------------------------------------------------------------------------
    def _refresh_catalog(self, cat: dict) -> None:
        self._last_catalog = cat or {}
        self._games = list((cat or {}).get("games") or [])
        consoles = sorted({g.get("console", "") for g in self._games if g.get("console")})
        preferred = ["PlayStation 5", "PlayStation 4", "Nintendo Switch",
                     "Nintendo Switch 2", "Xbox Series X"]
        ordered = [c for c in preferred if c in consoles] + [c for c in consoles if c not in preferred]
        values = ["All consoles"] + ordered
        self.console_box.configure(values=values)
        if self.console_var.get() not in values:
            self.console_var.set("All consoles")

        ts = (cat or {}).get("generated_ts") or 0
        when = datetime.fromtimestamp(ts).strftime("%H:%M") if ts else "never"
        self.v_sync.configure(
            text=f"{len(self._games)} games in stock",
            fg=FG)
        ip = local_ipv4()
        self.v_net.configure(text=f"{ip}:{self.cfg.get('server.http_port', 8000)}", fg=FG)
        self._apply_filters()
        self.lbl_status.configure(
            text=f"last sync {when}  ·  {self._status_line}")

    def _schedule_filter(self, *_args) -> None:
        if self._filter_job:
            try:
                self.root.after_cancel(self._filter_job)
            except Exception:
                pass
        self._filter_job = self.root.after(300, self._apply_filters)

    def _apply_filters(self) -> None:
        self._filter_job = None
        q = self.search_var.get().strip().lower()
        console = self.console_var.get()
        selected = self._selected_pid

        out: list[dict] = []
        for g in self._games:
            if console and console != "All consoles" and g.get("console") != console:
                continue
            if q:
                hay = " ".join((g.get("title", ""), g.get("title_latin", ""),
                                g.get("console", ""), g.get("sku", ""))).lower()
                if q not in hay:
                    continue
            out.append(g)
        self._filtered = out

        self.tree.delete(*self.tree.get_children())
        self._iid.clear()
        for g in out:
            self._insert_row(g)

        self.lbl_count.configure(text=f"{len(out)} of {len(self._games)} in-stock titles")

        target = selected if selected in self._iid else (out[0]["id"] if out else None)
        if target is not None and target in self._iid:
            iid = self._iid[target]
            self.tree.selection_set(iid)
            self.tree.focus(iid)
            self.tree.see(iid)

    def _insert_row(self, g: dict) -> None:
        stock = g.get("stock", "?")
        tag = {"in": "in", "out": "out"}.get(stock, "unknown")
        mark = {"in": "V  IN", "out": "X  OUT"}.get(stock, "?  N/A")
        desc = (g.get("desc") or "").strip()
        if len(desc) > 72:
            desc = desc[:70].rstrip() + "…"
        title = g.get("title") or g.get("title_latin") or ""
        iid = self.tree.insert(
            "", "end",
            text="  " + rtl(title),
            image=self._thumb_for(g),
            values=(rtl(desc) or "—", g.get("console", ""),
                    g.get("price_text") or "—", mark),
            tags=(tag,),
        )
        self._iid[g["id"]] = iid

    def _game_by_pid(self, pid: int | None) -> dict | None:
        if pid is None:
            return None
        for g in self._games:
            if g.get("id") == pid:
                return g
        return None

    # ---------------------------------------------------------------------------------
    #  Detail pane
    # ---------------------------------------------------------------------------------
    def _on_select(self, _event=None) -> None:
        sel = self.tree.selection()
        if not sel:
            return
        pid = next((p for p, iid in self._iid.items() if iid == sel[0]), None)
        self._selected_pid = pid
        self._show_detail(self._game_by_pid(pid))

    def _show_detail(self, g: dict | None) -> None:
        if not g:
            self.d_img.configure(image=self._preview_for(None))
            self.d_title.configure(text="Nothing selected")
            self.d_meta.configure(text="Pick a title from the list")
            self.d_price.configure(text="")
            self.d_stock.configure(text="", bg=PANEL, fg=MUTED)
            self.d_sku.configure(text="")
            self.d_desc.configure(
                text="Every game shows its artwork, price, SKU and live stock for the "
                     "Holon branch. Artwork is downloaded once and cached locally.")
            return

        self.d_img.configure(image=self._preview_for(g))
        self.d_title.configure(text=rtl(g.get("title") or g.get("title_latin") or "—"))
        sku = g.get("sku") or "—"
        self.d_meta.configure(text=f"{g.get('console', '')}   ·   SKU {sku}")
        price = g.get("price_text") or "—"
        self.d_price.configure(text=price)

        stock = g.get("stock", "?")
        if stock == "in":
            self.d_stock.configure(text=" IN STOCK ", bg=OK, fg="#04140a")
        elif stock == "out":
            self.d_stock.configure(text=" OUT OF STOCK ", bg=BAD, fg="#ffffff")
        else:
            self.d_stock.configure(text=" UNKNOWN ", bg=WARN, fg="#1a1200")

        desc = (g.get("desc") or "").strip()
        if not desc:
            desc = ("Description and artwork are loading in the background — "
                    "they will appear here automatically.")
        self.d_desc.configure(text=rtl(desc))

    def _copy_sku(self) -> None:
        g = self._game_by_pid(self._selected_pid)
        if g and g.get("sku"):
            self.root.clipboard_clear()
            self.root.clipboard_append(g["sku"])
            self._last_log = f"SKU {g['sku']} copied"
            self.lbl_status.configure(text=self._last_log)

    # ---------------------------------------------------------------------------------
    #  Actions
    # ---------------------------------------------------------------------------------
    def _open_file(self, path: Path) -> None:
        try:
            if path.exists():
                os.startfile(path)  # type: ignore[attr-defined]
            else:
                self.log("warning", f"missing file: {path.name}")
        except Exception as exc:  # noqa: BLE001
            self.log("error", f"cannot open {path.name}: {exc}")

    def _open_selected_url(self, _event=None) -> None:
        g = self._game_by_pid(self._selected_pid)
        if g and g.get("url"):
            webbrowser.open(g["url"])

    def on_sync(self) -> None:
        self.log("info", "manual sync requested")
        self.engine.request_sync()

    def on_reload(self) -> None:
        if self.cfg.reload(force=True):
            self.log("ok", "config.json reloaded")
        else:
            self.log("warning", "config.json could not be reloaded")

    def on_firewall(self) -> None:
        add_firewall_rules(int(self.cfg.get("server.http_port", 8000)),
                           int(self.cfg.get("server.udp_port", 4210)))
        self.log("info", "firewall: confirm the UAC prompt to add the rules")

    # ---------------------------------------------------------------------------------
    #  Timers
    # ---------------------------------------------------------------------------------
    def _tick(self) -> None:
        try:
            p = self.presence.snapshot()
            if p["connected"]:
                self.v_esp32.configure(text=f"connected · {p['ip']}", fg=OK)
                self.lbl_live.configure(text="●  kiosk live", fg=OK)
            else:
                age = p["age_sec"]
                self.v_esp32.configure(
                    text=("waiting for kiosk" if age is None else f"offline · {int(age)}s"),
                    fg=WARN if age is not None else MUTED)
                self.lbl_live.configure(text="●  idle", fg=MUTED)

            st = self.engine.status()
            nxt = st.get("next_sync_at") or 0
            left = max(0, int(nxt - time.time())) if nxt else 0
            mm, ss = divmod(left, 60)
            bits = []
            if self._media_total and self._media_done < self._media_total:
                bits.append(f"artwork {self._media_done}/{self._media_total}")
            bits.append(f"next sync {mm:02d}:{ss:02d}")
            if st["failures"]:
                bits.append(f"{st['failures']} failed")
            if self._last_log:
                bits.append(self._last_log)
            self.lbl_status.configure(text="  ·  ".join(bits))
        except Exception:
            pass
        self.root.after(1000, self._tick)

    def _drain_events(self) -> None:
        try:
            for _ in range(250):
                try:
                    ev = self.events.get_nowait()
                except queue.Empty:
                    break
                kind = ev[0]
                if kind == "log":
                    _, level, line = ev
                    self._last_log = line
                elif kind == "catalog":
                    self._refresh_catalog(ev[1])
                elif kind == "progress":
                    _, done, total, msg = ev
                    if total:
                        self._status_line = f"{msg} {done}/{total}"
                elif kind == "engine":
                    st = ev[1]
                    self.v_scraper.configure(
                        text=str(st["state"]).capitalize(),
                        fg=OK if st["state"] == "idle" else (BAD if st["state"] == "error" else ACCENT))
                elif kind == "media_progress":
                    _, done, total = ev
                    self._media_done, self._media_total = done, total
                elif kind == "media":
                    _, pid, fields = ev
                    if fields.get("img") and pid in self._thumbs:
                        del self._thumbs[pid]
                    if pid in self._iid:
                        g = self._game_by_pid(pid)
                        if g:
                            self.tree.item(self._iid[pid], image=self._thumb_for(g))
                    if pid == self._selected_pid:
                        self._show_detail(self._game_by_pid(pid))
        except Exception:
            pass
        self.root.after(120, self._drain_events)

    # ---------------------------------------------------------------------------------
    #  Lifecycle
    # ---------------------------------------------------------------------------------
    def on_close(self) -> None:
        try:
            self.engine.stop()
        except Exception:
            pass
        self.root.destroy()

    def run(self) -> None:
        self.root.mainloop()


# --------------------------------------------------------------------------------------
# main
# --------------------------------------------------------------------------------------


def run_once(args) -> int:
    events: "queue.Queue[tuple]" = queue.Queue()
    file_log = setup_file_logging()
    log = LogBus(events, file_log)
    cfg = Config()
    store = CatalogStore()
    targets = load_target_urls()
    log("info", f"{APP_NAME} v{APP_VERSION} - one-shot sync ({len(targets)} targets)")
    scraper = BugScraper(cfg, log, on_progress=lambda d, t, m: print(f"\r{m}: {d}/{t}", end="", flush=True))
    try:
        catalog = scraper.build(targets, limit_override=args.limit)
    except Exception as exc:  # noqa: BLE001
        print(f"\nFAILED: {exc}")
        return 1
    catalog = store.publish(catalog)
    print()
    print(f"catalog v{catalog['v']} -> {CATALOG_PATH}")
    print(f"{catalog['count']} games, {catalog['in_stock']} in stock at {catalog['branch']}")
    for g in catalog["games"][:12]:
        mark = {"in": "V", "out": "X"}.get(g["stock"], "?")
        print(f"  {mark} [{g['console']:<18}] {g['title_latin'][:48]:<48} {g['price_text']}")
    return 0


def probe(args) -> int:
    """Fetch one product + its inventory HTML and dump raw samples for debugging."""
    dbg = DATA_DIR / "debug"
    dbg.mkdir(exist_ok=True)
    cfg = Config()
    file_log = setup_file_logging()
    log = LogBus(queue.Queue(), file_log)
    scraper = BugScraper(cfg, log)
    targets = load_target_urls()
    cat_url = next((u for u in targets if "/brand/" not in urlparse(u).path), targets[0])
    log("info", f"probing {cat_url}")
    resp = scraper._get(cat_url)
    (dbg / "category.html").write_text(resp.text, encoding="utf-8")
    tiles = scraper._parse_tiles(resp.text)
    print(f"tiles parsed: {len(tiles)}")
    if tiles:
        t = tiles[0]
        print(f"first tile: id={t['id']} price={t['price']} manufacturer={t['manufacturer']!r}")
        prod = scraper.fetch_product_page(t["url"])
        print(f"product: id={prod['id']} sku={prod['sku']} price={prod['price']}")
        inv = scraper._get(scraper.inventory_url.format(id=t["id"]))
        (dbg / "inventory.html").write_text(inv.text, encoding="utf-8")
        print(f"holon stock for {t['id']}: {scraper.parse_stock(inv.text)}")
    print(f"debug files written to {dbg}")
    return 0


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(prog="GameDeck_Server", description=APP_NAME)
    parser.add_argument("--no-gui", action="store_true", help="run headless (HTTP + UDP + scheduler)")
    parser.add_argument("--once", action="store_true", help="scrape once, write catalog.json and exit")
    parser.add_argument("--limit", type=int, default=None, help="max products per category (testing)")
    parser.add_argument("--probe", action="store_true", help="dump debug HTML samples")
    parser.add_argument("--port", type=int, default=None, help="override HTTP port")
    parser.add_argument("--firewall", action="store_true", help="add Windows firewall rules and exit")
    args = parser.parse_args(argv)

    ensure_default_files()
    cfg = Config()
    if args.port:
        cfg.data["server"]["http_port"] = int(args.port)

    if args.firewall:
        add_firewall_rules(int(cfg.get("server.http_port", 8000)), int(cfg.get("server.udp_port", 4210)))
        return 0
    if args.probe:
        return probe(args)
    if args.once:
        return run_once(args)

    events: "queue.Queue[tuple]" = queue.Queue()
    file_log = setup_file_logging()
    log = LogBus(events, file_log)
    store = CatalogStore()
    presence = PresenceTracker()

    http_port = int(cfg.get("server.http_port", 8000))
    if port_in_use(http_port):
        msg = (f"Port {http_port} is already in use.\n\n"
               f"Another GameDeck Server may already be running, or another program "
               f"uses that port (change it in config.json).")
        log("error", msg.replace("\n", " "))
        if not args.no_gui:
            import tkinter as tk
            from tkinter import messagebox
            root = tk.Tk(); root.withdraw()
            messagebox.showerror(APP_NAME, msg)
            root.destroy()
        else:
            print(msg)
        return 2

    try:
        httpd = start_http_server(cfg, store, log, presence)
    except Exception as exc:  # noqa: BLE001
        log("error", f"cannot start HTTP server on port {http_port}: {exc}")
        return 2

    beacon = BeaconThread(cfg, log)
    beacon.start()

    engine = SyncEngine(cfg, store, log, events)

    media_holder: dict[str, MediaEnricher | None] = {"t": None}

    def _start_media(cat: dict) -> None:
        running = media_holder.get("t")
        if running and running.is_alive():
            return
        enricher = MediaEnricher(cfg, store, log, events, int(cat.get("v", 0)))
        media_holder["t"] = enricher
        enricher.start()

    engine.on_publish = _start_media
    engine.start()

    stock_monitor = BranchStockMonitor(cfg, engine, log)
    stock_monitor.start()

    ip = local_ipv4()
    log("ok", f"{APP_NAME} v{APP_VERSION} listening on http://{ip}:{http_port}")
    log("info", f"ESP32 discovery: UDP {cfg.get('server.udp_port', 4210)} · "
                f"kiosk will fetch http://{ip}:{http_port}/catalog.json")
    log("info", f"data folder: {DATA_DIR}")

    if args.no_gui:
        try:
            while True:
                time.sleep(1)
                try:
                    while True:
                        ev = events.get_nowait()
                        if ev[0] == "log":
                            print(ev[2], flush=True)
                except queue.Empty:
                    pass
        except KeyboardInterrupt:
            log("info", "shutting down")
        finally:
            stock_monitor.stop(); engine.stop(); beacon.stop(); httpd.shutdown()
        return 0

    gui = GameDeckGUI(cfg, store, engine, events, presence, log)
    try:
        gui.run()
    finally:
        stock_monitor.stop()
        engine.stop()
        beacon.stop()
        try:
            httpd.shutdown()
        except Exception:
            pass
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except KeyboardInterrupt:
        sys.exit(130)

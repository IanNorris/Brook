import io
import json
import os
import tempfile
import unittest
from email.message import Message
from pathlib import Path

from PIL import Image

from flathub_catalog import (Catalogue, CatalogError, FlathubRedirect, allowed_url,
                             app_details, preview_png, screenshot_url)


class Response(io.BytesIO):
    def __init__(self, data):
        super().__init__(data)
        self.headers = Message()
        self.headers["Content-Type"] = "application/json"


class Fixture:
    def __init__(self, result):
        self.result = result
        self.requests = []

    def open(self, request, timeout):
        self.requests.append((request, timeout))
        if isinstance(self.result, Exception):
            raise self.result
        return Response(json.dumps(self.result).encode())


class FlathubCatalogueTest(unittest.TestCase):
    def test_endpoints_and_redirects_are_confined(self):
        self.assertTrue(allowed_url("https://flathub.org/api/v2/search"))
        self.assertTrue(allowed_url("https://dl.flathub.org/repo/image.png"))
        self.assertTrue(allowed_url("https://dl.flathub.org/media/org/gnome/Calculator/icon.png"))
        for url in ("https://flathub.org.other.invalid/api/v2/search",
                    "http://flathub.org/api/v2/search", "https://flathub.org/help",
                    "https://user@flathub.org/api/v2/search",
                    "https://flathub.org:8080/api/v2/search"):
            self.assertFalse(allowed_url(url), url)
        with self.assertRaises(CatalogError):
            FlathubRedirect().redirect_request(None, None, 302, "", {},
                                               "https://other.invalid/file")

    def test_search_and_offline_cache(self):
        response = {"hits": [{"app_id": "org.example.Paint", "name": "Example Paint",
                              "summary": "Draw pictures", "verification_verified": True},
                             {"app_id": "../not-an-id"}]}
        fixture = Fixture(response)
        with tempfile.TemporaryDirectory() as cache:
            online = Catalogue(cache, opener=fixture)
            rows = online.browse("search", "paint")
            self.assertEqual([app["id"] for app in rows], ["org.example.Paint"])
            self.assertTrue(rows[0]["verified"])
            request, timeout = fixture.requests[0]
            self.assertEqual(request.full_url, "https://flathub.org/api/v2/search")
            self.assertEqual(request.get_method(), "POST")
            self.assertEqual(json.loads(request.data), {"query": "paint", "hits_per_page": 40})
            self.assertEqual(timeout, 8)
            remote = Fixture(OSError("offline"))
            offline = Catalogue(cache, offline=True, opener=remote)
            self.assertEqual(offline.browse("search", "paint"), rows)
            self.assertEqual(remote.requests, [])
            self.assertTrue(offline.cached)

    def test_expired_cache_survives_network_failure(self):
        with tempfile.TemporaryDirectory() as cache:
            good = Catalogue(cache, opener=Fixture({"hits": []}))
            self.assertEqual(good.browse("popular", ""), [])
            for item in Path(cache).iterdir():
                os.utime(item, (1, 1))
            fallback = Catalogue(cache, opener=Fixture(OSError("offline")))
            self.assertEqual(fallback.browse("popular", ""), [])
            self.assertTrue(fallback.cached)

    def test_appstream_and_summary_details(self):
        app_id = "org.example.Paint"
        appstream = {"id": app_id, "name": "Paint", "description": "<p>Draw &amp; paint</p>",
                     "developer_name": "Example", "project_license": "GPL-3.0-only",
                     "metadata": {"flathub::verification::verified": True},
                     "screenshots": [{"sizes": [{"src": "https://outside.invalid/paint.png"},
                                                 {"src": "https://dl.flathub.org/media/paint.png"}]}]}
        summary = {"download_size": 100, "metadata": {"permissions": {"shared": ["network"],
                                                                      "devices": ["dri"]}}}
        app = app_details(app_id, appstream, summary)
        self.assertEqual(app["description"], "Draw & paint")
        self.assertEqual(app["download_bytes"], 100)
        self.assertEqual(app["permissions"], {"shared": ["network"], "devices": ["dri"]})
        self.assertTrue(app["verified"])
        self.assertEqual(app["screenshots"], [{"url": "https://dl.flathub.org/media/paint.png", "caption": ""}])
        self.assertIsNone(app_details(app_id, appstream, {})["permissions"])
        with self.assertRaises(CatalogError):
            app_details("org.example.Other", appstream, summary)

    def test_screenshot_uses_a_bounded_rendition(self):
        host = "https://dl.flathub.org/media/"
        sizes = [
            {"width": "1994", "height": "1434", "src": host + "original.png"},
            {"width": "752", "height": "540", "src": host + "preview.png"},
            {"width": "224", "height": "161", "src": host + "small.png"},
        ]
        self.assertEqual(screenshot_url(sizes), host + "preview.png")
        self.assertEqual(screenshot_url(sizes[2:]), host + "small.png")
        self.assertFalse(screenshot_url([{"src": "https://example.invalid/screenshot.png"}]))

    def test_preview_has_bounded_dimensions_and_rejects_other_formats(self):
        def encode(size, format):
            stream = io.BytesIO()
            Image.new("RGB", size, "red").save(stream, format=format)
            return stream.getvalue()

        preview = preview_png(encode((1000, 600), "JPEG"), (100, 80))
        with Image.open(io.BytesIO(preview)) as image:
            self.assertEqual(image.format, "PNG")
            self.assertEqual(image.size, (100, 60))
        for unexpected in (b"malformed", encode((12, 12), "GIF"),
                           encode((3000, 3000), "PNG")):
            with self.assertRaises(CatalogError):
                preview_png(unexpected, (100, 80))


if __name__ == "__main__":
    unittest.main()

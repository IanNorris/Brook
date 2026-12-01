"""Flathub catalogue requests and cache used by Brook App Gallery."""

import argparse
import hashlib
from html.parser import HTMLParser
import io
import json
import os
from pathlib import Path
import re
import sys
import tempfile
import time
import urllib.parse
import urllib.request

API = "https://flathub.org/api/v2"
JSON_LIMIT = 2 << 20
IMAGE_LIMIT = 4 << 20
SCREENSHOT_SIZE = (720, 480)
CACHE_LIMIT = 48 << 20
FRESH_FOR = 6 * 3600
APP_ID = re.compile(r"[A-Za-z0-9_][A-Za-z0-9_-]*(?:\.[A-Za-z0-9_][A-Za-z0-9_-]*){2,}")


class CatalogError(ValueError):
    pass


def allowed_url(value):
    if not isinstance(value, str) or len(value) > 2048 or any(ord(c) <= 32 for c in value):
        return False
    try:
        parts = urllib.parse.urlsplit(value)
        return (parts.scheme == "https" and parts.port in (None, 443)
                and parts.username is None and parts.password is None and not parts.fragment
                and ((parts.hostname == "flathub.org" and parts.path.startswith("/api/v2/"))
                     or (parts.hostname == "dl.flathub.org"
                         and parts.path.startswith(("/repo/", "/media/")))))
    except ValueError:
        return False


class FlathubRedirect(urllib.request.HTTPRedirectHandler):
    def redirect_request(self, req, fp, code, msg, headers, newurl):
        if not allowed_url(newurl):
            raise CatalogError("Flathub redirected outside its catalogue and CDN")
        return super().redirect_request(req, fp, code, msg, headers, newurl)


def text_field(value, limit=4096):
    if not isinstance(value, str):
        return ""
    return "".join(c if c in "\n\t" or c.isprintable() else " " for c in value[:limit]).strip()


class Description(HTMLParser):
    def __init__(self):
        super().__init__(convert_charrefs=True)
        self.parts = []

    def handle_data(self, data):
        self.parts.append(data)

    def handle_endtag(self, tag):
        if tag in ("p", "li", "ul", "ol"):
            self.parts.append("\n")


def app_row(row):
    app_id = row.get("app_id") or row.get("id")
    if not isinstance(app_id, str) or len(app_id) > 255 or not APP_ID.fullmatch(app_id):
        raise CatalogError("Invalid Flathub application ID")
    metadata = row.get("metadata")
    verified = row.get("verification_verified") is True
    if isinstance(metadata, dict):
        verified |= metadata.get("flathub::verification::verified") is True
    icon = row.get("icon")
    return {"id": app_id, "name": text_field(row.get("name"), 256) or app_id,
            "summary": text_field(row.get("summary"), 1024),
            "developer": text_field(row.get("developer_name"), 256),
            "license": text_field(row.get("project_license"), 256), "verified": verified,
            "icon": icon if allowed_url(icon) else ""}


def search_rows(result):
    if not isinstance(result, dict) or not isinstance(result.get("hits"), list):
        raise CatalogError("Flathub returned an unrecognized app list")
    rows = []
    for row in result["hits"][:60]:
        if isinstance(row, dict):
            try:
                rows.append(app_row(row))
            except CatalogError:
                continue
    return rows


def screenshot_url(sizes):
    choices = [item for item in sizes if isinstance(item, dict) and allowed_url(item.get("src"))]
    fallback = choices[0]["src"] if choices else ""
    sized = []
    for choice in choices:
        width = str(choice.get("width", ""))
        height = str(choice.get("height", ""))
        if re.fullmatch(r"[0-9]{1,6}", width) and re.fullmatch(r"[0-9]{1,6}", height):
            sized.append((int(width), int(height), choice["src"]))
    adequate = [size for size in sized if size[0] >= SCREENSHOT_SIZE[0] or size[1] >= SCREENSHOT_SIZE[1]]
    if adequate:
        return min(adequate, key=lambda size: size[0] * size[1])[2]
    if sized:
        return max(sized, key=lambda size: size[0] * size[1])[2]
    return fallback


def app_details(app_id, description, summary):
    if not isinstance(description, dict) or not isinstance(summary, dict):
        raise CatalogError("Flathub returned incomplete app information")
    app = app_row(description)
    if app["id"] != app_id:
        raise CatalogError("Flathub returned information for a different app")
    parser = Description()
    parser.feed(text_field(description.get("description")))
    screenshots = description.get("screenshots") or []
    images = []
    for screenshot in screenshots[:8] if isinstance(screenshots, list) else []:
        sizes = screenshot.get("sizes") if isinstance(screenshot, dict) else None
        if not isinstance(sizes, list):
            continue
        url = screenshot_url(sizes)
        if url:
            images.append({"url": url, "caption": text_field(screenshot.get("caption"), 256)})
    download = summary.get("download_size")
    metadata = summary.get("metadata")
    permissions = metadata.get("permissions") if isinstance(metadata, dict) else None
    # A missing permission record is distinct from an empty one.
    context = None
    if isinstance(permissions, dict):
        context = {}
        for key in ("shared", "sockets", "filesystems", "devices"):
            values = permissions.get(key)
            if isinstance(values, list):
                context[key] = [text_field(item, 256) for item in values[:32] if isinstance(item, str)]
        bus = permissions.get("session-bus")
        if isinstance(bus, dict):
            context["session-bus"] = [
                f"{text_field(name, 256)}: {', '.join(text_field(rule, 32) for rule in rules[:8])}"
                for name, rules in list(bus.items())[:32] if isinstance(name, str) and isinstance(rules, list)
            ]
    app.update(description="".join(parser.parts).strip(), screenshots=images,
               download_bytes=download if type(download) is int and download >= 0 else None,
               permissions=context)
    return app


def preview_png(data, size):
    from PIL import Image

    try:
        with Image.open(io.BytesIO(data), formats=("PNG", "JPEG", "WEBP")) as image:
            if image.width * image.height > 8_000_000:
                raise CatalogError("Flathub image is too large to display")
            # The C UI receives only a bounded, single-frame preview.
            image.thumbnail(size)
            output = io.BytesIO()
            image.convert("RGBA").save(output, format="PNG")
        return output.getvalue()
    except (OSError, Image.DecompressionBombError) as error:
        raise CatalogError("Flathub returned an invalid image") from error


class Catalogue:
    def __init__(self, cache, offline=False, opener=None):
        self.cache = Path(cache)
        self.offline = offline
        self.opener = opener or urllib.request.build_opener(urllib.request.ProxyHandler({}), FlathubRedirect())
        self.cached = False

    def request(self, url, payload=None, image=False):
        if not allowed_url(url):
            raise CatalogError("Only Flathub catalogue and CDN URLs are allowed")
        body = json.dumps(payload, sort_keys=True).encode() if payload is not None else None
        digest = hashlib.sha256(url.encode() + b"\0" + (body or b"")).hexdigest()
        limit = IMAGE_LIMIT if image else JSON_LIMIT
        path = self.cache / digest
        cached = None
        try:
            with path.open("rb") as stream:
                cached = stream.read(limit + 1)
            if len(cached) > limit:
                cached = None
            else:
                if not image:
                    json.loads(cached)
                if self.offline or time.time() - path.stat().st_mtime < FRESH_FOR:
                    self.cached = True
                    return cached
        except (OSError, ValueError):
            cached = None
        if self.offline:
            raise CatalogError("This information is not cached for offline use")
        request = urllib.request.Request(url, body, {"Accept": "image/*" if image else "application/json"})
        if body is not None:
            request.add_header("Content-Type", "application/json")
        try:
            with self.opener.open(request, timeout=8) as response:
                result = response.read(limit + 1)
                if len(result) > limit:
                    raise CatalogError("Flathub response exceeded the size limit")
                if image and response.headers.get_content_type() not in ("image/png", "image/jpeg", "image/webp"):
                    raise CatalogError("Flathub returned an unsupported image")
            if not image:
                json.loads(result)
        except (CatalogError, OSError, ValueError) as error:
            if cached is None:
                raise CatalogError("Flathub is unavailable or returned an invalid response") from error
            self.cached = True
            return cached
        try:
            self.cache.mkdir(mode=0o700, parents=True, exist_ok=True)
            with tempfile.NamedTemporaryFile(dir=self.cache, delete=False) as stream:
                temporary = Path(stream.name)
                try:
                    stream.write(result)
                    stream.flush()
                    os.replace(temporary, path)
                finally:
                    temporary.unlink(missing_ok=True)
            self.prune_cache()
        except OSError:
            pass
        return result

    def prune_cache(self):
        entries = [(item.stat(), item) for item in self.cache.iterdir()
                   if re.fullmatch(r"[0-9a-f]{64}", item.name)]
        entries.sort(key=lambda entry: entry[0].st_mtime, reverse=True)
        retained = 0
        for info, path in entries:
            retained += info.st_size
            if retained > CACHE_LIMIT:
                path.unlink(missing_ok=True)

    def json(self, route, payload=None):
        return json.loads(self.request(API + route, payload))

    def browse(self, view, query):
        if view == "search":
            return search_rows(self.json("/search", {"query": query, "hits_per_page": 40}))
        if view == "category":
            route = "/collection/category/" + urllib.parse.quote(query, safe="")
        else:
            route = "/collection/" + view
        return search_rows(self.json(route + "?page=1&per_page=40"))

    def details(self, app_id):
        if len(app_id) > 255 or not APP_ID.fullmatch(app_id):
            raise CatalogError("Invalid Flathub application ID")
        return app_details(app_id, self.json("/appstream/" + app_id), self.json("/summary/" + app_id))


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--offline", action="store_true")
    parser.add_argument("operation", choices=("popular", "trending", "categories", "category", "search",
                                              "details", "icon", "media"))
    parser.add_argument("value", nargs="?", default="")
    args = parser.parse_args(argv)
    root = Path(os.environ.get("XDG_CACHE_HOME") or (Path.home() / ".cache"))
    catalogue = Catalogue(root / "brook-gallery" / "flathub", args.offline)
    try:
        if args.operation == "details":
            data = catalogue.details(args.value)
        elif args.operation == "categories":
            data = catalogue.json("/collection/category")
        elif args.operation in ("icon", "media"):
            size = (96, 96) if args.operation == "icon" else SCREENSHOT_SIZE
            sys.stdout.buffer.write(preview_png(catalogue.request(args.value, image=True), size))
            return 0
        else:
            query = text_field(args.value, 160)
            if args.operation in ("search", "category") and not query:
                raise CatalogError("Enter a search term or choose a category")
            data = catalogue.browse(args.operation, query)
        print(json.dumps({"data": data, "cached": catalogue.cached}))
        return 0
    except (CatalogError, ValueError, OSError) as error:
        print(json.dumps({"error": str(error)}))
        return 1


if __name__ == "__main__":
    raise SystemExit(main())

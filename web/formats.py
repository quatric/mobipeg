#!/usr/bin/env python3
"""Writes one page per format mobipeg adds, from the tables under "Formats" in README.md.

Usage: python3 web/formats.py <dist>
People searching for a file format land on its page and go on to the converter.
Also writes formats/index.html and sitemap.xml.
"""
import html, os, re, sys

SITE = "https://mobipeg.quatricsoftware.com"
REPO = "https://github.com/quatric/mobipeg"
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def slug(name):
    return re.sub(r"[^a-z0-9]+", "-", name.lower().replace("+", " plus")).strip("-")


def plain(text):
    return re.sub(r"\[([^\]]+)\]\([^)]*\)|[*`]", lambda m: m.group(1) or "", text)


def formats():
    """[(kind, name, extensions, platform, encode, decode)] from the video and audio tables."""
    found, kind = [], None
    for line in open(os.path.join(ROOT, "README.md"), encoding="utf-8"):
        if line.startswith("#"):
            kind = {"### Video formats": "video", "### Audio formats": "audio"}.get(line.strip())
            continue
        cells = [c.strip() for c in line.strip().split("|")[1:-1]]
        if not kind or len(cells) != 5 or cells[0] == "Format" or set(cells[0]) <= set("-: "):
            continue
        name, container, platform, enc, dec = cells
        found.append((kind, plain(name), re.findall(r"\.[a-z0-9+]+", container), plain(platform), plain(enc), plain(dec)))
    return found


def support(cell):
    if "\u2705" not in cell:
        return "No"
    note = cell.replace("\u2705", "").strip(" ()")
    return f"Yes ({note})" if note else "Yes"


def page(path, title, desc, body):
    return f"""<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>{html.escape(title)}</title>
<meta name="description" content="{html.escape(desc)}">
<link rel="canonical" href="{SITE}{path}">
<meta property="og:title" content="{html.escape(title)}">
<meta property="og:description" content="{html.escape(desc)}">
<meta property="og:url" content="{SITE}{path}">
<meta property="og:image" content="{SITE}/logo.png">
<link rel="icon" href="/favicon.ico">
<style>
:root{{color-scheme:light dark}}
@font-face{{font-family:rodin;font-display:swap;src:url(/RodinNTLGPro-DB-Extended.woff2) format("woff2")}}
@font-face{{font-family:rodin;font-display:swap;font-weight:700;src:url(/RodinNTLGPro-B-Extended.woff2) format("woff2")}}
body{{font:16px/1.6 rodin,system-ui,sans-serif;max-width:52rem;margin:0 auto;padding:1rem;overflow-wrap:anywhere}}
.go{{display:inline-block;border:2px solid;border-radius:999px;padding:.4rem 1.2rem;font-weight:700;text-decoration:none}}
</style>
</head>
<body>
<p><a href="/">mobipeg</a> &rsaquo; <a href="/formats/">File formats</a></p>
{body}
</body>
</html>
"""


def write(dist, path, text):
    out = os.path.join(dist, path)
    os.makedirs(os.path.dirname(out), exist_ok=True)
    with open(out, "w", encoding="utf-8") as f:
        f.write(text)


def build(dist):
    found = formats()
    if not found:
        sys.exit("formats.py: no format tables found in README.md")
    links = {"video": [], "audio": []}
    keys = []
    for kind, name, exts, platform, enc, dec in found:
        key = slug(name)
        assert key not in keys, f"two formats named {name}"
        keys.append(key)
        ext = ", ".join(exts)
        writes, reads = "\u2705" in enc, "\u2705" in dec
        verb = "make, play and convert" if writes and reads else "play and convert" if reads else "make"
        label = f"{name} ({ext})" if ext else name
        desc = f"How to {verb} {label} files for {platform} with mobipeg, free in your browser or on your computer."
        body = (f"<h1>{html.escape(label)}</h1>\n<p>{html.escape(desc)}</p>\n"
                f'<p><a class="go" href="/">Open the converter</a></p>\n'
                f"<p>Type: {kind}<br>Platform: {html.escape(platform)}<br>"
                f"Encode: {html.escape(support(enc))}<br>Decode: {html.escape(support(dec))}</p>\n"
                f'<p>Your files stay on your device. <a href="{REPO}/releases/latest">Download the desktop version</a> '
                f'or <a href="{REPO}#formats">read the format notes</a>.</p>')
        write(dist, f"formats/{key}/index.html",
              page(f"/formats/{key}/", f"{label} files: how to {verb} them | mobipeg", desc, body))
        links[kind].append(f'<li><a href="/formats/{key}/">{html.escape(label)}</a></li>')

    desc = f"{len(found)} console video and audio formats that mobipeg adds to FFmpeg."
    body = f"<h1>File formats</h1>\n<p>{desc}</p>\n" + "".join(
        f"<h2>{kind.title()}</h2>\n<ul>{''.join(items)}</ul>\n" for kind, items in links.items())
    write(dist, "formats/index.html", page("/formats/", "Video and audio formats | mobipeg", desc, body))

    urls = ["/", "/formats/"] + [f"/formats/{key}/" for key in keys]
    write(dist, "sitemap.xml",
          '<?xml version="1.0" encoding="UTF-8"?>\n<urlset xmlns="http://www.sitemaps.org/schemas/sitemap/0.9">\n'
          + "".join(f"  <url><loc>{SITE}{u}</loc></url>\n" for u in urls) + "</urlset>\n")
    print(f"{len(found)} format pages")


if __name__ == "__main__":
    build(sys.argv[1])

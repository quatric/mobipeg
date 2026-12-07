"""Open mobipeg's formats from the desktop: double-click or "Open with" on
macOS, Windows and Linux.

The file types come from encode_gui.DECODER_FAMILIES, so whatever the Decode
tab accepts is what gets associated.  Extensions other programs own (ROMs,
images, ordinary audio) are never claimed.

* macOS: CFBundleDocumentTypes in the app's Info.plist (written at build time,
  `python3 file_assoc.py --plist path/to/Info.plist`); the files arrive as an
  Apple event, which Tk hands to ::tk::mac::OpenDocument.
* Windows and Linux: the packaged app registers itself for the current user
  when it starts (no installer, no admin rights) and gets the file in argv.
The GUI plays a file opened this way (encode.py play).
"""

import ast
import os
import re
import sys

APP_ID = "mobipeg"
NOT_CLAIMED = {"gba", "vid", "ppm", "m4a"}  # GBA ROMs, Netpbm images, AAC audio, generic .vid


def families_from_source(path=None):
    """DECODER_FAMILIES read out of encode_gui.py without importing it (no Tk needed)."""
    path = path or os.path.join(os.path.dirname(os.path.abspath(__file__)), "encode_gui.py")
    with open(path, encoding="utf-8") as f:
        tree = ast.parse(f.read())
    for node in tree.body:
        if isinstance(node, ast.Assign) and getattr(node.targets[0], "id", "") == "DECODER_FAMILIES":
            return ast.literal_eval(node.value)
    raise LookupError("DECODER_FAMILIES not found in " + path)


def extensions(families):
    """[(family name, [ext, ...])] for the extensions mobipeg should open."""
    out = []
    for name, globs in families:
        exts = [g[2:].lower() for g in globs.split()
                if g.startswith("*.") and g[2:].lower() not in NOT_CLAIMED]
        if exts:
            out.append((name, exts))
    return out


def _slug(name):
    return re.sub(r"[^a-z0-9]+", "-", name.lower()).strip("-")


# ── macOS ────────────────────────────────────────────────────────────────────
def mac_document_types(families):
    return [
        {
            "CFBundleTypeName": name,
            "CFBundleTypeRole": "Viewer",
            "LSHandlerRank": "Default",
            "CFBundleTypeExtensions": exts,
        }
        for name, exts in extensions(families)
    ]


def write_plist(plist_path, families):
    import plistlib

    with open(plist_path, "rb") as f:
        info = plistlib.load(f)
    info["CFBundleDocumentTypes"] = mac_document_types(families)
    with open(plist_path, "wb") as f:
        plistlib.dump(info, f)


# ── Windows ──────────────────────────────────────────────────────────────────
def register_windows(families, exe):
    """Per-user registration under HKCU\\Software\\Classes.  Puts mobipeg in
    "Open with" for every type and makes it the handler where nothing else is."""
    import winreg

    classes = r"Software\Classes"
    prog = f"{APP_ID}.file"
    command = f'"{exe}" "%1"'
    hkcu = winreg.HKEY_CURRENT_USER

    def get(path, name=""):
        try:
            with winreg.OpenKey(hkcu, path) as k:
                return winreg.QueryValueEx(k, name)[0]
        except OSError:
            return None

    def put(path, value, name=""):
        with winreg.CreateKey(hkcu, path) as k:
            winreg.SetValueEx(k, name, 0, winreg.REG_SZ, value)

    if get(rf"{classes}\{prog}\shell\open\command") == command:
        return False  # already registered from this location
    put(rf"{classes}\{prog}", "mobipeg video/audio file")
    put(rf"{classes}\{prog}\DefaultIcon", f'"{exe}",0')
    put(rf"{classes}\{prog}\shell\open\command", command)
    for _, exts in extensions(families):
        for ext in exts:
            key = rf"{classes}\.{ext}"
            if not get(key):  # never take over a type another program already owns
                put(key, prog)
            put(rf"{key}\OpenWithProgids", "", prog)
    import ctypes

    ctypes.windll.shell32.SHChangeNotify(0x08000000, 0, None, None)  # SHCNE_ASSOCCHANGED
    return True


# ── Linux (freedesktop) ──────────────────────────────────────────────────────
def linux_files(families, exe, icon):
    """{relative path under XDG_DATA_HOME: contents} for the MIME types and the desktop entry."""
    types = []
    xml = ['<?xml version="1.0" encoding="UTF-8"?>',
           '<mime-info xmlns="http://www.freedesktop.org/standards/shared-mime-info">']
    for name, exts in extensions(families):
        mime = f"application/x-{APP_ID}-{_slug(name)}"
        types.append(mime)
        xml.append(f'  <mime-type type="{mime}">')
        xml.append(f"    <comment>{name.replace('&', '&amp;')}</comment>")
        xml += [f'    <glob pattern="*.{e}"/>' for e in exts]
        xml.append("  </mime-type>")
    xml.append("</mime-info>")
    desktop = "\n".join([
        "[Desktop Entry]",
        "Type=Application",
        "Name=mobipeg",
        "Comment=Encode and decode Mobiclip and other Nintendo formats",
        'Exec="{}" %f'.format(exe.replace("\\", "\\\\").replace('"', '\\"')),
        f"Icon={icon}",
        "Terminal=false",
        "Categories=AudioVideo;Video;",
        "MimeType=" + ";".join(types) + ";",
        "",
    ])
    return {
        f"mime/packages/{APP_ID}.xml": "\n".join(xml) + "\n",
        f"applications/{APP_ID}-gui.desktop": desktop,
    }


def register_linux(families, exe, icon, data_home=None):
    import subprocess

    data_home = data_home or os.environ.get("XDG_DATA_HOME") or os.path.expanduser("~/.local/share")
    changed = False
    for rel, text in linux_files(families, exe, icon).items():
        path = os.path.join(data_home, rel)
        try:
            with open(path, encoding="utf-8") as f:
                if f.read() == text:
                    continue
        except OSError:
            pass
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "w", encoding="utf-8") as f:
            f.write(text)
        changed = True
    if changed:
        for cmd in (["update-mime-database", os.path.join(data_home, "mime")],
                    ["update-desktop-database", os.path.join(data_home, "applications")]):
            try:
                subprocess.run(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=60)
            except (OSError, subprocess.SubprocessError):
                pass
    return changed


# ── GUI hook ─────────────────────────────────────────────────────────────────
def hook(root, open_paths, argv, families):
    """Route files the OS hands over to open_paths(list) and, in the packaged
    app, keep this user's registration pointing at it."""
    if sys.platform == "darwin":
        root.createcommand("::tk::mac::OpenDocument", lambda *paths: open_paths(list(paths)))
    files = [a for a in argv if os.path.isfile(a)]
    if files:
        root.after_idle(open_paths, files)
    if getattr(sys, "frozen", False) and sys.platform != "darwin":
        import threading

        def register():
            try:
                if sys.platform.startswith("win"):
                    register_windows(families, sys.executable)
                else:
                    icon = os.path.join(getattr(sys, "_MEIPASS", os.path.dirname(sys.executable)), "logo.png")
                    register_linux(families, sys.executable, icon)
            except Exception:  # noqa: BLE001 - never let this stop the app from starting
                pass

        threading.Thread(target=register, daemon=True).start()


if __name__ == "__main__":
    if len(sys.argv) == 3 and sys.argv[1] == "--plist":
        write_plist(sys.argv[2], families_from_source())
    else:
        sys.exit("usage: file_assoc.py --plist path/to/Info.plist")

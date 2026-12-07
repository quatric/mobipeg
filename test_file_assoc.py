"""Tests for file_assoc.py (desktop file associations).

    python3 test_file_assoc.py
"""

import os
import plistlib
import sys
import tempfile
import unittest
import xml.etree.ElementTree as ET

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import file_assoc as fa  # noqa: E402

FAMILIES = fa.families_from_source()
EXTS = {e for _, exts in fa.extensions(FAMILIES) for e in exts}


class ExtensionTests(unittest.TestCase):
    def test_nintendo_formats_claimed(self):
        for e in ("mo", "moflex", "mods", "thp", "brstm", "bcstm", "kwz", "ty+"):
            self.assertIn(e, EXTS)

    def test_other_programs_types_left_alone(self):
        self.assertFalse(EXTS & {"gba", "ppm", "m4a", "vid"})


class MacTests(unittest.TestCase):
    def test_plist_gets_document_types(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = os.path.join(tmp, "Info.plist")
            with open(path, "wb") as f:
                plistlib.dump({"CFBundleName": "mobipeg-gui"}, f)
            fa.write_plist(path, FAMILIES)
            with open(path, "rb") as f:
                info = plistlib.load(f)
        self.assertEqual(info["CFBundleName"], "mobipeg-gui")
        exts = {e for t in info["CFBundleDocumentTypes"] for e in t["CFBundleTypeExtensions"]}
        self.assertEqual(exts, EXTS)


class LinuxTests(unittest.TestCase):
    def test_register_writes_mime_and_desktop_once(self):
        with tempfile.TemporaryDirectory() as tmp:
            exe = "/opt/mobi peg/mobipeg-gui"
            self.assertTrue(fa.register_linux(FAMILIES, exe, "/opt/logo.png", data_home=tmp))
            self.assertFalse(fa.register_linux(FAMILIES, exe, "/opt/logo.png", data_home=tmp))
            root = ET.parse(os.path.join(tmp, "mime/packages/mobipeg.xml")).getroot()
            globs = {g.get("pattern") for g in root.iter("{http://www.freedesktop.org/standards/shared-mime-info}glob")}
            self.assertEqual(globs, {f"*.{e}" for e in EXTS})
            with open(os.path.join(tmp, "applications/mobipeg-gui.desktop")) as f:
                desktop = f.read()
        self.assertIn('Exec="/opt/mobi peg/mobipeg-gui" %f', desktop)
        mimes = [m for m in desktop.split("MimeType=")[1].strip().split(";") if m]
        self.assertEqual(len(mimes), len(fa.extensions(FAMILIES)))


class GuiTests(unittest.TestCase):
    def test_file_from_argv_is_played(self):
        try:
            import encode_gui

            app = encode_gui.EncodeGUI()
        except Exception as e:  # no display / no Tk
            self.skipTest(f"GUI unavailable: {e}")
        played = []
        app.run_play = lambda: played.append(app.dec_input_var.get())  # no real player in tests
        try:
            with tempfile.NamedTemporaryFile(suffix=".mo") as f:
                fa.hook(app, app.open_paths, ["-psn_0_123", f.name], FAMILIES)
                app.update()
                self.assertEqual(played, [f.name])
                self.assertTrue(app.decode_frame.grid_info())  # Decode tab is the one shown
        finally:
            app.destroy()


if __name__ == "__main__":
    unittest.main()

# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Chalid Raqami
"""Refresh help must cover the actual controls and remain a read-only overlay."""
from pathlib import Path
import importlib.util
import tempfile
import unittest
import xml.etree.ElementTree as ET
import zipfile

ROOT = Path(__file__).resolve().parents[2]
APP = ROOT / "android/vendor/remarkable/ferrari/einkcenter"
ANDROID = "{http://schemas.android.com/apk/res/android}"
JAVA = APP / "src/com/remarkable/eink/center"


class RefreshHelpTest(unittest.TestCase):
    def setUp(self):
        self.source = (JAVA / "QuickModeOverlay.java").read_text()
        self.help = self.source.split("private static void showRefreshHelp", 1)[1].split(
            "private static void addRefreshHelp", 1)[0]
        self.strings = {entry.get("name"): "".join(entry.itertext())
                        for entry in ET.parse(APP / "res/values/refresh_help.xml").getroot()}

    def test_every_refresh_control_has_a_help_row_using_its_actual_label(self):
        for control, body in (("idle", "idle"), ("taps", "taps"), ("pages", "pages"),
                              ("animation", "animation"), ("delay", "delay")):
            self.assertIn(f"R.string.refresh_{control}, R.string.refresh_help_{body}_body", self.help)
            self.assertIn(f"R.id.refresh_{control}", (JAVA / "RefreshControls.java").read_text())
        for name in ("scope", "off", "unavailable", "revert"):
            self.assertIn(f"R.string.refresh_help_{name}_body", self.help)

    def test_explanations_match_mode_availability_and_timing(self):
        self.assertIn("DisplayMode.COLOR.label", self.help)
        self.assertIn("DisplayMode.COLOR_FULL_GPU_GHOST.label", self.help)
        self.assertIn("DisplayMode.MONO_FAST.label", self.help)
        self.assertIn("minimum gap", self.strings["refresh_help_idle_body"])
        self.assertIn("not a timer", self.strings["refresh_help_idle_body"])
        self.assertIn("page numbers", self.strings["refresh_help_pages_body"])
        self.assertIn("Pen strokes and scrolling do not count", self.strings["refresh_help_taps_body"])
        self.assertIn("1000 ms is 1 second", self.strings["refresh_help_delay_body"])
        self.assertIn("≥25%%", self.strings["refresh_help_animation_body"])

    def test_help_does_not_change_profiles_or_launch_an_activity(self):
        for operation in ("new ModeStore", "setAppBehavior", "clearAppBehavior", "clearProfile",
                          "startActivity", "putInt", "putBoolean", "applyModeSelection"):
            self.assertNotIn(operation, self.help)
        self.assertIn("TYPE_APPLICATION_OVERLAY", self.help)
        self.assertIn("params.setSystemApplicationOverlay(true)", self.help)
        self.assertIn("refreshHelp != null", self.help)

    def test_parent_teardown_closes_help_without_duplicate_clean(self):
        teardown = self.source.split("private static void dismissOnMain", 1)[1]
        self.assertIn("visibleRegion()", teardown)
        self.assertIn("dismissRefreshHelpSilently()", teardown)
        silent = self.source.split("private static void dismissRefreshHelpSilently()", 1)[1].split("\n    }", 1)[0]
        self.assertLess(silent.index("refreshHelp = null"), silent.index("previous.dismiss()"))
        self.assertIn("if (current && isShowing() && dialog == owner", self.help)
        self.assertIn("opener.requestFocus()", self.help)

    def test_help_remains_available_while_controls_scroll(self):
        layout = ET.parse(APP / "res/layout/activity_quick_mode.xml").getroot()
        nodes = {node.get(ANDROID + "id"): node for node in layout.iter()}
        button = nodes["@+id/refresh_help"]
        self.assertEqual(button.get(ANDROID + "layout_width"), "56dp")
        self.assertEqual(button.get(ANDROID + "layout_height"), "56dp")
        self.assertEqual(button.get(ANDROID + "contentDescription"), "@string/refresh_help_open")
        scroll = nodes["@+id/quick_refresh_scroll"]
        self.assertNotIn(button, list(scroll.iter()))
        self.assertNotIn("refresh_explainer", (APP / "res/layout/activity_quick_mode.xml").read_text())
        self.assertNotIn("Tap cleanup counts finger taps only", (APP / "res/values/strings.xml").read_text())

    def test_popup_scrolls_with_fixed_close_and_bounded_geometry(self):
        layout = ET.parse(APP / "res/layout/dialog_refresh_help.xml").getroot()
        scroll = layout.find("ScrollView")
        close = layout.find("Button")
        self.assertIsNotNone(scroll)
        self.assertEqual(scroll.get(ANDROID + "layout_weight"), "1")
        self.assertEqual(close.get(ANDROID + "minHeight"), "56dp")
        self.assertIn("availableWidth - dp(root, 32)", self.help)
        self.assertIn("availableHeight - dp(root, 32)", self.help)
        self.assertIn("WindowInsets.Type.systemBars()", self.help)
        self.assertIn("Animation_EinkNone", self.help)
        for node in layout.iter("TextView"):
            self.assertNotEqual(node.get(ANDROID + "singleLine"), "true")

    def test_help_and_scope_share_one_fixed_row_with_adjacent_label(self):
        layout = ET.parse(APP / "res/layout/activity_quick_mode.xml").getroot()
        nodes = {node.get(ANDROID + "id"): node for node in layout.iter()}
        row = nodes["@+id/refresh_scope_row"]
        self.assertEqual(row.get(ANDROID + "orientation"), "horizontal")
        self.assertEqual(row.get(ANDROID + "gravity"), "center_vertical")
        self.assertEqual(row.get(ANDROID + "layout_height"), "wrap_content")
        self.assertEqual([child.get(ANDROID + "id") for child in row],
                         ["@+id/refresh_help", "@+id/refresh_scope_label", "@+id/refresh_scope"])
        label = nodes["@+id/refresh_scope_label"]
        self.assertIn("end", label.get(ANDROID + "gravity"))
        self.assertEqual(label.get(ANDROID + "layout_marginEnd"), "12dp")
        self.assertEqual(label.get(ANDROID + "labelFor"), "@id/refresh_scope")
        self.assertNotEqual(label.get(ANDROID + "singleLine"), "true")
        self.assertNotIn(row, list(nodes["@+id/quick_refresh_scroll"].iter()))
        self.assertNotIn("stackControlRow(root.findViewById(R.id.refresh_scope_row))", self.source)
        self.assertFalse(any(node.get(ANDROID + "text") == "@string/refresh_help_title"
                             for node in layout.iter()))

    def test_compiled_apk_gate_rejects_missing_stale_and_inline_content(self):
        spec = importlib.util.spec_from_file_location("refresh_gate", ROOT / "scripts/verify-refresh-help.py")
        gate = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(gate)
        resources = "\0".join(self.strings.values()).encode()
        dex = b"E-Ink refresh help\0refresh help open\0refresh help close"
        with tempfile.TemporaryDirectory(prefix="rm-refresh-help-") as directory:
            for missing, data, code, accepted in (
                (False, resources, dex, True), (True, resources, dex, False),
                (False, resources.replace(b"minimum gap", b"wrong value"), dex, False),
                (False, resources + b"Tap cleanup counts finger taps only", dex, False),
                (False, resources, b"old controller", False),
            ):
                with self.subTest(missing=missing, accepted=accepted):
                    apk = Path(directory) / "fixture.apk"
                    with zipfile.ZipFile(apk, "w") as archive:
                        if not missing:
                            archive.writestr("res/layout/dialog_refresh_help.xml", b"fixture")
                        archive.writestr("res/layout/item_refresh_help.xml", b"fixture")
                        archive.writestr("resources.arsc", data)
                        archive.writestr("classes.dex", code)
                    if accepted:
                        gate.verify(apk)
                    else:
                        with self.assertRaises(ValueError):
                            gate.verify(apk)

    def test_both_products_use_the_compiled_apk_gate(self):
        self.assertIn("verify-refresh-help.py", (ROOT / "scripts/verify-eink-center-apk.sh").read_text())
        for name in ("verify-build.sh", "verify-chiappa-build.sh"):
            self.assertIn("verify-eink-center-apk.sh", (ROOT / "scripts" / name).read_text())

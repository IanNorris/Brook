from pathlib import Path
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import Mock, patch

from flathub_ops import (Flatpak, GLib, OperationError, app_ref, exported_icon,
                         metadata_permissions, review_plan)


class ResolvedReview(unittest.TestCase):
    def test_installed_icon_prefers_the_smallest_suitable_export(self):
        app = Mock()
        app.get_name.return_value = "org.gnome.Calculator"
        with TemporaryDirectory() as deploy:
            app.get_deploy_dir.return_value = deploy
            theme = Path(deploy) / "export/share/icons/hicolor"
            for name in ("32x32", "24x24@2x", "128x128"):
                path = theme / name / "apps" / "org.gnome.Calculator.png"
                path.parent.mkdir(parents=True)
                path.touch()
            self.assertEqual(exported_icon(app), str(theme / "24x24@2x/apps/org.gnome.Calculator.png"))
            for path in theme.glob("*/apps/*.png"):
                path.unlink()
            self.assertEqual(exported_icon(app), "")
            cached = Path(deploy) / "files/share/app-info/icons/flatpak/24x24@2/org.gnome.Calculator.png"
            cached.parent.mkdir(parents=True)
            cached.touch()
            self.assertEqual(exported_icon(app), str(cached))

    def test_ref_scope(self):
        self.assertTrue(app_ref("org.gnome.Calculator").endswith("/stable"))
        for app_id in ("--help", "app/org.gnome.Calculator", "org.gnome.", "org.gnome.Calculator/gtk"):
            with self.subTest(app_id=app_id), self.assertRaises(OperationError):
                app_ref(app_id)

    def test_resolved_permissions(self):
        contents = ("[Application]\nname=org.gnome.Calculator\n"
                    "[Context]\nsockets=wayland;\nfilesystems=home:ro;\n"
                    "[Session Bus Policy]\norg.example.Data=talk\n"
                    "[System Bus Policy]\norg.example.System=talk\n")
        metadata = GLib.KeyFile()
        metadata.load_from_data(contents, len(contents), GLib.KeyFileFlags.NONE)
        self.assertEqual(metadata_permissions(metadata), [
            "Context · sockets: wayland;",
            "Context · filesystems: home:ro;",
            "Session Bus Policy · org.example.Data: talk",
            "System Bus Policy · org.example.System: talk",
        ])

    def test_other_remote_or_added_app_refused(self):
        target = app_ref("org.gnome.Calculator")
        tx = Mock()
        operation = Mock()
        tx.get_operations.return_value = [operation]
        with patch("flathub_ops.require_origin"):
            operation.get_ref.return_value = target
            operation.get_remote.return_value = "other"
            with self.assertRaisesRegex(OperationError, "other than Flathub"):
                review_plan(tx, None, None, "install", target)
            operation.get_ref.return_value = app_ref("org.gnome.TextEditor")
            operation.get_remote.return_value = "flathub"
            with self.assertRaisesRegex(OperationError, "unexpected app"):
                review_plan(tx, None, None, "install", target)

    def test_missing_signed_metadata_refused(self):
        target = app_ref("org.gnome.Calculator")
        tx = Mock()
        operation = Mock()
        operation.get_ref.return_value = target
        operation.get_remote.return_value = "flathub"
        operation.get_operation_type.return_value = Flatpak.TransactionOperationType.INSTALL
        operation.get_metadata.return_value = None
        tx.get_operations.return_value = [operation]
        with patch("flathub_ops.require_origin"):
            with self.assertRaisesRegex(OperationError, "permissions could not be resolved"):
                review_plan(tx, None, None, "install", target)


if __name__ == "__main__":
    unittest.main()

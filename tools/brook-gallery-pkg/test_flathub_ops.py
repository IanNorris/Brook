import unittest
from unittest.mock import Mock, patch

from flathub_ops import (Flatpak, GLib, OperationError, app_ref,
                         metadata_permissions, review_plan)


class ResolvedReview(unittest.TestCase):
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

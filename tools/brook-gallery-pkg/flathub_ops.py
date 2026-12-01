"""Per-user Flatpak operations for App Gallery.

The transaction helper never accepts repository URLs, keys, filesystem paths or
arbitrary Flatpak arguments from the catalogue or the UI. JSON lines carry
review, progress and results. A single "accept" line approves the resolved plan.
"""
from dataclasses import dataclass
import json
import os
from pathlib import Path
import re
import subprocess
import sys

import gi
gi.require_version("Flatpak", "1.0")
gi.require_version("OSTree", "1.0")
from gi.repository import Flatpak, Gio, GLib, OSTree


APP_ID = re.compile(r"[A-Za-z0-9_-]+(?:\.[A-Za-z0-9_-]+){2,}\Z")
BRANCH = "stable"
REMOTE = "flathub"
ORIGIN_URL = "https://dl.flathub.org/repo/"
SIGNING_KEYS = frozenset({"6E5C05D979C76DAF93C081354184DD4D907A7CAE"})
KEY_FILE = Path(__file__).with_name("flathub.flatpakrepo")


class OperationError(RuntimeError):
    pass


@dataclass(frozen=True)
class Origin:
    url: str
    keys: frozenset
    descriptor: Path


def emit(event, **fields):
    try:
        print(json.dumps({"event": event, **fields}, ensure_ascii=True), flush=True)
    except BrokenPipeError:
        # A consented transaction can still finish if Gallery closes.
        pass


def validate_id(app_id):
    if not app_id or len(app_id) > 255 or not APP_ID.fullmatch(app_id):
        raise OperationError("Invalid Flathub application ID.")


def app_ref(app_id):
    validate_id(app_id)
    return "/".join(("app", app_id, Flatpak.get_default_arch(), BRANCH))


def require_origin(installation, origin, *, create=False):
    # Canonical Flatpak name alone is insufficient. Check URL, both OSTree
    # verification switches, and the entire set of primary trusted keys.
    try:
        remote = installation.get_remote_by_name(REMOTE, None)
    except GLib.Error:
        if not create or REMOTE in {r.get_name() for r in installation.list_remotes(None)}:
            raise
        remote = Flatpak.Remote.new_from_file(REMOTE, GLib.Bytes.new(origin.descriptor.read_bytes()))
        remote.set_gpg_verify(True)
        installation.add_remote(remote, False, None)
        remote = installation.get_remote_by_name(REMOTE, None)

    path = installation.get_path().get_child("repo")
    repo = OSTree.Repo.new(path)
    repo.open(None)
    if (remote.get_disabled()
            or remote.get_remote_type() != Flatpak.RemoteType.STATIC
            or (remote.get_url() or "").rstrip("/") != origin.url.rstrip("/")
            or not repo.remote_get_gpg_verify(REMOTE).out_gpg_verify
            or not repo.remote_get_gpg_verify_summary(REMOTE).out_gpg_verify_summary):
        raise OperationError("Flathub must use the official repository and signature verification.")

    keys = repo.remote_get_gpg_keys(REMOTE, None, None).out_keys
    fingerprints = frozenset(key.unpack()[0][0]["fingerprint"] for key in keys)
    if fingerprints != origin.keys:
        raise OperationError("The Flathub signing keys do not match those trusted by Brook.")
    return repo


def installed_apps(installation):
    return [app for app in installation.list_installed_refs_by_kind(Flatpak.RefKind.APP, None)
            if app.get_origin() == REMOTE and app.get_arch() == Flatpak.get_default_arch()
            and app.get_branch() == BRANCH]


def exported_icon(app):
    deploy = app.get_deploy_dir()
    if not deploy:
        return ""
    deploy = Path(deploy)
    icons = deploy / "export/share/icons/hicolor"
    name = app.get_name()
    paths = [*icons.glob(f"*/apps/{name}.png"),
             *(deploy / "files/share/app-info/icons/flatpak").glob(f"*/{name}.png")]
    png = []
    for path in paths:
        size_dir = path.parent.parent if path.parent.name == "apps" else path.parent
        match = re.fullmatch(r"([0-9]{1,4})x\1(?:@([1-9])x?)?", size_dir.name)
        if match and path.is_file():
            size = int(match[1]) * int(match[2] or 1)
            png.append((size < 40, abs(size - 40), path))
    if png:
        return str(min(png)[2])
    svg = icons / "scalable/apps" / f"{name}.svg"
    return str(svg) if svg.is_file() else ""


def list_apps(installation, origin, updates):
    apps = installed_apps(installation)
    if apps:
        require_origin(installation, origin)
    selected = []
    for app in apps:
        if updates:
            remote = installation.fetch_remote_ref_sync(
                REMOTE, Flatpak.RefKind.APP, app.get_name(), app.get_arch(), app.get_branch(), None)
            if remote.get_commit() == app.get_commit():
                continue
        selected.append({"id": app.get_name(), "name": app.get_appdata_name() or app.get_name(),
                         "summary": app.get_appdata_summary() or "", "local_icon": exported_icon(app)})
    return sorted(selected, key=lambda app: (app["name"].casefold(), app["id"]))


def verify_installed_commit(repo, ref):
    if repo.verify_commit_for_remote(ref.get_commit(), REMOTE, None).count_valid() == 0:
        raise OperationError("The installed ref has no valid Flathub signature.")


def installed_app(installation, repo, app_id):
    ref = installation.get_installed_ref(Flatpak.RefKind.APP, app_id,
                                         Flatpak.get_default_arch(), BRANCH, None)
    if ref.get_origin() != REMOTE:
        raise OperationError("This copy of the app was installed from a different source.")
    verify_installed_commit(repo, ref)
    return ref


def metadata_permissions(metadata):
    """Preserve all context keys and bus/USB policies from the resolved commit."""
    permissions = []
    for group in metadata.get_groups()[0]:
        if group == "Context" or group.endswith(" Bus Policy") or group == "USB Devices":
            for key in metadata.get_keys(group)[0]:
                value = metadata.get_value(group, key)
                if value:
                    permissions.append(f"{group} · {key}: {value}")
    return permissions


def verify_runtime(installation, repo, metadata):
    try:
        name, arch, branch = metadata.get_string("Application", "runtime").split("/")
    except (GLib.Error, ValueError) as error:
        raise OperationError("The resolved app does not identify its runtime.") from error
    for runtime in installation.list_installed_refs_by_kind(Flatpak.RefKind.RUNTIME, None):
        if (runtime.get_name(), runtime.get_arch(), runtime.get_branch()) == (name, arch, branch):
            if runtime.get_origin() != REMOTE:
                raise OperationError("The required runtime was installed from a different source.")
            verify_installed_commit(repo, runtime)
            return True
    return False


def review_plan(transaction, installation, origin, action, target):
    repo = require_origin(installation, origin)
    reviewed = None
    download = 0
    dependencies = []
    for operation in transaction.get_operations():
        ref = operation.get_ref()
        if operation.get_remote() != REMOTE:
            raise OperationError("The resolved transaction uses a source other than Flathub.")
        if ref != target:
            if not ref.startswith("runtime/"):
                raise OperationError("The resolved transaction includes an unexpected app.")
            dependencies.append(ref)
        elif operation.get_operation_type() != Flatpak.TransactionOperationType.UNINSTALL:
            metadata = operation.get_metadata()
            commit = operation.get_commit()
            if not metadata or not commit or not re.fullmatch(r"[a-f0-9]{64}", commit):
                raise OperationError("Signed app permissions could not be resolved.")
            verify_runtime(installation, repo, metadata)
            reviewed = {"commit": commit, "permissions": metadata_permissions(metadata)}
        download += operation.get_download_size()

    if action == "remove":
        reviewed = {"commit": "", "permissions": []}
    if reviewed is None:
        # Flatpak can resolve an update to no operations if the app is current.
        if action == "update" and transaction.is_empty():
            return None
        raise OperationError("The requested app is missing from the resolved transaction.")
    return dict(reviewed, app=target, action=action, download_bytes=download,
                dependencies=dependencies)


def refresh_index(indexer):
    try:
        subprocess.run([indexer], check=True, stdout=subprocess.DEVNULL, timeout=30)
    except (OSError, subprocess.SubprocessError):
        return " The launcher could not be refreshed."
    return ""


def run_transaction(installation, origin, action, app_id, approve, indexer):
    target = app_ref(app_id)
    repo = require_origin(installation, origin, create=(action == "install"))
    if action != "install":
        installed_app(installation, repo, app_id)
    transaction = Flatpak.Transaction.new_for_installation(installation, None)
    transaction.set_no_interaction(True)
    # No new remotes, replacement apps or trust prompts. Runtime dependencies
    # may only resolve from the one approved source.
    transaction.connect("add-new-remote", lambda *args: False)
    transaction.connect("choose-remote-for-ref", lambda tx, ref, from_remote, names:
                        names.index(REMOTE) if REMOTE in names else -1)
    state = {"failure": None, "cancelled": False, "started": False}

    def ready(tx):
        try:
            plan = review_plan(tx, installation, origin, action, target)
            if plan is not None and not approve(plan):
                state["cancelled"] = True
                return False
            if plan is not None:
                require_origin(installation, origin)
            return True
        except (OperationError, GLib.Error, ValueError) as error:
            state["failure"] = error
            return False

    def progress(tx, op, meter):
        del tx
        state["started"] = True
        name = op.get_ref().split("/")[1]
        meter.set_update_frequency(200)
        meter.connect("changed", lambda p: emit(
            "progress", percent=p.get_progress(), message=f"Working on {name}…"))

    transaction.connect("ready", ready)
    transaction.connect("new-operation", progress)
    if action == "install":
        transaction.add_install(REMOTE, target, None)
    elif action == "update":
        transaction.add_update(target, None, None)
    else:
        transaction.add_uninstall(target)

    try:
        transaction.run(None)
    except GLib.Error as error:
        if state["failure"]:
            raise OperationError(str(state["failure"])) from error
        if state["cancelled"]:
            return "Operation cancelled.", False
        if state["started"]:
            raise OperationError(str(error) + refresh_index(indexer)) from error
        raise

    suffix = refresh_index(indexer)
    return ({"install": "App installed.", "update": "App is up to date.",
             "remove": "App removed."}[action] + suffix, True)


def approve_interactively(plan):
    emit("review", **plan)
    return sys.stdin.readline(32) == "accept\n"


def launch_app(installation, origin, app_id):
    repo = require_origin(installation, origin)
    app = installed_app(installation, repo, app_id)
    metadata = GLib.KeyFile()
    metadata.load_from_bytes(app.load_metadata(None), GLib.KeyFileFlags.NONE)
    if not verify_runtime(installation, repo, metadata):
        raise OperationError("The app's Flathub runtime is not installed.")
    # Brook desktop wrappers use host paths that do not exist in the sandbox.
    for name in ("FONTCONFIG_FILE", "FONTCONFIG_PATH", "GSETTINGS_SCHEMA_DIR"):
        os.environ.pop(name, None)
    # libflatpak starts the app in the background with inherited output. Keep
    # that output on the desktop's diagnostic stream so the app cannot hold
    # the Gallery protocol pipe open or write protocol messages.
    stdout = sys.stdout.fileno()
    sys.stdout.flush()
    saved = os.dup(stdout)
    try:
        os.dup2(sys.stderr.fileno(), stdout)
        installation.launch(app.get_name(), app.get_arch(), app.get_branch(), app.get_commit(), None)
    finally:
        os.dup2(saved, stdout)
        os.close(saved)


def main(argv):
    try:
        if os.geteuid() == 0:
            raise OperationError("Flatpak operations require a signed-in desktop user.")
        indexer, operation, *args = argv
        if operation not in {"installed", "updates", "install", "update", "remove", "open"}:
            raise OperationError("Unknown Flatpak operation.")
        if operation in {"installed", "updates"}:
            if args:
                raise OperationError("Unexpected Flatpak arguments.")
        elif len(args) != 1:
            raise OperationError("An application ID is required.")
        else:
            validate_id(args[0])

        origin = Origin(ORIGIN_URL, SIGNING_KEYS, KEY_FILE)
        installation = Flatpak.Installation.new_user(None)
        if operation in {"installed", "updates"}:
            if operation == "installed":
                # Also pick up existing exports when a refreshed Gallery is
                # first opened after a live profile update.
                error = refresh_index(indexer)
                if error:
                    print(error.strip(), file=sys.stderr)
            emit("list", apps=list_apps(installation, origin, operation == "updates"))
        elif operation == "open":
            launch_app(installation, origin, args[0])
            emit("done", message="App started.")
        else:
            emit("progress", percent=-1, message="Resolving the signed Flathub transaction…")
            message, changed = run_transaction(installation, origin, operation, args[0],
                                               approve_interactively, indexer)
            emit("done", message=message, changed=changed)
        return 0
    except (GLib.Error, OSError, OperationError, ValueError, IndexError) as error:
        emit("error", message=str(error))
        return 1


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))

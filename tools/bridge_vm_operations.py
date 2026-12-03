"""Typed, bounded VM operations exposed by the Mission Control relay."""

VM_RESULT_LIMIT = 12 * 1024 * 1024
VM_TIMEOUT = 275
VM_OPERATIONS = {
    "vm_apps": "ro",
    "vm_artifacts": "ro",
    "vm_audio_analyze": "rwx",
    "vm_audio_capture": "rwx",
    "vm_control": "rwx",
    "vm_debug": "rwx",
    "vm_doctor": "ro",
    "vm_frame": "ro",
    "vm_guest": "rwx",
    "vm_guest_run": "rwx",
    "vm_input": "rwx",
    "vm_job": "ro",
    "vm_launch": "rwx",
    "vm_lifecycle": "rwx",
    "vm_logs": "ro",
    "vm_observe": "rwx",
    "vm_profile": "rwx",
    "vm_record": "rwx",
    "vm_reset_status": "ro",
    "vm_sessions": "ro",
    "vm_start": "rwx",
    "vm_stats": "ro",
    "vm_ui": "rwx",
    "vm_wait": "ro",
    "vm_window": "rwx",
    "vm_windows": "ro",
}


PORTABLE_OPERATIONS = {
    "portable_status": "ro",
    "portable_logs": "ro",
    "portable_screenshot": "ro",
    "portable_input": "rwx",
    "portable_sync": "rwx",
    "portable_shutdown": "rwx",
    "portable_restart": "rwx",
    "portable_force_stop": "rwx",
}


def operation_class(name, arguments):
    if not isinstance(name, str) or (name not in VM_OPERATIONS and name not in PORTABLE_OPERATIONS) or not isinstance(arguments, dict):
        raise ValueError("unknown typed VM operation")
    if name == "vm_control" and arguments.get("action") not in (
        "pause", "resume", "reset", "stop", "takeover", "release"
    ):
        raise ValueError("unsupported managed VM control action")
    if name in ("vm_lifecycle", "vm_profile", "vm_record") and arguments.get("action") == "status":
        return "ro"
    return PORTABLE_OPERATIONS[name] if name in PORTABLE_OPERATIONS else VM_OPERATIONS[name]

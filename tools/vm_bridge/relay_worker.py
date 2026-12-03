"""Run one already-admitted typed operation in the broker-owned VM registry."""

import json
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))
from bridge_vm_operations import operation_class
from server import call_tool


def main():
    request = json.load(sys.stdin)
    name, arguments = request["name"], request["arguments"]
    try:
        operation_class(name, arguments)
        result = call_tool(name, arguments, broker_worker=True)
    except (ValueError, OSError, RuntimeError, KeyError):
        result = {"isError": True, "content": [{"type": "text", "text": "VM operation rejected or failed"}]}
    sys.stdout.write(json.dumps(result, separators=(",", ":")))


if __name__ == "__main__":
    main()

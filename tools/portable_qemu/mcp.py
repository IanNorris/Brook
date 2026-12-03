#!/usr/bin/env python3
"""Small stdio MCP adapter for a running portable Brook instance.

Use: python3 mcp.py /absolute/path/to/session.json
Images are artifact paths, never base64 text. Full profiling/guest-job tools
remain available in the separately included Linux development bridge.
"""
import http.client
import json
from pathlib import Path
import sys
from urllib.parse import urlsplit

sys.path.append(str(Path(__file__).resolve().parent.parent))
import relay_client
from bridge_vm_operations import VM_RESULT_LIMIT, operation_class

TOOLS = {
    'vm_status': ('Inspect the VM and obtain its current generation.', 'status'),
    'vm_logs': ('Return the last 32 KiB of the guest serial log.', 'logs'),
    'vm_screenshot': ('Save a full-resolution PPM screenshot; return its absolute path.', 'screenshot'),
    'vm_input': ('Send QMP key/button/absolute/relative events into this VM.', 'input'),
    'vm_sync': ('Flush guest filesystems through the guarded COM2 protocol.', 'sync'),
    'vm_shutdown': ('Request clean guest shutdown and confirm filesystem sync and QEMU exit.', 'shutdown'),
    'vm_restart': ('Request clean guest restart and wait for a fresh boot identity.', 'restart'),
    'vm_force_stop': ('Force-stop the VM; may lose guest data. Requires explicit acknowledgement.', 'force_stop'),
}


def local_request(descriptor, payload):
    endpoint = json.loads(Path(descriptor).read_text())
    url = urlsplit(endpoint["url"])
    if (url.scheme != "http" or url.hostname != "127.0.0.1" or not url.port
            or url.username or url.password or url.path != "/control" or url.query or url.fragment):
        raise ValueError("Expected a loopback control descriptor")
    connection = http.client.HTTPConnection(url.hostname, url.port, timeout=270)
    try:
        connection.request("POST", "/control", json.dumps(payload).encode(),
                           {"Authorization": "Bearer " + endpoint["token"],
                            "Content-Type": "application/json"})
        response = connection.getresponse()
        raw = response.read(VM_RESULT_LIMIT + 1)
        if len(raw) > VM_RESULT_LIMIT or 300 <= response.status < 400:
            raise OSError("Rejected portable VM response")
        body = json.loads(raw)
        if response.status != 200:
            raise RuntimeError(body.get("error", f"Portable VM control HTTP {response.status}"))
        return body["result"]
    finally:
        connection.close()


def request(descriptor, payload):
    action = payload["action"]
    if relay_client.enabled():
        name = "portable_" + action
        arguments = {key: value for key, value in payload.items() if key != "action"}
        result = relay_client.typed_vm_operation(name, arguments)
        content = result["content"][0]["text"]
        if result.get("isError"):
            raise RuntimeError(content)
        return json.loads(content)
    relay_client.require_direct_permission("portable_" + action)
    return local_request(descriptor, payload)


def relay_worker(descriptor):
    request_data = json.load(sys.stdin)
    name, arguments = request_data["name"], request_data["arguments"]
    try:
        operation_class(name, arguments)
        if not name.startswith("portable_") or not arguments.keys() <= {
            "generation", "events", "acknowledge_data_loss"
        }:
            raise ValueError("invalid portable VM arguments")
        value = local_request(descriptor, dict(arguments, action=name.removeprefix("portable_")))
        result = {"content": [{"type": "text", "text": json.dumps(value)}], "isError": False}
    except (OSError, ValueError, RuntimeError, KeyError):
        result = {"content": [{"type": "text", "text": "Portable VM operation rejected or failed"}],
                  "isError": True}
    print(json.dumps(result))


def main():
    if len(sys.argv) != 2:
        raise SystemExit(__doc__)
    for line in sys.stdin:
        response = None
        try:
            message = json.loads(line)
            if 'id' not in message:
                continue
            method = message['method']
            if method == 'initialize':
                result = dict(protocolVersion=message.get('params', {}).get('protocolVersion', '2024-11-05'),
                              capabilities={'tools': {}}, serverInfo={'name': 'brook-portable', 'version': '0.1'})
            elif method == 'ping':
                result = {}
            elif method == 'tools/list':
                result = {'tools': []}
                for name, (description, action) in TOOLS.items():
                    properties = {} if action == 'status' else {'generation': {'type': 'integer', 'minimum': 1}}
                    required = [] if action == 'status' else ['generation']
                    if action == 'input':
                        properties['events'] = {'type': 'array', 'minItems': 1, 'maxItems': 64, 'items': {'type': 'object'}}
                        required.append('events')
                    if action == 'force_stop':
                        properties['acknowledge_data_loss'] = {'type': 'boolean', 'const': True}
                        required.append('acknowledge_data_loss')
                    result['tools'].append(dict(name=name, description=description,
                                               inputSchema=dict(type='object', properties=properties, required=required, additionalProperties=False)))
            elif method == 'tools/call':
                params = message['params']
                try:
                    action = TOOLS[params['name']][1]
                    arguments = dict(params.get('arguments', {}), action=action)
                    value = request(sys.argv[1], arguments)
                    result = {'content': [{'type': 'text', 'text': json.dumps(value)}]}
                except Exception as exc:
                    result = {'isError': True, 'content': [{'type': 'text', 'text': str(exc)}]}
            else:
                response = dict(jsonrpc='2.0', id=message['id'], error=dict(code=-32601, message='Unknown method'))
            if response is None:
                response = dict(jsonrpc='2.0', id=message['id'], result=result)
        except Exception as exc:
            response = dict(jsonrpc='2.0', id=None, error=dict(code=-32600, message=str(exc)))
        print(json.dumps(response), flush=True)


if __name__ == '__main__':
    if len(sys.argv) == 3 and sys.argv[1] == "--relay-worker":
        relay_worker(sys.argv[2])
    else:
        main()

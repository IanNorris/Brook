"""Check the narrow export exception described in docs/brook/unsafe-policy.md."""
import re

EXPORT = re.compile(
    r'#\s*\[\s*unsafe\s*\(\s*no_mangle\s*\)\s*\]\s*'
    r'#\s*\[\s*allow\s*\(\s*unsafe_code\s*\)\s*\]\s*'
    r'pub\s+(?P<unsafe>unsafe\s+)?extern\s+(?P<abi>")\s+fn\s+'
    r'(?P<name>brook_rust_[a-z][a-z0-9]*(?:_[a-z][a-z0-9]*)+)\s*\('
)
SAFETY = re.compile(r"^//\s*SAFETY:[ \t]*\S", re.M)
FACADE = re.compile(r"^//\s*FACADE:[ \t]*(src/[\w/]+/rust_facade/\w+\.h)#(\w+)[ \t]*$", re.M)
POINTER = re.compile(r"\*\s*(?:const|mut)\b|\bForeign(?:Bytes(?:Mut)?|StateBlock|StateView)\b"
                     r"|\b\w*(?:Callback|Function)\b|\bfn\s*\(")
# Only plain arguments, borrows, and the documented state type parameter.
# An arbitrary expression in the argument list would inherit the unsafe block.
ARGUMENT = r"(?:&\s*(?:mut\s+)?)?[A-Za-z_]\w*"
CONVERSION = re.compile(
    r"(?:ForeignBoundary\s*::\s*(?:readable_bytes|writable_bytes|output_bytes|"
    r"(?:exclusive_state|shared_state)(?:\s*::\s*<\s*\w+\s*>)?)|"
    r"(?:ForeignCallbacks|\w+Callback)\s*::\s*from_foreign)"
    rf"\s*\(\s*{ARGUMENT}(?:\s*,\s*{ARGUMENT})*\s*,?\s*\)"
)


def conversions_only(body):
    calls = CONVERSION.sub("@", body)
    calls = re.sub(r"\s+", "", calls)
    return bool(re.fullmatch(r"@|\(@(?:,@)*,?\)", calls))


def check_export(root, source, match, permitted):
    code = source.code
    start = match.start()
    if not source.text.startswith('"C"', match.start("abi")):
        source.error(start, 'export requires extern "C"')
    docs = source.documentation(start)
    if not SAFETY.search(docs):
        source.error(start, "export needs // SAFETY: justification")
    permitted.add(code.index("unsafe", start))
    opening = match.end() - 1
    arguments_end = source.pairs.get(opening, opening)
    # Inbound flags use u8. Rust bool has an invalid bit pattern for any
    # input other than 0 or 1, before the export could validate it.
    for flag in re.compile(r"\bbool\b").finditer(code, opening, arguments_end):
        source.error(flag.start(), "inbound bool is invalid in the C ABI, use u8")
    body = code.find("{", arguments_end)
    if body not in source.pairs or ";" in code[arguments_end:body]:
        source.error(start, "export requires a body")
        return
    signature = code[opening:body]
    pointer = POINTER.search(signature)
    if not match["unsafe"]:
        if pointer:
            source.error(start, "pointer-bearing export must be unsafe")
        return
    permitted.add(match.start("unsafe"))
    if not pointer:
        source.error(start, "value export must be safe")
    if not re.search(r"^///[ \t]+# Safety[ \t]*\n///[ \t]+\S", docs, re.M):
        source.error(start, "unsafe export needs a documented # Safety contract")
    # The first FACADE line names the facade function that calls this export; any further lines
    # name facade helpers that function relies on to uphold the contract (a C string's bounded
    # measurement, #103), so their text is in the registry fingerprints too.
    references = FACADE.findall(docs)
    if not references or not all((root / path).is_file() for path, _ in references):
        source.error(start, "expected // FACADE: src/.../rust_facade/Header.h#Function")
    blocks = list(re.compile(r"\bunsafe\s*\{").finditer(code, body, source.pairs[body]))
    if len(blocks) != 1:
        source.error(start, "unsafe export needs one conversion block")
        return
    block = blocks[0]
    permitted.add(block.start())
    contract = source.documentation(block.start())
    if not SAFETY.search(contract) or FACADE.findall(contract) != references:
        source.error(block.start(), "conversion needs SAFETY and matching FACADE")
    end = source.pairs.get(block.end() - 1, block.end())
    if not conversions_only(code[block.end():end]):
        source.error(block.start(), "only ForeignBoundary and callback conversions allowed")


def check_unsafe(root, source, central, exports, routing):
    permitted = set()
    allowed_lints = set()
    export_names = set()
    if exports:
        for match in EXPORT.finditer(source.code):
            check_export(root, source, match, permitted)
            export_names.add(match.start("name"))
            allowed_lints.add(source.code.index("#", match.start() + 1))
    for declaration in re.finditer(r"\bfn\s+(brook_rust_\w+)", source.code):
        if declaration.start(1) not in export_names:
            source.error(declaration.start(), "brook_rust_ name reserved for approved C exports")
    leading = source.code.lstrip()
    for start, end, attr in source.attributes():
        if re.search(r"(?:allow|expect|warn)\([^)]*\bunsafe_code\b", attr) and start not in allowed_lints:
            source.error(start, "unsafe_code exception only on a reviewed C export")
        if re.search(r"\b(?:no_mangle|export_name|link_section)\b", attr) and not any(
                start <= pos < end for pos in permitted):
            source.error(start, "unsafe attribute outside a valid export")
    if not central and not routing:
        lint = "deny" if exports else "forbid"
        if not re.match(rf'^(?:#!\s*\[\s*no_std\s*\]\s*)?#!\s*\[\s*{lint}\s*\(\s*unsafe_code\s*\)\s*\]', leading):
            source.error(0, f"module must start with #![{lint}(unsafe_code)]")
    for token in re.finditer(r"\bunsafe\b", source.code):
        if token.start() in permitted:
            continue
        after = source.code[token.end():].lstrip()
        # An unsafe function pointer type does not perform an operation.
        if re.match(r'(?:extern\s*"?\s*)?fn\s*\(', after):
            continue
        if not central or after.startswith("("):
            source.error(token.start(), "unsafe outside central code or valid export")
        elif not SAFETY.search(source.documentation(token.start())):
            source.error(token.start(), "unsafe site needs // SAFETY: justification")

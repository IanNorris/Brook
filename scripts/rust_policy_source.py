"""Rust source positions for the Brook policy checks, independent of active cfgs.

Keep byte strings, raw strings and nested comments opaque. Rustc checks syntax.
Here we need balanced token trees even for the code rustc will configure out.
"""
import re
from bisect import bisect_right


def blank(text):
    return re.sub(r"[^\n]", " ", text)


# Match identifiers as units so a trailing r cannot start a raw string.
TOKEN = re.compile(
    r'//[^\n]*|/\*|(?:br|cr|r)(?P<hashes>#{0,255})"|(?:b|c)?"(?:\\.|[^"\\])*"'
    r"|b?'(?:\\(?:x\w\w|u\{[\da-fA-F_]+\}|.)|[^'\\\n])'|\w+|[(){}\[\]]",
    re.DOTALL,
)
CLOSE = {"(": ")", "[": "]", "{": "}"}


class Source:
    def __init__(self, path, text, errors):
        self.path = path
        self.text = text
        self.errors = errors
        self.starts = [0] + [m.end() for m in re.finditer("\n", text)]
        self.comments = {}
        self.pairs = {}
        code = list(text)
        stack = []
        offset = 0
        while match := TOKEN.search(text, offset):
            start, offset = match.span()
            token = match[0]
            if token in CLOSE:
                stack.append((start, CLOSE[token]))
                continue
            if token in CLOSE.values():
                if not stack or stack[-1][1] != token:
                    self.error(start, "unmatched delimiter")
                else:
                    self.pairs[stack.pop()[0]] = start
                continue
            if token.startswith("//"):
                self.comments[self.line(start)] = token
            elif token == "/*":
                level = 1
                for part in re.finditer(r"/\*|\*/", text[offset:]):
                    level += 1 if part[0] == "/*" else -1
                    if not level:
                        offset += part.end()
                        break
                else:
                    self.error(start, "unterminated block comment")
                    break
            elif match["hashes"] is not None:
                end = '"' + match["hashes"]
                stop = text.find(end, offset)
                if stop < 0:
                    self.error(start, "unterminated raw string")
                    break
                offset = stop + len(end)
            elif token.isidentifier() or token[0].isdigit():
                continue
            # Keep one sentinel for literal tokens so they cannot join adjacent items.
            code[start:offset] = blank(text[start:offset])
            if not token.startswith("/"):
                code[start] = '"'
        for start, closing in stack:
            self.error(start, f"missing {closing}")
        self.code = "".join(code)

    def line(self, offset):
        return bisect_right(self.starts, offset)

    def error(self, offset, message):
        self.errors.append(f"{self.path}:{self.line(offset)}: {message}")

    def documentation(self, offset):
        lines = []
        line = self.line(offset) - 1
        while line in self.comments:
            if self.text[self.starts[line - 1]:self.starts[line]].strip() != self.comments[line]:
                break
            lines.append(self.comments[line])
            line -= 1
        return "\n".join(reversed(lines))

    def item_end(self, start):
        """Skip argument lists, attributes and arrays up to the item body or ;."""
        pos = start
        while pos < len(self.code):
            if self.code[pos] == ";":
                return pos + 1
            if self.code[pos] == "{":
                return self.pairs.get(pos, pos) + 1
            pos = self.pairs.get(pos, pos) + 1
        return pos

    def attributes(self):
        for match in re.finditer(r"#\s*!?\s*\[", self.code):
            end = self.pairs.get(match.end() - 1, match.end())
            yield match.start(), end + 1, re.sub(r"\s+", "", self.code[match.start():end + 1])

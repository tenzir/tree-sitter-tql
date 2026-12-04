Error recovery now keeps string quotes balanced, so a parse error no longer recolors the rest of a file as strings. Valid TQL parses unchanged.

## 🔧 Changes

### Apache 2.0 license

The Tree-sitter grammar for TQL is now licensed under the Apache License, Version 2.0, replacing the MIT License. This aligns it with the Tenzir engine and our other open-source projects.

*By @jachris in #18.*

## 🐞 Bug fixes

### Keep string quotes balanced during error recovery

Error recovery now preserves closed plain, byte, raw, and format strings instead of skipping opening quotes or splitting format strings at inner quotes, and recognizes prefixed literals at statement start (`r#…`, `b#…`, `br#…`, `r"…"`, `b"…"`, `br"…"`, and closed `f"…"`) without turning their prefixes into identifiers. Two separate nesting bounds apply to recovery while deeper valid nesting continues to parse normally: open format-string brace tracking closes broken replacements cleanly through 128 nested format strings (best effort beyond 128), and whole-literal `f"…"` lookahead at statement start or during recovery handles up to 65 nested format strings before falling back to the grammar.

*By @mavam in #19.*

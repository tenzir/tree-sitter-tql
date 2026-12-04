---
title: Keep string quotes balanced during error recovery
type: bugfix
authors:
  - mavam
prs:
  - 19
created: 2026-12-04T09:33:43.839858Z
---

Error recovery now preserves closed plain, byte, raw, and format strings instead of skipping opening quotes or splitting format strings at inner quotes, and recognizes prefixed literals at statement start (`r#…`, `b#…`, `br#…`, `r"…"`, `b"…"`, `br"…"`, and closed `f"…"`) without turning their prefixes into identifiers. Two separate nesting bounds apply to recovery while deeper valid nesting continues to parse normally: open format-string brace tracking closes broken replacements cleanly through 128 nested format strings (best effort beyond 128), and whole-literal `f"…"` lookahead at statement start or during recovery handles up to 65 nested format strings before falling back to the grammar.

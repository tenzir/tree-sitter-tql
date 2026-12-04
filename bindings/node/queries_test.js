// Checks what the queries capture and where literals end, which the corpus
// tests cannot express.

const assert = require("node:assert");
const { readFileSync } = require("node:fs");
const { join } = require("node:path");
const { test } = require("node:test");

const Parser = require("tree-sitter");
const language = require(".");

const parser = new Parser();
parser.setLanguage(language);

const query = (name) =>
  new Parser.Query(
    language,
    readFileSync(
      join(__dirname, "..", "..", "queries", "tql", `${name}.scm`),
      "utf8",
    ),
  );

/** The text of the nodes that `name` captures with `capture` in `source`. */
const captured = (name, capture, source) =>
  query(name)
    .captures(parser.parse(source).rootNode)
    .filter((c) => c.name === capture)
    .map((c) => c.node.text);

test("unterminated literals run to the end of the input", () => {
  for (const [source, type, literal] of [
    ['x = "a\ny = 1', "string", '"a\ny = 1'],
    ['x = r#"a"\ny = 1', "string", 'r#"a"\ny = 1'],
    ['x = b#"a"\ny = 1', "string", 'b#"a"\ny = 1'],
    ['x = f"a {b("c\ny = 1', "format_expr", 'f"a {b("c\ny = 1'],
    ["x = 1 /* a\ny = 2", "comment", "/* a\ny = 2"],
  ]) {
    const tree = parser.parse(source);
    const node = tree.rootNode.descendantForIndex(source.length - 1);
    let literalNode = node;
    while (literalNode.type !== type) literalNode = literalNode.parent;
    assert.strictEqual(literalNode.text, literal, source);
    assert.strictEqual(tree.rootNode.hasError, false, source);
  }
  // The text of an unterminated format string follows its opening quote.
  const tree = parser.parse('x = f"a {b');
  const format = tree.rootNode.descendantForIndex(4);
  assert.strictEqual(format.type, "format_expr");
  assert.deepStrictEqual(
    format.namedChildren.map((n) => [n.type, n.text]),
    [["format_text", "a {b"]],
  );
});

test("byte strings with hashes close like raw strings", () => {
  // Unlike raw strings, they process escapes, so `\"` never closes them.
  for (const [source, literal] of [
    ['x = b#"a")"#', 'b#"a")"#'],
    ['x = b##"q"#"##', 'b##"q"#"##'],
    ['x = b#"a\\"#b"#', 'b#"a\\"#b"#'],
    ['x = b#"a\\\\"#', 'b#"a\\\\"#'],
    ['x = b#"""#', 'b#"""#'],
  ]) {
    const tree = parser.parse(source);
    const node = tree.rootNode.descendantForIndex(4);
    assert.strictEqual(node.type, "string", source);
    assert.strictEqual(node.text, literal, source);
    assert.strictEqual(tree.rootNode.hasError, false, source);
  }
});

test("indentation of verbatim text excludes replacements", () => {
  const source = 'x = f"a\n  b{[\n  1\n]}c\n  d"';
  assert.deepStrictEqual(captured("indents", "indent.auto", source), [
    "a\n  b",
    "c\n  d",
  ]);
  assert.deepStrictEqual(captured("indents", "indent", source), ["[\n  1\n]"]);
  assert.deepStrictEqual(captured("indents", "indent.auto", 'x = f"a {['), [
    "a {[",
  ]);
});

test("brackets pair within their node", () => {
  const source = "x = f(a, [1, {b: 2}])";
  const matches = query("brackets")
    .matches(parser.parse(source).rootNode)
    .map((m) => m.captures.map((c) => `${c.name}:${c.node.startIndex}`));
  assert.deepStrictEqual(matches.sort(), [
    ["open:13", "close:18"],
    ["open:5", "close:20"],
    ["open:9", "close:19"],
  ]);
});

/**
 * Parses `prefix` followed by valid statements (`where x == "OK"` and
 * `end = 1`) and verifies that recovery keeps the trailing lines intact:
 * `where` highlights as an operator, `"OK"` as a string, and `end = 1`
 * parses cleanly without errors.
 */
const assertRecoversAfter = (
  prefix,
  { noOperators = [], noComments = false } = {},
) => {
  const source = `${prefix}\nwhere x == "OK"\nend = 1\n`;
  const tree = parser.parse(source);
  const root = tree.rootNode;
  const whereIdx = source.lastIndexOf('where x == "OK"');
  const endIdx = source.lastIndexOf("end = 1");
  const captures = query("highlights").captures(root);

  const trailingOps = captures
    .filter(
      (c) =>
        c.name === "function.operator" &&
        c.node.startIndex >= whereIdx &&
        c.node.text,
    )
    .map((c) => c.node.text);
  assert.deepStrictEqual(trailingOps, ["where"], source);

  const trailingStrings = captures
    .filter(
      (c) =>
        c.name === "string" &&
        c.node.startIndex >= whereIdx &&
        c.node.endIndex <= endIdx,
    )
    .map((c) => c.node.text);
  assert.deepStrictEqual(trailingStrings, ['"OK"'], source);

  const trailingNumbers = captures
    .filter((c) => c.name === "number" && c.node.startIndex >= endIdx)
    .map((c) => c.node.text);
  assert.deepStrictEqual(trailingNumbers, ["1"], source);

  let endNode = root.descendantForIndex(endIdx, endIdx + "end = 1".length);
  while (endNode && endNode.startIndex >= endIdx) {
    assert.strictEqual(endNode.hasError, false, source);
    endNode = endNode.parent;
  }

  if (noOperators.length > 0) {
    const allOps = captures
      .filter((c) => c.name === "function.operator" && c.node.text)
      .map((c) => c.node.text);
    for (const bogus of noOperators) {
      assert.strictEqual(
        allOps.includes(bogus),
        false,
        `unexpected operator ${bogus} in:\n${source}`,
      );
    }
  }

  if (noComments) {
    const comments = captures
      .filter((c) => c.name === "comment")
      .map((c) => c.node.text);
    assert.deepStrictEqual(comments, [], source);
  }
};

test("error recovery keeps string quotes balanced across following lines", () => {
  const assistantSnippet = [
    "let $activity_id = match src.action? {",
    '  "accept" | "close" => 6,  // Traffic',
    '  "deny" | "block" => 5,',
    "  _ => 0,",
    "}",
  ].join("\n");
  assertRecoversAfter(assistantSnippet, { noOperators: ["close", "block"] });
  assert.deepStrictEqual(
    captured(
      "highlights",
      "string",
      `${assistantSnippet}\nwhere x == "OK"\nend = 1\n`,
    ),
    ['"accept"', '"close"', '"deny"', '"block"', '"OK"'],
  );
  assert.deepStrictEqual(
    captured(
      "highlights",
      "comment",
      `${assistantSnippet}\nwhere x == "OK"\nend = 1\n`,
    ),
    ["// Traffic"],
  );

  for (const prefix of [
    'x = y? { "a" | "b" }\nz = "c"\nw = 1',
    'x = y? { "a" | "b" }\nlet $r = r#"foo "bar"\nbaz"#\nlet $b = b#"qux""#',
    'let $id = match src.action? {\n  b"accept" | b"close" => 6,\n}',
    '  "accept" | "close" => {\n    x = 2\n  }\n}\nlet $msg = "multi\nline"',
    '  foo: "bar",\n  baz: 2,\n}\nlet $msg = "multi\nline"',
  ]) {
    assertRecoversAfter(prefix);
  }
});

test("error recovery closes open format strings after broken replacements", () => {
  for (const prefix of [
    'msg = f"{.}"',
    'msg = f"a {.} b"',
    'msg = f"{ match a? { "x" | "y" => 1 } }"',
    'msg = f"{match a?{"x"|"y"=>1}}"',
    'msg = f"{ f"{.}" }"',
    'msg = f"{ . } {x}"',
    'msg = f"a {.} \"b\""',
    'match a {\n  "x" => {\n    msg = f"{.}"\n  }\n}',
    'match a {\n  "x" => {\n    msg = f"{ {a: .} }"\n  }\n}',
  ]) {
    assertRecoversAfter(prefix);
  }
});

test("deep format and record nesting stay within bounds", () => {
  // Recovery inside broken replacements tracks up to 128 nested format strings.
  for (const depth of [64, 65, 128]) {
    const prefix = `msg = ${'f"{'.repeat(depth)}.${'}"'.repeat(depth)}`;
    assertRecoversAfter(prefix);
  }
  // Valid format nesting past the tracked bound still parses cleanly.
  const valid200 = `msg = ${'f"{'.repeat(200)}{x: 1}${'}"'.repeat(200)}\n`;
  assert.strictEqual(parser.parse(valid200).rootNode.hasError, false);
  // Valid replacements with 65,535 nested records never saturate brace counts.
  const deepRecords = `msg = f"{ ${"{x:".repeat(65535)}1${"}".repeat(65535)} }"\n`;
  assert.strictEqual(parser.parse(deepRecords).rootNode.hasError, false);
});

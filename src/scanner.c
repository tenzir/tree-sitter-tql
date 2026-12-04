// Recognizes format string delimiters, braces, and format-string recovery
// tokens.
//
// Opening `f"` and closing `"` live here along with `{`/`}` tracking inside
// open format strings so error recovery distinguishes a format string's own
// closing quote (at brace depth 0) from quotes inside replacements or outside
// format strings. Outside format strings, plain, byte, and raw strings win in
// STATE(0), and complete `f"…"` literals are consumed whole during recovery
// (and at statement start) so inner quotes never split them.
//
// Right after `f"`, this scanner also looks ahead and, if the input ends before
// the closing quote, returns the rest of the input as one `format_text` token
// so editors see a format string while it is being typed.
//
// Two separate nesting limits apply during recovery, while deeper valid
// nesting always parses normally:
// - Open format-string brace tracking supports up to MAX_FORMAT_DEPTH (128)
//   nested frames (5 + 4 * 128 = 517 bytes serialized, well below
//   tree-sitter's 1024-byte limit); recovery inside a broken replacement past
//   128 frames is best effort.
// - Whole-literal `f"…"` lookahead (for unterminated format strings, recovery
//   tokens, and statement-start recognition) recurses up to MAX_NESTING (64)
//   inner levels—65 nested format strings total—before returning UNKNOWN and
//   falling back to the grammar.

#include "tree_sitter/alloc.h"
#include "tree_sitter/parser.h"

#include <stdbool.h>
#include <stdint.h>

enum TokenType {
  UNTERMINATED_FORMAT_TEXT,
  FORMAT_OPEN,
  FORMAT_CLOSE,
  LBRACE,
  RBRACE,
  FORMAT_LBRACE,
  FORMAT_RBRACE,
  RECOVERY_FORMAT_TEXT,
  RECOVERY_FORMAT_STRING,
  STATEMENT_FORMAT_STRING,
  // Unsatisfiable token guarding recovery-only grammar prefixes.
  NEVER,
  // Never valid in the grammar, so it is only valid during error recovery.
  ERROR_SENTINEL,
};

// The outcome of skipping a literal.
typedef enum {
  CLOSED,
  UNCLOSED,
  // Nested too deeply to tell, which leaves the literal to the grammar.
  UNKNOWN,
} Outcome;

// Bounds recursion in `skip_format_text_from` for unterminated and whole-`f"…"`
// recovery lookahead (outer level 0 plus 64 inner levels = 65 nested formats).
#define MAX_NESTING 64

// Bounds tracked open format-string frames (5 + 4 * 128 = 517 <= 1024 bytes).
#define MAX_FORMAT_DEPTH 128

// The number of hashes the grammar allows for raw and byte strings.
#define MAX_HASHES 8

// Tracks open format strings and, for each one, the brace depth inside its
// current replacement (0 when directly inside format text).
typedef struct {
  uint8_t depth;
  uint32_t overflow;
  uint32_t braces[MAX_FORMAT_DEPTH];
} Scanner;

static inline void advance(TSLexer *lexer) { lexer->advance(lexer, false); }

static inline bool is_word(int32_t c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
         (c >= '0' && c <= '9') || c == '_' || c == '$';
}

// Skips horizontal whitespace and backslash line continuations, matching the
// non-comment extras in grammar.js.
static bool skip_extras(TSLexer *lexer) {
  while (!lexer->eof(lexer)) {
    if (lexer->lookahead == ' ' || lexer->lookahead == '\t' ||
        lexer->lookahead == '\r') {
      lexer->advance(lexer, true);
    } else if (lexer->lookahead == '\\') {
      lexer->advance(lexer, true);
      while (!lexer->eof(lexer) &&
             (lexer->lookahead == ' ' || lexer->lookahead == '\t')) {
        lexer->advance(lexer, true);
      }
      if (lexer->eof(lexer) || lexer->lookahead != '\n') {
        return false;
      }
      lexer->advance(lexer, true);
    } else {
      return true;
    }
  }
  return false;
}

// Skips a plain or byte string from its opening quote, where a backslash
// escapes any character.
static Outcome skip_quoted(TSLexer *lexer) {
  advance(lexer);
  while (!lexer->eof(lexer)) {
    int32_t c = lexer->lookahead;
    advance(lexer);
    if (c == '"') {
      return CLOSED;
    }
    if (c == '\\') {
      if (lexer->eof(lexer)) {
        break;
      }
      advance(lexer);
    }
  }
  return UNCLOSED;
}

// Skips a raw string or a byte string with hashes from its opening quote. It
// closes at the first quote followed by as many hashes as it opened with. With
// `escapes`, as in a byte string, a backslash escapes any character.
static Outcome skip_hashed(TSLexer *lexer, unsigned hashes, bool escapes) {
  advance(lexer);
  while (!lexer->eof(lexer)) {
    if (escapes && lexer->lookahead == '\\') {
      advance(lexer);
      if (!lexer->eof(lexer)) {
        advance(lexer);
      }
      continue;
    }
    if (lexer->lookahead != '"') {
      advance(lexer);
      continue;
    }
    advance(lexer);
    unsigned count = 0;
    while (count < hashes && lexer->lookahead == '#') {
      advance(lexer);
      count++;
    }
    if (count == hashes) {
      return CLOSED;
    }
  }
  return UNCLOSED;
}

// Skips a comment after its opening slash, from the slash or star that
// follows it.
static Outcome skip_comment(TSLexer *lexer) {
  bool line = lexer->lookahead == '/';
  advance(lexer);
  if (line) {
    while (!lexer->eof(lexer) && lexer->lookahead != '\n') {
      advance(lexer);
    }
    return lexer->eof(lexer) ? UNCLOSED : CLOSED;
  }
  bool star = false;
  while (!lexer->eof(lexer)) {
    int32_t c = lexer->lookahead;
    advance(lexer);
    if (star && c == '/') {
      return CLOSED;
    }
    star = c == '*';
  }
  return UNCLOSED;
}

static Outcome skip_format_text_from(TSLexer *lexer, unsigned nesting,
                                     unsigned braces);

// Skips a word and, if it prefixes a string with hashes or a format string,
// the string after it. Returns CLOSED for a word that prefixes neither.
static Outcome skip_word(TSLexer *lexer, unsigned nesting) {
  // Only the words `r`, `b`, `br`, and `f` change how a string is read.
  char word[3] = {0};
  unsigned length = 0;
  while (is_word(lexer->lookahead)) {
    if (length < sizeof word) {
      word[length] = (char)lexer->lookahead;
    }
    length++;
    advance(lexer);
  }
  bool raw = (length == 1 && word[0] == 'r') ||
             (length == 2 && word[0] == 'b' && word[1] == 'r');
  bool blob = length == 1 && word[0] == 'b';
  // A byte string without hashes is a plain string, which the caller skips.
  if (raw || (blob && lexer->lookahead == '#')) {
    unsigned hashes = 0;
    while (lexer->lookahead == '#') {
      advance(lexer);
      hashes++;
    }
    if (lexer->lookahead == '"' && hashes <= MAX_HASHES) {
      return skip_hashed(lexer, hashes, blob);
    }
    return CLOSED;
  }
  if (length == 1 && word[0] == 'f' && lexer->lookahead == '"') {
    advance(lexer);
    return skip_format_text_from(lexer, nesting + 1, 0);
  }
  // Any other quote, like that of a byte string without hashes, starts a
  // plain string.
  return CLOSED;
}

// Skips a format string from the given brace depth (0 outside a replacement),
// including the expressions in its replacements.
static Outcome skip_format_text_from(TSLexer *lexer, unsigned nesting,
                                     unsigned braces) {
  if (nesting > MAX_NESTING) {
    return UNKNOWN;
  }
  while (!lexer->eof(lexer)) {
    int32_t c = lexer->lookahead;
    if (braces == 0) {
      advance(lexer);
      if (c == '"') {
        return CLOSED;
      }
      if (c == '\\') {
        if (lexer->eof(lexer)) {
          break;
        }
        advance(lexer);
      } else if (c == '{') {
        // `{{` stands for a brace, `{` starts a replacement.
        if (lexer->lookahead == '{') {
          advance(lexer);
        } else {
          braces = 1;
        }
      }
      continue;
    }
    Outcome outcome = CLOSED;
    if (c == '"') {
      outcome = skip_quoted(lexer);
    } else if (is_word(c)) {
      outcome = skip_word(lexer, nesting);
    } else {
      advance(lexer);
      if (c == '{') {
        braces++;
      } else if (c == '}') {
        braces--;
      } else if (c == '/' &&
                 (lexer->lookahead == '/' || lexer->lookahead == '*')) {
        outcome = skip_comment(lexer);
      }
    }
    if (outcome != CLOSED) {
      return outcome;
    }
  }
  return UNCLOSED;
}

// Consumes a complete `f"…"` literal using the nesting-aware format scanner.
static bool scan_complete_format_string(TSLexer *lexer) {
  if (lexer->lookahead != 'f') {
    return false;
  }
  advance(lexer);
  if (lexer->eof(lexer) || lexer->lookahead != '"') {
    return false;
  }
  advance(lexer);
  return skip_format_text_from(lexer, 0, 0) == CLOSED;
}

static inline bool in_format_text(const Scanner *s) {
  return s->depth > 0 && s->overflow == 0 && s->braces[s->depth - 1] == 0;
}

static inline bool in_format_replacement(const Scanner *s) {
  return s->depth > 0 && s->overflow == 0 && s->braces[s->depth - 1] > 0;
}

static inline void push_format(Scanner *s) {
  if (s->depth < MAX_FORMAT_DEPTH) {
    s->braces[s->depth++] = 0;
  } else if (s->overflow < UINT32_MAX) {
    s->overflow++;
  }
}

static inline void pop_format(Scanner *s) {
  if (s->overflow > 0) {
    s->overflow--;
  } else if (s->depth > 0) {
    s->depth--;
  }
}

void *tree_sitter_tql_external_scanner_create(void) {
  return ts_calloc(1, sizeof(Scanner));
}

void tree_sitter_tql_external_scanner_destroy(void *payload) {
  ts_free(payload);
}

static inline void write_u32(char *buffer, unsigned *offset, uint32_t value) {
  buffer[(*offset)++] = (char)(value & 0xffu);
  buffer[(*offset)++] = (char)((value >> 8) & 0xffu);
  buffer[(*offset)++] = (char)((value >> 16) & 0xffu);
  buffer[(*offset)++] = (char)((value >> 24) & 0xffu);
}

static inline uint32_t read_u32(const char *buffer, unsigned offset) {
  return (uint32_t)(uint8_t)buffer[offset] |
         ((uint32_t)(uint8_t)buffer[offset + 1] << 8) |
         ((uint32_t)(uint8_t)buffer[offset + 2] << 16) |
         ((uint32_t)(uint8_t)buffer[offset + 3] << 24);
}

unsigned tree_sitter_tql_external_scanner_serialize(void *payload,
                                                    char *buffer) {
  const Scanner *s = (const Scanner *)payload;
  if (s->depth == 0 && s->overflow == 0) {
    return 0;
  }
  unsigned size = 0;
  buffer[size++] = (char)s->depth;
  write_u32(buffer, &size, s->overflow);
  for (uint8_t i = 0; i < s->depth; i++) {
    write_u32(buffer, &size, s->braces[i]);
  }
  return size;
}

void tree_sitter_tql_external_scanner_deserialize(void *payload,
                                                  const char *buffer,
                                                  unsigned length) {
  Scanner *s = (Scanner *)payload;
  s->depth = 0;
  s->overflow = 0;
  if (length < 5) {
    return;
  }
  uint8_t depth = (uint8_t)buffer[0];
  if (depth > MAX_FORMAT_DEPTH || length < 5u + 4u * depth) {
    return;
  }
  s->depth = depth;
  s->overflow = read_u32(buffer, 1);
  for (uint8_t i = 0; i < depth; i++) {
    s->braces[i] = read_u32(buffer, 5u + 4u * i);
  }
}

bool tree_sitter_tql_external_scanner_scan(void *payload, TSLexer *lexer,
                                           const bool *valid_symbols) {
  Scanner *s = (Scanner *)payload;
  bool recovering = valid_symbols[ERROR_SENTINEL];

  // 1. Inside format text (brace depth 0 of an open format string):
  //    no extras are skipped before `"`, `{`, or format text.
  if (in_format_text(s)) {
    // A closing quote closes the format string immediately (also for `f""`).
    if (valid_symbols[FORMAT_CLOSE] && !lexer->eof(lexer) &&
        lexer->lookahead == '"') {
      advance(lexer);
      pop_format(s);
      lexer->result_symbol = FORMAT_CLOSE;
      return true;
    }
    if (!recovering && valid_symbols[UNTERMINATED_FORMAT_TEXT]) {
      if (valid_symbols[FORMAT_LBRACE] && !lexer->eof(lexer) &&
          lexer->lookahead == '{') {
        advance(lexer);
        lexer->mark_end(lexer);
        if (!lexer->eof(lexer) && lexer->lookahead == '{') {
          // `{{` is an escaped brace in format_text, not a replacement opener.
          advance(lexer);
          if (skip_format_text_from(lexer, 0, 0) == UNCLOSED) {
            lexer->mark_end(lexer);
            pop_format(s);
            lexer->result_symbol = UNTERMINATED_FORMAT_TEXT;
            return true;
          }
          return false;
        }
        if (skip_format_text_from(lexer, 0, 1) == UNCLOSED) {
          lexer->mark_end(lexer);
          pop_format(s);
          lexer->result_symbol = UNTERMINATED_FORMAT_TEXT;
          return true;
        }
        s->braces[s->depth - 1] = 1;
        lexer->result_symbol = FORMAT_LBRACE;
        return true;
      }
      if (skip_format_text_from(lexer, 0, 0) == UNCLOSED) {
        pop_format(s);
        lexer->result_symbol = UNTERMINATED_FORMAT_TEXT;
        return true;
      }
      return false;
    }
    if (valid_symbols[FORMAT_LBRACE] && !lexer->eof(lexer) &&
        lexer->lookahead == '{') {
      advance(lexer);
      lexer->mark_end(lexer);
      if (!lexer->eof(lexer) && lexer->lookahead == '{') {
        return false;
      }
      s->braces[s->depth - 1] = 1;
      lexer->result_symbol = FORMAT_LBRACE;
      return true;
    }
    if (recovering && valid_symbols[RECOVERY_FORMAT_TEXT] &&
        !lexer->eof(lexer) && lexer->lookahead != '"') {
      bool consumed = false;
      while (!lexer->eof(lexer) && lexer->lookahead != '"') {
        if (lexer->lookahead == '{') {
          lexer->mark_end(lexer);
          advance(lexer);
          if (!lexer->eof(lexer) && lexer->lookahead == '{') {
            advance(lexer);
            lexer->mark_end(lexer);
            consumed = true;
            continue;
          }
          break;
        }
        if (lexer->lookahead == '\\') {
          advance(lexer);
          if (!lexer->eof(lexer)) {
            advance(lexer);
          }
        } else {
          advance(lexer);
        }
        lexer->mark_end(lexer);
        consumed = true;
      }
      if (consumed) {
        lexer->result_symbol = RECOVERY_FORMAT_TEXT;
        return true;
      }
    }
    return false;
  }

  // When nesting exceeds MAX_FORMAT_DEPTH, keep format delimiters working outside
  // recovery without indexing past `braces`.
  if (!recovering && s->overflow > 0) {
    if (valid_symbols[FORMAT_CLOSE] && !lexer->eof(lexer) &&
        lexer->lookahead == '"') {
      advance(lexer);
      pop_format(s);
      lexer->result_symbol = FORMAT_CLOSE;
      return true;
    }
    if (valid_symbols[FORMAT_LBRACE] && !lexer->eof(lexer) &&
        lexer->lookahead == '{') {
      advance(lexer);
      lexer->mark_end(lexer);
      if (!lexer->eof(lexer) && lexer->lookahead == '{') {
        return false;
      }
      lexer->result_symbol = FORMAT_LBRACE;
      return true;
    }
  }

  // 2. Outside format text (top-level or inside a `{…}` replacement):
  //    skip horizontal whitespace and backslash continuations.
  if (!skip_extras(lexer)) {
    return false;
  }

  if (valid_symbols[LBRACE] && lexer->lookahead == '{') {
    advance(lexer);
    if (in_format_replacement(s) && s->braces[s->depth - 1] < UINT32_MAX) {
      s->braces[s->depth - 1]++;
    }
    lexer->result_symbol = LBRACE;
    return true;
  }

  if (lexer->lookahead == '}') {
    if (!recovering) {
      // Outside recovery, FORMAT_RBRACE and RBRACE are never both valid;
      // honor whichever the grammar expects even if the counter saturated.
      if (valid_symbols[FORMAT_RBRACE]) {
        advance(lexer);
        if (in_format_replacement(s)) {
          s->braces[s->depth - 1] = 0;
        }
        lexer->result_symbol = FORMAT_RBRACE;
        return true;
      }
      if (valid_symbols[RBRACE]) {
        advance(lexer);
        if (in_format_replacement(s) && s->braces[s->depth - 1] > 1) {
          s->braces[s->depth - 1]--;
        }
        lexer->result_symbol = RBRACE;
        return true;
      }
    } else {
      if (in_format_replacement(s) && s->braces[s->depth - 1] == 1) {
        if (valid_symbols[FORMAT_RBRACE]) {
          advance(lexer);
          s->braces[s->depth - 1] = 0;
          lexer->result_symbol = FORMAT_RBRACE;
          return true;
        }
      } else if (valid_symbols[RBRACE]) {
        advance(lexer);
        if (in_format_replacement(s)) {
          s->braces[s->depth - 1]--;
        }
        lexer->result_symbol = RBRACE;
        return true;
      }
    }
  }

  if (!recovering && valid_symbols[FORMAT_OPEN] && lexer->lookahead == 'f') {
    advance(lexer);
    if (lexer->eof(lexer) || lexer->lookahead != '"') {
      return false;
    }
    advance(lexer);
    push_format(s);
    lexer->result_symbol = FORMAT_OPEN;
    return true;
  }

  if (recovering && valid_symbols[RECOVERY_FORMAT_STRING]) {
    if (scan_complete_format_string(lexer)) {
      lexer->result_symbol = RECOVERY_FORMAT_STRING;
      return true;
    }
  }

  if (!recovering && valid_symbols[STATEMENT_FORMAT_STRING]) {
    if (scan_complete_format_string(lexer)) {
      lexer->result_symbol = STATEMENT_FORMAT_STRING;
      return true;
    }
  }

  return false;
}

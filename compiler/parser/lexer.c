#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <stdbool.h>
#include <limits.h>
#include "tokens.h"
#include "lexer.h"
#include "../aether_source_text.h"
#include "../aether_error.h"

#define MAX_IDENTIFIER_LENGTH 256

static const char* source;
static int source_length;
static int current_pos;
static int current_line;
static int current_column;

/* Where the token being scanned STARTED. Tokens used to be stamped with the
 * position reached after consuming them, so every caret in every diagnostic
 * pointed one token past the thing it described: an unused `digest` reported
 * the column of the `=` that follows it. Readers stamp their token with this
 * instead, which also points an unterminated-literal error at the opening
 * quote rather than at the end of the file. */
static int token_start_line = 1;
static int token_start_column = 1;

/* Set while lexer_tokenize_file reads a whole source file. */
static int line_directives = 0;

void lexer_init(const char* src) {
    source = src;
    source_length = strlen(src);
    /* #2999: a byte order mark starting the file is no part of its text;
     * it was lexed as three unknown characters and reported as E0100 with
     * its first byte for a message. Columns count from after it. */
    current_pos = (int)aether_source_bom_length(src);
    current_line = 1;
    current_column = 1;
    token_start_line = 1;
    token_start_column = 1;
}

void lexer_save(LexerState* out) {
    out->source        = source;
    out->source_length = source_length;
    out->current_pos   = current_pos;
    out->current_line  = current_line;
    out->current_column = current_column;
}

void lexer_restore(const LexerState* in) {
    source        = in->source;
    source_length = in->source_length;
    current_pos   = in->current_pos;
    current_line  = in->current_line;
    current_column = in->current_column;
}

char peek(void) {
    if (current_pos >= source_length) return '\0';
    return source[current_pos];
}

char advance(void) {
    if (current_pos >= source_length) return '\0';
    char c = source[current_pos++];
    if (c == '\n') {
        current_line++;
        current_column = 1;
    } else if (((unsigned char)c & 0xC0) != 0x80) {
        /* Advance the column once per CHARACTER, not per byte. A UTF-8
         * continuation byte (0b10xxxxxx) is the 2nd+ byte of a multibyte
         * codepoint and must not bump the column, or the source-snippet
         * caret drifts right of any token following a multibyte char on
         * the same line (issue #645). Leading bytes (ASCII or the first
         * byte of a sequence) still count. */
        current_column++;
    }
    return c;
}

void skip_whitespace(void) {
    while (current_pos < source_length) {
        char c = peek();
        if (c == ' ' || c == '\t' || c == '\r') {
            advance();
        } else if (c == '\n') {
            advance();
        } else {
            break;
        }
    }
}

int skip_comment(void) {
    if (peek() == '/' && current_pos + 1 < source_length && source[current_pos + 1] == '/') {
        // Single line comment
        while (current_pos < source_length && peek() != '\n') {
            advance();
        }
        return 1;
    } else if (peek() == '/' && current_pos + 1 < source_length && source[current_pos + 1] == '*') {
        // Multi-line comment
        advance(); // skip /
        advance(); // skip *
        int found_end = 0;
        while (current_pos < source_length) {
            if (peek() == '*' && current_pos + 1 < source_length && source[current_pos + 1] == '/') {
                advance(); // skip *
                advance(); // skip /
                found_end = 1;
                break;
            }
            advance();
        }
        if (!found_end) {
            fprintf(stderr, "Error: unterminated multi-line comment at line %d\n", current_line);
        }
        return 1;
    }
    return 0;
}

/* The messages for a malformed `\u` escape, each with its help line in
 * lexer_error_help. */
static const char* UNICODE_SHAPE_MESSAGE = "malformed `\\u` escape";
static const char* UNICODE_RANGE_MESSAGE = "`\\u` escape out of range: the largest code point is U+10FFFF";
static const char* UNICODE_SURROGATE_MESSAGE = "`\\u` escape names a surrogate (U+D800 to U+DFFF), which is not a character";

static int hex_value(char h) {
    return h >= 'a' ? h - 'a' + 10 : h >= 'A' ? h - 'A' + 10 : h - '0';
}

/* The `\u` escape at `p` (p[0] is the backslash, p[1] the `u`): `\uXXXX`,
 * exactly four hex digits, or `\u{X}` to `\u{XXXXXX}`, one to six. Sets
 * *cp to the code point and returns the source bytes the escape spans, or
 * returns 0 and sets *why to the error's message: a wrong shape, a value
 * past U+10FFFF, or a surrogate (U+D800 to U+DFFF), which has no UTF-8
 * form of its own. Each is a compile error rather than a guess at what
 * was meant. */
int lexer_unicode_escape(const char* p, unsigned* cp, const char** why) {
    unsigned val = 0;
    int span;
    if (p[2] == '{') {
        int digits = 0;
        while (isxdigit((unsigned char)p[3 + digits])) {
            if (digits == 6) { *why = UNICODE_SHAPE_MESSAGE; return 0; }
            val = val * 16 + (unsigned)hex_value(p[3 + digits]);
            digits++;
        }
        if (digits == 0 || p[3 + digits] != '}') { *why = UNICODE_SHAPE_MESSAGE; return 0; }
        span = 4 + digits;
    } else {
        for (int d = 0; d < 4; d++) {
            if (!isxdigit((unsigned char)p[2 + d])) { *why = UNICODE_SHAPE_MESSAGE; return 0; }
            val = val * 16 + (unsigned)hex_value(p[2 + d]);
        }
        span = 6;
    }
    if (val > 0x10FFFF) { *why = UNICODE_RANGE_MESSAGE; return 0; }
    if (val >= 0xD800 && val <= 0xDFFF) { *why = UNICODE_SURROGATE_MESSAGE; return 0; }
    *cp = val;
    return span;
}

/* Decode the escape at `p` (p[0] is the backslash) into out[0..*len) and
 * return how many source bytes it spans: \n \t \r \\ \" , \xN or \xNN (a
 * lone `\x` is `x`), \N to \NNN octal, \uXXXX and \u{X...} as the code
 * point's UTF-8 (one to four bytes), and any other `\c` is `c`. `out` has
 * room for four bytes, and an escape never decodes to more bytes than it
 * is spelled with, so a literal can be decoded in place. The one decoder
 * for plain literals (read_string) and the text of interpolated ones
 * (parse_interp_string_expr), so a string means the same with or without
 * a `${}` in it (#2512). read_string has already refused a malformed `\u`;
 * one reaching here is the letter `u`, as it was before `\u` existed. */
int lexer_decode_escape(const char* p, char* out, int* len) {
    char c = p[1];
    *len = 1;
    if (c == '\0') { *out = '\\'; return 1; }
    switch (c) {
        case 'n': *out = '\n'; return 2;
        case 't': *out = '\t'; return 2;
        case 'r': *out = '\r'; return 2;
        case 'x': {
            int val = 0, digits = 0;
            while (digits < 2 && isxdigit((unsigned char)p[2 + digits])) {
                val = val * 16 + hex_value(p[2 + digits]);
                digits++;
            }
            *out = digits ? (char)val : 'x';
            return 2 + digits;
        }
        case 'u': {
            unsigned cp;
            const char* why;
            int span = lexer_unicode_escape(p, &cp, &why);
            if (span == 0) { *out = 'u'; return 2; }
            if (cp < 0x80) {
                out[0] = (char)cp;
            } else if (cp < 0x800) {
                out[0] = (char)(0xC0 | (cp >> 6));
                out[1] = (char)(0x80 | (cp & 0x3F));
                *len = 2;
            } else if (cp < 0x10000) {
                out[0] = (char)(0xE0 | (cp >> 12));
                out[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
                out[2] = (char)(0x80 | (cp & 0x3F));
                *len = 3;
            } else {
                out[0] = (char)(0xF0 | (cp >> 18));
                out[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
                out[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
                out[3] = (char)(0x80 | (cp & 0x3F));
                *len = 4;
            }
            return span;
        }
        case '0': case '1': case '2': case '3':
        case '4': case '5': case '6': case '7': {
            int val = c - '0', digits = 1;
            while (digits < 3 && p[1 + digits] >= '0' && p[1 + digits] <= '7') {
                val = val * 8 + (p[1 + digits] - '0');
                digits++;
            }
            *out = (char)(val & 0xFF);
            return 1 + digits;
        }
        default: *out = c; return 2;   /* \\, \" and any other \c */
    }
}

Token* read_string(void) {
    advance(); // skip opening quote
    int capacity = MAX_IDENTIFIER_LENGTH;
    char* buffer = malloc(capacity);
    int i = 0;
    bool has_interp = false;
    // Depth of ${...} nesting we're currently inside. While > 0, an
    // unescaped '"' opens a NESTED string literal (e.g. ${id("hi")})
    // rather than ending the outer string, and a '}' closes one level
    // of interpolation instead of being ordinary literal text.
    int interp_depth = 0;

    while (current_pos < source_length && (interp_depth > 0 || peek() != '"')) {
        if (i >= capacity - 3) {
            capacity *= 2;
            char* new_buf = realloc(buffer, capacity);
            if (!new_buf) { free(buffer); return create_token(TOKEN_ERROR, "out of memory", token_start_line, token_start_column); }
            buffer = new_buf;
        }
        if (peek() == '$' && current_pos + 1 < source_length && source[current_pos + 1] == '{') {
            has_interp = true;
            interp_depth++;
            // Store raw ${...} content without escape processing
            buffer[i++] = advance(); // $
            buffer[i++] = advance(); // {
        } else if (interp_depth > 0 &&
                   (peek() == '"' ||
                    (peek() == '\\' && current_pos + 1 < source_length && source[current_pos + 1] == '"'))) {
            // Nested string literal inside ${...}: copy it through verbatim
            // (including its own escapes) so the parser's re-lex of the
            // interpolation expression sees real Aether source, not text
            // that was only valid in the OUTER string's escaping convention.
            // A leading '\"' is accepted the same as '"' (the natural
            // spelling a developer reaches for since the outer string's own
            // quotes must be escaped) and normalized down to a plain '"' —
            // it's not needed here since a bare '"' no longer terminates
            // the outer string, but rejecting it outright would resurrect
            // the silent-empty trap for whichever spelling isn't the one
            // this branch expects.
            if (peek() == '\\') advance(); // drop the escaping backslash
            buffer[i++] = advance(); // opening "
            bool closed = false;
            while (current_pos < source_length) {
                if (i >= capacity - 3) { capacity *= 2; char* nb = realloc(buffer, capacity); if (!nb) { free(buffer); return create_token(TOKEN_ERROR, "out of memory", token_start_line, token_start_column); } buffer = nb; }
                if (peek() == '"') {
                    buffer[i++] = advance(); // closing "
                    closed = true;
                    break;
                }
                if (peek() == '\\' && current_pos + 1 < source_length && source[current_pos + 1] == '"') {
                    advance(); // drop the escaping backslash
                    buffer[i++] = advance(); // closing " (normalized, unescaped)
                    closed = true;
                    break;
                }
                if (peek() == '\\' && current_pos + 1 < source_length) {
                    buffer[i++] = advance(); // backslash
                    buffer[i++] = advance(); // escaped char
                } else {
                    buffer[i++] = advance();
                }
            }
            if (!closed) {
                free(buffer);
                return create_token(TOKEN_ERROR, "unterminated string literal", token_start_line, token_start_column);
            }
        } else if (interp_depth > 0 && peek() == '{') {
            interp_depth++;
            buffer[i++] = advance();
        } else if (interp_depth > 0 && peek() == '}') {
            interp_depth--;
            buffer[i++] = advance();
        } else if (peek() == '\\') {
            /* Escapes are kept as written and decoded once the whole string
             * is read: whether it is interpolated is only known at its first
             * `${`, and text before that used to be decoded here and then,
             * once `${` turned up, decoded again by the parser, so an escaped
             * backslash in it was lost ("a\\0b ${n}" held a NUL) (#2512). A
             * plain literal is decoded below; an interpolated one by
             * parse_interp_string_expr, segment by segment. */
            /* A `\u` is checked here, where its line and column are known;
             * past the lexer it can only be decoded. Inside a `${...}` it is
             * not text (a nested string literal is re-lexed, and checked,
             * on its own). */
            if (interp_depth == 0 && current_pos + 1 < source_length &&
                source[current_pos + 1] == 'u') {
                unsigned cp;
                const char* why = NULL;
                int span = lexer_unicode_escape(source + current_pos, &cp, &why);
                if (span == 0) {
                    int line = current_line, col = current_column;
                    free(buffer);
                    return create_token(TOKEN_ERROR, why, line, col);
                }
                for (int d = 0; d < span; d++) {
                    if (i >= capacity - 3) { capacity *= 2; char* nb = realloc(buffer, capacity); if (!nb) { free(buffer); return create_token(TOKEN_ERROR, "out of memory", token_start_line, token_start_column); } buffer = nb; }
                    buffer[i++] = advance();
                }
                continue;
            }
            buffer[i++] = advance(); // backslash
            if (current_pos < source_length) {
                char esc = peek();
                buffer[i++] = advance(); // escaped char (e.g. 'x', '0', 'n')
                if (esc == 'x') {
                    // Copy up to 2 hex digits so parser sees \xNN together
                    int d = 0;
                    while (d < 2 && current_pos < source_length &&
                           isxdigit((unsigned char)peek())) {
                        if (i >= capacity - 3) { capacity *= 2; char* nb = realloc(buffer, capacity); if (!nb) { free(buffer); return create_token(TOKEN_ERROR, "out of memory", token_start_line, token_start_column); } buffer = nb; }
                        buffer[i++] = advance();
                        d++;
                    }
                } else if (esc >= '0' && esc <= '7') {
                    // Copy up to 2 more octal digits so parser sees \NNN together
                    int d = 0;
                    while (d < 2 && current_pos < source_length &&
                           peek() >= '0' && peek() <= '7') {
                        if (i >= capacity - 3) { capacity *= 2; char* nb = realloc(buffer, capacity); if (!nb) { free(buffer); return create_token(TOKEN_ERROR, "out of memory", token_start_line, token_start_column); } buffer = nb; }
                        buffer[i++] = advance();
                        d++;
                    }
                }
            }
        } else {
            buffer[i++] = advance();
        }
    }

    if (current_pos < source_length && peek() == '"') {
        advance(); // skip closing quote
    } else {
        // Unterminated string
        free(buffer);
        return create_token(TOKEN_ERROR, "unterminated string literal", token_start_line, token_start_column);
    }

    buffer[i] = '\0';
    Token* token;
    if (!has_interp) {
        /* A plain literal: decode its escapes in place (a decoded escape is
         * never longer than its spelling). A decoded `\0` or `\x00` is a
         * byte of the literal, so the token takes the decoded length rather
         * than reading the bytes as a C string (#2520). */
        int o = 0;
        for (int k = 0; k < i; ) {
            if (buffer[k] == '\\') {
                char ch[4];
                int n;
                k += lexer_decode_escape(buffer + k, ch, &n);
                for (int b = 0; b < n; b++) buffer[o++] = ch[b];
            } else {
                buffer[o++] = buffer[k++];
            }
        }
        buffer[o] = '\0';
        token = create_token_bytes(TOKEN_STRING_LITERAL, buffer, o, token_start_line, token_start_column);
    } else {
        token = create_token(TOKEN_INTERP_STRING, buffer, token_start_line, token_start_column);
    }
    free(buffer);
    return token;
}

/* Digit separators (#3155). An underscore in a number literal goes between
 * two digits of one run: `1_000_000`, `3.141_592`, `1e1_0`, `0xFF_FF`,
 * `0o7_55`, `0b1010_0101`, `30_000ms`. The same rule holds in every base,
 * and in the integer digits, the fraction, the exponent and a duration's
 * digits alike. Anywhere else (at the end, two in a row, beside the `.`
 * or the exponent's `e`, straight after `0x`) it is a compile error naming
 * the `_`. Decimal literals took no separator at all before: `1_000` was the
 * number 1 and then the name `_000`, which the type checker reported as an
 * undefined variable. The other bases skipped every `_`, wherever it stood.
 *
 * A misplaced `_` is consumed with the literal, so the error points at it
 * and nothing after the number is misread; the first one is reported. */
static const char* SEPARATOR_MESSAGE = "misplaced `_` in a number";
static int separator_line;
static int separator_column;

static int is_dec_digit(int c) { return c >= '0' && c <= '9'; }
static int is_hex_digit(int c) { return isxdigit(c) != 0; }
static int is_oct_digit(int c) { return c >= '0' && c <= '7'; }
static int is_bin_digit(int c) { return c == '0' || c == '1'; }

/* The `_` at the current position: valid when the character before it in
 * the literal and the one after it in the source are digits of `digit`. */
static void take_separator(const char* buffer, int i, int (*digit)(int)) {
    int before = i > 0 && digit((unsigned char)buffer[i - 1]);
    int after = current_pos + 1 < source_length && digit((unsigned char)source[current_pos + 1]);
    if (!(before && after) && separator_line == 0) {
        separator_line = current_line;
        separator_column = current_column;
    }
    advance();
}

const char* lexer_error_help(const char* message) {
    if (message && strcmp(message, SEPARATOR_MESSAGE) == 0) {
        return "an underscore goes between two digits, as in 1_000_000 or 0xFF_FF";
    }
    if (message && strcmp(message, UNICODE_SHAPE_MESSAGE) == 0) {
        return "write \\uXXXX with exactly four hex digits, or \\u{X} to \\u{XXXXXX}, as in \\u00e9 or \\u{1F600}";
    }
    if (message && strcmp(message, UNICODE_SURROGATE_MESSAGE) == 0) {
        return "write the character itself as one escape, as in \\u{1F600} rather than \\uD83D\\uDE00";
    }
    if (message && strcmp(message, UNICODE_RANGE_MESSAGE) == 0) {
        return "a code point is at most \\u{10FFFF}";
    }
    return NULL;
}

/* Append the next source character to the literal's buffer, growing it. */
static int append_char(char** buffer, int* capacity, int i) {
    if (i >= *capacity - 1) {
        *capacity *= 2;
        char* grown = realloc(*buffer, *capacity);
        if (!grown) return -1;
        *buffer = grown;
    }
    (*buffer)[i] = advance();
    return i + 1;
}

/* The finished literal: its token, or the error for a misplaced `_`. */
static Token* number_token(char* buffer, int i) {
    buffer[i] = '\0';
    Token* token;
    if (separator_line != 0) {
        token = create_token(TOKEN_ERROR, SEPARATOR_MESSAGE, separator_line, separator_column);
    } else {
        token = create_token(TOKEN_NUMBER, buffer, token_start_line, token_start_column);
    }
    free(buffer);
    return token;
}

/* #3905: is the `.` at `pos`, after a number's digits, its decimal point?
 * Not before a second `.` (the range `0..n`), and not before a letter that
 * no number goes on with: `5.helper()` is the method call `helper(5)`, as
 * `(5).helper()` is, and not the float `5.` followed by a name, which a
 * statement read as a call with no argument and an interpolation dropped.
 * A letter that goes on with the number keeps the dot its point: an
 * exponent (`1.e5`) and a duration unit (`5.s`, `2.ms`), each in the shape
 * read_number reads after the digits. */
static int dot_is_decimal_point(int pos) {
    if (pos + 1 >= source_length) return 1;
    char c = source[pos + 1];
    if (c == '.') return 0;
    if (!isalpha((unsigned char)c)) return 1;
    if (c == 'e' || c == 'E') {
        int k = pos + 2;
        if (k < source_length && (source[k] == '+' || source[k] == '-')) k++;
        while (k < source_length && source[k] == '_') k++;
        if (k < source_length && isdigit((unsigned char)source[k])) return 1;
    }
    int unit = 0;
    if (pos + 2 < source_length && source[pos + 2] == 's' &&
        (c == 'n' || c == 'u' || c == 'm'))
        unit = 2;
    else if (c == 's' || c == 'm' || c == 'h' || c == 'd')
        unit = 1;
    if (!unit) return 0;
    char after = pos + 1 + unit < source_length ? source[pos + 1 + unit] : 0;
    return !(isalpha((unsigned char)after) || after == '_');
}

Token* read_number(void) {
    int capacity = MAX_IDENTIFIER_LENGTH;
    char* buffer = malloc(capacity);
    int i = 0;
    separator_line = 0;
    separator_column = 0;

    // Check for hex (0x), octal (0o), binary (0b) prefixes
    if (peek() == '0' && current_pos + 1 < source_length) {
        char next = source[current_pos + 1];
        int (*digit)(int) = NULL;
        if (next == 'x' || next == 'X') {
            digit = is_hex_digit;        // 0x[0-9a-fA-F]+
        } else if (next == 'o' || next == 'O') {
            digit = is_oct_digit;        // 0o[0-7]+
        } else if (next == 'b' || next == 'B') {
            digit = is_bin_digit;        // 0b[01]+
        }
        if (digit) {
            buffer[i++] = advance(); // '0'
            buffer[i++] = advance(); // 'x', 'o' or 'b'
            while (current_pos < source_length && (digit((unsigned char)peek()) || peek() == '_')) {
                if (peek() == '_') { take_separator(buffer, i, digit); continue; }
                i = append_char(&buffer, &capacity, i);
                if (i < 0) { free(buffer); return create_token(TOKEN_ERROR, "out of memory", token_start_line, token_start_column); }
            }
            return number_token(buffer, i);
        }
    }

    // Decimal literal, with a decimal point for floats (dot_is_decimal_point)
    while (current_pos < source_length &&
           (isdigit((unsigned char)peek()) || peek() == '_' ||
            (peek() == '.' && dot_is_decimal_point(current_pos)))) {
        if (peek() == '_') { take_separator(buffer, i, is_dec_digit); continue; }
        i = append_char(&buffer, &capacity, i);
        if (i < 0) { free(buffer); return create_token(TOKEN_ERROR, "out of memory", token_start_line, token_start_column); }
    }

    /* Scientific notation: `e` or `E`, an optional sign, then at least one
     * digit. Without this the exponent was left behind as a separate
     * identifier: `1.0e30` lexed as the float `1.0` followed by `e30`. In
     * expression position that surfaced as "undefined variable 'e30'"; in
     * statement position it silently swallowed the FOLLOWING line into the
     * expression, so a program lost a statement and still compiled clean
     * (#1954).
     *
     * The full shape is required before anything is consumed, so a bare `e`
     * or a trailing `1e` is left exactly as it lexed before and the letter
     * stays available to whatever follows. Hex, octal and binary literals
     * return earlier and never reach here, so the `E` in `0x1E` is safe. An
     * `_` where the first digit belongs (`1e_5`) is a misplaced separator,
     * and the exponent is read on so the error names it. */
    int has_exponent = 0;
    if (current_pos < source_length && (peek() == 'e' || peek() == 'E')) {
        int look = current_pos + 1;
        if (look < source_length && (source[look] == '+' || source[look] == '-')) look++;
        int first = look;
        while (first < source_length && source[first] == '_') first++;
        if (first < source_length && isdigit((unsigned char)source[first])) {
            int take = look - current_pos;   /* e[, sign] */
            for (int k = 0; k < take; k++) {
                i = append_char(&buffer, &capacity, i);
                if (i < 0) { free(buffer); return create_token(TOKEN_ERROR, "out of memory", token_start_line, token_start_column); }
            }
            while (current_pos < source_length && (isdigit((unsigned char)peek()) || peek() == '_')) {
                if (peek() == '_') { take_separator(buffer, i, is_dec_digit); continue; }
                i = append_char(&buffer, &capacity, i);
                if (i < 0) { free(buffer); return create_token(TOKEN_ERROR, "out of memory", token_start_line, token_start_column); }
            }
            has_exponent = 1;
        }
    }

    // Duration suffixes: ns, us, ms, s, m, h, d. Compound forms
    // (`2m30s`, `1h15m`) stay a single numeric token so parser
    // precedence remains ordinary literal precedence.
    //
    // Not after an exponent: `1e3` is a float, and `s`/`m`/`h`/`d` after one
    // would read a unit off a number that is not a duration.
    while (!has_exponent && current_pos < source_length) {
        int unit_len = 0;
        if (current_pos + 1 < source_length &&
            ((source[current_pos] == 'n' && source[current_pos + 1] == 's') ||
             (source[current_pos] == 'u' && source[current_pos + 1] == 's') ||
             (source[current_pos] == 'm' && source[current_pos + 1] == 's'))) {
            unit_len = 2;
        } else if (source[current_pos] == 's' || source[current_pos] == 'm' ||
                   source[current_pos] == 'h' || source[current_pos] == 'd') {
            unit_len = 1;
        }

        if (unit_len == 0) break;

        char after_unit = (current_pos + unit_len < source_length) ? source[current_pos + unit_len] : '\0';
        if (isalpha((unsigned char)after_unit) || after_unit == '_') break;

        for (int u = 0; u < unit_len; u++) {
            i = append_char(&buffer, &capacity, i);
            if (i < 0) { free(buffer); return create_token(TOKEN_ERROR, "out of memory", token_start_line, token_start_column); }
        }

        while (current_pos < source_length &&
               (isdigit((unsigned char)peek()) || peek() == '_' ||
                (peek() == '.' && dot_is_decimal_point(current_pos)))) {
            if (peek() == '_') { take_separator(buffer, i, is_dec_digit); continue; }
            i = append_char(&buffer, &capacity, i);
            if (i < 0) { free(buffer); return create_token(TOKEN_ERROR, "out of memory", token_start_line, token_start_column); }
        }
    }

    return number_token(buffer, i);
}

Token* read_identifier(void) {
    int capacity = MAX_IDENTIFIER_LENGTH;
    char* buffer = malloc(capacity);
    int i = 0;
    
    while (current_pos < source_length && (isalnum((unsigned char)peek()) || peek() == '_')) {
        if (i >= capacity - 1) {
            capacity *= 2;
            char* new_buf = realloc(buffer, capacity);
            if (!new_buf) { free(buffer); return create_token(TOKEN_ERROR, "out of memory", token_start_line, token_start_column); }
            buffer = new_buf;
        }
        buffer[i++] = advance();
    }
    
    buffer[i] = '\0';

    // Check if it's a keyword - create token then free buffer
    Token* token;
    if (strcmp(buffer, "actor") == 0) token = create_token(TOKEN_ACTOR, buffer, token_start_line, token_start_column);
    else if (strcmp(buffer, "main") == 0) token = create_token(TOKEN_MAIN, buffer, token_start_line, token_start_column);
    else if (strcmp(buffer, "func") == 0) token = create_token(TOKEN_FUNC, buffer, token_start_line, token_start_column);
    else if (strcmp(buffer, "let") == 0) token = create_token(TOKEN_LET, buffer, token_start_line, token_start_column);
    else if (strcmp(buffer, "var") == 0) token = create_token(TOKEN_VAR, buffer, token_start_line, token_start_column);
    else if (strcmp(buffer, "if") == 0) token = create_token(TOKEN_IF, buffer, token_start_line, token_start_column);
    else if (strcmp(buffer, "else") == 0) token = create_token(TOKEN_ELSE, buffer, token_start_line, token_start_column);
    else if (strcmp(buffer, "for") == 0) token = create_token(TOKEN_FOR, buffer, token_start_line, token_start_column);
    else if (strcmp(buffer, "while") == 0) token = create_token(TOKEN_WHILE, buffer, token_start_line, token_start_column);
    else if (strcmp(buffer, "switch") == 0) token = create_token(TOKEN_SWITCH, buffer, token_start_line, token_start_column);
    else if (strcmp(buffer, "case") == 0) token = create_token(TOKEN_CASE, buffer, token_start_line, token_start_column);
    else if (strcmp(buffer, "default") == 0) token = create_token(TOKEN_DEFAULT, buffer, token_start_line, token_start_column);
    else if (strcmp(buffer, "break") == 0) token = create_token(TOKEN_BREAK, buffer, token_start_line, token_start_column);
    else if (strcmp(buffer, "continue") == 0) token = create_token(TOKEN_CONTINUE, buffer, token_start_line, token_start_column);
    else if (strcmp(buffer, "return") == 0) token = create_token(TOKEN_RETURN, buffer, token_start_line, token_start_column);
    else if (strcmp(buffer, "defer") == 0) token = create_token(TOKEN_DEFER, buffer, token_start_line, token_start_column);
    else if (strcmp(buffer, "builder") == 0) token = create_token(TOKEN_BUILDER, buffer, token_start_line, token_start_column);
    else if (strcmp(buffer, "match") == 0) token = create_token(TOKEN_MATCH, buffer, token_start_line, token_start_column);
    else if (strcmp(buffer, "when") == 0) token = create_token(TOKEN_WHEN, buffer, token_start_line, token_start_column);
    else if (strcmp(buffer, "receive") == 0) token = create_token(TOKEN_RECEIVE, buffer, token_start_line, token_start_column);
    else if (strcmp(buffer, "send") == 0) token = create_token(TOKEN_SEND, buffer, token_start_line, token_start_column);
    else if (strcmp(buffer, "spawn_actor") == 0) token = create_token(TOKEN_SPAWN_ACTOR, buffer, token_start_line, token_start_column);
    else if (strcmp(buffer, "spawn") == 0) token = create_token(TOKEN_SPAWN, buffer, token_start_line, token_start_column);
    else if (strcmp(buffer, "make") == 0) token = create_token(TOKEN_MAKE, buffer, token_start_line, token_start_column);
    else if (strcmp(buffer, "self") == 0) token = create_token(TOKEN_SELF, buffer, token_start_line, token_start_column);
    else if (strcmp(buffer, "state") == 0) token = create_token(TOKEN_STATE, buffer, token_start_line, token_start_column);
    else if (strcmp(buffer, "struct") == 0) token = create_token(TOKEN_STRUCT, buffer, token_start_line, token_start_column);
    else if (strcmp(buffer, "union") == 0) token = create_token(TOKEN_UNION, buffer, token_start_line, token_start_column);
    else if (strcmp(buffer, "import") == 0) token = create_token(TOKEN_IMPORT, buffer, token_start_line, token_start_column);
    else if (strcmp(buffer, "as") == 0) token = create_token(TOKEN_AS, buffer, token_start_line, token_start_column);
    else if (strcmp(buffer, "export") == 0) token = create_token(TOKEN_EXPORT, buffer, token_start_line, token_start_column);
    else if (strcmp(buffer, "exports") == 0) token = create_token(TOKEN_EXPORTS, buffer, token_start_line, token_start_column);
    else if (strcmp(buffer, "module") == 0) token = create_token(TOKEN_MODULE, buffer, token_start_line, token_start_column);
    else if (strcmp(buffer, "message") == 0) token = create_token(TOKEN_MESSAGE_KEYWORD, buffer, token_start_line, token_start_column);
    else if (strcmp(buffer, "reply") == 0) token = create_token(TOKEN_REPLY, buffer, token_start_line, token_start_column);
    else if (strcmp(buffer, "extern") == 0) token = create_token(TOKEN_EXTERN, buffer, token_start_line, token_start_column);
    else if (strcmp(buffer, "null") == 0) token = create_token(TOKEN_NULL, buffer, token_start_line, token_start_column);
    else if (strcmp(buffer, "const") == 0) token = create_token(TOKEN_CONST, buffer, token_start_line, token_start_column);
    else if (strcmp(buffer, "in") == 0) token = create_token(TOKEN_IN, buffer, token_start_line, token_start_column);
    else if (strcmp(buffer, "after") == 0) token = create_token(TOKEN_AFTER, buffer, token_start_line, token_start_column);
    else if (strcmp(buffer, "callback") == 0) token = create_token(TOKEN_CALLBACK, buffer, token_start_line, token_start_column);
    else if (strcmp(buffer, "hide") == 0) token = create_token(TOKEN_HIDE, buffer, token_start_line, token_start_column);
    else if (strcmp(buffer, "seal") == 0) token = create_token(TOKEN_SEAL, buffer, token_start_line, token_start_column);
    else if (strcmp(buffer, "except") == 0) token = create_token(TOKEN_EXCEPT, buffer, token_start_line, token_start_column);
    else if (strcmp(buffer, "try") == 0) token = create_token(TOKEN_TRY, buffer, token_start_line, token_start_column);
    else if (strcmp(buffer, "catch") == 0) token = create_token(TOKEN_CATCH, buffer, token_start_line, token_start_column);
    else if (strcmp(buffer, "panic") == 0) token = create_token(TOKEN_PANIC, buffer, token_start_line, token_start_column);
    else if (strcmp(buffer, "requires") == 0) token = create_token(TOKEN_REQUIRES, buffer, token_start_line, token_start_column);
    else if (strcmp(buffer, "ensures") == 0) token = create_token(TOKEN_ENSURES, buffer, token_start_line, token_start_column);
    else if (strcmp(buffer, "ptr") == 0) token = create_token(TOKEN_PTR, buffer, token_start_line, token_start_column);
    else if (strcmp(buffer, "int") == 0) token = create_token(TOKEN_INT, buffer, token_start_line, token_start_column);
    else if (strcmp(buffer, "long") == 0) token = create_token(TOKEN_INT64, buffer, token_start_line, token_start_column);
    else if (strcmp(buffer, "uint64") == 0) token = create_token(TOKEN_UINT64, buffer, token_start_line, token_start_column);
    else if (strcmp(buffer, "Duration") == 0) token = create_token(TOKEN_DURATION, buffer, token_start_line, token_start_column);
    else if (strcmp(buffer, "float") == 0) token = create_token(TOKEN_FLOAT, buffer, token_start_line, token_start_column);
    else if (strcmp(buffer, "bool") == 0) token = create_token(TOKEN_BOOL, buffer, token_start_line, token_start_column);
    else if (strcmp(buffer, "byte") == 0) token = create_token(TOKEN_BYTE, buffer, token_start_line, token_start_column);
    else if (strcmp(buffer, "string") == 0) token = create_token(TOKEN_STRING, buffer, token_start_line, token_start_column);
    else if (strcmp(buffer, "ActorRef") == 0 || strcmp(buffer, "actor_ref") == 0) token = create_token(TOKEN_ACTOR_REF, buffer, token_start_line, token_start_column);
    else if (strcmp(buffer, "Message") == 0) token = create_token(TOKEN_MESSAGE, buffer, token_start_line, token_start_column);
    else if (strcmp(buffer, "true") == 0) token = create_token(TOKEN_TRUE, buffer, token_start_line, token_start_column);
    else if (strcmp(buffer, "false") == 0) token = create_token(TOKEN_FALSE, buffer, token_start_line, token_start_column);
    else if (strcmp(buffer, "print") == 0) token = create_token(TOKEN_PRINT, buffer, token_start_line, token_start_column);
    else token = create_token(TOKEN_IDENTIFIER, buffer, token_start_line, token_start_column);

    free(buffer);
    return token;
}

/* Raw identifier: `name` — any identifier-shaped token, including a
 * reserved keyword, used verbatim as an ordinary identifier (#867).
 * Lets a C→Aether port keep faithful names like `reply`, `when`, `after`,
 * `ptr`, `message` as parameter / local / struct-field / function names.
 * The opening backtick has already been consumed by the caller. Always
 * emits TOKEN_IDENTIFIER, so every identifier-expecting grammar position
 * accepts it with no parser change. Mirrors read_identifier's buffer
 * handling so the value buffer is owned and freed identically (no leak). */
Token* read_raw_identifier(void) {
    int start_line = current_line, start_col = current_column;
    int capacity = MAX_IDENTIFIER_LENGTH;
    char* buffer = malloc(capacity);
    int i = 0;

    while (current_pos < source_length && (isalnum((unsigned char)peek()) || peek() == '_')) {
        if (i >= capacity - 1) {
            capacity *= 2;
            char* new_buf = realloc(buffer, capacity);
            if (!new_buf) { free(buffer); return create_token(TOKEN_ERROR, "out of memory", start_line, start_col); }
            buffer = new_buf;
        }
        buffer[i++] = advance();
    }
    buffer[i] = '\0';

    if (i == 0) {
        free(buffer);
        return create_token(TOKEN_ERROR, "empty raw identifier, `` is not a valid name", start_line, start_col);
    }
    if (isdigit((unsigned char)buffer[0])) {
        free(buffer);
        return create_token(TOKEN_ERROR, "raw identifier must not start with a digit", start_line, start_col);
    }
    if (current_pos >= source_length || peek() != '`') {
        free(buffer);
        return create_token(TOKEN_ERROR, "unterminated raw identifier, missing closing backtick", start_line, start_col);
    }
    advance(); /* consume the closing backtick */

    Token* token = create_token(TOKEN_IDENTIFIER, buffer, start_line, start_col);
    free(buffer);
    return token;
}

/* Is current_pos the first non-blank character of its line? */
static int at_line_start(void) {
    for (int p = current_pos - 1; p >= 0; p--) {
        char b = source[p];
        if (b == '\n') return 1;
        if (b != ' ' && b != '\t' && b != '\r') return 0;
    }
    return 1;
}

/* `#line N` or `#line N "file"`, alone on its line (docs/line-directive.md):
 * the line after it is line N of `file` (without one, of the file the
 * previous directive named). Read whole and noted against the file being
 * lexed, the one diagnostics name (aether_error_get_source); it yields no
 * token. Returns NULL when it was a directive, or an error token when it
 * starts like one and is malformed. Only reached between tokens, so a
 * `#line` inside a string, heredoc or comment is text. */
static Token* read_line_directive(void) {
    int line = current_line, col = current_column;
    for (int i = 0; i < 5; i++) advance();          /* #line */
    if (peek() != ' ' && peek() != '\t')
        return create_token(TOKEN_ERROR, "malformed #line directive: expected `#line N` or `#line N \"file\"`", line, col);
    while (peek() == ' ' || peek() == '\t') advance();
    long n = 0;
    int digits = 0;
    while (isdigit((unsigned char)peek())) {
        n = n * 10 + (peek() - '0');
        advance();
        if (++digits > 9) break;
    }
    if (digits == 0 || digits > 9 || n < 1)
        return create_token(TOKEN_ERROR, "malformed #line directive: the line number must be a whole number from 1", line, col);
    while (peek() == ' ' || peek() == '\t') advance();
    char* file = NULL;
    if (peek() == '"') {
        advance();
        size_t cap = 64, len = 0;
        file = (char*)malloc(cap);
        if (!file) return create_token(TOKEN_ERROR, "out of memory", line, col);
        while (current_pos < source_length && peek() != '"' && peek() != '\n') {
            char ch = advance();
            if (ch == '\\' && (peek() == '"' || peek() == '\\')) ch = advance();
            if (len + 1 >= cap) {
                char* grown = (char*)realloc(file, cap *= 2);
                if (!grown) { free(file); return create_token(TOKEN_ERROR, "out of memory", line, col); }
                file = grown;
            }
            file[len++] = ch;
        }
        file[len] = '\0';
        if (peek() != '"' || len == 0) {
            free(file);
            return create_token(TOKEN_ERROR, "malformed #line directive: the file name must be a non-empty \"quoted\" string", line, col);
        }
        advance();
        while (peek() == ' ' || peek() == '\t' || peek() == '\r') advance();
    }
    if (current_pos < source_length && peek() != '\n') {
        free(file);
        return create_token(TOKEN_ERROR, "malformed #line directive: nothing may follow it on its line but a quoted file name", line, col);
    }
    const char* lexing = NULL;
    aether_error_get_source(&lexing, NULL);
    aether_linemap_note(lexing, line, file, (int)n);
    free(file);
    return NULL;
}

Token* next_token(void) {
    skip_whitespace();

    token_start_line = current_line;
    token_start_column = current_column;
    
    if (current_pos >= source_length) {
        return create_token(TOKEN_EOF, NULL, token_start_line, token_start_column);
    }
    
    char c = peek();
    
    if (c == '#' && line_directives && current_pos + 5 <= source_length &&
        strncmp(source + current_pos, "#line", 5) == 0 && at_line_start()) {
        Token* bad = read_line_directive();
        if (bad) return bad;
        return next_token();
    }

    // Handle comments
    if (c == '/' && skip_comment()) {
        return next_token(); // Recursively get next token after comment
    }
    
    // Handle string literals
    if (c == '"') {
        return read_string();
    }

    // Handle raw identifiers: `name` escapes a reserved keyword for use
    // as an ordinary identifier (#867).
    if (c == '`') {
        advance(); // consume the opening backtick
        return read_raw_identifier();
    }

    // Handle numbers
    if (isdigit((unsigned char)c)) {
        return read_number();
    }

    // Handle identifiers and keywords
    if (isalpha((unsigned char)c) || c == '_') {
        return read_identifier();
    }
    
    // Handle operators and delimiters
    switch (c) {
        case '+':
            advance();
            if (peek() == '+') {
                advance();
                return create_token(TOKEN_INCREMENT, "++", token_start_line, token_start_column);
            }
            if (peek() == '=') {
                advance();
                return create_token(TOKEN_PLUS_ASSIGN, "+=", token_start_line, token_start_column);
            }
            return create_token(TOKEN_PLUS, "+", token_start_line, token_start_column);
        case '-':
            advance();
            if (peek() == '>') {
                advance();
                return create_token(TOKEN_ARROW, "->", token_start_line, token_start_column);
            }
            if (peek() == '-') {
                advance();
                return create_token(TOKEN_DECREMENT, "--", token_start_line, token_start_column);
            }
            if (peek() == '=') {
                advance();
                return create_token(TOKEN_MINUS_ASSIGN, "-=", token_start_line, token_start_column);
            }
            return create_token(TOKEN_MINUS, "-", token_start_line, token_start_column);
        case '*':
            advance();
            if (peek() == '=') {
                advance();
                return create_token(TOKEN_MULTIPLY_ASSIGN, "*=", token_start_line, token_start_column);
            }
            return create_token(TOKEN_MULTIPLY, "*", token_start_line, token_start_column);
        case '/':
            advance();
            if (peek() == '=') {
                advance();
                return create_token(TOKEN_DIVIDE_ASSIGN, "/=", token_start_line, token_start_column);
            }
            return create_token(TOKEN_DIVIDE, "/", token_start_line, token_start_column);
        case '%':
            advance();
            if (peek() == '=') {
                advance();
                return create_token(TOKEN_MODULO_ASSIGN, "%=", token_start_line, token_start_column);
            }
            return create_token(TOKEN_MODULO, "%", token_start_line, token_start_column);
        case '=':
            advance();
            if (peek() == '=') {
                advance();
                return create_token(TOKEN_EQUALS, "==", token_start_line, token_start_column);
            }
            return create_token(TOKEN_ASSIGN, "=", token_start_line, token_start_column);
        case '!':
            advance();
            if (peek() == '=') {
                advance();
                return create_token(TOKEN_NOT_EQUALS, "!=", token_start_line, token_start_column);
            }
            // In Actor V2, ! is the fire-and-forget operator
            // Also used as logical NOT - context determines usage
            return create_token(TOKEN_EXCLAIM, "!", token_start_line, token_start_column);
        case '<':
            advance();
            if (peek() == '=') {
                advance();
                return create_token(TOKEN_LESS_EQUAL, "<=", token_start_line, token_start_column);
            }
            if (peek() == '<') {
                advance();
                if (peek() == '=') {
                    advance();
                    return create_token(TOKEN_LSHIFT_ASSIGN, "<<=", token_start_line, token_start_column);
                }
                // Heredoc: <<MARKER ... MARKER
                // Content is a literal string (no interpolation).
                // Preserves all whitespace and newlines exactly.
                // Use regular "..." strings for interpolation.
                if (isalpha((unsigned char)peek()) || peek() == '_') {
                    // Read the marker name: the source's own characters, as
                    // long as they are. A copy into 256 bytes cut a longer
                    // marker, whose rest was skipped as the line's, and no
                    // closing line matched the cut one (#3569).
                    const char* marker = &source[current_pos];
                    int mlen = 0;
                    while (isalnum((unsigned char)peek()) || peek() == '_') {
                        advance();
                        mlen++;
                    }

                    // Skip to end of current line (past the marker)
                    while (peek() != '\n' && peek() != '\0') advance();
                    if (peek() == '\n') advance();

                    // Collect everything until a line that is exactly the marker
                    int start_line = current_line;
                    int buf_capacity = 4096;
                    char* buf = malloc(buf_capacity);
                    if (!buf) return create_token(TOKEN_ERROR, "out of memory", token_start_line, token_start_column);
                    int blen = 0;
                    // Close detection (#922). Scan line by line. A line closes
                    // the heredoc only when it is, in full, optional leading
                    // whitespace followed by exactly the marker and then a line
                    // ending or EOF — AND its indentation is at-or-below the
                    // shallowest non-blank body line seen so far. The closing
                    // marker lives at the content's base level: a line that is
                    // *more* indented than the body but happens to equal the
                    // marker is therefore body content, not a terminator, so an
                    // indented marker-like line can never silently truncate the
                    // body. (A lone marker indented PAST the body never matches,
                    // so the scan runs to EOF and reports an unterminated
                    // heredoc rather than dropping content.) The marker must be
                    // the only token on its line — `foo MARK` / `xMARK` stay
                    // content. Body dedent (below) is unchanged: common leading
                    // whitespace, i.e. the least-indented line, like Ruby's
                    // squiggly `<<~`.
                    int min_body_indent = INT_MAX;
                    int closed = 0;
                    while (current_pos < source_length) {
                        // Leading whitespace of the line at current_pos.
                        int ws = 0;
                        while (current_pos + ws < source_length &&
                               (source[current_pos + ws] == ' ' ||
                                source[current_pos + ws] == '\t')) {
                            ws++;
                        }
                        int mpos = current_pos + ws;
                        // Is the rest of the line exactly the marker + EOL/EOF?
                        int is_marker_line = 0;
                        if (mpos + mlen <= source_length &&
                            memcmp(&source[mpos], marker, (size_t)mlen) == 0) {
                            int after = mpos + mlen;
                            if (after >= source_length ||
                                source[after] == '\n' ||
                                (source[after] == '\r' && after + 1 < source_length &&
                                 source[after + 1] == '\n')) {
                                is_marker_line = 1;
                            }
                        }
                        if (is_marker_line && ws <= min_body_indent) {
                            // Consume the marker line + its ending, then stop.
                            for (int i = 0; i < ws + mlen; i++) advance();
                            if (peek() == '\r') advance();
                            if (peek() == '\n') advance();
                            closed = 1;
                            break;
                        }
                        // Body line. A blank line (only whitespace) does not
                        // constrain the base indent, mirroring the dedent pass.
                        int line_is_blank = (mpos >= source_length ||
                                             source[mpos] == '\n' ||
                                             (source[mpos] == '\r' && mpos + 1 < source_length &&
                                              source[mpos + 1] == '\n'));
                        if (!line_is_blank && ws < min_body_indent) min_body_indent = ws;
                        // Copy the line and its newline, normalizing \r\n -> \n.
                        while (peek() != '\n' && peek() != '\0') {
                            char ch = peek();
                            if (ch != '\r' || (current_pos + 1 < source_length &&
                                               source[current_pos + 1] != '\n')) {
                                if (blen >= buf_capacity - 1) {
                                    buf_capacity *= 2;
                                    char* new_buf = realloc(buf, buf_capacity);
                                    if (!new_buf) {
                                        free(buf);
                                        return create_token(TOKEN_ERROR, "heredoc too large", token_start_line, token_start_column);
                                    }
                                    buf = new_buf;
                                }
                                buf[blen++] = ch;
                            }
                            advance();
                        }
                        if (peek() == '\n') {
                            if (blen >= buf_capacity - 1) {
                                buf_capacity *= 2;
                                char* new_buf = realloc(buf, buf_capacity);
                                if (!new_buf) {
                                    free(buf);
                                    return create_token(TOKEN_ERROR, "heredoc too large", token_start_line, token_start_column);
                                }
                                buf = new_buf;
                            }
                            buf[blen++] = '\n';
                            advance();
                        } else {
                            break;   // EOF mid-line, no closing marker
                        }
                    }
                    if (!closed) {
                        free(buf);
                        size_t elen = (size_t)mlen + 64;
                        char* err = (char*)malloc(elen);
                        if (!err) return create_token(TOKEN_ERROR, "out of memory", start_line, current_column);
                        snprintf(err, elen, "unterminated heredoc: missing closing marker '%.*s'",
                                 mlen, marker);
                        Token* et = create_token(TOKEN_ERROR, err, start_line, current_column);
                        free(err);
                        return et;
                    }
                    // Strip the final newline before the marker line.
                    // Content between the markers is preserved exactly,
                    // but the newline immediately before the closing
                    // marker is an artifact of the syntax, not content.
                    if (blen > 0 && buf[blen-1] == '\n') blen--;
                    buf[blen] = '\0';

                    // ---- Common-leading-whitespace dedent ----
                    // Strip the longest run of leading whitespace shared by
                    // every non-blank content line, so a heredoc can be
                    // indented to match its surrounding code without that
                    // indentation leaking into the string. Blank lines
                    // (empty or whitespace-only) don't constrain the common
                    // prefix (a single blank line shouldn't force prefix=0),
                    // but they are still emitted. The prefix match is
                    // character-exact: a space where another line has a tab
                    // (or vice-versa) is an inconsistency that stops the
                    // strip at that column — we never shift past a column
                    // where lines disagree. To keep a literal common indent,
                    // shift one line further left than the rest.
                    {
                        // Pass 1: compute the common whitespace prefix.
                        // `common` points at the first non-blank line's
                        // leading whitespace; `common_len` shrinks as later
                        // lines diverge.
                        const char* common = NULL;
                        int common_len = 0;
                        int li = 0;
                        while (li < blen) {
                            // Measure this line's leading whitespace.
                            int ws = 0;
                            while (li + ws < blen &&
                                   (buf[li + ws] == ' ' || buf[li + ws] == '\t')) {
                                ws++;
                            }
                            int line_end = li + ws;
                            int is_blank = (line_end >= blen || buf[line_end] == '\n');
                            if (!is_blank) {
                                if (common == NULL) {
                                    common = &buf[li];
                                    common_len = ws;
                                } else {
                                    // Trim common_len to the longest exact
                                    // character match with this line's ws.
                                    int k = 0;
                                    while (k < common_len && k < ws &&
                                           common[k] == buf[li + k]) {
                                        k++;
                                    }
                                    common_len = k;
                                }
                            }
                            // Advance to the start of the next line.
                            int p = li;
                            while (p < blen && buf[p] != '\n') p++;
                            if (p < blen) p++;   // skip the '\n'
                            li = p;
                        }

                        // Pass 2: rewrite buf in place, dropping the first
                        // `common_len` chars of each line.
                        if (common_len > 0) {
                            int rd = 0, wr = 0;
                            while (rd < blen) {
                                // Skip up to common_len leading ws chars on
                                // this line (a blank/short line may have
                                // fewer — drop only what it has).
                                int skip = 0;
                                while (skip < common_len && rd < blen &&
                                       (buf[rd] == ' ' || buf[rd] == '\t') &&
                                       buf[rd] != '\n') {
                                    rd++;
                                    skip++;
                                }
                                // Copy the rest of the line including '\n'.
                                while (rd < blen && buf[rd] != '\n') {
                                    buf[wr++] = buf[rd++];
                                }
                                if (rd < blen) {        // copy the newline
                                    buf[wr++] = buf[rd++];
                                }
                            }
                            blen = wr;
                            buf[blen] = '\0';
                        }
                    }

                    Token* tok = create_token(TOKEN_STRING_LITERAL, buf, start_line, current_column);
                    free(buf);
                    return tok;
                }
                return create_token(TOKEN_LSHIFT, "<<", token_start_line, token_start_column);
            }
            return create_token(TOKEN_LESS, "<", token_start_line, token_start_column);
        case '>':
            advance();
            if (peek() == '=') {
                advance();
                return create_token(TOKEN_GREATER_EQUAL, ">=", token_start_line, token_start_column);
            }
            if (peek() == '>') {
                advance();
                if (peek() == '=') {
                    advance();
                    return create_token(TOKEN_RSHIFT_ASSIGN, ">>=", token_start_line, token_start_column);
                }
                return create_token(TOKEN_RSHIFT, ">>", token_start_line, token_start_column);
            }
            return create_token(TOKEN_GREATER, ">", token_start_line, token_start_column);
        case '&':
            advance();
            if (peek() == '&') {
                advance();
                return create_token(TOKEN_AND, "&&", token_start_line, token_start_column);
            }
            if (peek() == '=') {
                advance();
                return create_token(TOKEN_AND_ASSIGN, "&=", token_start_line, token_start_column);
            }
            return create_token(TOKEN_AMPERSAND, "&", token_start_line, token_start_column);
        case '|':
            advance();
            if (peek() == '|') {
                advance();
                return create_token(TOKEN_OR, "||", token_start_line, token_start_column);
            }
            if (peek() == '=') {
                advance();
                return create_token(TOKEN_OR_ASSIGN, "|=", token_start_line, token_start_column);
            }
            return create_token(TOKEN_PIPE, "|", token_start_line, token_start_column);
        case '^':
            advance();
            if (peek() == '=') {
                advance();
                return create_token(TOKEN_XOR_ASSIGN, "^=", token_start_line, token_start_column);
            }
            return create_token(TOKEN_CARET, "^", token_start_line, token_start_column);
        case '~': advance(); return create_token(TOKEN_TILDE, "~", token_start_line, token_start_column);
        case '(': advance(); return create_token(TOKEN_LEFT_PAREN, "(", token_start_line, token_start_column);
        case ')': advance(); return create_token(TOKEN_RIGHT_PAREN, ")", token_start_line, token_start_column);
        case '{': advance(); return create_token(TOKEN_LEFT_BRACE, "{", token_start_line, token_start_column);
        case '}': advance(); return create_token(TOKEN_RIGHT_BRACE, "}", token_start_line, token_start_column);
        case '[': advance(); return create_token(TOKEN_LEFT_BRACKET, "[", token_start_line, token_start_column);
        case ']': advance(); return create_token(TOKEN_RIGHT_BRACKET, "]", token_start_line, token_start_column);
        case ';': advance(); return create_token(TOKEN_SEMICOLON, ";", token_start_line, token_start_column);
        case ',': advance(); return create_token(TOKEN_COMMA, ",", token_start_line, token_start_column);
        case '.':
            advance();
            if (peek() == '.') {
                advance();
                if (peek() == '.') {
                    advance();
                    return create_token(TOKEN_DOTDOTDOT, "...", token_start_line, token_start_column);
                }
                /* #1047: `..=` inclusive and `..<` half-open range operators for
                 * match/switch case labels. Plain `..` stays exclusive (for). */
                if (peek() == '=') {
                    advance();
                    return create_token(TOKEN_DOTDOT_EQ, "..=", token_start_line, token_start_column);
                }
                if (peek() == '<') {
                    advance();
                    return create_token(TOKEN_DOTDOT_LT, "..<", token_start_line, token_start_column);
                }
                return create_token(TOKEN_DOTDOT, "..", token_start_line, token_start_column);
            }
            return create_token(TOKEN_DOT, ".", token_start_line, token_start_column);
        case ':': advance(); return create_token(TOKEN_COLON, ":", token_start_line, token_start_column);
        case '?':
            advance();
            // #340: `??` null-coalesce, `?.` optional-chain. A lone `?` stays
            // the actor-ask operator.
            if (peek() == '?') { advance(); return create_token(TOKEN_QUESTION_QUESTION, "??", token_start_line, token_start_column); }
            if (peek() == '.') { advance(); return create_token(TOKEN_QUESTION_DOT, "?.", token_start_line, token_start_column); }
            return create_token(TOKEN_QUESTION, "?", token_start_line, token_start_column);
        case '@': advance(); return create_token(TOKEN_AT, "@", token_start_line, token_start_column);
        default: {
            /* A character no token starts with. The message was its first
             * byte alone, which for anything past ASCII (a byte order mark,
             * a typographic quote) printed as garbage (#2999). Its whole
             * UTF-8 sequence is consumed and named. */
            unsigned char lead = (unsigned char)c;
            int extra = lead >= 0xF0 && lead <= 0xF4 ? 3
                      : lead >= 0xE0 && lead < 0xF0 ? 2
                      : lead >= 0xC2 && lead < 0xE0 ? 1 : 0;
            unsigned int cp = extra == 3 ? (lead & 0x07u)
                            : extra == 2 ? (lead & 0x0Fu)
                            : extra == 1 ? (lead & 0x1Fu) : lead;
            char text[5];
            int n = 0;
            text[n++] = c;
            advance();
            int got = 0;
            while (got < extra && ((unsigned char)peek() & 0xC0) == 0x80) {
                char b = advance();
                text[n++] = b;
                cp = (cp << 6) | ((unsigned char)b & 0x3Fu);
                got++;
            }
            text[n] = '\0';
            char msg[160];
            if (lead >= 0x80 && (extra == 0 || got < extra)) {
                snprintf(msg, sizeof(msg),
                         "invalid UTF-8 in the source (byte 0x%02X): save the file as UTF-8",
                         lead);
            } else if (cp == 0xFEFF) {
                snprintf(msg, sizeof(msg),
                         "a byte order mark (U+FEFF) is allowed only at the start of the "
                         "file; this one is inside it");
            } else if (lead >= 0x80) {
                snprintf(msg, sizeof(msg),
                         "unexpected character '%s' (U+%04X) outside a string or a comment",
                         text, cp);
            } else if (isprint(lead)) {
                snprintf(msg, sizeof(msg), "unexpected character '%c'", c);
            } else {
                snprintf(msg, sizeof(msg), "unexpected control character (byte 0x%02X)", lead);
            }
            return create_token(TOKEN_ERROR, msg, token_start_line, token_start_column);
        }
    }
}

Token* create_token(AeTokenType type, const char* value, int line, int column) {
    Token* token = malloc(sizeof(Token));
    if (!token) return NULL;
    token->type = type;
    token->line = line;
    token->column = column;
    token->value_len = 0;
    if (value) {
        size_t len = strlen(value);
        token->value = malloc(len + 1);
        if (!token->value) { free(token); return NULL; }
        memcpy(token->value, value, len + 1);
    } else {
        token->value = NULL;
    }
    return token;
}

Token* create_token_bytes(AeTokenType type, const char* bytes, int len, int line, int column) {
    Token* token = malloc(sizeof(Token));
    if (!token) return NULL;
    token->type = type;
    token->line = line;
    token->column = column;
    token->value = malloc((size_t)len + 1);
    if (!token->value) { free(token); return NULL; }
    memcpy(token->value, bytes, (size_t)len);
    token->value[len] = '\0';
    /* Only a literal with a NUL carries its length; every reader of a
     * token without one keeps treating `value` as a C string (#2520). */
    token->value_len = memchr(bytes, '\0', (size_t)len) ? len : 0;
    return token;
}

void free_token(Token* token) {
    if (token) {
        if (token->value) {
            free(token->value);
        }
        free(token);
    }
}

void free_tokens(Token** tokens, int count) {
    if (!tokens) return;
    for (int i = 0; i < count; i++) free_token(tokens[i]);
    free(tokens);
}

/* Set while lexer_tokenize_file reads a whole source file: only there is a
 * `#line` a directive. The text of an interpolation's `${...}`, lexed on
 * its own, starts "a line" too. */
Token** lexer_tokenize_file(const char* src, int* out_count) {
    line_directives = 1;
    Token** tokens = lexer_tokenize(src, out_count);
    line_directives = 0;
    return tokens;
}

Token** lexer_tokenize(const char* src, int* out_count) {
    lexer_init(src);
    int capacity = 4096;
    int count = 0;
    Token** tokens = malloc(sizeof(Token*) * capacity);
    if (!tokens) return NULL;
    for (;;) {
        if (count == capacity) {
            Token** grown = realloc(tokens, sizeof(Token*) * (size_t)capacity * 2);
            if (!grown) {
                free_tokens(tokens, count);
                return NULL;
            }
            tokens = grown;
            capacity *= 2;
        }
        Token* token = next_token();
        if (!token) {
            free_tokens(tokens, count);
            return NULL;
        }
        tokens[count++] = token;
        if (token->type == TOKEN_EOF || token->type == TOKEN_ERROR) break;
    }
    *out_count = count;
    return tokens;
}

const char* token_type_to_string(AeTokenType type) {
    switch (type) {
        case TOKEN_ACTOR: return "ACTOR";
        case TOKEN_MAIN: return "MAIN";
        case TOKEN_FUNC: return "FUNC";
        case TOKEN_LET: return "LET";
        case TOKEN_VAR: return "VAR";
        case TOKEN_IF: return "IF";
        case TOKEN_ELSE: return "ELSE";
        case TOKEN_FOR: return "FOR";
        case TOKEN_WHILE: return "WHILE";
        case TOKEN_SWITCH: return "SWITCH";
        case TOKEN_CASE: return "CASE";
        case TOKEN_DEFAULT: return "DEFAULT";
        case TOKEN_BREAK: return "BREAK";
        case TOKEN_CONTINUE: return "CONTINUE";
        case TOKEN_RETURN: return "RETURN";
        case TOKEN_BUILDER: return "BUILDER";
        case TOKEN_MATCH: return "MATCH";
        case TOKEN_WHEN: return "WHEN";
        case TOKEN_RECEIVE: return "RECEIVE";
        case TOKEN_SEND: return "SEND";
        case TOKEN_SPAWN_ACTOR: return "SPAWN_ACTOR";
        case TOKEN_SPAWN: return "SPAWN";
        case TOKEN_SELF: return "SELF";
        case TOKEN_STATE: return "STATE";
        case TOKEN_STRUCT: return "STRUCT";
        case TOKEN_UNION: return "UNION";
        case TOKEN_IMPORT: return "IMPORT";
        case TOKEN_AS: return "AS";
        case TOKEN_EXPORT: return "EXPORT";
        case TOKEN_EXPORTS: return "EXPORTS";
        case TOKEN_MODULE: return "MODULE";
        case TOKEN_MESSAGE_KEYWORD: return "MESSAGE_KEYWORD";
        case TOKEN_REPLY: return "REPLY";
        case TOKEN_INT: return "INT";
        case TOKEN_FLOAT: return "FLOAT";
        case TOKEN_BOOL: return "BOOL";
        case TOKEN_BYTE: return "BYTE";
        case TOKEN_STRING: return "STRING";
        case TOKEN_ACTOR_REF: return "ACTOR_REF";
        case TOKEN_MESSAGE: return "MESSAGE";
        case TOKEN_IDENTIFIER: return "IDENTIFIER";
        case TOKEN_NUMBER: return "NUMBER";
        case TOKEN_STRING_LITERAL: return "STRING_LITERAL";
        case TOKEN_TRUE: return "TRUE";
        case TOKEN_FALSE: return "FALSE";
        case TOKEN_PLUS: return "PLUS";
        case TOKEN_MINUS: return "MINUS";
        case TOKEN_MULTIPLY: return "MULTIPLY";
        case TOKEN_DIVIDE: return "DIVIDE";
        case TOKEN_MODULO: return "MODULO";
        case TOKEN_ASSIGN: return "ASSIGN";
        case TOKEN_EQUALS: return "EQUALS";
        case TOKEN_NOT_EQUALS: return "NOT_EQUALS";
        case TOKEN_LESS: return "LESS";
        case TOKEN_LESS_EQUAL: return "LESS_EQUAL";
        case TOKEN_GREATER: return "GREATER";
        case TOKEN_GREATER_EQUAL: return "GREATER_EQUAL";
        case TOKEN_AND: return "AND";
        case TOKEN_OR: return "OR";
        case TOKEN_NOT: return "NOT";
        case TOKEN_INCREMENT: return "INCREMENT";
        case TOKEN_DECREMENT: return "DECREMENT";
        case TOKEN_AMPERSAND: return "AMPERSAND";
        case TOKEN_CARET: return "CARET";
        case TOKEN_TILDE: return "TILDE";
        case TOKEN_LSHIFT: return "LSHIFT";
        case TOKEN_RSHIFT: return "RSHIFT";
        case TOKEN_PLUS_ASSIGN: return "PLUS_ASSIGN";
        case TOKEN_MINUS_ASSIGN: return "MINUS_ASSIGN";
        case TOKEN_MULTIPLY_ASSIGN: return "MULTIPLY_ASSIGN";
        case TOKEN_DIVIDE_ASSIGN: return "DIVIDE_ASSIGN";
        case TOKEN_MODULO_ASSIGN: return "MODULO_ASSIGN";
        case TOKEN_AND_ASSIGN: return "AND_ASSIGN";
        case TOKEN_OR_ASSIGN: return "OR_ASSIGN";
        case TOKEN_XOR_ASSIGN: return "XOR_ASSIGN";
        case TOKEN_LSHIFT_ASSIGN: return "LSHIFT_ASSIGN";
        case TOKEN_RSHIFT_ASSIGN: return "RSHIFT_ASSIGN";
        case TOKEN_NULL: return "NULL";
        case TOKEN_CALLBACK: return "CALLBACK";
        case TOKEN_IN: return "IN";
        case TOKEN_DOTDOT: return "DOTDOT";
        case TOKEN_DOTDOT_EQ: return "DOTDOT_EQ";
        case TOKEN_DOTDOT_LT: return "DOTDOT_LT";
        case TOKEN_DOTDOTDOT: return "DOTDOTDOT";
        case TOKEN_CONST: return "CONST";
        case TOKEN_TRY: return "TRY";
        case TOKEN_CATCH: return "CATCH";
        case TOKEN_PANIC: return "PANIC";
        case TOKEN_REQUIRES: return "REQUIRES";
        case TOKEN_ENSURES: return "ENSURES";
        case TOKEN_LEFT_PAREN: return "LEFT_PAREN";
        case TOKEN_RIGHT_PAREN: return "RIGHT_PAREN";
        case TOKEN_LEFT_BRACE: return "LEFT_BRACE";
        case TOKEN_RIGHT_BRACE: return "RIGHT_BRACE";
        case TOKEN_LEFT_BRACKET: return "LEFT_BRACKET";
        case TOKEN_RIGHT_BRACKET: return "RIGHT_BRACKET";
        case TOKEN_SEMICOLON: return "SEMICOLON";
        case TOKEN_COMMA: return "COMMA";
        case TOKEN_DOT: return "DOT";
        case TOKEN_COLON: return "COLON";
        case TOKEN_ARROW: return "ARROW";
        case TOKEN_PIPE: return "PIPE";
        case TOKEN_AT: return "AT";
        case TOKEN_EXCLAIM: return "EXCLAIM";
        case TOKEN_QUESTION: return "QUESTION";
        case TOKEN_QUESTION_QUESTION: return "QUESTION_QUESTION";
        case TOKEN_QUESTION_DOT: return "QUESTION_DOT";
        case TOKEN_PRINT: return "PRINT";
        case TOKEN_EOF: return "EOF";
        case TOKEN_ERROR: return "ERROR";
        default: return "UNKNOWN";
    }
}

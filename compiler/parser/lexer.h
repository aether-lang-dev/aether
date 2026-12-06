#ifndef LEXER_H
#define LEXER_H

#include "tokens.h"

// Lexer state snapshot for re-entrant lexing (used by string interpolation parser)
typedef struct {
    const char* source;
    int source_length;
    int current_pos;
    int current_line;
    int current_column;
} LexerState;

// Lexer functions
void lexer_init(const char* src);
void lexer_save(LexerState* out);
void lexer_restore(const LexerState* in);
Token* next_token(void);

// Internal lexer functions (exposed for testing)
char peek(void);
char advance(void);
void skip_whitespace(void);
int skip_comment(void);
Token* read_string(void);
// Decode the escape at p (p[0] is the backslash) into out (room for 4 bytes),
// setting *len to the bytes written; returns the source bytes it spans (#2512).
int lexer_decode_escape(const char* p, char* out, int* len);
// Check the \u escape at p: sets *cp and returns its span, or returns 0 and
// sets *why to the error message.
int lexer_unicode_escape(const char* p, unsigned* cp, const char** why);
Token* read_number(void);
// The help line for a lexer error token's message, or NULL for the
// generic syntax help (#3155).
const char* lexer_error_help(const char* message);
Token* read_identifier(void);
Token* read_raw_identifier(void);

#endif // LEXER_H


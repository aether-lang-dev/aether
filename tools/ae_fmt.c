// Aether source formatter.
//
// Design: a whitespace-only, comment-preserving reformatter. It scans the
// source into a stream of significant tokens and comments (preserving the
// exact text of every token, string literal, and comment), then re-emits that
// stream with canonical layout: 4-space structural indentation, normalized
// inter-token spacing, at most one blank line between constructs, no trailing
// whitespace, and a single final newline. User line breaks are preserved (the
// formatter re-indents and re-spaces but does not reflow expressions).
//
// Safety invariant: the significant-token sequence is never reordered, dropped,
// or fused, and string/comment bytes are copied verbatim. Since the lexer
// already tokenizes `a-b` the same as `a - b`, re-spacing between separated
// tokens cannot change parsing; the one hazard, fusing two tokens that would
// re-lex as one (`a b` -> `ab`, `<` `<` -> `<<`), is prevented by would_merge().
// The formatter therefore preserves program semantics by construction.

#include "ae_fmt.h"
#include "../compiler/aether_source_text.h"
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <limits.h>

// ------------------------------------------------------------ growable buffer
typedef struct { char* data; size_t len, cap; } Buf;
static int buf_init(Buf* b){ b->cap=256; b->len=0; b->data=(char*)malloc(b->cap); if(!b->data) return 0; b->data[0]=0; return 1; }
static int buf_reserve(Buf* b, size_t extra){
    if (b->len+extra+1 <= b->cap) return 1;
    size_t nc=b->cap ? b->cap : 256;
    while (nc < b->len+extra+1) nc*=2;
    char* nd=(char*)realloc(b->data,nc); if(!nd) return 0;
    b->data=nd; b->cap=nc; return 1;
}
static void buf_putc(Buf* b, char c){ if(!buf_reserve(b,1)) return; b->data[b->len++]=c; b->data[b->len]=0; }
static void buf_putn(Buf* b, const char* s, size_t n){ if(!buf_reserve(b,n)) return; memcpy(b->data+b->len,s,n); b->len+=n; b->data[b->len]=0; }
static void buf_puts(Buf* b, const char* s){ buf_putn(b,s,strlen(s)); }
static void buf_spaces(Buf* b, int n){ for(int i=0;i<n && buf_reserve(b,1);i++){ b->data[b->len++]=' '; b->data[b->len]=0; } }

// ------------------------------------------------------------------- lexemes
typedef enum { LX_TOKEN, LX_LINE_COMMENT, LX_BLOCK_COMMENT, LX_DIRECTIVE } LxKind;
typedef struct {
    LxKind kind;
    char* text;         // exact source slice, NUL-terminated (owned)
    int nl_before;      // '\n' count between the previous lexeme and this one
    int space_before;   // whitespace present before it on the same line (nl==0)
} Lexeme;

typedef struct { Lexeme* v; size_t n, cap; } LxVec;
static int lxvec_push(LxVec* a, Lexeme x){
    if (a->n==a->cap){ size_t nc=a->cap? a->cap*2:128; Lexeme* nv=(Lexeme*)realloc(a->v,nc*sizeof(Lexeme)); if(!nv) return 0; a->v=nv; a->cap=nc; }
    a->v[a->n++]=x; return 1;
}
static void lxvec_free(LxVec* a){ for(size_t i=0;i<a->n;i++) free(a->v[i].text); free(a->v); }

static char* slice(const char* s, size_t a, size_t b){
    size_t n=b-a; char* r=(char*)malloc(n+1); if(!r) return NULL; memcpy(r,s+a,n); r[n]=0; return r;
}

static int is_ident_start(int c){ return isalpha(c) || c=='_'; }
static int is_ident_char(int c){ return isalnum(c) || c=='_'; }
static int is_word_char(int c){ return isalnum(c) || c=='_'; }

// Multi-char operators, longest first. Single-char punctuation handled below.
static const char* OPS3[] = {"<<=", ">>=", "..=", "..<", "...", NULL};
static const char* OPS2[] = {"->","=>","==","!=","<=",">=","&&","||","++","--",
                             "<<",">>","+=","-=","*=","/=","%=","&=","|=","^=",
                             "??","?.","..", NULL};
static int op_len(const char* s){
    for (int k=0; OPS3[k]; k++) if (strncmp(s,OPS3[k],3)==0) return 3;
    for (int k=0; OPS2[k]; k++) if (strncmp(s,OPS2[k],2)==0) return 2;
    if (s[0] && strchr("+-*/%=<>&^~|!?:;,.()[]{}@", s[0])) return 1;
    return 0;
}

// Scan a "..." literal starting at s[i]=='"'. Returns index just past the
// closing quote, or 0 if unterminated. This mirrors the compiler lexer's
// read_string exactly: the string ends at the first unescaped '"' seen
// outside any ${...} interpolation, and `\<c>` is a two-character escape.
// Inside a ${...} span (tracked via interp_depth, matching '{'/'}' nesting),
// a '"' or '\"' opens a NESTED string literal rather than ending the outer
// one (#1237: `${id("hi")}` and `${id(\"hi\")}` are both valid Aether).
static size_t scan_quoted(const char* s, size_t i){
    i++; // opening quote
    int interp_depth=0;
    while (s[i]){
        char c=s[i];
        if (c=='$' && s[i+1]=='{'){ interp_depth++; i+=2; continue; }
        if (interp_depth>0 && c=='{'){ interp_depth++; i++; continue; }
        if (interp_depth>0 && c=='}'){ interp_depth--; i++; continue; }
        if (interp_depth>0 && (c=='"' || (c=='\\' && s[i+1]=='"'))){
            if (c=='\\') i++; // drop escaping backslash (opening)
            i++; // opening "
            for(;;){
                if (!s[i]) return 0;
                if (s[i]=='"'){ i++; break; }
                if (s[i]=='\\' && s[i+1]=='"'){ i+=2; break; }
                if (s[i]=='\\'){ if(!s[i+1]) return 0; i+=2; continue; }
                i++;
            }
            continue;
        }
        if (c=='\\'){ if(!s[i+1]) return 0; i+=2; continue; }
        if (c=='"') return i+1;
        i++;
    }
    return 0;
}

// Scan a `<<MARKER ... MARKER` heredoc starting at s[i]=='<' (with s[i+1]=='<'
// and s[i+2] an identifier start). Returns the index just past the closing
// marker, or 0 if unterminated. This mirrors the lexer's close detection: a
// line closes the heredoc only when, after optional leading whitespace at or
// below the shallowest body indent, it is exactly the marker followed by a line
// ending or EOF. The whole span is preserved verbatim by the formatter because
// the body's indentation is semantically significant (the `<<~` auto-dedent).
static size_t scan_heredoc(const char* s, size_t i){
    size_t j=i+2;
    char marker[256]; int mlen=0;
    while ((isalnum((unsigned char)s[j])||s[j]=='_') && mlen<255) marker[mlen++]=s[j++];
    marker[mlen]='\0';
    while (s[j] && s[j]!='\n') j++;          // skip rest of the opening line
    if (s[j]=='\n') j++;
    int min_indent=INT_MAX;
    while (s[j]){
        size_t ws=0; while (s[j+ws]==' '||s[j+ws]=='\t') ws++;
        size_t mpos=j+ws;
        int is_marker=0;
        if (strncmp(s+mpos, marker, (size_t)mlen)==0){
            char after=s[mpos+mlen];
            if (after=='\0'||after=='\n'||(after=='\r'&&s[mpos+mlen+1]=='\n')) is_marker=1;
        }
        if (is_marker && (int)ws<=min_indent) return mpos+mlen;
        int blank=(s[mpos]=='\0'||s[mpos]=='\n'||(s[mpos]=='\r'&&s[mpos+1]=='\n'));
        if (!blank && (int)ws<min_indent) min_indent=(int)ws;
        while (s[j] && s[j]!='\n') j++;
        if (s[j]=='\n') j++; else return 0;  // EOF mid-line, no closing marker
    }
    return 0;
}

static Lexeme* scan(const char* s, size_t* out_n, const char** err){
    LxVec v = {0,0,0};
    size_t i=0; int pending_nl=0, pending_sp=0;
    while (s[i]){
        char c=s[i];
        if (c=='\n'){ pending_nl++; pending_sp=0; i++; continue; }
        if (c==' '||c=='\t'||c=='\r'){ pending_sp=1; i++; continue; }

        Lexeme lx; lx.nl_before=pending_nl; lx.space_before=pending_sp;
        pending_nl=0; pending_sp=0;

        /* A `#line` directive (docs/line-directive.md), alone on its line:
         * kept verbatim and written at column 0, where a generator put it. */
        if (c=='#' && strncmp(s+i,"#line",5)==0 && (v.n==0 || lx.nl_before>0)){
            size_t st=i; while(s[i] && s[i]!='\n') i++;
            size_t e=i; while(e>st && (s[e-1]==' '||s[e-1]=='\t'||s[e-1]=='\r')) e--;
            lx.kind=LX_DIRECTIVE; lx.text=slice(s,st,e);
            if(!lx.text||!lxvec_push(&v,lx)){ if(err)*err="out of memory"; lxvec_free(&v); return NULL; }
            continue;
        }
        if (c=='/' && s[i+1]=='/'){
            size_t st=i; while(s[i] && s[i]!='\n') i++;
            size_t e=i; while(e>st && (s[e-1]==' '||s[e-1]=='\t'||s[e-1]=='\r')) e--;
            lx.kind=LX_LINE_COMMENT; lx.text=slice(s,st,e);
            if(!lx.text||!lxvec_push(&v,lx)){ if(err)*err="out of memory"; lxvec_free(&v); return NULL; }
            continue;
        }
        if (c=='/' && s[i+1]=='*'){
            size_t st=i; i+=2; int closed=0;
            while (s[i]){ if(s[i]=='*'&&s[i+1]=='/'){ i+=2; closed=1; break; } i++; }
            if(!closed){ if(err)*err="unterminated block comment"; lxvec_free(&v); return NULL; }
            lx.kind=LX_BLOCK_COMMENT; lx.text=slice(s,st,i);
            if(!lx.text||!lxvec_push(&v,lx)){ if(err)*err="out of memory"; lxvec_free(&v); return NULL; }
            continue;
        }
        if (c=='"'){
            size_t e=scan_quoted(s,i);
            if(!e){ if(err)*err="unterminated string literal"; lxvec_free(&v); return NULL; }
            lx.kind=LX_TOKEN; lx.text=slice(s,i,e); i=e;
            if(!lx.text||!lxvec_push(&v,lx)){ if(err)*err="out of memory"; lxvec_free(&v); return NULL; }
            continue;
        }
        // Backtick raw identifier `name` (#867): lets a reserved keyword be used
        // as an ordinary name. Preserved verbatim, including the backticks.
        if (c=='`'){
            size_t j=i+1;
            while (isalnum((unsigned char)s[j])||s[j]=='_') j++;
            if (s[j]=='`' && j>i+1){
                j++;
                lx.kind=LX_TOKEN; lx.text=slice(s,i,j); i=j;
                if(!lx.text||!lxvec_push(&v,lx)){ if(err)*err="out of memory"; lxvec_free(&v); return NULL; }
                continue;
            }
            // Not a valid raw identifier; fall through to emit '`' as a lone token.
        }
        // Heredoc `<<MARKER ... MARKER` (the lexer treats `<<` + identifier as a
        // heredoc; `<<`, `<<=`, `<<2` stay operators). Captured whole and verbatim.
        if (c=='<' && s[i+1]=='<' && (is_ident_start((unsigned char)s[i+2]))){
            size_t e=scan_heredoc(s,i);
            if(!e){ if(err)*err="unterminated heredoc"; lxvec_free(&v); return NULL; }
            lx.kind=LX_TOKEN; lx.text=slice(s,i,e); i=e;
            if(!lx.text||!lxvec_push(&v,lx)){ if(err)*err="out of memory"; lxvec_free(&v); return NULL; }
            continue;
        }
        if (is_ident_start((unsigned char)c)){
            size_t st=i; while(is_ident_char((unsigned char)s[i])) i++;
            lx.kind=LX_TOKEN; lx.text=slice(s,st,i);
            if(!lx.text||!lxvec_push(&v,lx)){ if(err)*err="out of memory"; lxvec_free(&v); return NULL; }
            continue;
        }
        if (isdigit((unsigned char)c) || (c=='.' && isdigit((unsigned char)s[i+1]))){
            size_t st=i;
            if (c=='0' && (s[i+1]=='x'||s[i+1]=='X')){
                i+=2; while(isalnum((unsigned char)s[i])||s[i]=='_') i++;
            } else {
                int seen_dot=0;
                while (s[i]){
                    if (isdigit((unsigned char)s[i]) || s[i]=='_'){ i++; continue; }
                    if (s[i]=='.' && !seen_dot && isdigit((unsigned char)s[i+1])){ seen_dot=1; i++; continue; }
                    if ((s[i]=='e'||s[i]=='E') &&
                        (isdigit((unsigned char)s[i+1]) ||
                         ((s[i+1]=='+'||s[i+1]=='-') && isdigit((unsigned char)s[i+2])))){
                        i++; if(s[i]=='+'||s[i]=='-') i++; continue;
                    }
                    break;
                }
                // numeric type suffix (e.g. 5i64), if any: keep it fused to the number
                while (is_ident_char((unsigned char)s[i])) i++;
            }
            lx.kind=LX_TOKEN; lx.text=slice(s,st,i);
            if(!lx.text||!lxvec_push(&v,lx)){ if(err)*err="out of memory"; lxvec_free(&v); return NULL; }
            continue;
        }
        int ol=op_len(s+i);
        if (ol>0){
            lx.kind=LX_TOKEN; lx.text=slice(s,i,i+ol); i+=ol;
            if(!lx.text||!lxvec_push(&v,lx)){ if(err)*err="out of memory"; lxvec_free(&v); return NULL; }
            continue;
        }
        // Unknown byte: preserve as a single-char token rather than drop it.
        lx.kind=LX_TOKEN; lx.text=slice(s,i,i+1); i++;
        if(!lx.text||!lxvec_push(&v,lx)){ if(err)*err="out of memory"; lxvec_free(&v); return NULL; }
    }
    *out_n=v.n; return v.v;
}

// ------------------------------------------------------------- classification
static int eq(const char* s, const char* t){ return strcmp(s,t)==0; }
static int is_open(const char* t){ return eq(t,"(")||eq(t,"[")||eq(t,"{"); }
static int is_close(const char* t){ return eq(t,")")||eq(t,"]")||eq(t,"}"); }
static int is_word_tok(const char* t){ return is_word_char((unsigned char)t[0]) || t[0]=='"' || t[0]=='`'; }

static int in_set(const char* t, const char* const* set){ for(int k=0; set[k]; k++) if(eq(t,set[k])) return 1; return 0; }

static const char* KEYWORDS[] = {
    "actor","main","func","fn","let","var","if","else","for","while","switch",
    "case","default","break","continue","return","defer","builder","match","when",
    "receive","send","spawn_actor","spawn","make","self","state","struct","union",
    "import","as","export","exports","module","message","reply","extern","null",
    "const","in","after","callback","hide","seal","except","try","catch","panic",
    "requires","ensures","true","false","and","or","not","isolate","consume", NULL
};
static const char* VALUE_KEYWORDS[] = { "true","false","null","self", NULL };
/* Keywords the parser also takes as ordinary names (token_is_value_ident in
 * compiler/parser/parser.c, #880): `after - mid` and `return func + 1` are
 * arithmetic on a name, and treating the name as a keyword wrote the
 * operator after it as a prefix one (`after -mid`, #2542). */
static const char* NAME_KEYWORDS[] = { "state","after","func", NULL };
static const char* STMT_KW_BEFORE_PAREN[] = { "if","while","for","switch","match","when","return","catch","in", NULL };
static const char* CALL_KW_BEFORE_PAREN[] = { "spawn","make","isolate","consume", NULL };

static int is_keyword(const char* t){ return in_set(t, KEYWORDS); }
/* An operator that is a prefix one where no value comes before it. */
static int is_prefix_capable(const char* t){
    return eq(t,"-") || eq(t,"+") || eq(t,"~") || eq(t,"*") || eq(t,"&");
}
static int is_value_end(const char* t){
    if (is_close(t)) return 1;
    if (in_set(t, VALUE_KEYWORDS)) return 1;
    if (in_set(t, NAME_KEYWORDS)) return 1;
    if (is_word_tok(t) && !is_keyword(t)) return 1;   // identifiers, numbers, strings
    return 0;
}

/* Does a `[` after `prev` index it or size it, written tight: a value, or
 * the `fn` of an array type `fn[N]` (every other type is a name)? A keyword
 * that ends no value (`return`, `in`) is followed by a literal (#2787). */
static int bracket_follows_operand(const char* prev){
    return is_value_end(prev) || eq(prev,"fn");
}

/* What layout knows of the tokens before `cur` beyond their text: whether
 * the one before `prev` ends a value (is_value_end, or a postfix `!`
 * written tight to a value, `f()!`, #2818), and whether `prev` was written
 * tight to the token before it on its line (#2842). */
typedef struct { int prevprev_value; int prev_tight; } FmtCtx;

// Desired spaces (0/1) before `cur`, given the previous two emitted tokens.
static int spaces_before(const char* prev, const char* prevprev, const char* cur, int cur_had_space,
                         const FmtCtx* cx){
    if (eq(cur,",") || eq(cur,";")) return 0;
    if (eq(cur,".") || eq(cur,"?.")) return 0;
    if (eq(prev,".") || eq(prev,"?.")) return 0;
    if (eq(cur,":")) return 0;
    if (eq(prev,":")) return 1;
    if (eq(prev,"(") || eq(prev,"[")) return 0;
    if (eq(cur,")") || eq(cur,"]")) return 0;
    if (eq(prev,"{")) return eq(cur,"}") ? 0 : 1;
    if (eq(cur,"}")) return 1;
    if (eq(prev,",") || eq(prev,";")) return 1;
    if (eq(prev,"@")) return 0;
    /* A `?` written tight after a name or a `)` / `]` is a type's optional
     * suffix (`int?`, `Shape?`, `fn(int)?`): what follows it is spaced as
     * it would be after the type, so a closure's parameters close as
     * `| o: int? |` as they do as `| s: Shape |` (#2842). */
    if (eq(prev,"?") && cx && cx->prev_tight && prevprev && is_value_end(prevprev))
        return spaces_before(prevprev, NULL, cur, cur_had_space, NULL);
    // `!` (send / not / unwrap) and `?` (optional, ask) are context-ambiguous
    // but purely cosmetic; preserve the author's spacing so we never guess
    // wrong.
    if (eq(cur,"!") || eq(prev,"!")) return cur_had_space ? 1 : 0;
    if (eq(cur,"?") || eq(prev,"?")) return cur_had_space ? 1 : 0;
    // datastar#5: `++`/`--` bind tight to their operand. A POSTFIX increment
    // follows a value (`i++`), and a PREFIX one precedes it (`++i`); either
    // way the operator and its operand are written together, which is how
    // every hand-written Aether source in this tree spells it. Without this
    // the formatter rendered `for (i = 0; i < n; i++)` as `... n; i ++)`,
    // disagreeing with the code it exists to normalise.
    if (eq(cur,"++") || eq(cur,"--")) {
        // `i++` / `x[0]++` -- no space when it follows a value.
        if (prev && is_value_end(prev)) return 0;
        return 1;                       // `n = ++i` keeps the space before it
    }
    if (eq(prev,"++") || eq(prev,"--")) {
        // Prefix form: `++i` binds to what follows. After a postfix use the
        // next token starts something new (`i++; j`), and the `;`/`,` rules
        // above have already returned for those.
        if (prevprev == NULL || !is_value_end(prevprev)) return 0;
        return 1;
    }
    // No space after a unary +/-/~/*/& (prev token was the operator and the
    // token before it does not end a value, so it is prefix, not infix). A
    // postfix `!` ends a value: `f()! + g()!` adds (#2818).
    if (is_prefix_capable(prev) &&
        (prevprev==NULL || !(cx ? cx->prevprev_value : is_value_end(prevprev))))
        return 0;
    if (eq(cur,"(")){
        if (in_set(prev, CALL_KW_BEFORE_PAREN)) return 0;
        /* `or` after a value is the error handler's keyword, and what
         * follows it is the handler, an expression: `x or (y or { 1 })`.
         * Written tight it read as a call of a function `or` (#2818). */
        if (eq(prev,"or") && prevprev && (cx ? cx->prevprev_value : is_value_end(prevprev)))
            return 1;
        if (in_set(prev, STMT_KW_BEFORE_PAREN)) return 1;
        if (is_word_tok(prev) || is_close(prev)) return 0;   // call foo( / chain )(
        return 1;
    }
    if (eq(cur,"[")){
        /* An index follows a value (`a[`, `f()[`, `self[`), an array type's
         * size its element type (`fn[2]`); after any other keyword
         * (`return [`, `in [`) the `[` opens a literal (#2787). */
        if (bracket_follows_operand(prev)) return 0;
        return 1;
    }
    if (eq(cur,"{")) return 1;                               // space before a brace
    // Ranges are written tight: 0..5, x..=y.
    if (eq(cur,"..")||eq(cur,"..=")||eq(cur,"..<")||eq(cur,"...")) return 0;
    if (eq(prev,"..")||eq(prev,"..=")||eq(prev,"..<")||eq(prev,"...")) return 0;
    return 1;   // default: one space (around operators, between words)
}

// Would emitting `a` then `b` with no space between them re-lex as a different
// token boundary (word fusion, or two operators forming a longer one)?
static int would_merge(const char* a, const char* b){
    if (!a[0] || !b[0]) return 0;
    char la=a[strlen(a)-1], fb=b[0];
    if (is_word_char((unsigned char)la) && is_word_char((unsigned char)fb)) return 1;
    char two[3]={la,fb,0};
    for (int k=0; OPS2[k]; k++) if (eq(OPS2[k],two)) return 1;
    return 0;
}

/* A name that can spell a type: an identifier that is not a keyword (a
 * number or a string literal is a word token too, and is not one), or
 * `fn`, the one type that is a keyword: `make([]fn, 2)` (#3081). */
static int is_type_name(const char* t){
    return ((isalpha((unsigned char)t[0]) || t[0]=='_') && !is_keyword(t)) || eq(t,"fn");
}

/* #2316: the type prefixes `[]T` (make's element type) and `[E]T` (an
 * enum-indexed array) are written tight, as the language reference spells
 * them. A `[` that does not follow a value opens a prefix group (after a
 * value it is an index); when the group closes having held nothing or one
 * name, and a type name or `*` comes next, that is a type prefix. An array
 * literal is never followed by a bare type name, and `[x] as T` keeps its
 * space because `as` is a keyword. */
#define FMT_MAX_BRACKETS 256
typedef struct { int prefix; int tokens; int one_name; } FmtBracket;
enum { TP_NONE, TP_CLOSED, TP_STAR };   /* after a prefix `]`, after its `*` */

static char* layout(Lexeme* lex, size_t n){
    Buf out; if(!buf_init(&out)) return NULL;
    if (n==0){ return out.data; }   // empty / whitespace-only input -> empty output
    int depth=0;
    const char* prev=NULL, *prevprev=NULL;   // previous emitted TOKEN texts
    int line_started=0;                       // any code emitted on the current line
    int after_inline_comment=0;               // last emitted was an inline block comment
    FmtBracket brackets[FMT_MAX_BRACKETS];    // open `[` groups, innermost last
    int nbrackets=0;
    int type_prefix=TP_NONE;                  // where the last tokens stand in `[]*T`
    int prev_began_line=0;                    // the previous token was its line's first
    int prev_value=0, prevprev_value=0;       // the previous two tokens end a value
    int prev_tight=0;                         // the previous token was written tight

    for (size_t k=0;k<n;k++){
        Lexeme* L=&lex[k];
        int first=(k==0);
        if (L->kind==LX_DIRECTIVE){
            if (!first) for (int q=0;q<(L->nl_before>=2?2:1);q++) buf_putc(&out,'\n');
            buf_puts(&out, L->text);
            line_started=0; after_inline_comment=0;
            continue;
        }
        int is_closer = (L->kind==LX_TOKEN) &&
                        (eq(L->text,"}")||eq(L->text,")")||eq(L->text,"]"));

        int emit_nl;
        if (first) emit_nl=0;
        else if (L->nl_before==0) emit_nl=0;
        else {
            emit_nl = (L->nl_before>=2) ? 2 : 1;
            if (prev && eq(prev,"{") && !(L->kind==LX_TOKEN && eq(L->text,"}"))) emit_nl=1;
            if (L->kind==LX_TOKEN && eq(L->text,"}")) emit_nl=1;
            if (prev && (eq(prev,"(")||eq(prev,"["))) emit_nl=1;
            if (L->kind==LX_TOKEN && (eq(L->text,")")||eq(L->text,"]"))) emit_nl=1;
        }

        int tight = 0;   /* this token is written with nothing before it on its line */
        if (emit_nl>0){
            for (int q=0;q<emit_nl;q++) buf_putc(&out,'\n');
            int ind=depth - (is_closer?1:0); if(ind<0) ind=0;
            buf_spaces(&out, ind*4);
            line_started=0; after_inline_comment=0;
        } else if (!first){
            int sp;
            if (L->kind!=LX_TOKEN){
                sp = line_started ? 1 : 0;                 // inline comment
            } else if (after_inline_comment){
                sp = 1;                                     // token after inline block comment
            } else if (prev){
                FmtCtx cx = { prevprev_value, prev_tight };
                sp = spaces_before(prev, prevprev, L->text, L->space_before, &cx);
                if (type_prefix==TP_CLOSED && (is_type_name(L->text) || eq(L->text,"*")))
                    sp = 0;                             // `[]int`, `[Dir]string`, `[]*Node`
                if (type_prefix==TP_STAR && is_type_name(L->text))
                    sp = 0;                             // the `Node` of `[]*Node`
                /* An operator that begins a line is a prefix one: the
                 * parser never continues an expression with an operator on
                 * a new line (operator_starts_newline), so it starts a
                 * statement, whatever ended the line before. The pointer
                 * type of `*Node n = ...`, a deref `*p = v`, and a negative
                 * value `-2` a block ends with (#2818). Read as infix after
                 * the previous line's `)` or value, they came out as
                 * `* Node n` and `- 2`. */
                if (prev_began_line && is_prefix_capable(prev)) sp = 0;
                if (sp==0 && would_merge(prev, L->text)) sp=1;
            } else sp=0;
            buf_spaces(&out, sp);
            tight = (L->kind==LX_TOKEN && sp==0 && line_started);
        }

        int began_line = !line_started;
        buf_puts(&out, L->text);

        if (L->kind==LX_TOKEN){
            prev_began_line = began_line;
            if (is_open(L->text)) depth++;
            else if (is_close(L->text)){ depth--; if(depth<0) depth=0; }

            /* Type-prefix tracking (#2316). */
            int next_prefix = TP_NONE;
            if (eq(L->text,"]") && nbrackets>0){
                FmtBracket b = brackets[--nbrackets];
                if (b.prefix && (b.tokens==0 || (b.tokens==1 && b.one_name)))
                    next_prefix = TP_CLOSED;
            } else {
                if (nbrackets>0){
                    FmtBracket* top = &brackets[nbrackets-1];
                    top->tokens++;
                    top->one_name = (top->tokens==1) && is_type_name(L->text);
                }
                if (eq(L->text,"[") && nbrackets<FMT_MAX_BRACKETS){
                    int index = prev && bracket_follows_operand(prev);   /* #2787 */
                    brackets[nbrackets].prefix = !index;
                    brackets[nbrackets].tokens = 0;
                    brackets[nbrackets].one_name = 0;
                    nbrackets++;
                }
                if (type_prefix==TP_CLOSED && eq(L->text,"*")) next_prefix = TP_STAR;
            }
            type_prefix = next_prefix;

            /* A `!` written tight after a value is its postfix unwrap
             * (`f()!`) and ends a value; after anything else it is a
             * prefix `!` or a send. */
            /* #3086: a name written after `@` is an attribute (`@retain`,
             * `@keep`), which ends no value: the `*` after it begins a type,
             * `tail: @retain *StringSeq`, which was written `@retain *
             * StringSeq`. */
            int value = (is_value_end(L->text) && !(prev && eq(prev,"@"))) ||
                        (eq(L->text,"!") && tight && prev_value);
            prevprev_value = prev_value; prev_value = value;
            prev_tight = tight;
            prevprev=prev; prev=L->text;
            after_inline_comment=0;
        } else {
            after_inline_comment = (L->kind==LX_BLOCK_COMMENT && emit_nl==0);
        }
        line_started=1;
    }
    buf_putc(&out,'\n');   // exactly one trailing newline
    return out.data;
}

char* ae_format_source(const char* src, const char** err){
    if (err) *err=NULL;
    if (!src){ if(err)*err="null source"; return NULL; }
    /* #2999: a byte order mark starting the file is no part of its text, so
     * it is not scanned (its bytes fused with the first token) and the
     * formatted text keeps it where it was: formatting changes whitespace
     * only. */
    size_t bom = aether_source_bom_length(src);
    size_t n=0;
    Lexeme* lex=scan(src+bom,&n,err);
    if (!lex && n==0 && err && *err) return NULL;   // scan error
    char* out = layout(lex ? lex : (Lexeme*)"", lex? n : 0);
    if (lex){ for(size_t i=0;i<n;i++) free(lex[i].text); free(lex); }
    if (out && bom){
        size_t len=strlen(out);
        char* with=(char*)malloc(bom+len+1);
        if (with){ memcpy(with,src,bom); memcpy(with+bom,out,len+1); }
        free(out);
        out=with;
    }
    if (!out && err && !*err) *err="out of memory";
    return out;
}

char* ae_format_source_changed(const char* src, int* changed, const char** err){
    char* out=ae_format_source(src,err);
    if (!out){ if(changed)*changed=0; return NULL; }
    if (changed) *changed = (src && strcmp(src,out)!=0) ? 1 : 0;
    return out;
}

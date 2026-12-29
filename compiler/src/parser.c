/* ============================================================
 *  Gampil Programming Language — Recursive Descent Parser
 *  parser.c
 * ============================================================ */

#include "../include/parser.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ── Internal helpers ───────────────────────────────────────── */

static void parser_error(Parser* p, const char* msg) {
    if (!p->had_error) {
        int err_line = p->current.line;
        int err_col = p->current.col;
        const char* src;
        int curr_line = 1;
        const char* line_start;
        int i;

        snprintf(p->error_msg, sizeof(p->error_msg),
                 "Error: %s (got '%s')",
                 msg,
                 p->current.value ? p->current.value
                                  : token_type_str(p->current.type));
        
        fprintf(stderr, "%s\n", p->error_msg);
        fprintf(stderr, "  --> line %d:%d\n", err_line, err_col);
        fprintf(stderr, "   |\n");
        fprintf(stderr, "%3d| ", err_line);
        
        /* Find start of the line */
        src = p->lexer->source;
        while (curr_line < err_line && *src) {
            if (*src == '\n') curr_line++;
            src++;
        }
        
        /* Print the line */
        line_start = src;
        while (*src && *src != '\n') {
            fputc(*src, stderr);
            src++;
        }
        fprintf(stderr, "\n");
        
        /* Print the caret */
        fprintf(stderr, "   | ");
        for (i = 1; i < err_col; i++) {
            /* Handle tabs */
            if (line_start[i-1] == '\t') fputc('\t', stderr);
            else fputc(' ', stderr);
        }
        fprintf(stderr, "^ %s\n", msg);
        fprintf(stderr, "   |\n");
        
        p->had_error = 1;
    }
}

/* Advance to next real token */
static Token advance(Parser* p) {
    token_free(p->current);
    p->current   = p->lookahead;
    p->lookahead = lexer_next(p->lexer);
    return p->current;
}

static int check(Parser* p, TokenType t) { return p->current.type == t; }
static int check2(Parser* p, TokenType t) { return p->lookahead.type == t; }

static int consume(Parser* p, TokenType t, const char* msg) {
    if (p->current.type == t) { advance(p); return 1; }
    parser_error(p, msg);
    return 0;
}

/* Skip blank lines (newline tokens) */
static void skip_newlines(Parser* p) {
    while (check(p, TOK_NEWLINE)) advance(p);
}

/* Check if current token is a type keyword */
static int is_type_tok(TokenType t) {
    switch (t) {
        case TOK_BITOFF: case TOK_BITON:
        case TOK_ASC8:  case TOK_ASC16: case TOK_ASC32: case TOK_ASC64:
        case TOK_NUM8:  case TOK_NUM16: case TOK_NUM32: case TOK_NUM64:
        case TOK_RAT32: case TOK_RAT64: case TOK_RAT128:
        case TOK_FIELD: case TOK_LET:
        case TOK_REG:
            return 1;
        default: return 0;
    }
}

static int can_start_arg(TokenType t) {
    if (is_type_tok(t) && t != TOK_LET) return 1;
    switch (t) {
        case TOK_INT_LIT: case TOK_FLOAT_LIT: case TOK_COMPLEX_LIT:
        case TOK_STR_DOUBLE: case TOK_STR_SINGLE:
        case TOK_TRUE: case TOK_FALSE: case TOK_NIL:
        case TOK_IDENT: case TOK_PRINTF: case TOK_PRINTN: case TOK_PRINT:
        case TOK_MALLOC: case TOK_LPAREN: case TOK_LBRACE: case TOK_AT:
        case TOK_NOT: case TOK_BANG: case TOK_TILDE:
            return 1;
        default: return 0;
    }
}

static int is_python_cast_name(const char* name);

static AstNode* maybe_convert_cast_call(AstNode* call_node) {
    if (call_node->kind == AST_CALL_EXPR && call_node->as.call.callee->kind == AST_IDENT) {
        char* cname = call_node->as.call.callee->as.ident.name;
        AstList* args = call_node->as.call.args;
        if (is_python_cast_name(cname)) {
            call_node->kind = AST_PYCAST_EXPR;
            call_node->as.py_cast.py_type = strdup(cname);
            call_node->as.py_cast.expr = args ? args->node : NULL;
            ast_free(call_node->as.call.callee);
            if (args) free(args);
        } else if (cname[0] == 'z') {
            GampilType t = str_to_gtype(cname + 1);
            if (t != GTYPE_UNKNOWN) {
                AstNode* inner_expr = args ? args->node : NULL;
                ast_free(call_node->as.call.callee);
                if (args) free(args);
                call_node->kind = AST_GACAST_EXPR;
                call_node->as.py_cast.target_type = t;
                call_node->as.py_cast.py_type = NULL;
                call_node->as.py_cast.expr = inner_expr;
            }
        }
    }
    return call_node;
}

/* Forward declarations */
static AstNode* parse_stmt(Parser* p);
static AstNode* parse_block(Parser* p);
static AstNode* parse_expr(Parser* p);
static GampilType parse_type_spec(Parser* p, int* is_pointer, int* array_sizes, int* num_dims);

/* ── Parser constructor ─────────────────────────────────────── */

static int is_python_cast_name(const char* name) {
    static const char* py_casts[] = {
        "int", "float", "str", "list", "set", "tuple", "dict",
        "frozenset", "bool", "complex", "bytes", "bytearray",
        "range", "type", NULL
    };
    int i;
    for (i = 0; py_casts[i]; i++) {
        if (strcmp(name, py_casts[i]) == 0) return 1;
    }
    return 0;
}

Parser* parser_new(Lexer* lexer) {
    Parser* p = (Parser*)calloc(1, sizeof(Parser));
    p->lexer   = lexer;
    /* Prime the two-token buffer */
    p->current   = lexer_next(lexer);
    p->lookahead = lexer_next(lexer);
    return p;
}

void parser_free(Parser* p) { free(p); }

/* ══════════════════════════════════════════════════════════════
 *  Expression parsing  (Pratt / precedence-climbing)
 * ══════════════════════════════════════════════════════════════ */

static int get_unary_prec(TokenType t) {
    switch (t) {
        case TOK_NOT: case TOK_BANG: case TOK_TILDE: case TOK_MINUS:
            return 14;
        default: return -1;
    }
}


static int get_binary_prec(TokenType t) {
    switch (t) {
        case TOK_OR:      return 1;
        case TOK_AND:     return 2;
        case TOK_PIPE:    return 3;
        case TOK_DPIPE:   return 4;
        case TOK_AMP:     return 5;
        case TOK_EQ:
        case TOK_NEQ:     return 6;
        case TOK_LT: case TOK_GT: case TOK_LTE: case TOK_GTE: return 7;
        case TOK_LSHIFT:
        case TOK_RSHIFT:  return 8;
        case TOK_PLUS:
        case TOK_MINUS:   return 9;
        case TOK_STAR:
        case TOK_SLASH:
        case TOK_PERCENT: return 10;
        case TOK_CARET:   return 11;  /* right-assoc (handle in loop) */
        default: return -1;
    }
}

/* Primary: literal, ident, call, index, address-of, parens */
static AstNode* parse_primary(Parser* p) {
    int ln = p->current.line, col = p->current.col;

    /* Integer literal */
    if (check(p, TOK_INT_LIT)) {
        AstNode* n = ast_new(AST_INT_LIT, ln, col);
        n->as.int_lit.value = strtoll(p->current.value, NULL, 0);
        advance(p);
        return n;
    }

    /* Float literal */
    if (check(p, TOK_FLOAT_LIT)) {
        AstNode* n = ast_new(AST_FLOAT_LIT, ln, col);
        n->as.float_lit.value = strtod(p->current.value, NULL);
        advance(p);
        return n;
    }

    /* String literals */
    if (check(p, TOK_STR_DOUBLE) || check(p, TOK_STR_SINGLE)) {
        AstNode* n = ast_new(AST_STR_LIT, ln, col);
        char* val = p->current.value;
        char delim = check(p, TOK_STR_DOUBLE) ? '"' : '\'';
        int is_triple = 0;
        char* prefix = NULL;
        
        char* q = strchr(val, delim);
        if (q) {
            int len;
            if (q > val) {
                prefix = (char*)malloc(q - val + 1);
                memcpy(prefix, val, q - val);
                prefix[q - val] = '\0';
            }
            if (q[1] == delim && q[2] == delim) {
                is_triple = 1;
                q += 3;
            } else {
                q += 1;
            }
            
            len = strlen(q);
            if (is_triple && len >= 3) {
                q[len-3] = '\0';
            } else if (!is_triple && len >= 1) {
                q[len-1] = '\0';
            }
            n->as.str_lit.value = strdup(q);
        } else {
            n->as.str_lit.value = strdup(val);
        }
        n->as.str_lit.prefix = prefix;
        n->as.str_lit.delim = delim;
        n->as.str_lit.is_triple = is_triple;
        
        advance(p);
        return n;
    }
    
    /* Complex literal */
    if (check(p, TOK_COMPLEX_LIT)) {
        AstNode* n = ast_new(AST_COMPLEX_LIT, ln, col);
        n->as.complex_lit.value = strdup(p->current.value);
        advance(p);
        return n;
    }

    /* Boolean */
    if (check(p, TOK_TRUE) || check(p, TOK_FALSE)) {
        AstNode* n = ast_new(AST_BOOL_LIT, ln, col);
        n->as.bool_lit.value = check(p, TOK_TRUE) ? 1 : 0;
        advance(p);
        return n;
    }

    /* nil */
    if (check(p, TOK_NIL)) {
        AstNode* n = ast_new(AST_NIL_LIT, ln, col);
        advance(p);
        return n;
    }

    /* else (expression flag) */
    if (check(p, TOK_ELSE)) {
        AstNode* n = ast_new(AST_ELSE_EXPR, ln, col);
        advance(p);
        return n;
    }

    /* Removed Address-of: moved to parse_unary */

    /* malloc <expr> */
    if (check(p, TOK_MALLOC)) {
        AstNode* n;
        advance(p);
        n = ast_new(AST_MALLOC_CALL, ln, col);
        n->as.malloc_call.size_expr = parse_expr(p);
        return n;
    }

    /* type cast / pointer cast: type[] <expr> */
    if (is_type_tok(p->current.type) && p->current.type != TOK_LET) {
        int is_ptr = 0; int arr_szs[4]; int n_dims = 0;
        GampilType gt = parse_type_spec(p, &is_ptr, arr_szs, &n_dims);
        AstNode* n = ast_new(AST_CAST_EXPR, ln, col);
        n->as.cast_expr.target_type = gt;
        n->as.cast_expr.is_pointer = is_ptr;
        n->as.cast_expr.expr = parse_expr(p);
        return n;
    }

    /* Table literal: { ... } */
    if (check(p, TOK_LBRACE)) {
        AstNode* n;
        AstList* elems = NULL;
        advance(p);
        p->in_table_lit++;
        n = ast_new(AST_TABLE_LIT, ln, col);
        while (!check(p, TOK_RBRACE) && !check(p, TOK_EOF)) {
            skip_newlines(p);
            if (check(p, TOK_RBRACE)) break;
            /* Could be a var_decl element (let id? num16 be 2 or id? num16) */
            if (check(p, TOK_LET) || (check(p, TOK_IDENT) && check2(p, TOK_QUESTION))) {
                AstNode* elem = parse_stmt(p);
                if (elem) elems = astlist_append(elems, elem);
            } else {
                elems = astlist_append(elems, parse_expr(p));
            }
            skip_newlines(p);
            if (check(p, TOK_COMMA)) advance(p);
        }
        consume(p, TOK_RBRACE, "expected '}'");
        p->in_table_lit--;
        n->as.table.elements = elems;
        return n;
    }

    /* Parenthesized expression, cast, malloc, keyword arg, or function call */
    if (check(p, TOK_LPAREN)) {
        int saved_in_call;
        AstNode* inner;
        advance(p);
        saved_in_call = p->in_call_args;
        p->in_call_args = 0;
        /* Keyword arg: (name be value) */
        if (check(p, TOK_IDENT) && check2(p, TOK_BE)) {
            char* kname = strdup(p->current.value);
            AstNode* karg;
            AstNode* target_id;
            advance(p); advance(p);
            karg = ast_new(AST_ASSIGN_STMT, ln, col);
            target_id = ast_new(AST_IDENT, ln, col);
            target_id->as.ident.name = kname;
            karg->as.assign.target_expr = target_id;
            karg->as.assign.op = TOK_BE;
            karg->as.assign.value = parse_expr(p);
            consume(p, TOK_RPAREN, "expected ')'");
            p->in_call_args = saved_in_call;
            return karg;
        }
        inner = parse_expr(p);
        consume(p, TOK_RPAREN, "expected ')'");
        p->in_call_args = saved_in_call;
        return inner;
    }

    /* Nil literal */
    if (check(p, TOK_NIL)) {
        AstNode* n = ast_new(AST_NIL_LIT, ln, col);
        advance(p);
        return n;
    }

    /* Identifiers: may be followed by '.' (field), '[' (index), or space-separated args (call) */
    if (check(p, TOK_IDENT) || check(p, TOK_PRINTF) || check(p, TOK_PRINTN)
        || check(p, TOK_PRINT)) {
        
        AstKind base_call_kind = AST_CALL_EXPR;
        char* name;
        AstNode* n;
        if (check(p, TOK_PRINTF)) base_call_kind = AST_PRINTF_CALL;
        else if (check(p, TOK_PRINTN)) base_call_kind = AST_PRINTN_CALL;
        else if (check(p, TOK_PRINT))  base_call_kind = AST_PRINT_CALL;

        name = p->current.value ? strdup(p->current.value)
                                : strdup(token_type_str(p->current.type));
        advance(p);
        
        n = ast_new(AST_IDENT, ln, col);
        n->as.ident.name = name;
        
        /* Trailing accessors loop: chained .field, [index], or @ (deref) */
        while (check(p, TOK_DOT) || check(p, TOK_LBRACKET) || check(p, TOK_AT)) {
            if (check(p, TOK_DOT)) {
                AstNode* fa;
                advance(p);
                fa = ast_new(AST_FIELD_EXPR, p->current.line, p->current.col);
                fa->as.field_access.object = n;
                if (!check(p, TOK_IDENT)) { parser_error(p, "expected field name"); return n; }
                fa->as.field_access.field  = strdup(p->current.value);
                advance(p);
                n = fa;
            } else if (check(p, TOK_LBRACKET)) {
                AstNode* idx;
                advance(p); /* [ */
                idx = ast_new(AST_INDEX_EXPR, p->current.line, p->current.col);
                idx->as.index.array = n;
                idx->as.index.index = parse_expr(p);
                consume(p, TOK_RBRACKET, "expected ']'");
                n = idx;
            } else if (check(p, TOK_AT)) {
                AstNode* dr;
                advance(p); /* @ */
                dr = ast_new(AST_DEREF, p->current.line, p->current.col);
                dr->as.addr_of.target = n;
                n = dr;
            }
        }

        /* Space-separated / I-expression function call */
        if (!p->in_call_args && can_start_arg(p->current.type)) {
            AstKind call_kind = AST_CALL_EXPR;
            AstNode* call_node;
            AstList* args = NULL;
            int saved_in_call;
            if (n->kind == AST_IDENT && base_call_kind != AST_CALL_EXPR) {
                call_kind = base_call_kind;
            }
            call_node = ast_new(call_kind, ln, col);
            call_node->as.call.callee = n;
            saved_in_call = p->in_call_args;
            p->in_call_args = 1;
            while (can_start_arg(p->current.type)) {
                args = astlist_append(args, parse_expr(p));
            }
            p->in_call_args = saved_in_call;
            call_node->as.call.args = args;
            return maybe_convert_cast_call(call_node);
        }

        return n;
    }

    parser_error(p, "expected expression");
    advance(p); /* recover */
    return NULL;
}

/* Unary prefix */
static AstNode* parse_unary(Parser* p) {
    int ln = p->current.line, col = p->current.col;
    TokenType t = p->current.type;
    if (get_unary_prec(t) >= 0) {
        AstNode* n;
        advance(p);
        n = ast_new(AST_UNARY_EXPR, ln, col);
        n->as.unary.op      = t;
        n->as.unary.operand = parse_unary(p);
        return n;
    }
    if (t == TOK_AT) {
        AstNode* n;
        advance(p);
        n = ast_new(AST_ADDR_OF, ln, col);
        n->as.addr_of.target = parse_unary(p);
        return n;
    }
    return parse_primary(p);
}

/* Binary infix with precedence climbing */
static AstNode* parse_binary(Parser* p, int min_prec) {
    AstNode* left = parse_unary(p);
    while (1) {
        int prec = get_binary_prec(p->current.type);
        int ln, col, next_prec;
        TokenType op;
        AstNode* right;
        AstNode* n;
        if (prec < min_prec) break;
        ln = p->current.line; col = p->current.col;
        op = p->current.type;
        advance(p);
        /* right-assoc for ^ */
        next_prec = (op == TOK_CARET) ? prec : prec + 1;
        right = parse_binary(p, next_prec);
        n     = ast_new(AST_BINARY_EXPR, ln, col);
        n->as.binary.op    = op;
        n->as.binary.left  = left;
        n->as.binary.right = right;
        left = n;
    }
    return left;
}

static AstNode* parse_expr(Parser* p) { return parse_binary(p, 0); }

/* ══════════════════════════════════════════════════════════════
 *  Statement parsing
 * ══════════════════════════════════════════════════════════════ */

/* Parse type + optional [size or empty] → returns pointer/array info */
static GampilType parse_type_spec(Parser* p, int* is_pointer, int* array_sizes, int* num_dims) {
    GampilType gt;
    *is_pointer = 0;
    *num_dims = 0;
    gt = tok_to_gtype(p->current.type);
    advance(p);
    /* Optional [N] for array or [] for pointer. Can be multiple e.g. [][] */
    while (check(p, TOK_LBRACKET)) {
        advance(p);
        if (check(p, TOK_RBRACKET)) {
            (*is_pointer)++; /* empty [] = pointer */
            advance(p);
        } else {
            /* size expression */
            if (check(p, TOK_INT_LIT)) {
                if (*num_dims < 4) {
                    array_sizes[*num_dims] = (int)strtol(p->current.value, NULL, 10);
                    (*num_dims)++;
                }
                advance(p);
            }
            consume(p, TOK_RBRACKET, "expected ']'");
        }
    }
    return gt;
}

/* Parse a single typed var_decl: <name>? <type> */
static AstNode* parse_typed_var_decl(Parser* p, int is_const, int is_global) {
    int ln = p->current.line, col = p->current.col;
    char* name;
    AstNode* n;
    int is_ptr = 0; int arr_szs[4]; int n_dims = 0;
    GampilType gt;
    int i;

    if (!check(p, TOK_IDENT)) {
        parser_error(p, "expected variable name");
        return NULL;
    }
    name = strdup(p->current.value);
    advance(p);
    consume(p, TOK_QUESTION, "expected '?' after variable name");

    n = ast_new(AST_VAR_DECL, ln, col);
    n->as.var_decl.name = name;
    n->as.var_decl.is_const = is_const;
    n->as.var_decl.is_global = is_global;

    /* Special check for (field {types}) */
    if (check(p, TOK_LPAREN) && check2(p, TOK_FIELD)) {
        AstList* fparams = NULL;
        advance(p); advance(p); /* consume '(' and 'field' */
        if (check(p, TOK_LBRACE)) {
            advance(p);
            while (!check(p, TOK_RBRACE) && !check(p, TOK_EOF)) {
                if (is_type_tok(p->current.type)) {
                    int p_is_ptr = 0; int p_arr_szs[4]; int p_n_dims = 0;
                    GampilType pt = parse_type_spec(p, &p_is_ptr, p_arr_szs, &p_n_dims);
                    AstNode* fn = ast_new(AST_VAR_DECL, p->current.line, p->current.col);
                    fn->as.var_decl.type = pt;
                    fn->as.var_decl.is_pointer = p_is_ptr;
                    fn->as.var_decl.num_dims = p_n_dims;
                    for (i = 0; i < p_n_dims; i++) fn->as.var_decl.array_sizes[i] = p_arr_szs[i];
                    fn->as.var_decl.name = strdup("");
                    fparams = astlist_append(fparams, fn);
                } else if (check(p, TOK_IDENT)) {
                    advance(p);
                }
                if (check(p, TOK_COMMA)) advance(p);
            }
            consume(p, TOK_RBRACE, "expected '}'");
        }
        consume(p, TOK_RPAREN, "expected ')'");
        n->as.var_decl.type = GTYPE_FIELD;
        n->as.var_decl.field_params = fparams;
        return n;
    }

    if (!is_type_tok(p->current.type)) {
        parser_error(p, "expected type after '?'");
        return n;
    }
    if (check(p, TOK_REG)) {
        n->as.var_decl.reg_name = p->current.value ? strdup(p->current.value) : NULL;
    }
    gt = parse_type_spec(p, &is_ptr, arr_szs, &n_dims);
    n->as.var_decl.type = gt;
    n->as.var_decl.is_pointer = is_ptr;
    n->as.var_decl.num_dims = n_dims;
    for (i = 0; i < n_dims; i++) n->as.var_decl.array_sizes[i] = arr_szs[i];
    return n;
}

/* Function parameter: ( [let] <name>? <type> [be <default>] ) */
static AstNode* parse_param(Parser* p) {
    int ln = p->current.line, col = p->current.col;
    char* name;
    int is_ptr = 0; int arr_szs[4]; int n_dims = 0;
    GampilType gt;
    AstNode* n;

    consume(p, TOK_LPAREN, "expected '(' around parameter");
    if (check(p, TOK_LET)) advance(p);
    if (!check(p, TOK_IDENT)) { parser_error(p, "expected parameter name"); return NULL; }
    name = strdup(p->current.value);
    advance(p);
    consume(p, TOK_QUESTION, "expected '?' after parameter name");
    if (!is_type_tok(p->current.type)) { parser_error(p, "expected parameter type"); free(name); return NULL; }
    gt = parse_type_spec(p, &is_ptr, arr_szs, &n_dims);
    n = ast_new(AST_PARAM, ln, col);
    n->as.param.type       = gt;
    n->as.param.name       = name;
    n->as.param.is_pointer = is_ptr;
    if (check(p, TOK_BE)) {
        advance(p);
        n->as.param.default_val = parse_expr(p);
    }
    consume(p, TOK_RPAREN, "expected ')' after parameter");
    return n;
}

/* Block: sequence of statements until 'ok' */
static AstNode* parse_block(Parser* p) {
    int ln = p->current.line, col = p->current.col;
    AstNode* block = ast_new(AST_BLOCK, ln, col);
    AstList* stmts = NULL;
    while (!check(p, TOK_OK) && !check(p, TOK_EOF) &&
           !check(p, TOK_BUT) && !check(p, TOK_ELSE)) {
        AstNode* s;
        skip_newlines(p);
        if (check(p, TOK_OK) || check(p, TOK_EOF) ||
            check(p, TOK_BUT) || check(p, TOK_ELSE)) break;
        s = parse_stmt(p);
        if (s) {
            if (s->kind == AST_BLOCK) {
                AstList* item = s->as.block.stmts;
                while (item) {
                    stmts = astlist_append(stmts, item->node);
                    item = item->next;
                }
                free(s);
            } else {
                stmts = astlist_append(stmts, s);
            }
        }
        /* Consume statement-ending newline / semicolon */
        while (check(p, TOK_NEWLINE)) advance(p);
    }
    block->as.block.stmts = stmts;
    return block;
}

/* If-statement with guard clauses */
static AstNode* parse_if_stmt(Parser* p) {
    int ln = p->current.line, col = p->current.col;
    AstNode* n;
    GuardClause* guards = NULL;
    GuardClause* last   = NULL;
    GuardClause* g;

    consume(p, TOK_IF, "expected 'if'");
    n = ast_new(AST_IF_STMT, ln, col);

    /* First guard: condition */
    g = (GuardClause*)calloc(1, sizeof(GuardClause));
    g->is_else_and = 0;
    g->cond        = parse_expr(p);
    consume(p, TOK_COLON, "expected ':' after if condition");
    skip_newlines(p);
    g->body        = parse_block(p);
    guards = last = g;

    /* 'but' chains */
    while (check(p, TOK_BUT)) {
        advance(p); /* consume 'but' */
        skip_newlines(p);
        if (check(p, TOK_OK)) break; /* bare 'but ok' ends */

        g = (GuardClause*)calloc(1, sizeof(GuardClause));

        /* Guard condition is just an expression now; `else` is parsed within parse_expr */
        g->is_else_and = 0;
        g->cond        = parse_expr(p);

        consume(p, TOK_COLON, "expected ':' after guard condition");
        skip_newlines(p);
        g->body = parse_block(p);
        last->next = g;
        last       = g;
    }

    consume(p, TOK_OK, "expected 'ok' to close if");
    n->as.if_stmt.guards = guards;
    return n;
}

/* Redo loop: 3 forms */
static AstNode* parse_redo_loop(Parser* p) {
    int ln = p->current.line, col = p->current.col;
    AstNode* n;
    AstList* arrays = NULL;
    AstList* iters = NULL;

    consume(p, TOK_REDO, "expected 'redo'");
    n = ast_new(AST_REDO_LOOP, ln, col);

    /* redo: ... ok  → infinite / while-sugar */
    if (check(p, TOK_COLON)) {
        advance(p);
        skip_newlines(p);
        /* Check for 'while cond' sugar */
        if (check(p, TOK_WHILE)) {
            advance(p);
            n->as.redo_loop.while_cond = parse_expr(p);
            skip_newlines(p);
        }
        n->as.redo_loop.body = parse_block(p);
        consume(p, TOK_OK, "expected 'ok' to close redo");
        return n;
    }

    /* redo <arrays> [quite] as <iters>: body ok */
    arrays = astlist_append(arrays, parse_expr(p));
    while (check(p, TOK_COMMA)) {
        advance(p);
        arrays = astlist_append(arrays, parse_expr(p));
    }
    n->as.redo_loop.arrays = arrays;

    if (check(p, TOK_QUITE)) {
        advance(p);
        n->as.redo_loop.quite = 1;
    }
    consume(p, TOK_AS, "expected 'as'");

    /* Parse iterator list: [let] <name>[? <type>] */
    while (1) {
        int is_ptr = 0; int arr_szs[4]; int n_dims = 0;
        GampilType gt = GTYPE_DYNAMIC;
        char* name = NULL;
        int iter_ln = p->current.line, iter_col = p->current.col;
        AstNode* iter_node;
        int i;

        if (check(p, TOK_LET)) advance(p);
        if (check(p, TOK_IDENT)) {
            name = strdup(p->current.value);
            advance(p);
            if (check(p, TOK_QUESTION)) {
                advance(p);
                if (!is_type_tok(p->current.type)) {
                    parser_error(p, "expected iterator type after '?'");
                } else {
                    gt = parse_type_spec(p, &is_ptr, arr_szs, &n_dims);
                }
            }
        } else {
            parser_error(p, "expected iterator declaration");
            break;
        }

        iter_node = ast_new(AST_VAR_DECL, iter_ln, iter_col);
        iter_node->as.var_decl.type = gt;
        iter_node->as.var_decl.name = name;
        iter_node->as.var_decl.is_pointer = is_ptr;
        iter_node->as.var_decl.num_dims = n_dims;
        for (i = 0; i < n_dims; i++) iter_node->as.var_decl.array_sizes[i] = arr_szs[i];
        
        iters = astlist_append(iters, iter_node);

        if (check(p, TOK_COMMA)) {
            advance(p);
        } else {
            break;
        }
    }
    n->as.redo_loop.iters = iters;

    consume(p, TOK_COLON, "expected ':' after redo header");
    skip_newlines(p);
    n->as.redo_loop.body = parse_block(p);
    consume(p, TOK_OK, "expected 'ok' to close redo");
    return n;
}

/* Function declaration: define (<name> (<param1>) (<param2>))? <retType>: body ok */
static AstNode* parse_func_decl(Parser* p) {
    int ln = p->current.line, col = p->current.col;
    char* name;
    AstList* params = NULL;
    int is_ptr = 0; int arr_szs[4]; int n_dims = 0;
    GampilType ret;
    AstNode* body;
    AstNode* n;

    consume(p, TOK_DEFINE, "expected 'define'");
    consume(p, TOK_LPAREN, "expected '(' after 'define'");

    if (!check(p, TOK_IDENT)) {
        parser_error(p, "expected function name after '('");
        return NULL;
    }
    name = strdup(p->current.value);
    advance(p);

    while (check(p, TOK_LPAREN)) {
        AstNode* pm = parse_param(p);
        if (pm) params = astlist_append(params, pm);
    }
    consume(p, TOK_RPAREN, "expected ')' after function signature");
    consume(p, TOK_QUESTION, "expected '?' before return type");

    if (!is_type_tok(p->current.type)) {
        parser_error(p, "expected return type after '?'");
        free(name);
        return NULL;
    }
    ret = parse_type_spec(p, &is_ptr, arr_szs, &n_dims);

    consume(p, TOK_COLON, "expected ':' after function signature");
    skip_newlines(p);
    body = parse_block(p);
    consume(p, TOK_OK, "expected 'ok' to close function");

    n = ast_new(AST_FUNC_DECL, ln, col);
    n->as.func_decl.ret_type   = ret;
    n->as.func_decl.name       = name;
    n->as.func_decl.is_pointer = is_ptr;
    n->as.func_decl.params     = params;
    n->as.func_decl.body       = body;
    return n;
}



/* Generic statement dispatcher */
static AstNode* parse_stmt(Parser* p) {
    int ln = p->current.line, col = p->current.col;
    AstNode* expr;
    TokenType ct;
    AstNode* es;

    skip_newlines(p);
    if (check(p, TOK_EOF)) return NULL;

    /* Function declaration: define (<name> ...)? <retType>: ... ok */
    if (check(p, TOK_DEFINE)) return parse_func_decl(p);

    /* 'let' declaration or assignment:
       1) let <name>? <type> [be | equal | be equalTo] <val>
       2) let <target_expr> [op]be <val>
       3) let <t1>, <t2> be <v1>, <v2> */
    if (check(p, TOK_LET)) {
        AstNode* let_expr;
        TokenType let_ct;
        advance(p); /* consume 'let' */
        if (check(p, TOK_IDENT) && check2(p, TOK_QUESTION)) {
            AstList* targets = NULL;
            AstNode* first_decl = parse_typed_var_decl(p, 0, 0);
            int target_count = 1;
            int is_const = 0;
            int is_global = 0;
            AstList* values = NULL;
            int val_count = 0;
            AstList* t;
            AstNode* m;

            if (!first_decl) return NULL;
            targets = astlist_append(targets, first_decl);

            while (!p->in_table_lit && check(p, TOK_COMMA)) {
                advance(p);
                if (check(p, TOK_IDENT) && check2(p, TOK_QUESTION)) {
                    AstNode* tn = parse_typed_var_decl(p, 0, 0);
                    if (tn) { targets = astlist_append(targets, tn); target_count++; }
                } else if (check(p, TOK_IDENT)) {
                    AstNode* tn = ast_new(AST_IDENT, p->current.line, p->current.col);
                    tn->as.ident.name = strdup(p->current.value);
                    targets = astlist_append(targets, tn);
                    target_count++;
                    advance(p);
                } else {
                    parser_error(p, "expected variable declaration or identifier after ','");
                    break;
                }
            }

            if (check(p, TOK_BE) || check(p, TOK_EQUAL)) {
                if (check(p, TOK_EQUAL)) {
                    is_const = 1;
                    advance(p);
                } else {
                    advance(p); /* consume 'be' */
                    if (check(p, TOK_EQUALTO)) {
                        is_global = 1;
                        advance(p);
                    }
                }
                values = astlist_append(values, parse_expr(p));
                val_count = 1;
                while (!p->in_table_lit && check(p, TOK_COMMA)) {
                    advance(p);
                    values = astlist_append(values, parse_expr(p));
                    val_count++;
                }
            }

            for (t = targets; t; t = t->next) {
                if (t->node->kind == AST_VAR_DECL) {
                    t->node->as.var_decl.is_const = is_const;
                    t->node->as.var_decl.is_global = is_global;
                }
            }

            if (target_count == 1 && val_count <= 1) {
                first_decl->as.var_decl.initializer = values ? values->node : NULL;
                if (values) free(values);
                free(targets);
                return first_decl;
            }

            m = ast_new(AST_MULTI_ASSIGN, ln, col);
            m->as.multi_assign.targets = targets;
            m->as.multi_assign.values = values;
            return m;
        }

        /* let <expr> [op]be <expr> (assignment or dynamic let or multi-assign) */
        let_expr = parse_expr(p);
        if (!let_expr) return NULL;
        let_ct = p->current.type;

        if (!p->in_table_lit && let_ct == TOK_COMMA) {
            AstList* targets = NULL;
            AstList* values = NULL;
            AstNode* m;
            targets = astlist_append(targets, let_expr);
            while (check(p, TOK_COMMA)) {
                advance(p);
                if (check(p, TOK_IDENT) && check2(p, TOK_QUESTION)) {
                    AstNode* tn = parse_typed_var_decl(p, 0, 0);
                    if (tn) targets = astlist_append(targets, tn);
                } else {
                    targets = astlist_append(targets, parse_expr(p));
                }
            }
            if (check(p, TOK_BE)) {
                advance(p);
                values = astlist_append(values, parse_expr(p));
                while (check(p, TOK_COMMA)) {
                    advance(p);
                    values = astlist_append(values, parse_expr(p));
                }
            } else {
                parser_error(p, "expected 'be' in multi-assignment");
            }
            m = ast_new(AST_MULTI_ASSIGN, let_expr->line, let_expr->col);
            m->as.multi_assign.targets = targets;
            m->as.multi_assign.values = values;
            return m;
        }

        if (let_ct == TOK_BE || let_ct == TOK_EQUAL || let_ct == TOK_PLUS_BE || let_ct == TOK_MINUS_BE ||
            let_ct == TOK_STAR_BE || let_ct == TOK_SLASH_BE || let_ct == TOK_PERCENT_BE ||
            let_ct == TOK_CARET_BE || let_ct == TOK_AMP_BE || let_ct == TOK_PIPE_BE ||
            let_ct == TOK_LSHIFT_BE || let_ct == TOK_RSHIFT_BE) {
            AstNode* n;
            advance(p);
            if (let_ct == TOK_BE && check(p, TOK_EQUALTO)) advance(p);
            n = ast_new(AST_ASSIGN_STMT, let_expr->line, let_expr->col);
            n->as.assign.target_expr = let_expr;
            n->as.assign.op = (let_ct == TOK_EQUAL) ? TOK_BE : let_ct;
            n->as.assign.value = parse_expr(p);
            n->as.assign.from_let = 1;
            return n;
        }

        parser_error(p, "expected 'be' or '?' after 'let'");
        return let_expr;
    }

    /* Typed declaration without 'let': <name>? <type> [, ...] */
    if (check(p, TOK_IDENT) && check2(p, TOK_QUESTION)) {
        AstList* targets = NULL;
        AstNode* first_decl = parse_typed_var_decl(p, 0, 0);
        int target_count = 1;
        AstList* values = NULL;
        int val_count = 0;
        AstNode* m;

        if (!first_decl) return NULL;
        targets = astlist_append(targets, first_decl);

        while (!p->in_table_lit && check(p, TOK_COMMA)) {
            advance(p);
            if (check(p, TOK_IDENT) && check2(p, TOK_QUESTION)) {
                AstNode* tn = parse_typed_var_decl(p, 0, 0);
                if (tn) { targets = astlist_append(targets, tn); target_count++; }
            } else if (check(p, TOK_IDENT)) {
                AstNode* tn = ast_new(AST_IDENT, p->current.line, p->current.col);
                tn->as.ident.name = strdup(p->current.value);
                targets = astlist_append(targets, tn);
                target_count++;
                advance(p);
            } else {
                parser_error(p, "expected variable declaration or identifier after ','");
                break;
            }
        }

        if (check(p, TOK_BE) || check(p, TOK_EQUAL)) {
            int is_const = check(p, TOK_EQUAL);
            int is_global = 0;
            AstList* t;
            advance(p);
            if (!is_const && check(p, TOK_EQUALTO)) { is_global = 1; advance(p); }
            for (t = targets; t; t = t->next) {
                if (t->node->kind == AST_VAR_DECL) {
                    t->node->as.var_decl.is_const = is_const;
                    t->node->as.var_decl.is_global = is_global;
                }
            }
            values = astlist_append(values, parse_expr(p));
            val_count = 1;
            while (!p->in_table_lit && check(p, TOK_COMMA)) {
                advance(p);
                values = astlist_append(values, parse_expr(p));
                val_count++;
            }
        }

        if (target_count == 1 && val_count <= 1) {
            first_decl->as.var_decl.initializer = values ? values->node : NULL;
            if (values) free(values);
            free(targets);
            return first_decl;
        }

        m = ast_new(AST_MULTI_ASSIGN, ln, col);
        m->as.multi_assign.targets = targets;
        m->as.multi_assign.values = values;
        return m;
    }

    /* if-statement */
    if (check(p, TOK_IF)) return parse_if_stmt(p);

    /* redo loop */
    if (check(p, TOK_REDO)) return parse_redo_loop(p);

    /* return */
    if (check(p, TOK_RETURN)) {
        AstNode* n;
        advance(p);
        n = ast_new(AST_RETURN_STMT, ln, col);
        if (!check(p, TOK_NEWLINE) && !check(p, TOK_EOF) && !check(p, TOK_OK))
            n->as.ret.value = parse_expr(p);
        return n;
    }

    /* stop */
    if (check(p, TOK_STOP)) {
        advance(p);
        return ast_new(AST_STOP_STMT, ln, col);
    }

    /* Fallback: assignment or expression statement */
    expr = parse_expr(p);
    if (!expr) return NULL;
    
    ct = p->current.type;
    if (ct == TOK_BE || ct == TOK_PLUS_BE  || ct == TOK_MINUS_BE ||
        ct == TOK_STAR_BE || ct == TOK_SLASH_BE || ct == TOK_PERCENT_BE ||
        ct == TOK_CARET_BE || ct == TOK_AMP_BE  || ct == TOK_PIPE_BE   ||
        ct == TOK_LSHIFT_BE || ct == TOK_RSHIFT_BE) {
        AstNode* n;
        advance(p);
        n = ast_new(AST_ASSIGN_STMT, expr->line, expr->col);
        n->as.assign.target_expr = expr;
        n->as.assign.op = ct;
        n->as.assign.value = parse_expr(p);
        return n;
    }

    es = ast_new(AST_EXPR_STMT, expr->line, expr->col);
    es->as.expr_stmt.expr = expr;
    return es;
}

/* ── Top-level program ──────────────────────────────────────── */

AstNode* parser_parse(Parser* p) {
    AstNode* prog = ast_new(AST_PROGRAM, 1, 1);
    AstList* decls = NULL;

    /* Skip leading header line (the `GAMPIL PROGRAMMING LANGUAGE` backtick string) */
    skip_newlines(p);

    while (!check(p, TOK_EOF)) {
        AstNode* s;
        skip_newlines(p);
        if (check(p, TOK_EOF)) break;
        s = parse_stmt(p);
        if (s) {
            if (s->kind == AST_BLOCK) {
                AstList* item = s->as.block.stmts;
                while (item) {
                    decls = astlist_append(decls, item->node);
                    item = item->next;
                }
                free(s);
            } else {
                decls = astlist_append(decls, s);
            }
        }
        while (check(p, TOK_NEWLINE)) advance(p);
    }

    prog->as.program.decls = decls;
    if (p->had_error) { ast_free(prog); return NULL; }
    return prog;
}

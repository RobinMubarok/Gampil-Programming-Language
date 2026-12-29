/* ============================================================
 *  Gampil Programming Language — C Code Generator
 *  codegen.c
 *
 *  Strategy:
 *   - Static types (num, rat, asc, bitOff/On, field) → pure C output
 *   - Dynamic types (`let`) → call embedded Python runtime via
 *     system("python gampil_runtime.py <snippet_file>")
 * ============================================================ */

#include "../include/codegen.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>

extern char* g_python_cmd;
extern char* g_runtime_path;

/* ── Internal utilities ─────────────────────────────────────── */

static void emit(CodegenCtx* ctx, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vfprintf(ctx->out, fmt, ap);
    va_end(ap);
}

static void emit_indent(CodegenCtx* ctx) {
    int i;
    for (i = 0; i < ctx->indent; i++) fprintf(ctx->out, "    ");
}

static void emit_line(CodegenCtx* ctx, const char* fmt, ...) {
    va_list ap;
    emit_indent(ctx);
    va_start(ap, fmt);
    vfprintf(ctx->out, fmt, ap);
    va_end(ap);
    fprintf(ctx->out, "\n");
}



/* Forward declarations */
static void emit(CodegenCtx* ctx, const char* fmt, ...);
static void gen_node(CodegenCtx* ctx, AstNode* n);
static void gen_expr(CodegenCtx* ctx, AstNode* n);
static int count_list(AstList* lst) {
    int c = 0;
    while (lst) { c++; lst = lst->next; }
    return c;
}
static void gen_block(CodegenCtx* ctx, AstNode* block);

CodegenCtx* codegen_new(FILE* out) {
    CodegenCtx* ctx = (CodegenCtx*)calloc(1, sizeof(CodegenCtx));
    ctx->out        = out;
    ctx->symtable   = symtable_new();
    return ctx;
}

void codegen_free(CodegenCtx* ctx) {
    int i;
    symtable_free(ctx->symtable);
    for (i = 0; i < ctx->py_count; i++) free(ctx->py_snippets[i]);
    free(ctx->py_snippets);
    free(ctx);
}

/* ── Type helpers ───────────────────────────────────────────── */
/* ctype helper (available for future pointer formatting) */

static GampilType infer_type(AstNode* n) {
    if (!n) return GTYPE_VOID;
    switch (n->kind) {
        case AST_INT_LIT:
            if (n->as.int_lit.value >= -2147483648LL && n->as.int_lit.value <= 2147483647LL)
                return GTYPE_NUM32;
            return GTYPE_NUM64;
        case AST_FLOAT_LIT: return GTYPE_RAT64;
        case AST_STR_LIT: return GTYPE_ASC8;
        case AST_BOOL_LIT: return GTYPE_BITON;
        default: return GTYPE_NUM64;
    }
}

/* Generate C type for var_decl or param */
static void emit_type_decl(CodegenCtx* ctx, GampilType t, int is_pointer,
                            int* array_sizes, int num_dims, const char* name, AstNode* decl_node) {
    int i, d, p;
    if (t == GTYPE_DYNAMIC) t = GTYPE_NUM64; /* Treat dynamic as 64-bit int natively */
    if (t == GTYPE_REG) {
        emit(ctx, "register int %s __asm__(\"%s\")", name, (decl_node && decl_node->kind == AST_VAR_DECL && decl_node->as.var_decl.reg_name) ? decl_node->as.var_decl.reg_name : "eax");
        return;
    }
    if (t == GTYPE_FIELD)   {
        AstNode* init;
        emit(ctx, "struct { ");
        init = (decl_node && decl_node->kind == AST_VAR_DECL) ? decl_node->as.var_decl.initializer : NULL;
        if (init && init->kind == AST_TABLE_LIT) {
            AstList* e;
            i = 0;
            for (e = init->as.table.elements; e; e = e->next, i++) {
                AstNode* elem = e->node;
                if (elem->kind == AST_MULTI_ASSIGN && count_list(elem->as.multi_assign.targets) == 1) {
                    elem = elem->as.multi_assign.targets->node;
                }
                if (elem->kind == AST_VAR_DECL) {
                    emit(ctx, "%s", gtype_to_c(elem->as.var_decl.type));
                    for (p = 0; p < elem->as.var_decl.is_pointer; p++) emit(ctx, "*");
                    if (elem->as.var_decl.num_dims > 0) {
                        emit(ctx, " %s", elem->as.var_decl.name);
                        for (d = 0; d < elem->as.var_decl.num_dims; d++) emit(ctx, "[%d]", elem->as.var_decl.array_sizes[d]);
                        emit(ctx, "; ");
                    }
                    else emit(ctx, " %s; ", elem->as.var_decl.name);
                } else {
                    GampilType inferred = infer_type(e->node);
                    emit(ctx, "%s", gtype_to_c(inferred));
                    if (e->node->kind == AST_STR_LIT) emit(ctx, "*");
                    emit(ctx, " _%d; ", i);
                }
            }
        } else if (decl_node && decl_node->kind == AST_VAR_DECL && decl_node->as.var_decl.field_params) {
            AstList* f;
            i = 0;
            for (f = decl_node->as.var_decl.field_params; f; f = f->next, i++) {
                AstNode* fn = f->node;
                emit(ctx, "%s", gtype_to_c(fn->as.var_decl.type));
                for (p = 0; p < fn->as.var_decl.is_pointer; p++) emit(ctx, "*");
                if (fn->as.var_decl.num_dims > 0) {
                    emit(ctx, " _%d", i);
                    for (d = 0; d < fn->as.var_decl.num_dims; d++) emit(ctx, "[%d]", fn->as.var_decl.array_sizes[d]);
                    emit(ctx, "; ");
                }
                else emit(ctx, " _%d; ", i);
            }
        } else {
            emit(ctx, "int _raw; ");
        }
        emit(ctx, "}");
        for (i = 0; i < is_pointer; i++) emit(ctx, "*");
        if (num_dims > 0) {
            emit(ctx, " %s", name);
            for (d = 0; d < num_dims; d++) emit(ctx, "[%d]", array_sizes[d]);
        }
        else emit(ctx, " %s", name);
        return;
    }
    emit(ctx, "%s", gtype_to_c(t));
    for (i = 0; i < is_pointer; i++) emit(ctx, "*");
    
    if (num_dims > 0) {
        emit(ctx, " %s", name);
        for (d = 0; d < num_dims; d++) emit(ctx, "[%d]", array_sizes[d]);
    } else {
        emit(ctx, " %s", name);
    }
}

static int is_asm_instruction(const char* name) {
    static const char* insts[] = {
        "mov", "add", "sub", "mul", "div", "jmp", "cmp", "je", "jne", "jg", "jge", "jl", "jle",
        "push", "pop", "call", "ret", "int", "nop", "inc", "dec", "xor", "or", "and", "shl", "shr", "lea",
        NULL
    };
    int i;
    for (i = 0; insts[i]; i++) {
        if (strcmp(insts[i], name) == 0) return 1;
    }
    return 0;
}

/* ── Python runtime bridge ──────────────────────────────────── */

static void emit_pyruntime_call(CodegenCtx* ctx, const char* snippet) {
    const char* c;
    const char* py_cmd;
    const char* rt_path;
    char esc_rt[2048];
    int i, j;

    /* Write snippet to a temp file and call python runtime */
    emit_indent(ctx);
    emit(ctx, "{\n");
    ctx->indent++;
    emit_line(ctx, "FILE* _pyf = fopen(\"_gampil_pysnip.py\", \"w\");");
    emit_line(ctx, "if (_pyf) {");
    ctx->indent++;
    emit_indent(ctx);
    emit(ctx, "fprintf(_pyf, \"%%s\", ");
    emit(ctx, "\"");
    for (c = snippet; *c; c++) {
        if (*c == '"')  emit(ctx, "\\\"");
        else if (*c == '\n') emit(ctx, "\\n");
        else if (*c == '\\') emit(ctx, "\\\\");
        else fputc(*c, ctx->out);
    }
    emit(ctx, "\");\n");
    emit_line(ctx, "fclose(_pyf);");
    ctx->indent--;
    emit_line(ctx, "}");
    py_cmd = g_python_cmd ? g_python_cmd : "python";
    rt_path = g_runtime_path ? g_runtime_path : "gampil_runtime.py";
    
    /* Escape backslashes for C string literal */
    memset(esc_rt, 0, sizeof(esc_rt));
    j = 0;
    for (i = 0; rt_path[i] && j < 2046; i++) {
        if (rt_path[i] == '\\') {
            esc_rt[j++] = '\\';
            esc_rt[j++] = '\\';
        } else {
            esc_rt[j++] = rt_path[i];
        }
    }
    esc_rt[j] = '\0';
    
    emit_indent(ctx);
    emit(ctx, "const char* _env_py = getenv(\"GAMPIL_PYTHON\");\n");
    emit_indent(ctx);
    emit(ctx, "const char* _py = _env_py ? _env_py : \"%s\";\n", py_cmd);
    emit_indent(ctx);
    emit(ctx, "const char* _env_rt = getenv(\"GAMPIL_RUNTIME\");\n");
    emit_indent(ctx);
    emit(ctx, "const char* _rt = _env_rt ? _env_rt : \"%s\";\n", esc_rt);
    emit_indent(ctx);
    emit(ctx, "char _cmd[2048];\n");
    emit_indent(ctx);
    emit(ctx, "snprintf(_cmd, sizeof(_cmd), \"%%s \\\"%%s\\\" _gampil_pysnip.py\", _py, _rt);\n");
    emit_indent(ctx);
    emit(ctx, "system(_cmd);\n");
    ctx->indent--;
    emit_line(ctx, "}");
}

/* ── Expression generation ──────────────────────────────────── */

static void gen_binary_op(CodegenCtx* ctx, TokenType op) {
    switch (op) {
        case TOK_PLUS:    emit(ctx, "+");  break;
        case TOK_MINUS:   emit(ctx, "-");  break;
        case TOK_STAR:    emit(ctx, "*");  break;
        case TOK_SLASH:   emit(ctx, "/");  break;
        case TOK_PERCENT: emit(ctx, "%%"); break;
        case TOK_CARET:   /* ^ in Gampil = power; C has no native, use pow() */
                          /* we'll handle via emit_pow below */
                          emit(ctx, " /* ^ */ "); break;
        case TOK_LT:      emit(ctx, "<");  break;
        case TOK_GT:      emit(ctx, ">");  break;
        case TOK_LTE:     emit(ctx, "<="); break;
        case TOK_GTE:     emit(ctx, ">="); break;
        case TOK_EQ:      emit(ctx, "=="); break;
        case TOK_NEQ:     emit(ctx, "!="); break;
        case TOK_AND:     emit(ctx, "&&"); break;
        case TOK_OR:      emit(ctx, "||"); break;
        case TOK_AMP:     emit(ctx, "&");  break;
        case TOK_PIPE:    emit(ctx, "|");  break;
        case TOK_DPIPE:   emit(ctx, "^");  break; /* XOR */
        case TOK_LSHIFT:  emit(ctx, "<<"); break;
        case TOK_RSHIFT:  emit(ctx, ">>"); break;
        default: emit(ctx, "/*op?*/"); break;
    }
}

/* Check if an identifier is a Python builtin cast name */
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

/* Returns 1 only when an explicit Python cast is present (e.g. int[x], list[{...}]) */
static int expr_has_python_cast(CodegenCtx* ctx, AstNode* n) {
    if (!n) return 0;
    switch (n->kind) {
        case AST_INDEX_EXPR:
            /* Check if this is python_type[expr] — the trigger for Python bridge */
            if (n->as.index.array->kind == AST_IDENT) {
                const char* name = n->as.index.array->as.ident.name;
                /* Only if it's NOT a declared variable (i.e. truly a Python cast) */
                Symbol* s = sym_lookup(ctx->symtable, name);
                if (!s && is_python_cast_name(name)) return 1;
            }
            /* Recurse into sub-expressions */
            return expr_has_python_cast(ctx, n->as.index.array)
                || expr_has_python_cast(ctx, n->as.index.index);
        case AST_GACAST_EXPR:
            return 1; /* Trigger bridge to read back python value to gampil type */
        case AST_PYCAST_EXPR:
            return 1;
        case AST_UNARY_EXPR:
            return expr_has_python_cast(ctx, n->as.unary.operand);
        case AST_BINARY_EXPR:
            return expr_has_python_cast(ctx, n->as.binary.left)
                || expr_has_python_cast(ctx, n->as.binary.right);
        case AST_CALL_EXPR:
        case AST_PRINTF_CALL:
        case AST_PRINT_CALL:
        case AST_PRINTN_CALL: {
            Symbol* s = NULL;
            AstList* arg;
            if (n->kind == AST_CALL_EXPR && n->as.call.callee) {
                if (n->as.call.callee->kind == AST_IDENT) {
                    char* cname = n->as.call.callee->as.ident.name;
                    s = sym_lookup(ctx->symtable, cname);
                    if (!s && !is_asm_instruction(cname)) return 1; /* implicit python call */
                } else {
                    return 0; /* Dynamic higher order call, not implicitly python */
                }
            }
            for (arg = n->as.call.args; arg; arg = arg->next) {
                if (expr_has_python_cast(ctx, arg->node)) return 1;
            }
            return 0;
        }
        case AST_TABLE_LIT: {
            AstList* el;
            for (el = n->as.table.elements; el; el = el->next) {
                if (expr_has_python_cast(ctx, el->node)) return 1;
            }
            return 0;
        }
        default: return 0;
    }
}

static void gen_expr(CodegenCtx* ctx, AstNode* n) {
    if (!n) { emit(ctx, "0"); return; }
    switch (n->kind) {
        case AST_INT_LIT:
            if (n->as.int_lit.value >= -2147483648LL && n->as.int_lit.value <= 2147483647LL)
                emit(ctx, "%lld", n->as.int_lit.value);
            else
                emit(ctx, "%lldLL", n->as.int_lit.value);
            break;
        case AST_FLOAT_LIT:
            emit(ctx, "%g", n->as.float_lit.value);
            break;
        case AST_COMPLEX_LIT: {
            char buf[128];
            int len;
            strncpy(buf, n->as.complex_lit.value, sizeof(buf)-1);
            buf[sizeof(buf)-1] = '\0';
            len = strlen(buf);
            if (len > 0 && (buf[len-1] == 'j' || buf[len-1] == 'J')) {
                buf[len-1] = '\0';
            }
            emit(ctx, "(%s * _Complex_I)", buf);
            break;
        }
        case AST_STR_LIT: {
            /* Check if this is an f-string */
            int is_fstring = 0;
            if (n->as.str_lit.prefix) {
                int i;
                for (i = 0; n->as.str_lit.prefix[i]; i++) {
                    if (n->as.str_lit.prefix[i] == 'f' || n->as.str_lit.prefix[i] == 'F') is_fstring = 1;
                }
            }
            if (is_fstring) {
                const char* src;
                char args_buf[2048];
                int args_len = 0;
                memset(args_buf, 0, sizeof(args_buf));
                /* Native C f-string using GCC statement expression:
                 * ({ char* _fb = malloc(1024); snprintf(_fb, 1024, "fmt", args...); _fb; })
                 * Parse the string value to find {var} interpolations.
                 */
                emit(ctx, "({ char* _fb = (char*)malloc(1024); snprintf(_fb, 1024, \"");
                /* Build format string and collect args */
                src = n->as.str_lit.value;
                while (*src) {
                    if (*src == '{') {
                        char varname[128];
                        int vi = 0;
                        Symbol* vs;
                        src++;
                        /* Extract variable name */
                        while (*src && *src != '}' && vi < 126) {
                            varname[vi++] = *src++;
                        }
                        varname[vi] = '\0';
                        if (*src == '}') src++;
                        /* Look up type in symtable to choose format specifier */
                        vs = sym_lookup(ctx->symtable, varname);
                        if (vs) {
                            switch (vs->type) {
                                case GTYPE_RAT32: case GTYPE_RAT64: case GTYPE_RAT128:
                                    emit(ctx, "%%g"); break;
                                case GTYPE_ASC8: case GTYPE_ASC16: case GTYPE_ASC32: case GTYPE_ASC64:
                                    if (vs->is_pointer) emit(ctx, "%%s");
                                    else emit(ctx, "%%c");
                                    break;
                                case GTYPE_BITON: case GTYPE_BITOFF:
                                    emit(ctx, "%%lld"); break;
                                case GTYPE_NUM8: case GTYPE_NUM16: case GTYPE_NUM32: case GTYPE_NUM64:
                                    emit(ctx, "%%lld"); break;
                                default:
                                    emit(ctx, "%%lld"); break;
                            }
                        } else {
                            /* Unknown var — default to %lld */
                            emit(ctx, "%%lld");
                        }
                        
                        /* Append variable as argument, cast integers to long long to prevent warnings */
                        if (vs && (vs->type == GTYPE_NUM8 || vs->type == GTYPE_NUM16 || vs->type == GTYPE_NUM32 || vs->type == GTYPE_NUM64 || vs->type == GTYPE_BITON || vs->type == GTYPE_BITOFF)) {
                            args_len += snprintf(args_buf + args_len, sizeof(args_buf) - args_len, ", (long long)%s", varname);
                        } else {
                            args_len += snprintf(args_buf + args_len, sizeof(args_buf) - args_len, ", %s", varname);
                        }
                    } else if (*src == '"') {
                        emit(ctx, "\\\"");
                        src++;
                    } else if (*src == '\n') {
                        emit(ctx, "\\n");
                        src++;
                    } else if (*src == '\\') {
                        /* Check for \n escape sequence */
                        if (*(src+1) == 'n') {
                            emit(ctx, "\\n");
                            src += 2;
                        } else {
                            emit(ctx, "\\\\");
                            src++;
                        }
                    } else if (*src == '%') {
                        emit(ctx, "%%%%");
                        src++;
                    } else {
                        fputc(*src, ctx->out);
                        src++;
                    }
                }
                emit(ctx, "\"%s); (void*)_fb; })", args_buf);
            } else {
                const char* c;
                /* Normal string literal */
                emit(ctx, "\"");
                for (c = n->as.str_lit.value; *c; c++) {
                    if (*c == '"') emit(ctx, "\\\"");
                    else if (*c == '\n') emit(ctx, "\\n");
                    else if (*c == '\\') emit(ctx, "\\\\");
                    else fputc(*c, ctx->out);
                }
                emit(ctx, "\"");
            }
            break;
        }
        case AST_BOOL_LIT:
            emit(ctx, "%d", n->as.bool_lit.value);
            break;
        case AST_NIL_LIT:
            emit(ctx, "NULL");
            break;
        case AST_ELSE_EXPR:
            emit(ctx, "_else_flag");
            break;
        case AST_IDENT: {
            Symbol* s = sym_lookup(ctx->symtable, n->as.ident.name);
            if (s && s->is_function) {
                int first = 1;
                AstList* pa;
                emit(ctx, "%s(", n->as.ident.name);
                for (pa = s->func_params; pa; pa = pa->next) {
                    if (!first) emit(ctx, ", ");
                    first = 0;
                    if (pa->node && pa->node->as.param.default_val)
                        gen_expr(ctx, pa->node->as.param.default_val);
                    else
                        emit(ctx, "0");
                }
                emit(ctx, ")");
            } else {
                emit(ctx, "%s", n->as.ident.name);
            }
            break;
        }
        case AST_ADDR_OF:
            emit(ctx, "&");
            gen_expr(ctx, n->as.addr_of.target);
            break;
        case AST_DEREF:
            emit(ctx, "(*(");
            gen_expr(ctx, n->as.addr_of.target);
            emit(ctx, "))");
            break;
        case AST_UNARY_EXPR:
            switch (n->as.unary.op) {
                case TOK_NOT:   emit(ctx, "!"); break;
                case TOK_BANG:  emit(ctx, "!"); break;
                case TOK_TILDE: emit(ctx, "~"); break;
                case TOK_MINUS: emit(ctx, "-"); break;
                default: break;
            }
            emit(ctx, "(");
            gen_expr(ctx, n->as.unary.operand);
            emit(ctx, ")");
            break;
        case AST_BINARY_EXPR:
            if (n->as.binary.op == TOK_CARET) {
                /* Power: pow(left, right) */
                emit(ctx, "(long long)pow((double)(");
                gen_expr(ctx, n->as.binary.left);
                emit(ctx, "), (double)(");
                gen_expr(ctx, n->as.binary.right);
                emit(ctx, "))");
            } else {
                emit(ctx, "(");
                gen_expr(ctx, n->as.binary.left);
                emit(ctx, " ");
                gen_binary_op(ctx, n->as.binary.op);
                emit(ctx, " ");
                gen_expr(ctx, n->as.binary.right);
                emit(ctx, ")");
            }
            break;
        case AST_INDEX_EXPR: {
            int is_field = 0;
            if (n->as.index.array->kind == AST_IDENT) {
                Symbol* s = sym_lookup(ctx->symtable, n->as.index.array->as.ident.name);
                if (s && s->type == GTYPE_FIELD) is_field = 1;
            }
            if (is_field && n->as.index.index->kind == AST_INT_LIT) {
                gen_expr(ctx, n->as.index.array);
                emit(ctx, "._%lld", n->as.index.index->as.int_lit.value);
            } else {
                gen_expr(ctx, n->as.index.array);
                emit(ctx, "[");
                gen_expr(ctx, n->as.index.index);
                emit(ctx, "]");
            }
            break;
        }
        case AST_FIELD_EXPR:
            gen_expr(ctx, n->as.field_access.object);
            emit(ctx, ".%s", n->as.field_access.field);
            break;
        case AST_MALLOC_CALL:
            emit(ctx, "malloc(sizeof(int) * (");
            gen_expr(ctx, n->as.malloc_call.size_expr);
            emit(ctx, "))");
            break;
        case AST_GACAST_EXPR:
            /* Read back the value written by the python bridge */
            if (n->as.py_cast.target_type == GTYPE_RAT32 || n->as.py_cast.target_type == GTYPE_RAT64 || n->as.py_cast.target_type == GTYPE_RAT128) {
                emit(ctx, "({ double _gv = 0.0; FILE* _gf = fopen(\"_gampil_pyout.txt\", \"r\"); if(_gf){ fscanf(_gf, \"%%lf\", &_gv); fclose(_gf); } _gv; })");
            } else {
                emit(ctx, "({ long long _gv = 0; FILE* _gf = fopen(\"_gampil_pyout.txt\", \"r\"); if(_gf){ fscanf(_gf, \"%%lld\", &_gv); fclose(_gf); } _gv; })");
            }
            break;
        case AST_PYCAST_EXPR:
            /* C side initialization is 0 for dynamic variables */
            emit(ctx, "0");
            break;
        case AST_CAST_EXPR: {
            int p;
            emit(ctx, "((");
            emit(ctx, "%s", gtype_to_c(n->as.cast_expr.target_type));
            for (p = 0; p < n->as.cast_expr.is_pointer; p++) emit(ctx, "*");
            emit(ctx, ")(");
            gen_expr(ctx, n->as.cast_expr.expr);
            emit(ctx, "))");
            break;
        }
        case AST_CALL_EXPR: {
            Symbol* func_sym = NULL;
            int is_asm = 0;
            char* cname = NULL;
            
            if (n->as.call.callee && n->as.call.callee->kind == AST_IDENT) {
                cname = n->as.call.callee->as.ident.name;
                func_sym = sym_lookup(ctx->symtable, cname);
                is_asm = (!func_sym) && is_asm_instruction(cname);
            }

            if (!func_sym && !is_asm && cname) {
                emit(ctx, "0"); /* implicit python call evaluated in bridge */
                break;
            }

            if (is_asm) {
                int argc = 0;
                AstList* a;
                for (a = n->as.call.args; a; a = a->next) argc++;
                
                if (argc == 0) {
                    emit(ctx, "__asm__ (\"%s\")", cname);
                } else if (argc == 1) {
                    int is_write = (strcmp(cname, "pop") == 0 || strcmp(cname, "inc") == 0 || strcmp(cname, "dec") == 0);
                    if (is_write) {
                        emit(ctx, "__asm__ (\"%s %%0\" : \"=g\"(", cname);
                        gen_expr(ctx, n->as.call.args->node);
                        emit(ctx, "))");
                    } else {
                        emit(ctx, "__asm__ (\"%s %%0\" : : \"g\"(", cname);
                        gen_expr(ctx, n->as.call.args->node);
                        emit(ctx, "))");
                    }
                } else if (argc == 2) {
                    emit(ctx, "__asm__ (\"%s %%1, %%0\" : \"=g\"(", cname);
                    gen_expr(ctx, n->as.call.args->node);
                    emit(ctx, ") : \"g\"(");
                    gen_expr(ctx, n->as.call.args->next->node);
                    emit(ctx, "))");
                } else {
                    int i;
                    emit(ctx, "__asm__ (\"%s", cname);
                    for (i = 0; i < argc; i++) {
                        emit(ctx, " %%%d%c", i, (i == argc - 1) ? '"' : ',');
                    }
                    emit(ctx, " : \"=g\"(");
                    gen_expr(ctx, n->as.call.args->node);
                    emit(ctx, ")");
                    if (argc > 1) {
                        int first = 1;
                        AstList* a;
                        emit(ctx, " : ");
                        for (a = n->as.call.args->next; a; a = a->next) {
                            if (!first) emit(ctx, ", ");
                            first = 0;
                            emit(ctx, "\"g\"(");
                            gen_expr(ctx, a->node);
                            emit(ctx, ")");
                        }
                    }
                    emit(ctx, ")");
                }
                break;
            }

            if (cname) {
                emit(ctx, "%s(", cname);
            } else {
                emit(ctx, "(");
                gen_expr(ctx, n->as.call.callee);
                emit(ctx, ")(");
            }

            {
            AstList* expected_param = func_sym ? func_sym->func_params : NULL;
            AstList* provided_arg = n->as.call.args;
            int first = 1;
            while (provided_arg || expected_param) {
                if (!first) emit(ctx, ", ");
                first = 0;
                
                if (provided_arg) {
                    if (provided_arg->node->kind == AST_ASSIGN_STMT)
                        gen_expr(ctx, provided_arg->node->as.assign.value);
                    else
                        gen_expr(ctx, provided_arg->node);
                    provided_arg = provided_arg->next;
                } else {
                    if (expected_param->node && expected_param->node->as.param.default_val) {
                        gen_expr(ctx, expected_param->node->as.param.default_val);
                    } else {
                        emit(ctx, "0");
                    }
                }
                
                if (expected_param) expected_param = expected_param->next;
            }
            emit(ctx, ")");
            }
            break;
        }
        case AST_PRINTF_CALL:
        case AST_PRINTN_CALL:
        case AST_PRINT_CALL: {
            int is_printn = (n->kind == AST_PRINTN_CALL);
            int first = 1;
            AstList* a;
            emit(ctx, "printf(");
            for (a = n->as.call.args; a; a = a->next) {
                if (!first) emit(ctx, ", ");
                first = 0;
                if (a->node->kind == AST_ASSIGN_STMT)
                    gen_expr(ctx, a->node->as.assign.value);
                else
                    gen_expr(ctx, a->node);
            }
            if (is_printn) emit(ctx, ", \"\\n\"");
            emit(ctx, ")");
            if (is_printn) {
                /* add newline to format if single string arg */
            }
            break;
        }
        case AST_TABLE_LIT: {
            int first = 1;
            AstList* e;
            emit(ctx, "{");
            for (e = n->as.table.elements; e; e = e->next) {
                AstNode* elem;
                if (!first) emit(ctx, ", ");
                first = 0;
                elem = e->node;
                if (elem->kind == AST_MULTI_ASSIGN && count_list(elem->as.multi_assign.targets) == 1) {
                    elem = elem->as.multi_assign.values->node;
                }
                if (elem->kind == AST_VAR_DECL)
                    gen_expr(ctx, elem->as.var_decl.initializer);
                else
                    gen_expr(ctx, elem);
            }
            emit(ctx, "}");
            break;
        }
        default:
            emit(ctx, "0 /*unsupported expr %d*/", n->kind);
            break;
    }
}

/* ── Statement generation ───────────────────────────────────── */

static void gen_compound_op(CodegenCtx* ctx, TokenType op) {
    switch (op) {
        case TOK_PLUS_BE:    emit(ctx, "+="); break;
        case TOK_MINUS_BE:   emit(ctx, "-="); break;
        case TOK_STAR_BE:    emit(ctx, "*="); break;
        case TOK_SLASH_BE:   emit(ctx, "/="); break;
        case TOK_PERCENT_BE: emit(ctx, "%%="); break;
        case TOK_AMP_BE:     emit(ctx, "&="); break;
        case TOK_PIPE_BE:    emit(ctx, "|="); break;
        case TOK_LSHIFT_BE:  emit(ctx, "<<="); break;
        case TOK_RSHIFT_BE:  emit(ctx, ">>="); break;
        default:             emit(ctx, "="); break;
    }
}

/* ── Python runtime bridge ──────────────────────────────────── */

static void ast_to_python(AstNode* n, char* buf, size_t maxlen) {
    char tmp[256];
    if (!n) { strncat(buf, "None", maxlen); return; }
    switch (n->kind) {
        case AST_INT_LIT: snprintf(tmp, sizeof(tmp), "%lld", n->as.int_lit.value); strncat(buf, tmp, maxlen); break;
        case AST_FLOAT_LIT: snprintf(tmp, sizeof(tmp), "%g", n->as.float_lit.value); strncat(buf, tmp, maxlen); break;
        case AST_COMPLEX_LIT: snprintf(tmp, sizeof(tmp), "%s", n->as.complex_lit.value); strncat(buf, tmp, maxlen); break;
        case AST_STR_LIT:
            snprintf(tmp, sizeof(tmp), "%s%s%c%s%c%s",
                   n->as.str_lit.prefix ? n->as.str_lit.prefix : "",
                   n->as.str_lit.is_triple ? (n->as.str_lit.delim == '"' ? "\"\"" : "''") : "",
                   n->as.str_lit.delim,
                   n->as.str_lit.value,
                   n->as.str_lit.delim,
                   n->as.str_lit.is_triple ? (n->as.str_lit.delim == '"' ? "\"\"" : "''") : "");
            strncat(buf, tmp, maxlen); break;
        case AST_BOOL_LIT: strncat(buf, n->as.bool_lit.value ? "True" : "False", maxlen); break;
        case AST_NIL_LIT: strncat(buf, "None", maxlen); break;
        case AST_IDENT: strncat(buf, n->as.ident.name, maxlen); break;
        case AST_TABLE_LIT: {
            int first = 1;
            AstList* e;
            strncat(buf, "GampilTable(", maxlen);
            for (e = n->as.table.elements; e; e = e->next) {
                if (!first) strncat(buf, ", ", maxlen);
                first = 0;
                if (e->node->kind == AST_VAR_DECL) {
                    snprintf(tmp, sizeof(tmp), "%s=", e->node->as.var_decl.name);
                    strncat(buf, tmp, maxlen);
                    ast_to_python(e->node->as.var_decl.initializer, buf, maxlen);
                } else {
                    ast_to_python(e->node, buf, maxlen);
                }
            }
            strncat(buf, ")", maxlen);
            break;
        }
        case AST_UNARY_EXPR:
            if (n->as.unary.op == TOK_NOT || n->as.unary.op == TOK_BANG) strncat(buf, "not ", maxlen);
            else if (n->as.unary.op == TOK_TILDE) strncat(buf, "~", maxlen);
            else if (n->as.unary.op == TOK_MINUS) strncat(buf, "-", maxlen);
            strncat(buf, "(", maxlen); ast_to_python(n->as.unary.operand, buf, maxlen); strncat(buf, ")", maxlen);
            break;
        case AST_BINARY_EXPR:
            strncat(buf, "(", maxlen);
            ast_to_python(n->as.binary.left, buf, maxlen);
            switch (n->as.binary.op) {
                case TOK_PLUS: strncat(buf, " + ", maxlen); break;
                case TOK_MINUS: strncat(buf, " - ", maxlen); break;
                case TOK_STAR: strncat(buf, " * ", maxlen); break;
                case TOK_SLASH: strncat(buf, " / ", maxlen); break;
                case TOK_PERCENT: strncat(buf, " % ", maxlen); break;
                case TOK_CARET: strncat(buf, " ** ", maxlen); break;
                case TOK_EQ: strncat(buf, " == ", maxlen); break;
                case TOK_NEQ: strncat(buf, " != ", maxlen); break;
                case TOK_LT: strncat(buf, " < ", maxlen); break;
                case TOK_GT: strncat(buf, " > ", maxlen); break;
                case TOK_LTE: strncat(buf, " <= ", maxlen); break;
                case TOK_GTE: strncat(buf, " >= ", maxlen); break;
                case TOK_AND: strncat(buf, " and ", maxlen); break;
                case TOK_OR: strncat(buf, " or ", maxlen); break;
                case TOK_AMP: strncat(buf, " & ", maxlen); break;
                case TOK_PIPE: strncat(buf, " | ", maxlen); break;
                case TOK_DPIPE: strncat(buf, " ^ ", maxlen); break;
                case TOK_LSHIFT: strncat(buf, " << ", maxlen); break;
                case TOK_RSHIFT: strncat(buf, " >> ", maxlen); break;
                default: break;
            }
            ast_to_python(n->as.binary.right, buf, maxlen);
            strncat(buf, ")", maxlen);
            break;
        case AST_CALL_EXPR:
        case AST_PRINTF_CALL:
        case AST_PRINTN_CALL:
        case AST_PRINT_CALL: {
            int first = 1;
            AstList* a;
            if (n->kind == AST_PRINTF_CALL) strncat(buf, "printf", maxlen);
            else if (n->kind == AST_PRINTN_CALL) strncat(buf, "printn", maxlen);
            else if (n->kind == AST_PRINT_CALL) strncat(buf, "print", maxlen);
            else {
                if (n->as.call.callee && n->as.call.callee->kind == AST_IDENT) {
                    strncat(buf, n->as.call.callee->as.ident.name, maxlen);
                } else {
                    strncat(buf, "unknown", maxlen);
                }
            }
            
            strncat(buf, "(", maxlen);
            for (a = n->as.call.args; a; a = a->next) {
                if (!first) strncat(buf, ", ", maxlen);
                first = 0;
                if (a->node->kind == AST_ASSIGN_STMT) {
                    if (a->node->as.assign.target_expr->kind == AST_IDENT) {
                        snprintf(tmp, sizeof(tmp), "%s=", a->node->as.assign.target_expr->as.ident.name);
                        strncat(buf, tmp, maxlen);
                    }
                    ast_to_python(a->node->as.assign.value, buf, maxlen);
                } else {
                    ast_to_python(a->node, buf, maxlen);
                }
            }
            strncat(buf, ")", maxlen);
            break;
        }
        case AST_INDEX_EXPR:
            if (n->as.index.array->kind == AST_IDENT) {
                char* name = n->as.index.array->as.ident.name;
                if (strcmp(name, "set") == 0 || strcmp(name, "list") == 0 || strcmp(name, "tuple") == 0 || strcmp(name, "frozenset") == 0) {
                    strncat(buf, name, maxlen);
                    strncat(buf, "(", maxlen);
                    ast_to_python(n->as.index.index, buf, maxlen);
                    strncat(buf, ")", maxlen);
                    break;
                }
            }
            ast_to_python(n->as.index.array, buf, maxlen);
            strncat(buf, "[", maxlen);
            ast_to_python(n->as.index.index, buf, maxlen);
            strncat(buf, "]", maxlen);
            break;
        case AST_PYCAST_EXPR:
            strncat(buf, n->as.py_cast.py_type, maxlen);
            strncat(buf, "(", maxlen);
            ast_to_python(n->as.py_cast.expr, buf, maxlen);
            strncat(buf, ")", maxlen);
            break;
        case AST_GACAST_EXPR:
            /* Just get the value when casting back to gampil */
            ast_to_python(n->as.py_cast.expr, buf, maxlen);
            break;
        case AST_FIELD_EXPR:
            ast_to_python(n->as.field_access.object, buf, maxlen);
            snprintf(tmp, sizeof(tmp), ".%s", n->as.field_access.field);
            strncat(buf, tmp, maxlen);
            break;
        default: strncat(buf, "None", maxlen); break;
    }
}

static char* build_py_let_snippet(AstNode* n) {
    char buf[4096] = {0};
    snprintf(buf, sizeof(buf), "%s = ", n->as.var_decl.name);
    ast_to_python(n->as.var_decl.initializer, buf, sizeof(buf)-1);
    strncat(buf, "\n", sizeof(buf)-1);
    
    if (n->as.var_decl.initializer && n->as.var_decl.initializer->kind == AST_GACAST_EXPR) {
        strncat(buf, "with open('_gampil_pyout.txt', 'w') as _f:\n", sizeof(buf)-1);
        strncat(buf, "    _f.write(str(", sizeof(buf)-1);
        strncat(buf, n->as.var_decl.name, sizeof(buf)-1);
        strncat(buf, "))\n", sizeof(buf)-1);
    }
    return strdup(buf);
}

static void gen_node(CodegenCtx* ctx, AstNode* n) {
    if (!n) return;

    switch (n->kind) {
        /* ── Variable declaration ─────────────────────────── */
        case AST_VAR_DECL: {
            /* Python bridge only for explicit Python casts in initializer */
            if (n->as.var_decl.initializer && expr_has_python_cast(ctx, n->as.var_decl.initializer)) {
                char* snippet = build_py_let_snippet(n);
                if (ctx->py_count >= ctx->py_cap) {
                    ctx->py_cap = ctx->py_cap == 0 ? 16 : ctx->py_cap * 2;
                    ctx->py_snippets = (char**)realloc(ctx->py_snippets, ctx->py_cap * sizeof(char*));
                }
                ctx->py_snippets[ctx->py_count++] = snippet;
                emit_pyruntime_call(ctx, snippet);
            }

            emit_indent(ctx);
            if (n->as.var_decl.is_const) emit(ctx, "const ");
            emit_type_decl(ctx, n->as.var_decl.type, n->as.var_decl.is_pointer,
                           n->as.var_decl.array_sizes, n->as.var_decl.num_dims, n->as.var_decl.name, n);
            
            if (n->as.var_decl.initializer) {
                emit(ctx, " = ");
                gen_expr(ctx, n->as.var_decl.initializer);
            } else if (n->as.var_decl.num_dims > 0) {
                emit(ctx, " = {0}");
            }
            emit(ctx, ";\n");
            
            sym_declare(ctx->symtable, n->as.var_decl.name,
                        n->as.var_decl.type, n->as.var_decl.is_pointer,
                        n->as.var_decl.array_sizes, n->as.var_decl.num_dims, 0);
            break;
        }

        /* ── Assignment ───────────────────────────────────── */
        case AST_ASSIGN_STMT: {
            emit_indent(ctx);
            if (n->as.assign.from_let && n->as.assign.op == TOK_BE &&
                n->as.assign.target_expr->kind == AST_IDENT) {
                const char* vname = n->as.assign.target_expr->as.ident.name;
                if (!sym_lookup(ctx->symtable, vname)) {
                    emit(ctx, "long long %s = ", vname);
                    gen_expr(ctx, n->as.assign.value);
                    emit(ctx, ";\n");
                    sym_declare(ctx->symtable, vname, GTYPE_DYNAMIC, 0, NULL, 0, 1);
                    break;
                }
            }
            if (n->as.assign.op == TOK_CARET_BE) {
                gen_expr(ctx, n->as.assign.target_expr);
                emit(ctx, " = pow(");
                gen_expr(ctx, n->as.assign.target_expr);
                emit(ctx, ", ");
                gen_expr(ctx, n->as.assign.value);
                emit(ctx, ");\n");
            } else {
                gen_expr(ctx, n->as.assign.target_expr);
                emit(ctx, " ");
                gen_compound_op(ctx, n->as.assign.op);
                emit(ctx, " ");
                gen_expr(ctx, n->as.assign.value);
                emit(ctx, ";\n");
            }
            
            /* Python bridge only for explicit Python casts in value */
            if (n->as.assign.value && expr_has_python_cast(ctx, n->as.assign.value)) {
                char buf[4096] = {0};
                ast_to_python(n->as.assign.target_expr, buf, sizeof(buf)-1);
                strncat(buf, " ", sizeof(buf)-1);
                switch (n->as.assign.op) {
                    case TOK_PLUS_BE: strncat(buf, "+= ", sizeof(buf)-1); break;
                    case TOK_MINUS_BE: strncat(buf, "-= ", sizeof(buf)-1); break;
                    case TOK_STAR_BE: strncat(buf, "*= ", sizeof(buf)-1); break;
                    case TOK_SLASH_BE: strncat(buf, "/= ", sizeof(buf)-1); break;
                    case TOK_PERCENT_BE: strncat(buf, "%= ", sizeof(buf)-1); break;
                    default: strncat(buf, "= ", sizeof(buf)-1); break;
                }
                ast_to_python(n->as.assign.value, buf, sizeof(buf)-1);
                strncat(buf, "\n", sizeof(buf)-1);
                emit_pyruntime_call(ctx, buf);
            }
            break;
        }

        /* ── Multi-Assignment (varmult) ───────────────────── */
        case AST_MULTI_ASSIGN: {
            char unique[64];
            int val_count = 0;
            int target_count = 0;
            AstList* v;
            AstList* t;
            int ti = 0;

            snprintf(unique, sizeof(unique), "_varmult_%d_%d", n->line, n->col);
            for (v = n->as.multi_assign.values; v; v = v->next) val_count++;
            for (t = n->as.multi_assign.targets; t; t = t->next) target_count++;
            
            if (target_count == 1) {
                AstNode* target = n->as.multi_assign.targets->node;
                AstNode* val = (val_count == 1) ? n->as.multi_assign.values->node : NULL;
                
                if (target->kind == AST_VAR_DECL) {
                    target->as.var_decl.initializer = val;
                    gen_node(ctx, target);
                    target->as.var_decl.initializer = NULL; /* Prevent double-free in ast_free */
                } else if (target->kind == AST_IDENT || target->kind == AST_INDEX_EXPR || target->kind == AST_FIELD_EXPR) {
                    AstNode assign = {0};
                    assign.kind = AST_ASSIGN_STMT;
                    assign.line = target->line;
                    assign.col = target->col;
                    assign.as.assign.target_expr = target;
                    assign.as.assign.op = TOK_BE;
                    assign.as.assign.value = val;
                    gen_node(ctx, &assign);
                }
                break;
            }
            
            if (val_count == 1 && target_count > 1) {
                emit_indent(ctx);
                emit(ctx, "%s %s_shared = ", gtype_to_c(infer_type(n->as.multi_assign.values->node)), unique);
                gen_expr(ctx, n->as.multi_assign.values->node);
                emit(ctx, ";\n");
            } else {
                int vi = 0;
                for (v = n->as.multi_assign.values; v; v = v->next, vi++) {
                    emit_indent(ctx);
                    emit(ctx, "%s %s_%d = ", gtype_to_c(infer_type(v->node)), unique, vi);
                    gen_expr(ctx, v->node);
                    emit(ctx, ";\n");
                }
            }
            
            for (t = n->as.multi_assign.targets; t; t = t->next, ti++) {
                AstNode* target = t->node;
                char* tmp_name = (val_count == 1 && target_count > 1) ? "_shared" : NULL;
                char tmp_buf[32];
                if (!tmp_name) {
                    snprintf(tmp_buf, sizeof(tmp_buf), "_%d", (ti < val_count) ? ti : (val_count - 1));
                    tmp_name = tmp_buf;
                }
                
                if (target->kind == AST_VAR_DECL) {
                    emit_indent(ctx);
                    emit_type_decl(ctx, target->as.var_decl.type, target->as.var_decl.is_pointer, target->as.var_decl.array_sizes, target->as.var_decl.num_dims, target->as.var_decl.name, target);
                    if (val_count > 0) {
                        emit(ctx, " = %s%s;\n", unique, tmp_name);
                    } else {
                        emit(ctx, ";\n");
                    }
                    sym_declare(ctx->symtable, target->as.var_decl.name, target->as.var_decl.type, target->as.var_decl.is_pointer, target->as.var_decl.array_sizes, target->as.var_decl.num_dims, 0);
                } else if (target->kind == AST_IDENT) {
                    if (val_count > 0) {
                        emit_indent(ctx);
                        emit(ctx, "%s = %s%s;\n", target->as.ident.name, unique, tmp_name);
                    }
                }
            }
            break;
        }

        /* ── If-statement: Parallel Guard Branching ───────── */
        case AST_IF_STMT: {
            int gi = 0;
            GuardClause* g;
            emit_indent(ctx); emit(ctx, "/* --- Parallel Guard Block --- */\n");
            emit_indent(ctx); emit(ctx, "{\n");
            ctx->indent++;
            emit_line(ctx, "int _else_flag = 1;");
            
            for (g = n->as.if_stmt.guards; g; g = g->next, gi++) {
                emit_indent(ctx);
                emit(ctx, "int _guard%d = (", gi);
                if (g->cond) gen_expr(ctx, g->cond);
                else emit(ctx, "1");
                emit(ctx, ");\n");
                
                emit_line(ctx, "if (_guard%d) _else_flag = 0;", gi);
            }
            
            gi = 0;
            for (g = n->as.if_stmt.guards; g; g = g->next, gi++) {
                emit_indent(ctx); emit(ctx, "if (_guard%d) {\n", gi);
                ctx->indent++;
                gen_block(ctx, g->body);
                ctx->indent--;
                emit_indent(ctx); emit(ctx, "}\n");
            }
            
            ctx->indent--;
            emit_indent(ctx); emit(ctx, "} /* --- end Guard Block --- */\n");
            break;
        }

        /* ── Redo loop ────────────────────────────────────── */
        case AST_REDO_LOOP: {
            /* Case 1: while-sugar  redo: while cond */
            if (n->as.redo_loop.while_cond && !n->as.redo_loop.arrays) {
                emit_indent(ctx); emit(ctx, "while (");
                gen_expr(ctx, n->as.redo_loop.while_cond);
                emit(ctx, ") {\n");
                ctx->indent++;
                gen_block(ctx, n->as.redo_loop.body);
                ctx->indent--;
                emit_indent(ctx); emit(ctx, "}\n");
                break;
            }

            /* Case 2: infinite  redo: ... ok */
            if (!n->as.redo_loop.arrays) {
                emit_indent(ctx); emit(ctx, "while (1) {\n");
                ctx->indent++;
                gen_block(ctx, n->as.redo_loop.body);
                ctx->indent--;
                emit_indent(ctx); emit(ctx, "}\n");
                break;
            }

            /* Case 3: foreach  redo arrs [quite] as iters: */
            {
            int ai = 0;
            AstList* al;
            AstNode* first_arr;
            char first_arr_name[256];
            int first_arr_size = 0;
            char idx_name[64];
            int i_idx = 0;
            AstList* curr_arr;
            AstList* it;

            emit_indent(ctx);
            emit(ctx, "{\n");
            ctx->indent++;
            
            for (al = n->as.redo_loop.arrays; al; al = al->next, ai++) {
                AstNode* arr_expr = al->node;
                if (arr_expr->kind == AST_TABLE_LIT) {
                    int n_elems = 0;
                    AstList* el;
                    GampilType elem_type = GTYPE_NUM64;
                    for (el = arr_expr->as.table.elements; el; el = el->next) n_elems++;
                    if (arr_expr->as.table.elements)
                        elem_type = infer_type(arr_expr->as.table.elements->node);
                        
                    emit_indent(ctx);
                    emit(ctx, "%s _tmp_arr_%d_%d[%d] = ", gtype_to_c(elem_type), n->line, ai, n_elems);
                    gen_expr(ctx, arr_expr);
                    emit(ctx, ";\n");
                }
            }
            
            first_arr = n->as.redo_loop.arrays ? n->as.redo_loop.arrays->node : NULL;
            strcpy(first_arr_name, "unknown");
            if (first_arr) {
                if (first_arr->kind == AST_TABLE_LIT) {
                    int n_elems = 0;
                    AstList* el;
                    for (el = first_arr->as.table.elements; el; el = el->next) n_elems++;
                    first_arr_size = n_elems;
                    sprintf(first_arr_name, "_tmp_arr_%d_0", n->line);
                } else if (first_arr->kind == AST_IDENT) {
                    Symbol* s;
                    strncpy(first_arr_name, first_arr->as.ident.name, sizeof(first_arr_name)-1);
                    first_arr_name[sizeof(first_arr_name)-1] = '\0';
                    s = sym_lookup(ctx->symtable, first_arr_name);
                    if (s && s->num_dims > 0) first_arr_size = s->array_sizes[0];
                }
            }
            
            sprintf(idx_name, "_idx_%d", n->line);
            
            emit_indent(ctx);
            if (first_arr_size > 0) {
                emit(ctx, "for (int %s = 0; %s < %d; %s++) {\n", idx_name, idx_name, first_arr_size, idx_name);
            } else {
                emit(ctx, "for (int %s = 0; %s < (int)(sizeof(%s)/sizeof(%s[0])); %s++) {\n", idx_name, idx_name, first_arr_name, first_arr_name, idx_name);
            }
            ctx->indent++;
            
            curr_arr = n->as.redo_loop.arrays;
            for (it = n->as.redo_loop.iters; it && curr_arr; it = it->next, curr_arr = curr_arr->next, i_idx++) {
                AstNode* iter_var = it->node;
                AstNode* arr_node = curr_arr->node;
                
                char arr_expr_str[256];
                if (arr_node->kind == AST_TABLE_LIT) {
                    sprintf(arr_expr_str, "_tmp_arr_%d_%d", n->line, i_idx);
                } else if (arr_node->kind == AST_IDENT) {
                    strcpy(arr_expr_str, arr_node->as.ident.name);
                } else {
                    strcpy(arr_expr_str, "unknown");
                }
                
                if (iter_var->as.var_decl.type == GTYPE_DYNAMIC) {
                    GampilType elem_type = GTYPE_NUM64;
                    if (arr_node->kind == AST_TABLE_LIT && arr_node->as.table.elements) {
                        elem_type = infer_type(arr_node->as.table.elements->node);
                    } else if (arr_node->kind == AST_IDENT) {
                        Symbol* s = sym_lookup(ctx->symtable, arr_node->as.ident.name);
                        if (s) elem_type = s->type;
                    }
                    
                    /* Declare local C variable for the dynamic iterator */
                    emit_indent(ctx);
                    emit_type_decl(ctx, elem_type, 0, NULL, 0, iter_var->as.var_decl.name, iter_var);
                    emit(ctx, " = %s[%s];\n", arr_expr_str, idx_name);
                } else {
                    emit_indent(ctx);
                    emit_type_decl(ctx, iter_var->as.var_decl.type,
                                   iter_var->as.var_decl.is_pointer,
                                   iter_var->as.var_decl.array_sizes,
                                   iter_var->as.var_decl.num_dims,
                                   iter_var->as.var_decl.name, iter_var);
                    emit(ctx, " = %s[%s];\n", arr_expr_str, idx_name);
                }
            }
            
            gen_block(ctx, n->as.redo_loop.body);
            ctx->indent--;
            emit_indent(ctx); emit(ctx, "}\n");
            
            ctx->indent--;
            emit_indent(ctx); emit(ctx, "}\n");
            }
            break;
        }

        /* ── Return ───────────────────────────────────────── */
        case AST_RETURN_STMT:
            emit_indent(ctx);
            if (n->as.ret.value) {
                emit(ctx, "return ");
                gen_expr(ctx, n->as.ret.value);
                emit(ctx, ";\n");
            } else {
                emit(ctx, "return;\n");
            }
            break;

        /* ── Stop (break) ─────────────────────────────────── */
        case AST_STOP_STMT:
            emit_line(ctx, "break;");
            break;

        /* ── Expression statement ─────────────────────────── */
        case AST_EXPR_STMT: {
            int has_pycast = expr_has_python_cast(ctx, n->as.expr_stmt.expr);
            
            if (has_pycast) {
                char buf[4096] = {0};
                ast_to_python(n->as.expr_stmt.expr, buf, sizeof(buf)-1);
                strncat(buf, "\n", sizeof(buf)-1);
                emit_pyruntime_call(ctx, buf);
            } else {
                /* Execute purely native expression */
                emit_indent(ctx);
                gen_expr(ctx, n->as.expr_stmt.expr);
                emit(ctx, ";\n");
            }
            break;
        }

        /* ── Nested block ─────────────────────────────────── */
        case AST_BLOCK:
            gen_block(ctx, n);
            break;

        /* ── Python runtime statement ─────────────────────── */
        case AST_PYRUNTIME_STMT:
            emit_pyruntime_call(ctx, n->as.pyruntime.snippet);
            break;

        /* ── Function declaration ─────────────────────────── */
        case AST_FUNC_DECL: {
            GampilType ret = n->as.func_decl.ret_type;
            int first = 1;
            AstList* pa;
            emit(ctx, "\n");
            emit_indent(ctx);
            if (ret == GTYPE_BITOFF) emit(ctx, "void");
            else emit(ctx, "%s", gtype_to_c(ret));
            emit(ctx, " %s(", n->as.func_decl.name);

            /* Parameters */
            for (pa = n->as.func_decl.params; pa; pa = pa->next) {
                AstNode* pm = pa->node;
                if (!first) emit(ctx, ", ");
                first = 0;
                emit_type_decl(ctx, pm->as.param.type,
                               pm->as.param.is_pointer, NULL, 0,
                               pm->as.param.name, pm);
            }
            emit(ctx, ") {\n");

            /* Emit default values as assignments at top of body */
            sym_push_scope(ctx->symtable);
            for (pa = n->as.func_decl.params; pa; pa = pa->next) {
                AstNode* pm = pa->node;
                sym_declare(ctx->symtable, pm->as.param.name,
                            pm->as.param.type, pm->as.param.is_pointer, NULL, 0, 0);
                /* Suppress unused parameter warning */
                emit_line(ctx, "(void)%s;", pm->as.param.name);
            }

            ctx->indent++;
            gen_block(ctx, n->as.func_decl.body);
            ctx->indent--;
            sym_pop_scope(ctx->symtable);

            emit_indent(ctx); emit(ctx, "}\n");
            break;
        }

        default:
            emit_indent(ctx);
            emit(ctx, "/* unhandled AST node %d */\n", n->kind);
            break;
    }
}

static void gen_block(CodegenCtx* ctx, AstNode* block) {
    AstList* s;
    if (!block) return;
    sym_push_scope(ctx->symtable);
    for (s = block->as.block.stmts; s; s = s->next)
        gen_node(ctx, s->node);
    sym_pop_scope(ctx->symtable);
}

/* ── Forward-declare all functions (for mutual recursion) ────── */
static void emit_forward_decls(CodegenCtx* ctx, AstNode* program) {
    AstList* d;
    for (d = program->as.program.decls; d; d = d->next) {
        AstNode* n = d->node;
        GampilType ret;
        int first = 1;
        AstList* pa;
        if (!n || n->kind != AST_FUNC_DECL) continue;
        ret = n->as.func_decl.ret_type;
        if (ret == GTYPE_BITOFF) emit(ctx, "void");
        else emit(ctx, "%s", gtype_to_c(ret));
        if (strcmp(n->as.func_decl.name, "algo") == 0) {
            emit(ctx, " _gampil_algo(");
        } else {
            emit(ctx, " %s(", n->as.func_decl.name);
        }
        for (pa = n->as.func_decl.params; pa; pa = pa->next) {
            AstNode* pm = pa->node;
            if (!first) emit(ctx, ", ");
            first = 0;
            emit_type_decl(ctx, pm->as.param.type,
                           pm->as.param.is_pointer, NULL, 0,
                           pm->as.param.name, pm);
        }
        emit(ctx, ");\n");
        sym_declare_func(ctx->symtable, n->as.func_decl.name, ret, n->as.func_decl.params);
    }
}

/* ── Main entry: generate full C file ──────────────────────── */
int codegen_run(CodegenCtx* ctx, AstNode* program) {
    AstNode* main_func = NULL;
    AstList* others    = NULL;
    AstList* d;
    AstList* cur;

    if (!program) return -1;

    /* C file header */
    emit(ctx, "/* Auto-generated by Gampil Compiler */\n");
    emit(ctx, "#include <stdio.h>\n");
    emit(ctx, "#include <stdlib.h>\n");
    emit(ctx, "#include <string.h>\n");
    emit(ctx, "#include <math.h>\n");
    emit(ctx, "#include <complex.h>\n\n");

    /* Forward declare all functions */
    emit(ctx, "/* --- Forward Declarations --- */\n");
    emit_forward_decls(ctx, program);
    emit(ctx, "\n");

    /* Find main function — it must be named 'main' in Gampil */
    for (d = program->as.program.decls; d; d = d->next) {
        AstNode* n = d->node;
        if (!n) continue;
        if (n->kind == AST_FUNC_DECL &&
            strcmp(n->as.func_decl.name, "algo") == 0) {
            main_func = n;
        } else {
            others = astlist_append(others, n);
        }
    }

    /* Generate non-main functions first */
    for (d = others; d; d = d->next) {
        AstNode* n = d->node;
        if (n) gen_node(ctx, n);
    }

    /* Generate main function */
    if (main_func) {
        /* Gampil algo becomes _gampil_algo */
        GampilType ret = main_func->as.func_decl.ret_type;
        int first = 1;
        AstList* pa;
        if (ret == GTYPE_BITOFF) emit(ctx, "\nvoid _gampil_algo(");
        else emit(ctx, "\n%s _gampil_algo(", gtype_to_c(ret));
        
        for (pa = main_func->as.func_decl.params; pa; pa = pa->next) {
            AstNode* pm = pa->node;
            if (!first) emit(ctx, ", ");
            first = 0;
            emit_type_decl(ctx, pm->as.param.type,
                           pm->as.param.is_pointer, NULL, 0,
                           pm->as.param.name, pm);
        }
        emit(ctx, ") {\n");
        ctx->indent++;
        for (pa = main_func->as.func_decl.params; pa; pa = pa->next) {
            AstNode* pm = pa->node;
            emit_line(ctx, "(void)%s;", pm->as.param.name);
        }
        gen_block(ctx, main_func->as.func_decl.body);
        ctx->indent--;
        emit(ctx, "}\n");
        
        /* C main */
        emit(ctx, "\nint main(int argc, char** argv) {\n");
        ctx->indent++;
        emit_line(ctx, "(void)argc;");
        emit_line(ctx, "_gampil_algo((unsigned char**)argv);");
        emit_line(ctx, "return 0;");
        ctx->indent--;
        emit(ctx, "}\n");
    } else {
        /* This should not be reached due to semantic analyzer check, but just in case */
        emit(ctx, "\n#error \"Missing entry function 'algo'\"\n");
    }

    /* Cleanup temp lists */
    cur = others;
    while (cur) { AstList* nx = cur->next; free(cur); cur = nx; }

    return ctx->had_error ? -1 : 0;
}

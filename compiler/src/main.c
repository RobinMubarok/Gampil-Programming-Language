/* ============================================================
 *  Gampil Programming Language — Compiler Entry Point
 *  main.c
 * ============================================================ */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../include/lexer.h"
#include "../include/parser.h"
#include "../include/ast.h"
#include "../include/semantic.h"
#include "../include/codegen.h"

char* g_python_cmd = NULL;
char* g_runtime_path = NULL;
char* g_assembler_cmd = NULL;

#ifdef _WIN32
__declspec(dllimport) unsigned long __stdcall GetModuleFileNameA(void* hModule, char* lpFilename, unsigned long nSize);
#endif

static char* get_runtime_path(void) {
#ifdef _WIN32
    char exe_path[1024] = {0};
    unsigned long len = GetModuleFileNameA(NULL, exe_path, sizeof(exe_path) - 1);
    if (len > 0) {
        char* last_slash = strrchr(exe_path, '\\');
        if (last_slash) {
            char rt[1024];
            *last_slash = '\0';
            if (strlen(exe_path) < 980) {
                sprintf(rt, "%s\\..\\runtime\\gampil_runtime.py", exe_path);
                return strdup(rt);
            }
        }
    }
#endif
    return strdup("../runtime/gampil_runtime.py");
}

static void load_config(void) {
    FILE* f;
    char* env_asm;
    char* env_py;
    char* env_rt;

    g_assembler_cmd = strdup("gcc -o \"{out}\" \"{src}\" -lm -Wall -Wextra");
    g_python_cmd = strdup("python");
    g_runtime_path = get_runtime_path();

    f = fopen("gampil.cfg", "r");
    if (f) {
        char line[256];
        while (fgets(line, sizeof(line), f)) {
            char* eq = strchr(line, '=');
            if (eq) {
                char* k = line;
                char* v = eq + 1;
                char* nl;
                *eq = '\0';
                nl = strchr(v, '\n'); if (nl) *nl = '\0';
                nl = strchr(v, '\r'); if (nl) *nl = '\0';
                if (strcmp(k, "assembler") == 0) { free(g_assembler_cmd); g_assembler_cmd = strdup(v); }
                if (strcmp(k, "python") == 0) { free(g_python_cmd); g_python_cmd = strdup(v); }
                if (strcmp(k, "runtime") == 0) { free(g_runtime_path); g_runtime_path = strdup(v); }
            }
        }
        fclose(f);
    }

    env_asm = getenv("GAMPIL_ASSEMBLER"); if (env_asm) { free(g_assembler_cmd); g_assembler_cmd = strdup(env_asm); }
    env_py = getenv("GAMPIL_PYTHON"); if (env_py) { free(g_python_cmd); g_python_cmd = strdup(env_py); }
    env_rt = getenv("GAMPIL_RUNTIME"); if (env_rt) { free(g_runtime_path); g_runtime_path = strdup(env_rt); }
}

/* ── Usage ──────────────────────────────────────────────────── */
static void print_usage(const char* prog) {
    fprintf(stderr,
        "Gampil Compiler v1.0\n"
        "Usage: %s <input.ga> [options]\n"
        "\n"
        "Options:\n"
        "  -o <output>   Output executable name (default: a.out / a.exe)\n"
        "  -S            Output C source only, do not invoke gcc\n"
        "  -c <file>     Write C source to <file> and compile it\n"
        "  --ast         Print AST and exit (debug)\n"
        "  --tokens      Print all tokens and exit (debug)\n"
        "  --assembler <cmd>  Use custom assembler command (use {src} and {out})\n"
        "  --python <bin>     Use custom python executable\n"
        "  --runtime <path>   Use custom gampil_runtime.py path\n"
        "\n"
        "Examples:\n"
        "  %s src/example.ga -o example\n"
        "  %s src/hello.ga -S          (generates hello.ga.c)\n"
        "\n", prog, prog, prog);
}

/* ── Main ───────────────────────────────────────────────────── */
int main(int argc, char* argv[]) {
    const char* input_file  = NULL;
    const char* output_file = NULL;
    const char* c_file      = NULL;
    int  only_c             = 0;
    int  print_ast          = 0;
    int  print_tokens       = 0;
    int  i;
    char* source;
    Lexer*  lexer;
    Parser* parser;
    AstNode* ast;
    SemanticCtx* sem;
    int sem_result;
    char c_out_path[512];
    FILE* c_out;
    CodegenCtx* cgen;
    int cgen_result;
    char bin_out[512];
    char build_cmd[2048];
    const char* p;
    char* out_ptr;
    int gcc_result;

    if (argc < 2) { print_usage(argv[0]); return 1; }

    load_config();

    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-o") == 0 && i+1 < argc) {
            output_file = argv[++i];
        } else if (strcmp(argv[i], "-S") == 0) {
            only_c = 1;
        } else if (strcmp(argv[i], "-c") == 0 && i+1 < argc) {
            c_file = argv[++i];
        } else if (strcmp(argv[i], "--ast") == 0) {
            print_ast = 1;
        } else if (strcmp(argv[i], "--tokens") == 0) {
            print_tokens = 1;
        } else if (strcmp(argv[i], "--assembler") == 0 && i+1 < argc) {
            free(g_assembler_cmd); g_assembler_cmd = strdup(argv[++i]);
        } else if (strcmp(argv[i], "--python") == 0 && i+1 < argc) {
            free(g_python_cmd); g_python_cmd = strdup(argv[++i]);
        } else if (strcmp(argv[i], "--runtime") == 0 && i+1 < argc) {
            free(g_runtime_path); g_runtime_path = strdup(argv[++i]);
        } else if (argv[i][0] == '-') {
            fprintf(stderr, "Unknown option: %s\n", argv[i]);
            return 1;
        } else {
            input_file = argv[i];
        }
    }

    if (!input_file) { print_usage(argv[0]); return 1; }

    /* Step 1: Read source file */
    source = read_file(input_file);
    if (!source) return 1;

    /* Step 2: Lex tokens (debug mode) */
    if (print_tokens) {
        Lexer* l = lexer_new(source);
        Token t;
        printf("=== TOKENS ===\n");
        while ((t = lexer_next(l)).type != TOK_EOF) {
            printf("[%3d:%2d] %-20s  %s\n",
                   t.line, t.col,
                   token_type_str(t.type),
                   t.value ? t.value : "");
            token_free(t);
        }
        token_free(t);
        lexer_free(l);
        free(source);
        return 0;
    }

    /* Step 3: Parse */
    lexer  = lexer_new(source);
    parser = parser_new(lexer);
    ast    = parser_parse(parser);

    if (!ast) {
        fprintf(stderr, "Compilation failed at parse stage.\n");
        parser_free(parser); lexer_free(lexer); free(source);
        return 1;
    }

    /* Debug: print AST */
    if (print_ast) {
        ast_print(ast, 0);
        ast_free(ast);
        parser_free(parser); lexer_free(lexer); free(source);
        return 0;
    }

    /* Step 4: Semantic analysis */
    sem = semantic_new(source);
    sem_result = semantic_analyze(sem, ast);
    if (sem_result != 0) {
        fprintf(stderr, "Compilation failed at semantic stage.\n");
        semantic_free(sem); ast_free(ast);
        parser_free(parser); lexer_free(lexer); free(source);
        return 1;
    }
    semantic_free(sem);

    /* Step 5: Determine output C file name */
    if (c_file) {
        strncpy(c_out_path, c_file, sizeof(c_out_path)-1);
        c_out_path[sizeof(c_out_path)-1] = '\0';
    } else {
        /* Default: <inputname>.out.c */
        strncpy(c_out_path, input_file, sizeof(c_out_path)-7);
        c_out_path[sizeof(c_out_path)-7] = '\0';
        strcat(c_out_path, ".out.c");
    }

    c_out = fopen(c_out_path, "w");
    if (!c_out) {
        fprintf(stderr, "Error: cannot open output file '%s'\n", c_out_path);
        ast_free(ast); parser_free(parser); lexer_free(lexer); free(source);
        return 1;
    }

    /* Step 6: Code generation */
    cgen = codegen_new(c_out);
    cgen_result = codegen_run(cgen, ast);
    fclose(c_out);
    codegen_free(cgen);
    ast_free(ast);
    parser_free(parser);
    lexer_free(lexer);
    free(source);

    if (cgen_result != 0) {
        fprintf(stderr, "Compilation failed at codegen stage.\n");
        return 1;
    }

    fprintf(stderr, "[gampil] C source written to: %s\n", c_out_path);

    /* Step 7: Invoke gcc (unless -S flag) */
    if (only_c) {
        fprintf(stderr, "[gampil] -S flag: stopping before gcc.\n");
        return 0;
    }

    /* Determine output binary name */
    if (output_file) {
        strncpy(bin_out, output_file, sizeof(bin_out)-1);
        bin_out[sizeof(bin_out)-1] = '\0';
    } else {
        char* dot;
        /* Default: strip .ga from input, use base name */
        strncpy(bin_out, input_file, sizeof(bin_out)-6);
        bin_out[sizeof(bin_out)-6] = '\0';
        /* Remove extension if present */
        dot = strrchr(bin_out, '.');
        if (dot) *dot = '\0';
#ifdef _WIN32
        strncat(bin_out, ".exe", sizeof(bin_out) - strlen(bin_out) - 1);
#endif
    }

    memset(build_cmd, 0, sizeof(build_cmd));
    p = g_assembler_cmd;
    out_ptr = build_cmd;
    while (*p && (out_ptr - build_cmd) < 2000) {
        if (strncmp(p, "{src}", 5) == 0) {
            strcpy(out_ptr, c_out_path);
            out_ptr += strlen(c_out_path);
            p += 5;
        } else if (strncmp(p, "{out}", 5) == 0) {
            strcpy(out_ptr, bin_out);
            out_ptr += strlen(bin_out);
            p += 5;
        } else {
            *out_ptr++ = *p++;
        }
    }
    *out_ptr = '\0';

    fprintf(stderr, "[gampil] Invoking: %s\n", build_cmd);
    gcc_result = system(build_cmd);

    if (gcc_result != 0) {
        fprintf(stderr, "[gampil] gcc failed with code %d.\n", gcc_result);
        return 1;
    }

    fprintf(stderr, "[gampil] Compiled successfully: %s\n", bin_out);
    return 0;
}

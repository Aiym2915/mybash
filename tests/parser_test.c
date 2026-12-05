/* Проверяет грамматику парсера, приоритеты, группировку и некорректный ввод. */
#include "lexer.h"
#include "parser.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef struct {
    const char *input; /* Исходная команда для лексера и парсера. */
    int root_type;     /* Ожидаемый тип верхнего узла AST либо -1 для пустого ввода. */
} ParserCase;

/* Макрос связывает корректную команду с ожидаемым корневым узлом дерева. */
#define VALID(input, type) {input, type}

/* Проверяет успешную грамматику и форму верхнего уровня построенного AST. */
static const ParserCase valid_cases[] = {
    VALID("", -1),
    VALID("echo", AST_COMMAND),
    VALID("echo hello", AST_COMMAND),
    VALID("echo hello world", AST_COMMAND),
    VALID("'echo' hello", AST_COMMAND),
    VALID("echo 'two words'", AST_COMMAND),
    VALID("echo \"two words\"", AST_COMMAND),
    VALID("echo a\\ b", AST_COMMAND),
    VALID("echo ''", AST_COMMAND),
    VALID("echo \"\"", AST_COMMAND),
    VALID("echo a\"b c\"d", AST_COMMAND),
    VALID("<in cat", AST_COMMAND),
    VALID("cat < in", AST_COMMAND),
    VALID("echo hi > out", AST_COMMAND),
    VALID("echo hi >> out", AST_COMMAND),
    VALID("echo hi 2> error", AST_COMMAND),
    VALID("echo hi 2>> error", AST_COMMAND),
    VALID("echo hi 2>&1", AST_COMMAND),
    VALID("echo hi > out 2>&1", AST_COMMAND),
    VALID("echo hi 2>&1 > out", AST_COMMAND),
    VALID("cat 0< in", AST_COMMAND),
    VALID("echo hi 1> out", AST_COMMAND),
    VALID("echo hi 1>> out", AST_COMMAND),
    VALID("echo hi &> out", AST_COMMAND),
    VALID("cat <<< text", AST_COMMAND),
    VALID("cat << END", AST_COMMAND),
    VALID("cat < in > out", AST_COMMAND),
    VALID(">out echo hi", AST_COMMAND),
    VALID("(echo hi)", AST_SUBSHELL),
    VALID("(echo a; echo b)", AST_SUBSHELL),
    VALID("(true)", AST_SUBSHELL),
    VALID("(echo hi) > out", AST_SUBSHELL),
    VALID("a | b", AST_PIPELINE),
    VALID("a | b | c", AST_PIPELINE),
    VALID("a && b", AST_AND),
    VALID("a || b", AST_OR),
    VALID("a && b || c", AST_OR),
    VALID("a || b && c", AST_AND),
    VALID("a; b", AST_LIST),
    VALID("a;b;c", AST_LIST),
    VALID("a &", AST_BACKGROUND),
    VALID("a & b", AST_LIST),
    VALID("a && b &", AST_BACKGROUND),
    VALID("(a; b) &", AST_BACKGROUND),
    VALID("a; b && c", AST_LIST),
    VALID("a || b; c", AST_LIST),
    VALID("a | (b; c)", AST_PIPELINE),
    VALID("(a) | b", AST_PIPELINE),
    VALID("a < in | b > out", AST_PIPELINE),
    VALID("a;", AST_COMMAND),
    VALID("a &", AST_BACKGROUND),
    VALID("a > f < g >> h", AST_COMMAND),
    VALID("(a) < in >> out", AST_SUBSHELL),
    VALID("(a; b) && c", AST_AND),
    VALID("a && (b || c)", AST_AND),
    VALID("a || (b; c) &", AST_BACKGROUND),
    VALID("a\nb", AST_LIST),
    VALID("echo # trailing comment", AST_COMMAND),
    VALID("echo a; # comment\necho b", AST_LIST),
    VALID("a && b || c && d", AST_AND),
    VALID("a | b | c | d", AST_PIPELINE),
    VALID("a ; b ; c ; d", AST_LIST),
    VALID("a & b & c", AST_LIST),
    VALID("(a | b) > out", AST_SUBSHELL),
    VALID("(a && b || c)", AST_SUBSHELL),
    VALID("a < in >> out", AST_COMMAND),
    VALID("echo one\\;two", AST_COMMAND),
};

/* Набор намеренно неполных и запрещённых конструкций, которые парсер обязан отвергать. */
static const char *const invalid_cases[] = {
    ";", "&", "&& a", "|| a", "| a", "a |", "a &&", "a ||",
    "a ; ; b", "a & & b", "a && && b", "a || || b", "a | | b",
    ">", "> out", "a >", "a >>", "a <", "a > ;", "< >",
    "cat <<", "cat <<<", "cat 2>", "cat 2>>", "cat &>",
    "(a", "a)", "()", "( )", "(a b", "(a))", "(a)(b)",
    "(a | )", "( | a)", "a && ; b", "a || ; b", "a; | b",
    "a > out >", "if x", "a; if b", "FOO=bar cmd", "echo $HOME",
    "echo a | | b", "echo a &&& echo b", "(a; b", "a || (b",
    "a <", "a >> out |", "a ; ;", "a & ;",
    "echo hi 3> out", "echo hi 12> out",
    "echo hi 3>> out", "echo hi 12>> out"
};

/* Объединяет лексирование, разбор, проверку ожидания и освобождение результата. */
static int check_input(const char *input, int should_succeed, int root_type)
{
    int count = 0;
    LexerError lexer_error = LEXER_OK;
    Token *tokens = lexer_tokenize(input, &count, &lexer_error);
    if (tokens == NULL) {
        if (should_succeed) {
            fprintf(stderr, "parser accepted-case lexing failed: %s\n", input);
            return 1;
        }
        return 0;
    }

    /* Каждый пример получает независимое состояние парсера с нулевой глубиной. */
    Parser parser = {tokens, 0, NULL, 0, 0};
    ASTNode *tree = parse_tokens(&parser);
    /* Пустой токеновый поток допустим, хотя для него не создаётся узел AST. */
    int is_empty = tokens[0].type == TOKEN_END;
    int accepted = parser.error == NULL && (tree != NULL || is_empty);
    int failed = accepted != should_succeed;
    if (accepted && should_succeed && root_type >= 0
        && (tree == NULL || tree->type != (ASTNodeType)root_type))
        failed = 1;
    if (failed) {
        fprintf(stderr, "parser %s-case mismatch: %s%s%s\n",
                should_succeed ? "valid" : "invalid", input,
                parser.error == NULL ? "" : " (error: ",
                parser.error == NULL ? "" : parser.error);
        if (parser.error != NULL) fputs(")\n", stderr);
    }

    ast_free(tree);
    token_array_free(tokens, count);
    return failed;
}

/* Проверяет левоассоциативную форму цепочек &&/|| и конвейера в дереве. */
static int check_associativity(void)
{
    int failures = 0;
    int count = 0;
    LexerError error = LEXER_OK;
    Token *tokens = lexer_tokenize("a && b || c", &count, &error);
    if (tokens == NULL) return 1;
    Parser parser = {tokens, 0, NULL, 0, 0};
    ASTNode *tree = parse_tokens(&parser);
    if (tree == NULL || tree->type != AST_OR
        || tree->data.binary.left == NULL
        || tree->data.binary.left->type != AST_AND)
        failures++;
    ast_free(tree);
    token_array_free(tokens, count);

    tokens = lexer_tokenize("a | b | c", &count, &error);
    if (tokens == NULL) return failures + 1;
    parser = (Parser){tokens, 0, NULL, 0, 0};
    tree = parse_tokens(&parser);
    if (tree == NULL || tree->type != AST_PIPELINE
        || tree->data.binary.left == NULL
        || tree->data.binary.left->type != AST_PIPELINE)
        failures++;
    ast_free(tree);
    token_array_free(tokens, count);
    return failures;
}

/* Проверяет, что '&' оборачивает только предыдущую команду списка. */
static int check_background_list_shape(void)
{
    int token_count = 0;
    LexerError error = LEXER_OK;
    Token *tokens = lexer_tokenize("a; b &", &token_count, &error);
    if (tokens == NULL) return 1;

    Parser parser = {tokens, 0, NULL, 0, 0};
    ASTNode *tree = parse_tokens(&parser);
    int failed = tree == NULL || tree->type != AST_LIST
        || tree->data.binary.left == NULL
        || tree->data.binary.left->type != AST_COMMAND
        || tree->data.binary.right == NULL
        || tree->data.binary.right->type != AST_BACKGROUND
        || tree->data.binary.right->data.unary.child == NULL
        || tree->data.binary.right->data.unary.child->type != AST_COMMAND;
    ast_free(tree);
    token_array_free(tokens, token_count);
    return failed;
}

/* Перехватывает ast_dump и проверяет типы внешнего и внутреннего редиректов. */
static int check_subshell_redirection_dump(void)
{
    int token_count = 0;
    LexerError error = LEXER_OK;
    Token *tokens = lexer_tokenize("(echo hi > inner) >> outer", &token_count, &error);
    if (tokens == NULL) return 1;

    Parser parser = {tokens, 0, NULL, 0, 0};
    ASTNode *tree = parse_tokens(&parser);
    if (tree == NULL || parser.error != NULL) {
        ast_free(tree);
        token_array_free(tokens, token_count);
        return 1;
    }

    /* Временный файл позволяет сравнить вывод дампа без зависимости от терминала. */
    FILE *capture = tmpfile();
    int saved_stdout = dup(STDOUT_FILENO);
    if (capture == NULL || saved_stdout < 0) {
        if (capture != NULL) fclose(capture);
        if (saved_stdout >= 0) close(saved_stdout);
        ast_free(tree);
        token_array_free(tokens, token_count);
        return 1;
    }
    fflush(stdout);
    if (dup2(fileno(capture), STDOUT_FILENO) < 0) {
        fclose(capture);
        close(saved_stdout);
        ast_free(tree);
        token_array_free(tokens, token_count);
        return 1;
    }
    ast_dump(tree, 0);
    fflush(stdout);
    int restore_failed = dup2(saved_stdout, STDOUT_FILENO) < 0;
    close(saved_stdout);

    char output[1024];
    rewind(capture);
    size_t output_size = fread(output, 1, sizeof(output) - 1, capture);
    output[output_size] = '\0';
    fclose(capture);
    int failed = restore_failed
        || strstr(output, "REDIR APPEND outer") == NULL
        || strstr(output, "REDIR OUTPUT inner") == NULL;
    if (failed) fprintf(stderr, "parser AST dump omitted subshell redirection type\n");

    ast_free(tree);
    token_array_free(tokens, token_count);
    return failed;
}

/* Строит чрезмерно вложенное выражение и проверяет безопасный отказ парсера. */
static int check_nesting_limit(void)
{
    /* Глубина выше установленного лимита должна завершиться синтаксической ошибкой. */
    const size_t nesting = 20000;
    size_t input_size = nesting * 2 + sizeof("true");
    char *input = malloc(input_size);
    if (input == NULL) return 1;
    memset(input, '(', nesting);
    memcpy(input + nesting, "true", sizeof("true") - 1);
    memset(input + nesting + sizeof("true") - 1, ')', nesting);
    input[input_size - 1] = '\0';

    int token_count = 0;
    LexerError error = LEXER_OK;
    Token *tokens = lexer_tokenize(input, &token_count, &error);
    free(input);
    if (tokens == NULL) return 1;

    Parser parser = {tokens, 0, NULL, 0, 0};
    ASTNode *tree = parse_tokens(&parser);
    int failed = parser.error == NULL || tree != NULL;
    if (failed)
        fprintf(stderr, "parser did not reject excessive subshell nesting\n");
    ast_free(tree);
    token_array_free(tokens, token_count);
    return failed;
}

/* Запускает корпус грамматики и отдельные проверки структуры, дампа и глубины AST. */
int main(void)
{
    /* Счётчик позволяет вывести все несовпадения за один запуск. */
    int failures = 0;
    for (size_t i = 0; i < sizeof(valid_cases) / sizeof(valid_cases[0]); i++)
        failures += check_input(valid_cases[i].input, 1, valid_cases[i].root_type);
    for (size_t i = 0; i < sizeof(invalid_cases) / sizeof(invalid_cases[0]); i++)
        failures += check_input(invalid_cases[i], 0, -1);
    /* Эти тесты проверяют не только принятие текста, но и внутреннюю форму AST. */
    failures += check_associativity();
    failures += check_background_list_shape();
    failures += check_subshell_redirection_dump();
    failures += check_nesting_limit();

    size_t grammar_cases = sizeof(valid_cases) / sizeof(valid_cases[0])
        + sizeof(invalid_cases) / sizeof(invalid_cases[0]);
    printf("parser: %zu grammar cases + 5 AST/limit checks, %d failed\n",
           grammar_cases, failures);
    return failures == 0 ? 0 : 1;
}

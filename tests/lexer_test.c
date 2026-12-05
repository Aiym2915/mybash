/* Проверяет по таблице правила лексического разбора и диагностические ошибки. */
#include "lexer.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    const char *input;    /* Исходная строка, передаваемая лексеру. */
    const char *expected; /* Ожидаемая последовательность имён и значений токенов. */
    LexerError error;     /* Ожидаемый результат: успех либо точный код ошибки. */
} LexerCase;

/* Макросы сокращают запись успешных и ошибочных строк тестовой таблицы. */
#define OK(input, expected) {input, expected, LEXER_OK}
#define BAD(input, error) {input, NULL, error}

/* Пустой ввод и операторы проверяют разделение строки на базовые токены. */
static const LexerCase cases[] = {
    OK("", "END:") ,
    OK("   \t", "END:"),
    OK("echo", "WORD:echo;END:"),
    OK("echo hello world", "WORD:echo;WORD:hello;WORD:world;END:"),
    OK("\techo\thello", "WORD:echo;WORD:hello;END:"),
    OK("echo\nnext", "WORD:echo;SEMICOLON:;;WORD:next;END:"),
    OK(";", "SEMICOLON:;;END:"),
    OK("&", "AMP:&;END:"),
    OK("&&", "AND:&&;END:"),
    OK("||", "OR:||;END:"),
    OK("|", "PIPE:|;END:"),
    OK("<", "INPUT:<;END:"),
    OK("<<", "HERE_DOCUMENT:<<;END:"),
    OK("<<<", "HERE_STRING:<<<;END:"),
    OK(">", "OUTPUT:>;END:"),
    OK(">>", "APPEND:>>;END:"),
    /* Эти случаи проверяют файловые перенаправления и порядок их токенов. */
    OK("2>error", "ERR_OUTPUT:2>;WORD:error;END:"),
    OK("2>>error", "ERR_APPEND:2>>;WORD:error;END:"),
    OK("2>&1", "ERR_TO_OUT:2>&1;END:"),
    OK("0<in", "INPUT:0<;WORD:in;END:"),
    OK("1>out", "OUTPUT:1>;WORD:out;END:"),
    OK("0>>out", "APPEND:0>>;WORD:out;END:"),
    OK("1>>out", "APPEND:1>>;WORD:out;END:"),
    OK("&>output", "BOTH_OUTPUT:&>;WORD:output;END:"),
    OK("echo 2>&1 >out",
       "WORD:echo;ERR_TO_OUT:2>&1;OUTPUT:>;WORD:out;END:"),
    OK("()", "LPAREN:(;RPAREN:);END:"),
    OK("a|b&&c||d;e&",
       "WORD:a;PIPE:|;WORD:b;AND:&&;WORD:c;OR:||;"
       "WORD:d;SEMICOLON:;;WORD:e;AMP:&;END:"),
    /* Кавычки снимаются, а пробелы и пустые группы остаются внутри одного аргумента. */
    OK("'a b'", "WORD:a b;END:"),
    OK("\"a b\"", "WORD:a b;END:"),
    OK("a\"b c\"d", "WORD:ab cd;END:"),
    OK("''", "WORD:;END:"),
    OK("\"\"", "WORD:;END:"),
    OK("a''b", "WORD:ab;END:"),
    OK("a\"\"b", "WORD:ab;END:"),
    /* Экранирование защищает оператор и пробел от разделения токена. */
    OK("a\\ b", "WORD:a b;END:"),
    OK("\\|", "WORD:|;END:"),
    OK("\\&", "WORD:&;END:"),
    OK("\\;", "WORD:;;END:"),
    OK("\\<", "WORD:<;END:"),
    OK("\\>", "WORD:>;END:"),
    OK("\\\\", "WORD:\\;END:"),
    OK("\"a\\\"b\"", "WORD:a\"b;END:"),
    OK("\"a\\\\b\"", "WORD:a\\b;END:"),
    OK("\"a\\tb\"", "WORD:a\\tb;END:"),
    OK("'a\\tb'", "WORD:a\\tb;END:"),
    /* '#' начинает комментарий только в начале слова; перевод строки разделяет команды. */
    OK("a#b", "WORD:a#b;END:"),
    OK("# comment", "END:"),
    OK("echo hi # comment", "WORD:echo;WORD:hi;END:"),
    OK("echo a # comment\necho b", "WORD:echo;WORD:a;SEMICOLON:;;WORD:echo;WORD:b;END:"),
    OK("echo \\\nnext", "WORD:echo;WORD:next;END:"),
    OK("\"a\\\nb\"", "WORD:ab;END:"),
    OK("echo >out", "WORD:echo;OUTPUT:>;WORD:out;END:"),
    OK("echo >>out", "WORD:echo;APPEND:>>;WORD:out;END:"),
    OK("echo <in", "WORD:echo;INPUT:<;WORD:in;END:"),
    OK(">out echo hi", "OUTPUT:>;WORD:out;WORD:echo;WORD:hi;END:"),
    OK("(echo x)", "LPAREN:(;WORD:echo;WORD:x;RPAREN:);END:"),
    OK("echo a\n", "WORD:echo;WORD:a;SEMICOLON:;;END:"),
    /* Ошибочные строки должны возвращать конкретную причину, а не частичный массив. */
    BAD("'open", LEXER_UNCLOSED_SINGLE_QUOTE),
    BAD("\"open", LEXER_UNCLOSED_DOUBLE_QUOTE),
    BAD("echo \\", LEXER_UNEXPECTED_ESCAPE),
    /* Проверяем запрет не реализованных раскрытий, включая хвост после $?. */
    BAD("echo $HOME", LEXER_UNSUPPORTED_CONSTRUCT),
    BAD("$?*", LEXER_UNSUPPORTED_CONSTRUCT),
    BAD("$?$1", LEXER_UNSUPPORTED_CONSTRUCT),
    BAD("$?`", LEXER_UNSUPPORTED_CONSTRUCT),
    BAD("echo *", LEXER_UNSUPPORTED_CONSTRUCT),
    BAD("echo ~", LEXER_UNSUPPORTED_CONSTRUCT),
    BAD("echo {a,b}", LEXER_UNSUPPORTED_CONSTRUCT),
    BAD("echo `date`", LEXER_UNSUPPORTED_CONSTRUCT),
    OK("echo 2>file", "WORD:echo;ERR_OUTPUT:2>;WORD:file;END:"),
    /* Номера дескрипторов вне поддерживаемого диапазона отклоняются. */
    BAD("echo 3>file", LEXER_UNSUPPORTED_FD),
    BAD("echo 12>file", LEXER_UNSUPPORTED_FD),
    BAD("echo 3>>file", LEXER_UNSUPPORTED_FD),
    BAD("echo 12>>file", LEXER_UNSUPPORTED_FD),
    OK("echo $?", "WORD:echo;WORD:$?;END:"),
    OK("echo \"$?\"", "WORD:echo;WORD:$?;END:"),
    OK("echo '$?'", "WORD:echo;WORD:$?;END:"),
    OK("echo \\$?", "WORD:echo;WORD:$?;END:"),
    OK("echo \"\\$?\"", "WORD:echo;WORD:$?;END:"),
    OK("echo \x1d", "WORD:echo;WORD:\x1d;END:"),
    BAD("echo ?", LEXER_UNSUPPORTED_CONSTRUCT),
    BAD("echo [ab]", LEXER_UNSUPPORTED_CONSTRUCT),
    OK("echo '\\$HOME'", "WORD:echo;WORD:\\$HOME;END:"),
    OK("echo \\*", "WORD:echo;WORD:*;END:"),
    OK("echo '~'", "WORD:echo;WORD:~;END:"),
    OK("echo a~b", "WORD:echo;WORD:a~b;END:"),
    OK("echo }", "WORD:echo;WORD:};END:"),
    OK("echo {}", "WORD:echo;WORD:{};END:"),
    OK("echo \"$\"", "WORD:echo;WORD:$;END:"),
    BAD("echo \"$HOME\"", LEXER_UNSUPPORTED_CONSTRUCT)
};

/* Запускает один табличный пример, сериализует токены и сравнивает точный результат. */
static int check_case(size_t index)
{
    const LexerCase *test = &cases[index];
    int count = 0;
    LexerError error = LEXER_OK;
    Token *tokens = lexer_tokenize(test->input, &count, &error);

    /* Для ошибочного случая проверяем и отсутствие результата, и точный enum ошибки. */
    if (test->error != LEXER_OK) {
        if (tokens != NULL || error != test->error) {
            fprintf(stderr, "lexer case %zu: expected error %s, got %s\n",
                    index + 1, lexer_error_message(test->error),
                    lexer_error_message(error));
            token_array_free(tokens, count);
            return 1;
        }
        return 0;
    }

    if (tokens == NULL) {
        fprintf(stderr, "lexer case %zu: unexpected error: %s\n",
                index + 1, lexer_error_message(error));
        return 1;
    }

    /* Заранее оцениваем размер сериализации, чтобы не расширять тестовый буфер в цикле. */
    size_t size = 1;
    for (int i = 0; i < count; i++)
        size += strlen(token_type_name(tokens[i].type)) + strlen(tokens[i].value) + 2;
    char *actual = malloc(size);
    if (actual == NULL) {
        token_array_free(tokens, count);
        return 1;
    }
    actual[0] = '\0';
    /* Сериализуем тип и значение каждого токена в форму, указанную таблицей. */
    for (int i = 0; i < count; i++) {
        if (i != 0) strcat(actual, ";");
        strcat(actual, token_type_name(tokens[i].type));
        strcat(actual, ":");
        strcat(actual, tokens[i].value);
    }
    int failed = strcmp(actual, test->expected) != 0;
    if (failed)
        fprintf(stderr, "lexer case %zu: expected <%s>, got <%s>\n",
                index + 1, test->expected, actual);
    free(actual);
    token_array_free(tokens, count);
    return failed;
}

/* Запускает все табличные случаи и отдельно проверяет позиции раскрытия $?. */
int main(void)
{
    /* Суммируем ошибки, чтобы один неудачный пример не скрывал остальные результаты. */
    size_t failed = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++)
        failed += (size_t)check_case(i);
    int count = 0;
    LexerError error = LEXER_OK;
    /* Только неэкранированные пары $? должны иметь метаданные раскрытия. */
    Token *tokens = lexer_tokenize("echo a$?b$? '$?' \\$? \"\\$?\"", &count,
                                  &error);
    int metadata_ok = tokens != NULL && count == 6
        && tokens[1].metadata.status_count == 2
        && tokens[1].metadata.status_offsets[0] == 1
        && tokens[1].metadata.status_offsets[1] == 4
        && tokens[2].metadata.status_count == 0
        && tokens[3].metadata.status_count == 0
        && tokens[4].metadata.status_count == 0
        && tokens[4].metadata.quoted;
    if (!metadata_ok) {
        fprintf(stderr, "lexer metadata: incorrect expandable $? offsets or escaping\n");
        failed++;
    }
    token_array_free(tokens, count);
    printf("lexer: %zu cases, %zu failed\n",
           sizeof cases / sizeof cases[0] + 1, failed);
    return failed == 0 ? 0 : 1;
}

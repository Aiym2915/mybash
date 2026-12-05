/* Строит явное дерево команд по последовательности токенов лексера. */
#include "parser.h"
#include "word.h"

#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define INITIAL_ARGUMENT_CAPACITY 8 /* Начальный размер массива argv, растущего по мере разбора. */

/* Создаёт нулевой узел и задаёт тип активной ветви объединения. */
static ASTNode *node_create(ASTNodeType type)
{
    /* calloc сразу обнуляет указатели, чтобы частичный узел можно было очистить. */
    ASTNode *result = calloc(1, sizeof(*result));
    if (result != NULL) result->type = type;
    return result;
}

/* Создаёт бинарную операцию и принимает владение её левым и правым узлами. */
static ASTNode *binary_create(ASTNodeType type, ASTNode *left, ASTNode *right)
{
    ASTNode *result = node_create(type);
    if (result == NULL) {
        /* При неудаче нового узла освобождаем обе уже построенные ветви. */
        ast_free(left);
        ast_free(right);
        return NULL;
    }
    result->data.binary.left = left;
    result->data.binary.right = right;
    return result;
}

/* Проверяет, относится ли тип токена к оператору перенаправления. */
static int is_redirection(TokenType type)
{
    return type == TOKEN_INPUT || type == TOKEN_OUTPUT || type == TOKEN_APPEND
        || type == TOKEN_ERR_OUTPUT || type == TOKEN_ERR_APPEND
        || type == TOKEN_ERR_TO_OUT || type == TOKEN_BOTH_OUTPUT
        || type == TOKEN_HERE_STRING || type == TOKEN_HERE_DOCUMENT;
}

/* Отсекает зарезервированные слова и присваивания, которые грамматика не реализует. */
static int unsupported_command(const char *word)
{
    static const char *const reserved[] = {
        "if", "then", "else", "elif", "fi", "for", "while", "until",
        "do", "done", "case", "esac", "in"
    };
    /* Составные команды Bash нельзя трактовать как имена внешних программ. */
    for (size_t i = 0; i < sizeof(reserved) / sizeof(reserved[0]); i++)
        if (strcmp(word, reserved[i]) == 0) return 1;

    /* Присваивание начинается с буквы или подчёркивания, затем может содержать '='. */
    if (!(isalpha((unsigned char)word[0]) || word[0] == '_')) return 0;
    size_t index = 1;
    while (isalnum((unsigned char)word[index]) || word[index] == '_') index++;
    return word[index] == '=';
}

/* Создаёт узел перенаправления и добавляет его в конец списка AST. */
static int redirection_append(Parser *parser, Redirection **head,
                              TokenType type, const char *filename,
                              const WordMetadata *filename_metadata,
                              int explicit_target_fd)
{
    Redirection *redirection = calloc(1, sizeof(*redirection));
    if (redirection == NULL) return -1;

    if (filename != NULL) {
        /* AST хранит собственную копию, поскольку токены будут освобождены после разбора. */
        redirection->filename = strdup(filename);
        if (redirection->filename == NULL) {
            free(redirection);
            return -1;
        }
        if (type == TOKEN_HERE_DOCUMENT) {
            /* Кавычки ограничителя определяют, нужно ли раскрывать тело документа. */
            redirection->expand_heredoc = filename_metadata == NULL
                || !filename_metadata->quoted;
        } else if (filename_metadata != NULL
                /* AST должен сохранить смещения раскрытия после освобождения токенов. */
                   && word_metadata_copy(&redirection->filename_metadata,
                                         filename_metadata) < 0) {
            free(redirection->filename);
            free(redirection);
            return -1;
        }
    }
    redirection->type = type;
    /* Ввод направляется в fd 0, ошибки — в fd 2, остальные формы — в fd 1. */
    int default_target_fd = type == TOKEN_INPUT || type == TOKEN_HERE_STRING
        || type == TOKEN_HERE_DOCUMENT ? 0
        : type == TOKEN_ERR_OUTPUT || type == TOKEN_ERR_APPEND
            || type == TOKEN_ERR_TO_OUT ? 2 : 1;
    redirection->target_fd = explicit_target_fd >= 0
        ? explicit_target_fd : default_target_fd;
    redirection->explicit_fd = explicit_target_fd >= 0;
    redirection->source_fd = type == TOKEN_ERR_TO_OUT ? 1 : -1;
    /* Индекс связывает оператор << с соответствующей строкой тела, прочитанной main.c. */
    redirection->heredoc_index = type == TOKEN_HERE_DOCUMENT
        ? parser->heredoc_count++ : 0;

    /* Добавление в хвост сохраняет исходный порядок операторов для их применения. */
    Redirection **tail = head;
    while (*tail != NULL) tail = &(*tail)->next;
    *tail = redirection;
    return 0;
}

/* Освобождает частично или полностью построенный список перенаправлений. */
static void redirection_free(Redirection *redirection)
{
    while (redirection != NULL) {
        /* Сохраняем связь со следующим узлом до освобождения текущего. */
        Redirection *next = redirection->next;
        free(redirection->filename);
        word_metadata_free(&redirection->filename_metadata);
        word_metadata_free(&redirection->here_document_metadata);
        free(redirection);
        redirection = next;
    }
}

/* Объявление нужно, потому что подоболочка рекурсивно разбирает список команд. */
static ASTNode *parse_list(Parser *parser);

/* Разбирает подряд стоящие перенаправления и проверяет наличие их операндов. */
static int parse_redirections(Parser *parser, Redirection **redirections)
{
    /* Перенаправления могут находиться до, между и после аргументов команды. */
    while (is_redirection(parser->tokens[parser->position].type)) {
        const Token *operator_token = &parser->tokens[parser->position++];
        TokenType type = operator_token->type;
        const char *filename = NULL;
        const WordMetadata *filename_metadata = NULL;
        /* 2>&1 использует fd-операнд, а остальные поддерживаемые формы — имя или ограничитель. */
        if (type != TOKEN_ERR_TO_OUT) {
            if (parser->tokens[parser->position].type != TOKEN_WORD) {
                parser->error = "expected filename after redirection";
                return -1;
            }
            /* Токен остаётся владельцем текста, пока функция не скопирует его в AST. */
            const Token *filename_token = &parser->tokens[parser->position++];
            filename = filename_token->value;
            filename_metadata = &filename_token->metadata;
        }
        if (redirection_append(parser, redirections, type, filename,
                               filename_metadata,
                               operator_token->target_fd) < 0) {
            parser->error = "out of memory";
            return -1;
        }
    }
    return 0;
}

/* Добавляет очередной аргумент и копирует связанные с ним метаданные раскрытия. */
static int argument_append(Parser *parser, char ***arguments,
                           WordMetadata **metadata, int *count, int *capacity)
{
    const Token *token = &parser->tokens[parser->position];
    /* При заполнении массивов создаём новые буферы с запасом для завершающего NULL. */
    if (*count == *capacity) {
        int new_capacity = *capacity == 0
            ? INITIAL_ARGUMENT_CAPACITY : *capacity * 2;
        char **new_arguments = calloc((size_t)new_capacity + 1,
                                      sizeof(*new_arguments));
        WordMetadata *new_metadata = calloc((size_t)new_capacity,
                                            sizeof(*new_metadata));
        if (new_arguments == NULL || new_metadata == NULL) {
            /* Освобождаем оба новых блока, если хотя бы одно выделение не удалось. */
            free(new_arguments);
            free(new_metadata);
            parser->error = "out of memory";
            return -1;
        }
        if (*count != 0) {
            /* Переносим уже накопленные указатели и метаданные без повторного копирования строк. */
            memcpy(new_arguments, *arguments,
                   (size_t)*count * sizeof(*new_arguments));
            memcpy(new_metadata, *metadata,
                   (size_t)*count * sizeof(*new_metadata));
        }
        free(*arguments);
        free(*metadata);
        *arguments = new_arguments;
        *metadata = new_metadata;
        *capacity = new_capacity;
    }

    /* Строка AST независима от строки токена и переживёт очистку лексера. */
    char *argument = strdup(token->value);
    if (argument == NULL) {
        parser->error = "out of memory";
        return -1;
    }
    if (word_metadata_copy(&(*metadata)[*count], &token->metadata) < 0) {
        free(argument);
        parser->error = "out of memory";
        return -1;
    }
    /* Увеличиваем счётчик и позицию только после успешного копирования аргумента. */
    (*arguments)[(*count)++] = argument;
    parser->position++;
    return 0;
}

/* Разбирает выражение в скобках с ограничением глубины рекурсии. */
static ASTNode *parse_subshell(Parser *parser)
{
    /* Защита от переполнения стека на чрезмерно вложенных скобках. */
    if (parser->nesting_depth >= PARSER_MAX_NESTING) {
        parser->error = "maximum subshell nesting exceeded";
        return NULL;
    }
    parser->position++;
    /* Учитываем только активный разбор тела подоболочки. */
    parser->nesting_depth++;
    ASTNode *inside = parse_list(parser);
    parser->nesting_depth--;
    if (inside == NULL) {
        if (parser->error == NULL) parser->error = "expected command";
        return NULL;
    }
    if (parser->tokens[parser->position].type != TOKEN_RPAREN) {
        ast_free(inside);
        parser->error = "expected ')'";
        return NULL;
    }
    parser->position++;

    ASTNode *result = node_create(AST_SUBSHELL);
    if (result == NULL) {
        ast_free(inside);
        parser->error = "out of memory";
        return NULL;
    }
    result->data.unary.child = inside;
    /* Перенаправления после ')' принадлежат всей подоболочке. */
    if (parse_redirections(parser, &result->data.unary.redirections) < 0) {
        ast_free(result);
        return NULL;
    }
    return result;
}

/* Разбирает простую команду или подоболочку с аргументами и перенаправлениями. */
static ASTNode *parse_command(Parser *parser)
{
    /* Скобки запускают отдельную рекурсивную ветвь грамматики. */
    if (parser->tokens[parser->position].type == TOKEN_LPAREN)
        return parse_subshell(parser);

    char **arguments = NULL;
    WordMetadata *argument_metadata = NULL;
    int argument_count = 0;
    int argument_capacity = 0;
    Redirection *redirections = NULL;

    /* Собираем слова и перенаправления до оператора следующего уровня грамматики. */
    while (parser->tokens[parser->position].type == TOKEN_WORD
           || is_redirection(parser->tokens[parser->position].type)) {
        if (is_redirection(parser->tokens[parser->position].type)) {
            if (parse_redirections(parser, &redirections) < 0) goto fail;
        } else if (argument_append(parser, &arguments, &argument_metadata,
                                   &argument_count, &argument_capacity) < 0) {
            goto fail;
        }
    }

    if (argument_count == 0) {
        /* Одни перенаправления не образуют поддерживаемую простую команду. */
        parser->error = "expected command";
        goto fail;
    }
    if (unsupported_command(arguments[0])) {
        /* Не выполняем частично конструкции, которые лексер не раскрывает полностью. */
        parser->error = "unsupported shell construct";
        goto fail;
    }
    arguments[argument_count] = NULL;

    /* После успешного создания узел принимает владение всеми собранными данными. */
    ASTNode *result = node_create(AST_COMMAND);
    if (result == NULL) {
        parser->error = "out of memory";
        goto fail;
    }
    result->data.command.argv = arguments;
    result->data.command.argv_metadata = argument_metadata;
    result->data.command.argc = argument_count;
    result->data.command.redirections = redirections;
    return result;

fail:
    /* Общий путь ошибки очищает частичный список аргументов и перенаправлений. */
    for (int i = 0; i < argument_count; i++) {
        free(arguments[i]);
        word_metadata_free(&argument_metadata[i]);
    }
    free(arguments);
    free(argument_metadata);
    redirection_free(redirections);
    return NULL;
}

/* Собирает последовательность команд, соединённых оператором '|'. */
static ASTNode *parse_pipeline(Parser *parser)
{
    ASTNode *left = parse_command(parser);
    if (left == NULL) return NULL;

    while (parser->tokens[parser->position].type == TOKEN_PIPE) {
        /* Каждая новая стадия становится правым потомком левоассоциативного узла конвейера. */
        parser->position++;
        ASTNode *right = parse_command(parser);
        if (right == NULL) {
            ast_free(left);
            return NULL;
        }
        left = binary_create(AST_PIPELINE, left, right);
        if (left == NULL) {
            parser->error = "out of memory";
            return NULL;
        }
    }
    return left;
}

/* Разбирает цепочку && и || с одинаковым приоритетом слева направо. */
static ASTNode *parse_and_or(Parser *parser)
{
    ASTNode *left = parse_pipeline(parser);
    if (left == NULL) return NULL;

    while (parser->tokens[parser->position].type == TOKEN_AND
           || parser->tokens[parser->position].type == TOKEN_OR) {
        /* Сохраняем оператор до разбора правого конвейера, чтобы выбрать тип узла AST. */
        TokenType operator = parser->tokens[parser->position++].type;
        ASTNode *right = parse_pipeline(parser);
        if (right == NULL) {
            ast_free(left);
            return NULL;
        }
        ASTNodeType type = operator == TOKEN_AND ? AST_AND : AST_OR;
        left = binary_create(type, left, right);
        if (left == NULL) {
            parser->error = "out of memory";
            return NULL;
        }
    }
    return left;
}

/* Разбирает список команд, разделённых ';' или фоновым оператором '&'. */
static ASTNode *parse_list(Parser *parser)
{
    ASTNode *list = NULL;
    for (;;) {
        /* Элемент списка сначала разбирается как конвейер и условная цепочка. */
        ASTNode *item = parse_and_or(parser);
        if (item == NULL) {
            ast_free(list);
            return NULL;
        }

        TokenType separator = parser->tokens[parser->position].type;
        /* '&' делает фоновым только предыдущий элемент and/or, а не весь список. */
        if (separator == TOKEN_AMP) {
            ASTNode *background = node_create(AST_BACKGROUND);
            if (background == NULL) {
                ast_free(item);
                ast_free(list);
                parser->error = "out of memory";
                return NULL;
            }
            background->data.unary.child = item;
            item = background;
        }

        if (list == NULL) {
            list = item;
        } else {
            /* Новый элемент присоединяется справа, сохраняя исходный порядок выполнения. */
            ASTNode *joined = binary_create(AST_LIST, list, item);
            if (joined == NULL) {
                ast_free(list);
                ast_free(item);
                parser->error = "out of memory";
                return NULL;
            }
            list = joined;
        }
        /* Другой токен завершает список и будет проверен вызывающим уровнем. */
        if (separator != TOKEN_SEMICOLON && separator != TOKEN_AMP) break;

        parser->position++;
        TokenType next = parser->tokens[parser->position].type;
        if (next == TOKEN_END || next == TOKEN_RPAREN) break;
    }
    return list;
}

/* Проверяет весь поток токенов и отвергает остаток после успешно разобранного AST. */
ASTNode *parse_tokens(Parser *parser)
{
    /* Нулевой ввод или пустая строка не содержат дерева команд. */
    if (parser == NULL || parser->tokens == NULL) return NULL;
    if (parser->tokens[parser->position].type == TOKEN_END) return NULL;

    ASTNode *result = parse_list(parser);
    /* После полного списка допустим только конечный токен. */
    if (result != NULL && parser->tokens[parser->position].type != TOKEN_END) {
        parser->error = "unexpected token";
        ast_free(result);
        return NULL;
    }
    return result;
}

/* Возвращает имя типа AST для диагностического дампа. */
static const char *node_type_name(ASTNodeType type)
{
    switch (type) {
        case AST_COMMAND: return "COMMAND";
        case AST_PIPELINE: return "PIPELINE";
        case AST_AND: return "AND";
        case AST_OR: return "OR";
        case AST_LIST: return "LIST";
        case AST_BACKGROUND: return "BACKGROUND";
        case AST_SUBSHELL: return "SUBSHELL";
    }
    return "UNKNOWN";
}

/* Выводит слово AST без дополнительного экранирования для компактного дампа. */
static void dump_word(const char *word)
{
    fputs(word, stdout);
}

/* Печатает операторы перенаправления с отступом и их текстовыми операндами. */
static void dump_redirections(const Redirection *redirection, int depth)
{
    /* Сохраняем порядок перенаправлений, важный для результата 2>&1 и >file. */
    for (; redirection != NULL; redirection = redirection->next) {
        for (int i = 0; i < depth; i++) printf("  ");
        printf("REDIR %s", token_type_name(redirection->type));
        if (redirection->type == TOKEN_ERR_TO_OUT)
            printf(" %d>&%d", redirection->target_fd, redirection->source_fd);
        else if (redirection->filename != NULL) {
            putchar(' ');
            if (redirection->explicit_fd
                && redirection->type != TOKEN_ERR_OUTPUT
                && redirection->type != TOKEN_ERR_APPEND) {
                printf("%d ", redirection->target_fd);
            }
            dump_word(redirection->filename);
        }
        putchar('\n');
    }
}

/* Рекурсивно печатает узлы AST и их потомков в диагностическом режиме. */
void ast_dump(const ASTNode *node, int depth)
{
    /* NULL означает отсутствие узла и не требует вывода. */
    if (node == NULL) return;
    for (int i = 0; i < depth; i++) printf("  ");
    printf("%s", node_type_name(node->type));

    if (node->type == AST_COMMAND) {
        /* Аргументы простой команды печатаются в заголовке её AST-узла. */
        for (int i = 0; i < node->data.command.argc; i++) {
            putchar(' ');
            dump_word(node->data.command.argv[i]);
        }
    }
    putchar('\n');

    switch (node->type) {
        case AST_COMMAND:
            /* У команды дочерних узлов нет, поэтому выводим только её редиректы. */
            dump_redirections(node->data.command.redirections, depth + 1);
            break;
        case AST_SUBSHELL:
            /* Перенаправления относятся ко всей подоболочке и выводятся перед телом. */
            dump_redirections(node->data.unary.redirections, depth + 1);
            ast_dump(node->data.unary.child, depth + 1);
            break;
        case AST_BACKGROUND:
            /* Фоновый запуск имеет единственный дочерний узел. */
            ast_dump(node->data.unary.child, depth + 1);
            break;
        case AST_PIPELINE:
        case AST_AND:
        case AST_OR:
        case AST_LIST:
            /* Бинарные операции печатают левое и правое поддеревья с одинаковым отступом. */
            ast_dump(node->data.binary.left, depth + 1);
            ast_dump(node->data.binary.right, depth + 1);
            break;
    }
}

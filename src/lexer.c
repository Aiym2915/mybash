
/*
 * Преобразует строку команды в токены: обрабатывает кавычки, экранирование,
 * комментарии, операторы и явно отвергает неподдерживаемые раскрытия.
 */
#include "lexer.h"
#include "word.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>

#define INITIAL_CAPACITY 16 /* Начальная вместимость динамического массива токенов и строк. */

/* Возвращает понятное сообщение для кода ошибки лексера. */
const char *lexer_error_message(LexerError error)
{
    /* Диагностический вывод использует единое текстовое имя для каждой ошибки. */
    switch (error) {
        case LEXER_OK:
            return "no error";
        case LEXER_UNCLOSED_SINGLE_QUOTE:
            return "unclosed single quote";
        case LEXER_UNCLOSED_DOUBLE_QUOTE:
            return "unclosed double quote";
        case LEXER_UNEXPECTED_ESCAPE:
            return "unexpected escape";
        case LEXER_UNSUPPORTED_CONSTRUCT:
            return "unsupported shell construct";
        case LEXER_UNSUPPORTED_FD:
            return "unsupported file descriptor redirection (use 0, 1, or 2)";
        case LEXER_MEMORY_ERROR:
            return "memory allocation error";
    }

    return "unknown lexer error";
}

typedef enum {
    /* Вне кавычек операторы и пробелы сохраняют особое значение. */
    QUOTE_NONE,
    /* В одинарных кавычках каждый символ является буквальным текстом. */
    QUOTE_SINGLE,
    /* В двойных кавычках сохраняются пробелы, но часть раскрытий остаётся активной. */
    QUOTE_DOUBLE
} QuoteMode;

typedef struct {
    char *data; /* Выделенный текст текущего слова. */
    size_t length; /* Число байтов слова без завершающего NUL. */
    size_t capacity; /* Объём выделенной памяти вместе с местом под NUL. */
} StringBuffer;

/* Выделяет начальный буфер слова и устанавливает пустую строку. */
static int buffer_init(StringBuffer *buffer)
{
    /* Вместимость включает место для завершающего нулевого байта. */
    buffer->capacity = 16;
    buffer->length = 0;
    buffer->data = malloc(buffer->capacity);

    if (buffer->data == NULL) {
        return -1;
    }

    buffer->data[0] = '\0';
    return 0;
}

/* Добавляет один байт в строку и увеличивает буфер при нехватке места. */
static int buffer_append(StringBuffer *buffer, char c)
{
    /* Оставляем один байт под терминатор C-строки перед каждой записью. */
    if (buffer->length + 1 >= buffer->capacity) {
        size_t new_capacity = buffer->capacity * 2;

        char *new_data = realloc(buffer->data, new_capacity);

        if (new_data == NULL) {
            return -1;
        }

        buffer->data = new_data;
        buffer->capacity = new_capacity;
    }

    buffer->data[buffer->length++] = c;
    buffer->data[buffer->length] = '\0';

    return 0;
}

/* Создаёт токен, копируя текст и задавая безопасные начальные значения полей. */
static int add_token(Token **tokens, int *count, int *capacity,
                     TokenType type, const char *value, size_t length)
{
    /* При заполнении массива токенов удваиваем его вместимость. */
    if (*count >= *capacity) {
        int new_capacity = *capacity * 2;

        Token *new_tokens = realloc(
            *tokens,
            (size_t)new_capacity * sizeof(Token)
        );

        if (new_tokens == NULL) {
            return -1;
        }

        *tokens = new_tokens;
        *capacity = new_capacity;
    }

    /* Текст токена копируется, поскольку исходная строка будет переиспользована. */
    char *token_value = malloc(length + 1);

    if (token_value == NULL) {
        return -1;
    }

    memcpy(token_value, value, length);
    token_value[length] = '\0';

    (*tokens)[*count].type = type;
    (*tokens)[*count].value = token_value;
    (*tokens)[*count].target_fd = -1;
    (*tokens)[*count].metadata = (WordMetadata){0};
    (*count)++;

    return 0;
}

/* Проверяет, завершает ли символ слово и начинает ли оператор оболочки. */
static int is_operator(char c)
{
    return strchr("|&;()<>", c) != NULL;
}

/* Определяет неподдерживаемые формы после '$', не включая отдельный случай $?. */
static int dollar_expands(char next)
{
    return isalnum((unsigned char)next) || next == '_' || next == '{'
        || next == '(' || next == '\'' || next == '"'
        || (next != '\0' && strchr("@*#?$!-", next) != NULL);
}

/* Ищет в фигурной группе запятую или диапазон, характерные для brace expansion. */
static int brace_expands(const char *input, size_t position)
{
    size_t close = position + 1;
    int comma = 0, range = 0;
    /* Поиск ограничен текущим словом и прекращается на закрывающей скобке. */
    while (input[close] != '\0' && !isspace((unsigned char)input[close])) {
        if (input[close] == ',') comma = 1;
        if (input[close] == '.' && input[close + 1] == '.') range = 1;
        if (input[close] == '}') return comma || range;
        close++;
    }
    return 0;
}

/* Распознаёт оператор, отдавая приоритет самой длинной допустимой форме. */
static int add_operator(Token **tokens, int *count, int *capacity,
                        const char *input, size_t *position,
                        int descriptor_fd)
{
    /* Цифровой префикс дескриптора входит в длину исходного оператора. */
    TokenType type;
    size_t prefix_length = descriptor_fd >= 0 ? 1 : 0;
    size_t length = prefix_length + 1;
    size_t operator_position = *position + prefix_length;

    if (descriptor_fd == 2 && input[operator_position] == '>'
        && input[operator_position + 1] == '&'
        && input[operator_position + 2] == '1') {
        /* 2>&1 содержит оба номера fd и не требует следующего слова-файла. */
        type = TOKEN_ERR_TO_OUT;
        length = prefix_length + 3;
        if (add_token(tokens, count, capacity, type,
                      input + *position, length) != 0)
            return -1;
        (*tokens)[*count - 1].target_fd = descriptor_fd;
        *position += length;
        return 0;
    }

    switch (input[operator_position]) {
        case '|':
            /* Один символ задаёт конвейер, два — логическое ИЛИ. */
            if (input[operator_position + 1] == '|') {
                type = TOKEN_OR;
                length = prefix_length + 2;
            } else {
                type = TOKEN_PIPE;
            }
            break;

        case '&':
            /* После амперсанда отличаем &&, &> и фоновый разделитель. */
            if (input[operator_position + 1] == '&') {
                type = TOKEN_AND;
                length = prefix_length + 2;
            } else if (input[operator_position + 1] == '>') {
                type = TOKEN_BOTH_OUTPUT;
                length = prefix_length + 2;
            } else {
                type = TOKEN_AMP;
            }
            break;

        case ';':
            type = TOKEN_SEMICOLON;
            break;

        case '(':
            type = TOKEN_LPAREN;
            break;

        case ')':
            type = TOKEN_RPAREN;
            break;

        case '<':
            /* Проверяем <<< до <<, чтобы выбрать максимально длинный оператор. */
            if (input[operator_position + 1] == '<'
                && input[operator_position + 2] == '<') {
                type = TOKEN_HERE_STRING;
                length = prefix_length + 3;
            } else if (input[operator_position + 1] == '<') {
                type = TOKEN_HERE_DOCUMENT;
                length = prefix_length + 2;
            } else {
                type = TOKEN_INPUT;
                length = prefix_length + 1;
            }
            break;

        case '>':
            /* Для fd 2 выбираются типы перенаправления stderr. */
            if (input[operator_position + 1] == '>') {
                type = descriptor_fd == 2 ? TOKEN_ERR_APPEND : TOKEN_APPEND;
                length = prefix_length + 2;
            } else {
                type = descriptor_fd == 2 ? TOKEN_ERR_OUTPUT : TOKEN_OUTPUT;
                length = prefix_length + 1;
            }
            break;

        default:
            return -1;
    }

    if (add_token(tokens, count, capacity, type,
                  input + *position, length) != 0) {
        return -1;
    }

    if (descriptor_fd >= 0)
        (*tokens)[*count - 1].target_fd = descriptor_fd;
    *position += length;
    return 0;
}

/* Собирает слово и отмечает позиции $? для последующего раскрытия при выполнении. */
static int parse_word(const char *input, size_t *position,
                      Token **tokens, int *count, int *capacity,
                      LexerError *error)
{
    StringBuffer buffer;
    /* Смещения относятся к собранному тексту; метаданные принадлежат функции до создания токена. */
    WordMetadata metadata = {0};

    if (buffer_init(&buffer) != 0) {
        *error = LEXER_MEMORY_ERROR;
        return -1;
    }

    /* Флаг нужен, чтобы пустые кавычки тоже стали пустым аргументом. */
    QuoteMode mode = QUOTE_NONE;
    int word_started = 0;

    while (input[*position] != '\0') {
        char c = input[*position];

        if (mode == QUOTE_NONE) {
            if (isspace((unsigned char)c) || is_operator(c)) {
                break;
            }

            if (c == '$' && input[*position + 1] == '?') {
                /* Сохраняем $? и его смещение: статус станет известен только при запуске команды. */
                if (word_metadata_add_status(&metadata, buffer.length) != 0
                    || buffer_append(&buffer, '$') != 0
                    || buffer_append(&buffer, '?') != 0)
                    goto memory_error;
                *position += 2;
                word_started = 1;
                continue;
            }

            if ((c == '$' && dollar_expands(input[*position + 1]))
                || c == '*' || c == '?' || c == '[' || c == '`'
                || (c == '~' && !word_started)
                || (c == '{' && brace_expands(input, *position))) {
                *error = LEXER_UNSUPPORTED_CONSTRUCT;
                goto error;
            }

            if (c == '\'') {
                /* В одинарных кавычках все байты сохраняются буквально. */
                mode = QUOTE_SINGLE;
                word_started = 1;
                metadata.quoted = 1;
                (*position)++;
                continue;
            }

            if (c == '"') {
                /* Двойные кавычки защищают пробелы, но оставляют поддержку $? и обратной косой черты. */
                mode = QUOTE_DOUBLE;
                word_started = 1;
                metadata.quoted = 1;
                (*position)++;
                continue;
            }

            if (c == '\\') {
                /* Вне кавычек обратная косая черта защищает следующий байт или перевод строки. */
                metadata.quoted = 1;
                (*position)++;

                if (input[*position] == '\0') {
                    *error = LEXER_UNEXPECTED_ESCAPE;
                    goto error;
                }

                if (input[*position] == '\n') {
                    /* Экранированный перевод строки продолжает команду и не попадает в аргумент. */
                    (*position)++;
                    continue;
                }

                c = input[*position];
                if (c == '$' && input[*position + 1] == '?') {
                    /* Экранированная пара остаётся буквальным текстом и не получает метаданные. */
                    if (buffer_append(&buffer, '$') != 0
                        || buffer_append(&buffer, '?') != 0)
                        goto memory_error;
                    *position += 2;
                    word_started = 1;
                    continue;
                }
                word_started = 1;
                (*position)++;

                if (buffer_append(&buffer, c) != 0) goto memory_error;

                continue;
            }
        } else if (mode == QUOTE_SINGLE) {
            if (c == '\'') {
                mode = QUOTE_NONE;
                (*position)++;
                continue;
            }
        } else if (mode == QUOTE_DOUBLE) {
            /* Неподдерживаемые раскрытия внутри двойных кавычек тоже дают ошибку. */
            if ((c == '$' && input[*position + 1] != '"'
                 && input[*position + 1] != '?'
                 && dollar_expands(input[*position + 1])) || c == '`') {
                *error = LEXER_UNSUPPORTED_CONSTRUCT;
                goto error;
            }
            if (c == '$' && input[*position + 1] == '?') {
                /* Неэкранированный $? раскрывается и внутри двойных кавычек. */
                if (word_metadata_add_status(&metadata, buffer.length) != 0
                    || buffer_append(&buffer, '$') != 0
                    || buffer_append(&buffer, '?') != 0)
                    goto memory_error;
                *position += 2;
                word_started = 1;
                continue;
            }
            if (c == '"') {
                mode = QUOTE_NONE;
                (*position)++;
                continue;
            }

            if (c == '\\') {
                /* Только эти символы и перевод строки экранируются внутри двойных кавычек. */
                char next = input[*position + 1];

                if (next == '"' || next == '\\' || next == '$'
                    || next == '`' || next == '\n') {
                    metadata.quoted = 1;
                    (*position)++;

                    if (next == '\n') {
                        (*position)++;
                        continue;
                    }

                    c = input[*position];
                }
            }
        }

        if (buffer_append(&buffer, c) != 0) {
            goto memory_error;
        }

        word_started = 1;
        (*position)++;
    }

    if (mode == QUOTE_SINGLE) {
        /* Незакрытые кавычки возвращаются отдельной ошибкой для диагностики парсером ввода. */
        *error = LEXER_UNCLOSED_SINGLE_QUOTE;
        goto error;
    }

    if (mode == QUOTE_DOUBLE) {
        *error = LEXER_UNCLOSED_DOUBLE_QUOTE;
        goto error;
    }

    if (word_started) {
        /* Пустые кавычки также создают токен, потому что word_started был установлен выше. */
        if (add_token(tokens, count, capacity,
                      TOKEN_WORD, buffer.data, buffer.length) != 0) {
            *error = LEXER_MEMORY_ERROR;
            goto error;
        }
        (*tokens)[*count - 1].metadata = metadata;
        metadata = (WordMetadata){0};
    }

    /* При успехе метаданные уже принадлежат токену; локально освобождаем только буфер. */
    free(buffer.data);
    word_metadata_free(&metadata);
    return 0;

memory_error:
    /* Различаем ошибку памяти от синтаксической ошибки, сохраняя общий путь очистки. */
    *error = LEXER_MEMORY_ERROR;
error:
    /* Общий путь освобождает временный текст и метаданные ровно один раз. */
    free(buffer.data);
    word_metadata_free(&metadata);
    return -1;
}

/* Разбирает всю строку, удаляет комментарии и добавляет конечный токен. */
Token *lexer_tokenize(const char *input, int *count, LexerError *error)
{
    /* Без выходных параметров вызывающий код не сможет узнать длину и ошибку. */
    if (count == NULL || error == NULL) {
        return NULL;
    }

    *count = 0;
    *error = LEXER_OK;

    /* NULL не равен пустому вводу: это неверный аргумент интерфейса. */
    if (input == NULL) {
        *error = LEXER_MEMORY_ERROR;
        return NULL;
    }

    /* Массив растёт динамически вместе с количеством найденных токенов. */
    int capacity = INITIAL_CAPACITY;

    Token *tokens = malloc((size_t)capacity * sizeof(Token));

    if (tokens == NULL) {
        *error = LEXER_MEMORY_ERROR;
        return NULL;
    }

    size_t position = 0;

    /* Основной проход каждый раз сдвигает position на целый обработанный фрагмент. */
    while (input[position] != '\0') {
        if (input[position] == '\n') {
            /* Перевод строки — разделитель, если перед ним завершена команда. */
            TokenType previous = *count > 0 ? tokens[*count - 1].type : TOKEN_END;
            /* Не создаём пустой элемент после начала ввода или другого разделителя. */
            if (*count > 0 && previous != TOKEN_SEMICOLON
                && previous != TOKEN_AMP && previous != TOKEN_LPAREN
                && previous != TOKEN_PIPE && previous != TOKEN_AND
                && previous != TOKEN_OR
                && add_token(&tokens, count, &capacity,
                             TOKEN_SEMICOLON, ";", 1) != 0) {
                *error = LEXER_MEMORY_ERROR;
                token_array_free(tokens, *count);
                *count = 0;
                return NULL;
            }
            position++;
            continue;
        }
        if (isspace((unsigned char)input[position])) {
            position++;
            continue;
        }

        if (input[position] == '#') {
            /* Комментарий заканчивается перед переводом строки, который будет обработан отдельно. */
            while (input[position] != '\0' && input[position] != '\n') position++;
            continue;
        }

        if (isdigit((unsigned char)input[position])) {
            /* Цифры перед '<' и '>' проверяются как возможный номер fd. */
            size_t digits_end = position;
            while (isdigit((unsigned char)input[digits_end])) digits_end++;
            if (input[digits_end] == '<' || input[digits_end] == '>') {
                if (digits_end != position + 1
                    || input[position] < '0' || input[position] > '2') {
                    *error = LEXER_UNSUPPORTED_FD;
                    /* На синтаксической ошибке освобождаем накопленные токены целиком. */
                    token_array_free(tokens, *count);
                    *count = 0;
                    return NULL;
                }
                int descriptor_fd = input[position] - '0';
                if (add_operator(&tokens, count, &capacity,
                                 input, &position, descriptor_fd) != 0) {
                    *error = LEXER_MEMORY_ERROR;
                    token_array_free(tokens, *count);
                    *count = 0;
                    return NULL;
                }
                continue;
            }
        }

        /* Оператор распознаётся раньше слова, чтобы не попасть в его текст. */
        if (is_operator(input[position])) {
            if (add_operator(&tokens, count, &capacity,
                             input, &position, -1) != 0) {
                *error = LEXER_MEMORY_ERROR;
                token_array_free(tokens, *count);
                *count = 0;
                return NULL;
            }

            continue;
        }

        if (parse_word(input, &position, &tokens,
                       count, &capacity, error) != 0) {
            token_array_free(tokens, *count);
            *count = 0;
            return NULL;
        }
    }

    /* Парсер всегда получает TOKEN_END и не обращается за границы массива. */
    if (add_token(&tokens, count, &capacity,
                  TOKEN_END, "", 0) != 0) {
        *error = LEXER_MEMORY_ERROR;
        token_array_free(tokens, *count);
        *count = 0;
        return NULL;
    }

    return tokens;
}

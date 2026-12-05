/* Читает команды и связывает лексер, парсер, редактор ввода и исполнитель. */
#define _POSIX_C_SOURCE 200809L
#include "execute.h"
#include "lexer.h"
#include "line_editor.h"
#include "parser.h"
#include "signals.h"
#include "word.h"

#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define INPUT_INITIAL_CAPACITY 1024U /* Начальный размер динамического буфера команды. */
#define CURRENT_DIRECTORY_CAPACITY 4096U /* Буфер пути для getcwd и динамического приглашения. */
#define PROMPT_BUFFER_SIZE (CURRENT_DIRECTORY_CAPACITY + 16U) /* Место для пути, префикса и суффикса приглашения. */

enum {
    /* Полная строка не требует чтения дополнительных физических строк. */
    CONTINUATION_NONE = 0,
    /* Последний обратный слеш экранировал перевод строки. */
    CONTINUATION_ESCAPE = 1U,
    /* Открытая одинарная или двойная кавычка продолжает ввод. */
    CONTINUATION_QUOTE = 2U,
    /* Операторы |, && и || могут требовать продолжения на следующей строке. */
    CONTINUATION_OPERATOR = 4U
};

/* Увеличивает буфер командной строки до требуемого размера. */
static int reserve_input_buffer(char **buffer, size_t *capacity,
                                size_t required)
{
    if (required <= *capacity) return 0;
    size_t new_capacity = *capacity == 0 ? INPUT_INITIAL_CAPACITY : *capacity;
    while (new_capacity < required) {
        if (new_capacity > SIZE_MAX / 2) {
            new_capacity = required;
            break;
        }
        new_capacity *= 2;
    }
    char *resized = realloc(*buffer, new_capacity);
    if (resized == NULL) return -1;
    *buffer = resized;
    *capacity = new_capacity;
    return 0;
}

/* Дописывает диапазон байтов, поддерживая завершающий NUL-байт. */
static int append_input(char **buffer, size_t *capacity, size_t *length,
                        const char *text, size_t text_length)
{
    /* Проверяем сложение до вычисления размера, чтобы не переполнить size_t. */
    if (*length == SIZE_MAX || text_length > SIZE_MAX - *length - 1) {
        errno = EOVERFLOW;
        return -1;
    }
    size_t required = *length + text_length + 1;
    if (reserve_input_buffer(buffer, capacity, required) < 0) return -1;
    memcpy(*buffer + *length, text, text_length);
    *length += text_length;
    (*buffer)[*length] = '\0';
    return 0;
}

/* Формирует приглашение с текущим каталогом или безопасный вариант при ошибке getcwd. */
static void get_prompt(char *buffer, size_t size)
{
    if (buffer == NULL || size == 0) return;

    /* Локальный буфер пути отделён от результата, поэтому snprintf не перезапишет источник. */
    char cwd[CURRENT_DIRECTORY_CAPACITY];
    if (getcwd(cwd, sizeof(cwd)) == NULL) {
        (void)snprintf(buffer, size, "mysh$ ");
        return;
    }
    (void)snprintf(buffer, size, "mysh:%s$ ", cwd);
}

/* Выводит текст токена в диагностическом режиме без преобразований. */
static void dump_word(const char *word)
{
    fputs(word, stdout);
}

/* Печатает приглашение и сбрасывает буфер, повторяя fflush после EINTR. */
static int prompt_write(const char *text)
{
    if (fputs(text, stdout) == EOF) return -1;
    int result;
    do {
        result = fflush(stdout);
        if (result == EOF && errno == EINTR) clearerr(stdout);
    } while (result == EOF && errno == EINTR);
    return result;
}

/* Увеличивает SHLVL в окружении дочерних процессов текущей оболочки. */
static int increment_shell_level(void)
{
    /* Некорректное или отсутствующее значение будет заменено начальным уровнем. */
    const char *current_text = getenv("SHLVL");
    char *end = NULL;
    errno = 0;
    long current = current_text == NULL ? 0 : strtol(current_text, &end, 10);
    /* Отклоняем переполнение, пустую строку, хвостовые символы и отрицательные уровни. */
    if (current_text == NULL || errno != 0 || end == current_text || *end != '\0'
        || current < 0 || current == LONG_MAX)
        current = 0;
    char next_text[32];
    int length = snprintf(next_text, sizeof(next_text), "%ld", current + 1);
    if (length < 0 || (size_t)length >= sizeof(next_text)
        || setenv("SHLVL", next_text, 1) < 0) {
        fprintf(stderr, "mysh: SHLVL: %s\n", strerror(errno));
        return -1;
    }
    return 0;
}

/* Определяет, требует ли строка продолжения из-за кавычек, '\\' или оператора. */
static unsigned int line_continuation_kind(const char *line)
{
    /* Флаги отражают состояния лексера, необходимые только для решения о продолжении. */
    int single = 0, dual = 0, escaped = 0, comment = 0, word_start = 1;
    int operator_continuation = 0;
    size_t length = strlen(line);
    while (length && (line[length - 1] == '\n' || line[length - 1] == '\r'))
        length--;
    /* Учитываем синтаксис до конца физической строки, не разбирая её в AST. */
    for (size_t i = 0; i < length; i++) {
        char c = line[i];
        /* Внутренний перевод строки завершает комментарий и возобновляет анализ строки. */
        if (comment) {
            if (c == '\n') {
                comment = 0;
                word_start = 1;
            }
            continue;
        }
        /* В одинарной кавычке только такая же кавычка завершает строку. */
        if (single) {
            if (c == '\'') single = 0;
            continue;
        }
        /* Защищённый символ не меняет состояние кавычек и операторов. */
        if (escaped) {
            escaped = 0;
            word_start = 0;
            operator_continuation = 0;
            continue;
        }
        /* В двойных кавычках учитываем закрывающую кавычку и специальное экранирование. */
        if (dual) {
            if (c == '"') dual = 0;
            else if (c == '\\' && i + 1 < length
                     && (line[i + 1] == '"' || line[i + 1] == '\\'
                         || line[i + 1] == '\n'))
                escaped = 1;
            word_start = 0;
            operator_continuation = 0;
            continue;
        }
        /* Вне кавычек обратная косая черта защищает следующий символ. */
        if (c == '\\') {
            escaped = 1;
            operator_continuation = 0;
            continue;
        }
        if (c == '\'') {
            single = 1;
            word_start = 0;
        } else if (c == '"') {
            dual = 1;
            word_start = 0;
        /* '#' начинает комментарий только в начале слова, не после обычных символов. */
        } else if (c == '#' && word_start) {
            comment = 1;
        } else if (c == '|' || c == '&') {
            /* Одинокий '&' завершает элемент, а '|' и удвоенные формы требуют продолжения. */
            int doubled = line[i + 1] == c;
            if (doubled) i++;
            operator_continuation = c == '|' || doubled;
            word_start = 1;
        } else if (c == ';' || c == '(' || c == ')' || c == '<' || c == '>') {
            operator_continuation = 0;
            word_start = 1;
        } else if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
            word_start = 1;
        } else {
            word_start = 0;
            operator_continuation = 0;
        }
    }
    /* Собираем независимые причины продолжения для логического ввода. */
    unsigned int result = CONTINUATION_NONE;
    if (escaped) result |= CONTINUATION_ESCAPE;
    if (single || dual) result |= CONTINUATION_QUOTE;
    if (!escaped && !single && !dual && operator_continuation)
        result |= CONTINUATION_OPERATOR;
    return result;
}

/* Читает одну логическую команду из аргумента -c, сохраняя остаток исходной строки. */
static int read_command_from_string(const char **source, char **buffer,
                                    size_t *capacity)
{
    size_t used = 0;
    if (reserve_input_buffer(buffer, capacity, 1) < 0) return -1;
    (*buffer)[0] = '\0';
        /* Делим -c по переводу строки лишь после завершения текущей команды. */
    while (**source != '\0') {
        char character = *(*source)++;
        if (append_input(buffer, capacity, &used, &character, 1) < 0)
            return -1;
        if (character == '\n'
            && line_continuation_kind(*buffer) == CONTINUATION_NONE)
            return 1;
    }
    return used == 0 ? 0 : 1;
}

/* Преобразует сигнальные флаги оболочки в события редактора строки. */
static LineEditorEvent line_editor_check_events(void *context)
{
    if (mysh_prompt_interrupt_take()) return LINE_EDITOR_EVENT_INTERRUPT;
    if (execute_child_event_needs_redraw(context))
        return LINE_EDITOR_EVENT_CHILD;
    return LINE_EDITOR_EVENT_NONE;
}

/* Передаёт редактору callback для вывода уведомлений о фоновых заданиях. */
static void line_editor_notify(void *context)
{
    execute_notify(context);
}

/* Собирает физические строки редактора в одну логическую команду. */
static int read_interactive_command(char **buffer, size_t *capacity,
                                    Shell *shell,
                                    LineEditorHistory *history)
{
    size_t used = 0;
    char *physical_line = NULL;
    size_t physical_capacity = 0;
    char prompt_buffer[PROMPT_BUFFER_SIZE];
    get_prompt(prompt_buffer, sizeof(prompt_buffer));
    const char *prompt = prompt_buffer;
    int result_code = -3;

    if (reserve_input_buffer(buffer, capacity, 1) < 0) goto done;
    (*buffer)[0] = '\0';

    /* После незакрытой конструкции показываем вторичное приглашение и ждём продолжение. */
    for (;;) {
        int result = line_editor_read_line(
            &physical_line, &physical_capacity, prompt, history, used == 0,
            line_editor_check_events, line_editor_notify, shell);
        /* Прерывание сбрасывает текущий ввод, выводит уведомления и обновляет приглашение. */
        if (result == LINE_EDITOR_INTERRUPTED) {
            used = 0;
            (*buffer)[0] = '\0';
            execute_notify(shell);
            get_prompt(prompt_buffer, sizeof(prompt_buffer));
            prompt = prompt_buffer;
            if (prompt_write(prompt) < 0) goto done;
            continue;
        }
        /* EOF во время продолжения сигнализирует об ошибочном неполном вводе. */
        if (result == LINE_EDITOR_EOF) {
            result_code = used == 0 ? 0 : 1;
            goto done;
        }
        if (result == LINE_EDITOR_TOO_LONG) {
            errno = EOVERFLOW;
            goto done;
        }
        if (result != LINE_EDITOR_LINE) {
            fprintf(stderr, "mysh: line editor: %s\n", strerror(errno));
            goto done;
        }

        size_t line_length = strlen(physical_line);
        if (append_input(buffer, capacity, &used, physical_line,
                         line_length) < 0) {
            fprintf(stderr, "mysh: input: %s\n", strerror(errno));
            goto done;
        }
        /* История получает только завершённую логическую команду. */
        if (line_continuation_kind(*buffer) == CONTINUATION_NONE) {
            if (line_editor_history_add(history, *buffer) < 0)
                fprintf(stderr, "mysh: history: unable to store command\n");
            result_code = 1;
            goto done;
        }
        /* Следующая физическая строка использует приглашение продолжения. */
        prompt = "> ";
        if (prompt_write(prompt) < 0) goto done;
    }

done:
    free(physical_line);
    return result_code;
}

/* Выбирает редактор для TTY и обычное побайтовое чтение для stdin/скрипта. */
static int read_command(char **buffer, size_t *capacity, Shell *shell,
                        LineEditorHistory *history)
{
    if (shell->interactive)
        return read_interactive_command(buffer, capacity, shell, history);

    size_t used = 0;
    if (reserve_input_buffer(buffer, capacity, 1) < 0) return -1;
    (*buffer)[0] = '\0';
    /* В неинтерактивном режиме читаем до конца завершённой логической команды. */
    for (;;) {
        /* Пока оболочка читает stdin, обслуживаем SIGCHLD между байтами ввода. */
        if (execute_chld_pending()) {
            execute_notify(shell);
        }
        char c;
        ssize_t n = read(STDIN_FILENO, &c, 1);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n < 0) {
            fprintf(stderr, "mysh: read: %s\n", strerror(errno));
            return -1;
        }
        if (n == 0) return used == 0 ? 0 : 1;
        if (append_input(buffer, capacity, &used, &c, 1) < 0) {
            fprintf(stderr, "mysh: input: %s\n", strerror(errno));
            return -1;
        }
        if (c == '\n') {
            if (line_continuation_kind(*buffer) == CONTINUATION_NONE) {
                return 1;
            }
        }
    }
}

/* Читает одну строку here-document из остатка -c, PTY или стандартного ввода. */
static int read_heredoc_line(char **line, size_t *capacity, Shell *shell,
                             LineEditorHistory *history,
                             const char **command_source)
{
    /* Для -c тело документа читается из той же строки после текста команды. */
    if (command_source != NULL && **command_source != '\0') {
        size_t used = 0;
        if (reserve_input_buffer(line, capacity, 1) < 0) return -1;
        (*line)[0] = '\0';
        while (**command_source != '\0') {
            char character = *(*command_source)++;
            if (append_input(line, capacity, &used, &character, 1) < 0)
                return -1;
            if (character == '\n') return 1;
        }
        if (used != 0) return 1;
    }
    /* Интерактивный режим показывает приглашение и использует редактор строки. */
    if (shell->interactive) {
        if (prompt_write("> ") < 0) return -1;
        int result = line_editor_read_line(
            line, capacity, "> ", history, 0,
            line_editor_check_events, line_editor_notify, shell);
        if (result == LINE_EDITOR_LINE) return 1;
        if (result == LINE_EDITOR_EOF) return 0;
        if (result == LINE_EDITOR_INTERRUPTED) {
            errno = EINTR;
            return -1;
        }
        return -1;
    }

    /* В режиме stdin читаем до одного перевода строки, не включая обработку редактора. */
    if (reserve_input_buffer(line, capacity, 1) < 0) return -1;
    size_t used = 0;
    (*line)[0] = '\0';
    for (;;) {
        char character;
        ssize_t count = read(STDIN_FILENO, &character, 1);
        if (count < 0 && errno == EINTR) continue;
        if (count < 0) return -1;
        if (count == 0) return used == 0 ? 0 : 1;
        if (append_input(line, capacity, &used, &character, 1) < 0) return -1;
        if (character == '\n') return 1;
    }
}

/* Помещает узлы here-document в массив по индексам, присвоенным парсером. */
static void collect_redirection_documents(Redirection *redirections,
                                          Redirection **documents,
                                          size_t count)
{
    for (Redirection *redirection = redirections; redirection != NULL;
         redirection = redirection->next) {
        if (redirection->type == TOKEN_HERE_DOCUMENT
            && redirection->heredoc_index < count)
            documents[redirection->heredoc_index] = redirection;
    }
}

/* Рекурсивно находит here-document во всех узлах дерева, включая подоболочки. */
static void collect_node_documents(ASTNode *node, Redirection **documents,
                                   size_t count)
{
    if (node == NULL) return;
    switch (node->type) {
        case AST_COMMAND:
            collect_redirection_documents(node->data.command.redirections,
                                          documents, count);
            break;
        case AST_SUBSHELL:
            /* Сначала исследуем тело, затем редиректы самой подоболочки. */
            collect_node_documents(node->data.unary.child, documents, count);
            collect_redirection_documents(node->data.unary.redirections,
                                          documents, count);
            break;
        case AST_BACKGROUND:
            collect_node_documents(node->data.unary.child, documents, count);
            break;
        case AST_PIPELINE:
        case AST_AND:
        case AST_OR:
        case AST_LIST:
            /* Тело here-document может относиться к любой ветви бинарного узла. */
            collect_node_documents(node->data.binary.left, documents, count);
            collect_node_documents(node->data.binary.right, documents, count);
            break;
    }
}

/* Добавляет строку here-document и отмечает разрешённые позиции $?. */
static int append_heredoc_body(Redirection *redirection,
                              char **body, size_t *capacity, size_t *length,
                              const char *line, size_t line_length)
{
    /* Кавычки в ограничителе отключают расширение тела целиком. */
    if (!redirection->expand_heredoc)
        return append_input(body, capacity, length, line, line_length);

    size_t position = 0;
    while (position < line_length) {
        /* Считаем последовательность обратных слешей перед возможной парой $?. */
        if (line[position] == '\\') {
            size_t slash_start = position;
            while (position < line_length && line[position] == '\\')
                position++;
            size_t slash_count = position - slash_start;
            /* Чётное число слешей оставляет $? раскрываемым, нечётное экранирует его. */
            if (position + 1 < line_length && line[position] == '$'
                && line[position + 1] == '?') {
                size_t literal_slashes = slash_count / 2;
                for (size_t i = 0; i < literal_slashes; i++) {
                    if (append_input(body, capacity, length, "\\", 1) < 0)
                        return -1;
                }
                if ((slash_count & 1U) == 0
                    && word_metadata_add_status(
                        &redirection->here_document_metadata, *length) < 0)
                    return -1;
                if (append_input(body, capacity, length, "$?", 2) < 0)
                    return -1;
                position += 2;
                continue;
            }
            if (append_input(body, capacity, length, line + slash_start,
                             slash_count) < 0)
                return -1;
            continue;
        }

        /* Неэкранированный $? сохраняется и получает смещение для подстановки при исполнении. */
        if (position + 1 < line_length && line[position] == '$'
            && line[position + 1] == '?') {
            if (word_metadata_add_status(&redirection->here_document_metadata,
                                         *length) < 0
                || append_input(body, capacity, length, "$?", 2) < 0)
                return -1;
            position += 2;
            continue;
        }

        if (append_input(body, capacity, length, line + position, 1) < 0)
            return -1;
        position++;
    }
    return 0;
}

/* Читает тело одного here-document до точного совпадения строки с ограничителем. */
static int read_one_heredoc(Redirection *redirection, Shell *shell,
                            LineEditorHistory *history,
                            const char **command_source)
{
    char *body = NULL;
    size_t body_capacity = 0;
    size_t body_length = 0;
    char *line = NULL;
    size_t line_capacity = 0;
    if (append_input(&body, &body_capacity, &body_length, "", 0) < 0)
        goto input_error;

    /* Повторяем чтение до ограничителя либо до EOF или ошибки ввода. */
    for (;;) {
        int line_result = read_heredoc_line(&line, &line_capacity,
                                            shell, history, command_source);
        if (line_result == 0) {
            fprintf(stderr, "mysh: here-document ended before delimiter '%s'\n",
                    redirection->filename);
            free(body);
            free(line);
            return 2;
        }
        if (line_result < 0) goto input_error;

        /* Для сравнения удаляем только окончания строки, но сохраняем их в теле. */
        size_t line_length = strlen(line);
        size_t compare_length = line_length;
        if (compare_length != 0 && line[compare_length - 1] == '\n')
            compare_length--;
        if (compare_length != 0 && line[compare_length - 1] == '\r')
            compare_length--;
        size_t delimiter_length = strlen(redirection->filename);
        /* Ограничитель сравнивается целиком, без пробелов до или после него. */
        if (compare_length == delimiter_length
            && memcmp(line, redirection->filename, delimiter_length) == 0)
            break;

        /* Обычная строка добавляется в тело вместе с исходным переводом строки. */
        if (append_heredoc_body(redirection,
                                &body, &body_capacity, &body_length,
                                line, line_length) < 0)
            goto input_error;
    }

    redirection->here_document = body;
    free(line);
    return 0;

input_error:
    /* Ошибка освобождает временное тело и строку, не передавая их AST. */
    fprintf(stderr, "mysh: here-document input: %s\n", strerror(errno));
    free(body);
    free(line);
    return 1;
}

/* Читает все here-document в порядке индексов, сохранённых при разборе AST. */
static int read_heredocs(ASTNode *tree, size_t count, Shell *shell,
                         LineEditorHistory *history,
                         const char **command_source)
{
    if (count == 0) return 0;
    /* Массив связывает порядок в исходной команде с узлами дерева. */
    Redirection **documents = calloc(count, sizeof(*documents));
    if (documents == NULL) {
        fprintf(stderr, "mysh: out of memory\n");
        return 1;
    }
    collect_node_documents(tree, documents, count);
    /* Ошибка чтения любого документа отменяет обработку оставшихся документов. */
    for (size_t i = 0; i < count; i++) {
        if (documents[i] == NULL) {
            fprintf(stderr, "mysh: internal here-document ordering error\n");
            free(documents);
            return 1;
        }
        int result = read_one_heredoc(documents[i], shell, history,
                                      command_source);
        if (result != 0) {
            free(documents);
            return result;
        }
    }
    free(documents);
    return 0;
}

/* Разбирает аргументы, организует главный цикл и освобождает общие ресурсы. */
int main(int argc, char **argv)
{
/* Диагностические режимы завершаются после одного разбора; -c может содержать список команд. */
    int dump_tokens = 0, dump_ast = 0, command_mode = 0;
    const char *command = NULL;
    /* Разбираем только поддерживаемые ключи и отвергаем остальные до запуска оболочки. */
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--dump-tokens")) dump_tokens = 1;
        else if (!strcmp(argv[i], "--dump-ast")) dump_ast = 1;
        else if (!strcmp(argv[i], "-c") && i + 1 < argc) {
            command = argv[++i]; command_mode = 1;
        } else {
            fprintf(stderr, "mysh: usage: mysh [-c command] [--dump-tokens|--dump-ast]\n");
            return 2;
        }
    }

    /* История и буфер живут до конца процесса и передаются между циклами ввода. */
    LineEditorHistory history = {0};
    char *input = NULL;
    size_t input_capacity = 0;
    const char *command_source = command;
    Shell shell = {0};
    shell.tty_fd = -1;
    /* -c всегда неинтерактивен; иначе режим определяется наличием терминала на stdin. */
    shell.interactive = !command_mode && isatty(STDIN_FILENO);
    int exit_code = 1;
    if (increment_shell_level() < 0) goto cleanup;
    if (execute_init(&shell) < 0) goto cleanup;

    /* Главный цикл по одной логической команде читает, разбирает и исполняет AST. */
    for (;;) {
    /* В режиме -c подаём по одной команде из строки, сохраняя остаток. */
        if (command_mode) {
            int read_result = read_command_from_string(
                &command_source, &input, &input_capacity);
            if (read_result == 0) break;
            if (read_result < 0) {
                fprintf(stderr, "mysh: input: %s\n", strerror(errno));
                shell.last_status = 1;
                break;
            }
        } else {
            /* Перед приглашением печатаем завершения фоновых заданий и динамический путь. */
            if (shell.interactive) {
                execute_notify(&shell);
                char prompt[PROMPT_BUFFER_SIZE];
                get_prompt(prompt, sizeof(prompt));
                if (prompt_write(prompt) < 0) {
                    fprintf(stderr, "mysh: prompt: %s\n", strerror(errno));
                    shell.last_status = 1;
                    break;
                }
            }
            int read_result = read_command(&input, &input_capacity,
                                           &shell, &history);
            if (read_result == 0) break;
            if (read_result == -3) {
                fprintf(stderr, "mysh: prompt: %s\n", strerror(errno));
                shell.last_status = 1;
                break;
            }
            if (read_result < 0) {
                shell.last_status = 1;
                break;
            }
        }

        int count = 0;
        LexerError lexer_error = LEXER_OK;
        /* Лексер владеет массивом токенов до явного token_array_free ниже. */
        Token *tokens = lexer_tokenize(input, &count, &lexer_error);
        if (tokens == NULL) {
            fprintf(stderr, "mysh: lexer: %s\n", lexer_error_message(lexer_error));
            shell.last_status = 2;
            if (!shell.interactive) break;
            continue;
        }
        /* Режим токенов заканчивает обработку после печати и очистки результата лексера. */
        if (dump_tokens) {
            for (int i = 0; i < count; i++) {
                printf("%-12s ", token_type_name(tokens[i].type));
                dump_word(tokens[i].value);
                putchar('\n');
            }
            token_array_free(tokens, count);
            exit_code = 0;
            goto cleanup;
        }

        /* Парсер строит AST и запоминает число тел here-document, которые нужно прочитать. */
        Parser parser = {tokens, 0, NULL, 0, 0};
        ASTNode *tree = parse_tokens(&parser);
        int heredoc_result = 0;
        /* Тела here-document читаются после разбора, когда AST уже содержит их ограничители. */
        if (parser.error == NULL && tree != NULL && !dump_ast)
            heredoc_result = read_heredocs(tree, parser.heredoc_count,
                                           &shell, &history,
                                           command_mode ? &command_source : NULL);
        /* Синтаксическая ошибка имеет приоритет над выполнением и возвращает статус 2. */
        if (parser.error != NULL) {
            fprintf(stderr, "mysh: syntax error: %s\n", parser.error);
            shell.last_status = 2;
        } else if (heredoc_result != 0) {
            shell.last_status = heredoc_result;
        } else if (tree != NULL) {
            if (dump_ast) ast_dump(tree, 0);
            else execute_tree(&shell, tree);
        }
        /* Освобождаем AST до токенов: узлы владеют своими копиями аргументов. */
        ast_free(tree);
        token_array_free(tokens, count);
        if (dump_ast) {
            exit_code = parser.error ? 2 : 0;
            goto cleanup;
        }
        /* Скрипт из stdin прекращается после ошибки; интерактивная оболочка ждёт следующую команду. */
        if (parser.error != NULL && !shell.interactive) break;
        if (shell.should_exit) break;
    }

    exit_code = shell.should_exit ? shell.exit_status : shell.last_status;

cleanup:
    /* Единая метка закрывает терминал и освобождает буферы при всех исходах. */
    execute_cleanup(&shell);
    free(input);
    line_editor_history_free(&history);
    return exit_code;
}

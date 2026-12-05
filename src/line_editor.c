/*
 * Читает и редактирует интерактивную команду через termios и управляющие ANSI-последовательности.
 * История не глобальна: её время жизни и память принадлежат вызывающему коду.
 */
#define _POSIX_C_SOURCE 200809L
#include "line_editor.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <termios.h>
#include <unistd.h>

#define ESCAPE_TIMEOUT_MICROSECONDS 50000 /* Сколько ждать хвост ANSI-последовательности после Esc. */
#define ESCAPE_SEQUENCE_CAPACITY 8U /* Максимальная длина буфера последовательности клавиш. */
#define LINE_EDITOR_INITIAL_CAPACITY 1024U /* Начальная вместимость буфера редактируемой строки. */

typedef enum {
    /* Обычный байт или неизвестная управляющая клавиша. */
    KEY_NONE,
    /* Перемещение на один UTF-8 символ влево. */
    KEY_LEFT,
    /* Перемещение на один UTF-8 символ вправо. */
    KEY_RIGHT,
    /* Загрузка предыдущей команды из истории. */
    KEY_UP,
    /* Переход к следующей команде в истории или исходной строке. */
    KEY_DOWN,
    /* Переход к началу строки клавишей Home. */
    KEY_HOME,
    /* Переход к концу строки клавишей End. */
    KEY_END,
    /* Удаление символа справа клавишей Delete. */
    KEY_DELETE
} EditorKey;

/* Увеличивает буфер ввода так, чтобы он вместил указанное число байтов. */
static int reserve_line_buffer(char **buffer, size_t *capacity,
                               size_t required)
{
    if (required <= *capacity) return 0;
    size_t new_capacity = *capacity == 0 ? LINE_EDITOR_INITIAL_CAPACITY
        : *capacity;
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

/* Находит место для самой длинной команды, которую можно вернуть из истории. */
static size_t history_buffer_requirement(const LineEditorHistory *history)
{
    size_t longest = 0;
    /* Буфер заранее резервируется, чтобы стрелка вверх не меняла его адрес неожиданно. */
    for (size_t i = 0; i < history->count; i++) {
        size_t length = strlen(history->entries[i]);
        if (length > longest) longest = length;
    }
    return longest == SIZE_MAX ? SIZE_MAX : longest + 1;
}

/* Записывает весь диапазон в терминал, повторяя write после EINTR. */
static int write_all(const char *data, size_t length)
{
    while (length != 0) {
        ssize_t written = write(STDOUT_FILENO, data, length);
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) return -1;
        data += (size_t)written;
        length -= (size_t)written;
    }
    return 0;
}

/* Выводит заданное количество пробелов блоками фиксированного размера. */
static int write_spaces(size_t count)
{
    static const char spaces[] = "                                ";
    while (count != 0) {
        size_t part = count < sizeof(spaces) - 1 ? count : sizeof(spaces) - 1;
        if (write_all(spaces, part) < 0) return -1;
        count -= part;
    }
    return 0;
}

/* Формирует ANSI-команду перемещения курсора на число символов. */
static int move_cursor(char direction, size_t count)
{
    if (count == 0) return 0;
    char sequence[64];
    int length = snprintf(sequence, sizeof(sequence), "\033[%zu%c", count,
                          direction);
    if (length < 0 || (size_t)length >= sizeof(sequence)) {
        errno = EOVERFLOW;
        return -1;
    }
    return write_all(sequence, (size_t)length);
}

/* Определяет байт продолжения UTF-8, чтобы не разрезать многобайтный символ. */
static int character_continuation(unsigned char character)
{
    return (character & 0xc0U) == 0x80U;
}

/* Считает видимые символы в UTF-8-строке по байтам начала символа. */
static size_t character_count(const char *text, size_t length)
{
    size_t count = 0;
    for (size_t i = 0; i < length; i++)
        if (!character_continuation((unsigned char)text[i])) count++;
    return count;
}

/* Находит начало символа UTF-8 слева от курсора. */
static size_t previous_character(const char *text, size_t cursor)
{
    if (cursor == 0) return 0;
    cursor--;
    while (cursor != 0 && character_continuation((unsigned char)text[cursor]))
        cursor--;
    return cursor;
}

/* Находит позицию после символа UTF-8 справа от курсора. */
static size_t next_character(const char *text, size_t length, size_t cursor)
{
    if (cursor >= length) return length;
    cursor++;
    while (cursor < length && character_continuation((unsigned char)text[cursor]))
        cursor++;
    return cursor;
}

/* Перемещает экранный курсор к концу строки, не меняя байтовую позицию. */
static int move_to_end(const char *buffer, size_t length, size_t cursor)
{
    return move_cursor('C', character_count(buffer + cursor, length - cursor));
}

/* Стирает набранную строку и возвращает терминальный курсор в её начало. */
static int clear_input(char *buffer, size_t length, size_t cursor)
{
    size_t columns = character_count(buffer, length);
    size_t cursor_columns = character_count(buffer, cursor);
    if (move_cursor('D', cursor_columns) < 0 || write_spaces(columns) < 0
        || move_cursor('D', columns) < 0)
        return -1;
    return 0;
}

/* Перерисовывает строку и задаёт новое положение курсора в байтах. */
static int replace_line_at_cursor(char *buffer, size_t size, size_t *length,
                                  size_t *cursor, const char *replacement,
                                  size_t replacement_cursor)
{
    size_t new_length = strlen(replacement);
    if (new_length >= size || replacement_cursor > new_length) {
        errno = EOVERFLOW;
        return -1;
    }
    size_t old_columns = character_count(buffer, *length);
    size_t cursor_columns = character_count(buffer, *cursor);
    size_t new_columns = character_count(replacement, new_length);
    size_t new_cursor_columns = character_count(replacement,
                                                 replacement_cursor);
    size_t rendered_columns = old_columns > new_columns
        ? old_columns : new_columns;
    size_t padding = old_columns > new_columns ? old_columns - new_columns : 0;

    if (move_cursor('D', cursor_columns) < 0
        || write_all(replacement, new_length) < 0
        || write_spaces(padding) < 0)
        return -1;

    if (move_cursor('D', rendered_columns - new_cursor_columns) < 0)
        return -1;

    memcpy(buffer, replacement, new_length + 1);
    *length = new_length;
    *cursor = replacement_cursor;
    return 0;
}

/* Заменяет строку целиком и ставит курсор после её последнего символа. */
static int replace_line(char *buffer, size_t size, size_t *length,
                        size_t *cursor, const char *replacement)
{
    size_t replacement_length = strlen(replacement);
    return replace_line_at_cursor(buffer, size, length, cursor, replacement,
                                  replacement_length);
}

/* Освобождает копии команд и сбрасывает количество записей истории. */
void line_editor_history_free(LineEditorHistory *history)
{
    if (history == NULL) return;
    /* Каждая сохранённая команда выделялась независимо. */
    for (size_t i = 0; i < history->count; i++) free(history->entries[i]);
    history->count = 0;
}

/* Добавляет непустую команду в историю и ограничивает её заданной вместимостью. */
int line_editor_history_add(LineEditorHistory *history, const char *line)
{
    if (history == NULL || line == NULL) return -1;
    size_t length = strlen(line);
    /* Убираем завершающие переводы строк, которые не являются частью команды. */
    while (length != 0 && (line[length - 1] == '\n' || line[length - 1] == '\r'))
        length--;
    if (length == 0 || memchr(line, '\n', length) != NULL) return 0;

    /* Не сохраняем строки из одних пробелов и табуляций. */
    int has_non_space = 0;
    for (size_t i = 0; i < length; i++) {
        if (line[i] != ' ' && line[i] != '\t' && line[i] != '\r') {
            has_non_space = 1;
            break;
        }
    }
    if (!has_non_space) return 0;
    /* Подряд повторённая команда не создаёт дубликат записи. */
    if (history->count != 0
        && strlen(history->entries[history->count - 1]) == length
        && memcmp(history->entries[history->count - 1], line, length) == 0)
        return 0;

    /* История хранит собственную копию команды с завершающим нулевым байтом. */
    char *copy = malloc(length + 1);
    if (copy == NULL) return -1;
    memcpy(copy, line, length);
    copy[length] = '\0';
    /* При заполнении удаляем старейшую запись и сдвигаем остальные влево. */
    if (history->count == LINE_EDITOR_HISTORY_LIMIT) {
        free(history->entries[0]);
        memmove(history->entries, history->entries + 1,
                (LINE_EDITOR_HISTORY_LIMIT - 1) * sizeof(*history->entries));
        history->count--;
    }
    history->entries[history->count++] = copy;
    return 0;
}

/* Читает ровно один байт с stdin и различает данные, EOF и системную ошибку. */
static int read_byte(unsigned char *character)
{
    ssize_t result = read(STDIN_FILENO, character, 1);
    if (result < 0) return -1;
    return result == 0 ? 0 : 1;
}

/* Читает байт с ограниченным ожиданием для разбора ANSI-последовательности. */
static int read_byte_with_timeout(unsigned char *character)
{
    fd_set read_set;
    FD_ZERO(&read_set);
    FD_SET(STDIN_FILENO, &read_set);
    struct timeval timeout = {
        .tv_sec = 0,
        .tv_usec = ESCAPE_TIMEOUT_MICROSECONDS
    };
    /* select отделяет одиночную клавишу Esc от последовательности клавиши-стрелки. */
    int ready = select(STDIN_FILENO + 1, &read_set, NULL, NULL, &timeout);
    if (ready < 0) return -1;
    if (ready == 0) return 0;
    ssize_t result = read(STDIN_FILENO, character, 1);
    if (result < 0 && errno == EINTR) return -1;
    if (result < 0) return -1;
    return result == 0 ? 0 : 1;
}

/* Преобразует ANSI-последовательность терминала в логическую клавишу редактора. */
static int parse_escape_sequence(EditorKey *key)
{
    unsigned char character;
    int result = read_byte_with_timeout(&character);
    if (result <= 0) return result;
    /* Неизвестный байт после Esc означает неподдерживаемую одиночную клавишу. */
    if (character != '[' && character != 'O') return 1;

    unsigned char sequence[ESCAPE_SEQUENCE_CAPACITY];
    size_t length = 0;
    unsigned char final = 0;
    /* Последовательность заканчивается байтом из диапазона финальных ANSI-кодов. */
    for (;;) {
        result = read_byte_with_timeout(&character);
        if (result <= 0) return result;
        if (character >= 0x40 && character <= 0x7e) {
            final = character;
            break;
        }
        if (length == sizeof(sequence)) return 1;
        sequence[length++] = character;
    }

    /* Сопоставляем финальный байт с клавишей; остальные коды оставляем неизвестными. */
    if (final == 'A') *key = KEY_UP;
    else if (final == 'B') *key = KEY_DOWN;
    else if (final == 'C') *key = KEY_RIGHT;
    else if (final == 'D') *key = KEY_LEFT;
    else if (final == 'H' || final == 'F')
        *key = final == 'H' ? KEY_HOME : KEY_END;
    else if (final == '~' && length != 0) {
        if (sequence[0] == '1' || sequence[0] == '7') *key = KEY_HOME;
        else if (sequence[0] == '4' || sequence[0] == '8') *key = KEY_END;
        else if (sequence[0] == '3') *key = KEY_DELETE;
    }
    return 1;
}

/* Обрабатывает сигнал или уведомление, перерисовывая приглашение и строку ввода. */
static int redraw_after_event(char *buffer, size_t length, size_t cursor,
                              const char *prompt, LineEditorEvent event,
                              LineEditorNotification notify, void *context)
{
    /* Сначала убираем текущую строку, чтобы сообщения не смешались с редактированием. */
    if (clear_input(buffer, length, cursor) < 0 || write_all("\n", 1) < 0)
        return LINE_EDITOR_ERROR;
    /* Ctrl-C возвращает управление вызывающему циклу без повторного приглашения здесь. */
    if (event == LINE_EDITOR_EVENT_INTERRUPT) return LINE_EDITOR_INTERRUPTED;

    if (notify != NULL) notify(context);
    if (fflush(stdout) == EOF || write_all(prompt, strlen(prompt)) < 0
        || write_all(buffer, length) < 0 || move_to_end(buffer, length, cursor) < 0)
        return LINE_EDITOR_ERROR;
    return 0;
}

/* Запрашивает асинхронные события и при необходимости выполняет перерисовку. */
static int check_for_events(char *buffer, size_t length, size_t cursor,
                            const char *prompt, LineEditorEventCheck check_events,
                            LineEditorNotification notify, void *context)
{
    if (check_events == NULL) return 0;
    LineEditorEvent event = check_events(context);
    if (event == LINE_EDITOR_EVENT_NONE) return 0;
    return redraw_after_event(buffer, length, cursor, prompt, event, notify, context);
}

/* Переключает историю стрелками вверх и вниз, сохраняя незавершённый черновик. */
static int history_move(char *buffer, size_t size, size_t *length,
                        size_t *cursor, size_t *history_position,
                        char **draft, LineEditorHistory *history,
                        int direction)
{
    /* Движение вверх сохраняет текущую строку перед первым входом в историю. */
    if (direction < 0) {
        if (*history_position == 0) return 0;
        if (*history_position == history->count) {
            free(*draft);
            *draft = malloc(*length + 1);
            if (*draft == NULL) return -1;
            memcpy(*draft, buffer, *length + 1);
        }
        (*history_position)--;
        return replace_line(buffer, size, length, cursor,
                            history->entries[*history_position]);
    }
    /* Движение вниз возвращает черновик после последней записи истории. */
    if (*history_position >= history->count) return 0;
    (*history_position)++;
    const char *replacement = *history_position == history->count
        ? (*draft == NULL ? "" : *draft)
        : history->entries[*history_position];
    if (replace_line(buffer, size, length, cursor, replacement) < 0) return -1;
    if (*history_position == history->count) {
        free(*draft);
        *draft = NULL;
    }
    return 0;
}

/* Удаляет символ слева или справа от курсора с учётом границ UTF-8. */
static int delete_character(char *buffer, size_t *length, size_t *cursor,
                             int before_cursor)
{
    /* На краю строки удаление в выбранном направлении ничего не меняет. */
    if ((before_cursor && *cursor == 0)
        || (!before_cursor && *cursor == *length)) return 0;
    size_t first = before_cursor
        ? previous_character(buffer, *cursor) : *cursor;
    size_t last = next_character(buffer, *length, first);
    size_t tail_start = last;
    size_t tail_columns = character_count(buffer + tail_start,
                                          *length - tail_start);
    if (before_cursor && move_cursor('D', 1) < 0) return -1;
    /* Сдвигаем хвост вместе с NUL-байтом и пересчитываем длину строки. */
    memmove(buffer + first, buffer + last, *length - last + 1);
    *length -= last - first;
    if (before_cursor) *cursor = first;
    if (write_all(buffer + *cursor, *length - *cursor) < 0
        || write_all(" ", 1) < 0
        || move_cursor('D', tail_columns + 1) < 0)
        return -1;
    return 0;
}

typedef struct {
    char *name; /* Копия имени команды или файла, предлагаемого дополнением. */
    int directory; /* Признак каталога: к его имени добавляется разделитель пути. */
} CompletionMatch;

typedef struct {
    CompletionMatch *items; /* Динамический массив найденных вариантов. */
    size_t count; /* Число уже записанных вариантов. */
    size_t capacity; /* Выделенная вместимость массива вариантов. */
} CompletionMatches;

/* Определяет байт, по которому Tab-дополнение ограничивает текущий аргумент. */
static int completion_boundary(char character)
{
    return isspace((unsigned char)character)
        || strchr("|&;()<>\n\r", character) != NULL;
}

/* Не меняет слова с кавычками или экранированием, чтобы не испортить их синтаксис. */
static int has_quote_or_escape(const char *buffer, size_t start, size_t end)
{
    for (size_t i = start; i < end; i++)
        if (buffer[i] == '\\' || buffer[i] == '\'' || buffer[i] == '"')
            return 1;
    return 0;
}

/* Проверяет совпадение начала имени с уже введённым префиксом. */
static int begins_with(const char *text, const char *prefix, size_t length)
{
    return strlen(text) >= length && memcmp(text, prefix, length) == 0;
}

/* Проверяет совпадение части слова, которая находится справа от курсора. */
static int ends_with(const char *text, const char *suffix, size_t length)
{
    size_t text_length = strlen(text);
    return text_length >= length
        && memcmp(text + text_length - length, suffix, length) == 0;
}

/* Учитывает и левую, и правую части слова вокруг позиции курсора. */
static int completion_matches_word(const char *name, const char *prefix,
                                   size_t prefix_length, const char *suffix,
                                   size_t suffix_length)
{
    size_t length = strlen(name);
    return length >= prefix_length + suffix_length
        && begins_with(name, prefix, prefix_length)
        && ends_with(name, suffix, suffix_length);
}

/* Добавляет уникальный вариант завершения в динамический массив. */
static int completion_add(CompletionMatches *matches, const char *name,
                          int is_directory)
{
    /* Если имя уже найдено, объединяем сведения о том, является ли оно каталогом. */
    for (size_t i = 0; i < matches->count; i++) {
        if (strcmp(matches->items[i].name, name) == 0) {
            matches->items[i].directory |= is_directory;
            return 0;
        }
    }
    if (matches->count == matches->capacity) {
        size_t new_capacity = matches->capacity == 0 ? 16U
            : matches->capacity * 2U;
        CompletionMatch *new_items = realloc(
            matches->items, new_capacity * sizeof(*new_items));
        if (new_items == NULL) return -1;
        matches->items = new_items;
        matches->capacity = new_capacity;
    }
    matches->items[matches->count].name = strdup(name);
    if (matches->items[matches->count].name == NULL) return -1;
    matches->items[matches->count].directory = is_directory;
    matches->count++;
    return 0;
}

/* Освобождает строки вариантов и обнуляет контейнер результатов. */
static void completion_matches_free(CompletionMatches *matches)
{
    for (size_t i = 0; i < matches->count; i++) free(matches->items[i].name);
    free(matches->items);
    memset(matches, 0, sizeof(*matches));
}

/* Соединяет каталог и имя, добавляя разделитель только при необходимости. */
static char *join_path(const char *directory, const char *name)
{
    size_t directory_length = strlen(directory);
    size_t name_length = strlen(name);
    int needs_slash = directory_length != 0
        && directory[directory_length - 1] != '/';
    /* Проверяем суммарную длину до выделения и сложения размеров. */
    if (directory_length > SIZE_MAX - name_length - (size_t)needs_slash - 1) {
        errno = EOVERFLOW;
        return NULL;
    }
    size_t length = directory_length + name_length + (size_t)needs_slash;
    char *path = malloc(length + 1);
    if (path == NULL) return NULL;
    memcpy(path, directory, directory_length);
    size_t offset = directory_length;
    if (needs_slash) path[offset++] = '/';
    memcpy(path + offset, name, name_length + 1);
    return path;
}

/* Ищет в каталоге имена с нужным префиксом и суффиксом текущего слова. */
static int add_directory_matches(CompletionMatches *matches,
                                 const char *directory,
                                 const char *display_prefix,
                                 const char *prefix, size_t prefix_length,
                                 const char *suffix, size_t suffix_length)
{
    /* Недоступный каталог означает отсутствие вариантов, а не ошибку редактора. */
    DIR *stream = opendir(directory);
    if (stream == NULL) return 0;
    int result = 0;
    struct dirent *entry;
    /* Скрытые файлы предлагаются только если пользователь уже ввёл точку. */
    const char *base_prefix = strrchr(prefix, '/');
    base_prefix = base_prefix == NULL ? prefix : base_prefix + 1;
    while ((entry = readdir(stream)) != NULL) {
        if (entry->d_name[0] == '.' && base_prefix[0] != '.') continue;
        size_t display_length = strlen(display_prefix);
        size_t entry_length = strlen(entry->d_name);
        if (display_length > SIZE_MAX - entry_length - 1) continue;
        /* Отображаемое имя включает путь каталога, введённый пользователем. */
        char *candidate = malloc(display_length + entry_length + 1);
        if (candidate == NULL) {
            result = -1;
            break;
        }
        memcpy(candidate, display_prefix, display_length);
        memcpy(candidate + display_length, entry->d_name, entry_length + 1);
        if (!completion_matches_word(candidate, prefix, prefix_length,
                                     suffix, suffix_length)) {
            free(candidate);
            continue;
        }

        /* Проверяем тип полного пути, чтобы для каталога добавить '/' при вставке. */
        char *full_path = join_path(directory, entry->d_name);
        struct stat attributes;
        int is_directory = full_path != NULL
            && stat(full_path, &attributes) == 0
            && S_ISDIR(attributes.st_mode);
        free(full_path);
        if (completion_add(matches, candidate, is_directory) < 0) result = -1;
        free(candidate);
        if (result < 0) break;
    }
    if (closedir(stream) < 0 && result == 0) result = -1;
    return result;
}

/* Проверяет, ожидает ли текущая позиция имя команды, а не аргумент. */
static int command_position(const char *buffer, size_t token_start)
{
    while (token_start != 0
           && isspace((unsigned char)buffer[token_start - 1]))
        token_start--;
    if (token_start == 0) return 1;
    return strchr("|&;(", buffer[token_start - 1]) != NULL;
}

/* Добавляет встроенные команды и исполняемые имена из каталогов PATH. */
static int add_command_matches(CompletionMatches *matches,
                               const char *prefix, size_t prefix_length,
                               const char *suffix, size_t suffix_length)
{
    static const char *const builtins[] = {
        "cd", "pwd", "echo", "help", "exit", "jobs", "fg", "bg",
        "kill", "wait"
    };
    /* Сначала отдаём приоритет точному имени встроенной команды. */
    /* Если точного совпадения нет, включаем все встроенные команды с подходящим префиксом. */
    for (size_t i = 0; i < sizeof(builtins) / sizeof(builtins[0]); i++) {
        size_t length = strlen(builtins[i]);
        if (prefix_length <= length && suffix_length == length - prefix_length
            && memcmp(builtins[i], prefix, prefix_length) == 0
            && memcmp(builtins[i] + prefix_length, suffix, suffix_length) == 0)
            return completion_add(matches, builtins[i], 0);
    }
    for (size_t i = 0; i < sizeof(builtins) / sizeof(builtins[0]); i++) {
        if (completion_matches_word(builtins[i], prefix, prefix_length,
                                    suffix, suffix_length)
            && completion_add(matches, builtins[i], 0) < 0)
            return -1;
    }

    /* Внешние команды ищутся только в каталогах из текущего PATH. */
    const char *path = getenv("PATH");
    if (path == NULL) return 0;
    const char *part = path;
    for (;;) {
        const char *separator = strchr(part, ':');
        size_t directory_length = separator == NULL
            ? strlen(part) : (size_t)(separator - part);
        char *directory = directory_length == 0
            ? strdup(".") : strndup(part, directory_length);
        if (directory == NULL) return -1;
        DIR *stream = opendir(directory);
        /* Неисполняемые и не-файловые записи PATH не показываются как команды. */
        if (stream != NULL) {
            struct dirent *entry;
            while ((entry = readdir(stream)) != NULL) {
                if (!completion_matches_word(entry->d_name, prefix,
                                            prefix_length, suffix,
                                            suffix_length))
                    continue;
                char *candidate_path = join_path(directory, entry->d_name);
                struct stat attributes;
                int executable = candidate_path != NULL
                    && stat(candidate_path, &attributes) == 0
                    && S_ISREG(attributes.st_mode)
                    && access(candidate_path, X_OK) == 0;
                free(candidate_path);
                if (executable
                    && completion_add(matches, entry->d_name, 0) < 0) {
                    (void)closedir(stream);
                    free(directory);
                    return -1;
                }
            }
            if (closedir(stream) < 0) {
                free(directory);
                return -1;
            }
        }
        free(directory);
        if (separator == NULL) break;
        part = separator + 1;
    }
    return 0;
}

/* Находит общий UTF-8-префикс всех вариантов для автоматической вставки Tab. */
static size_t common_prefix_length(const CompletionMatches *matches)
{
    size_t common = strlen(matches->items[0].name);
    for (size_t i = 1; i < matches->count; i++) {
        size_t length = strlen(matches->items[i].name);
        if (length < common) common = length;
        size_t index = 0;
        while (index < common
               && matches->items[0].name[index] == matches->items[i].name[index])
            index++;
        common = index;
    }
    /* Не заканчиваем общий префикс посреди многобайтного символа. */
    while (common != 0
           && character_continuation(
               (unsigned char)matches->items[0].name[common]))
        common--;
    return common;
}

/* Сортирует варианты лексикографически для устойчивого вывода в терминал. */
static int completion_match_compare(const void *left, const void *right)
{
    const CompletionMatch *first = left;
    const CompletionMatch *second = right;
    return strcmp(first->name, second->name);
}

/* Экранирует только вставляемую часть имени, сохраняя обычные символы UTF-8. */
static int escaped_middle(const char *text, size_t length, char **result,
                          size_t *result_length)
{
    if (length > (SIZE_MAX - 1) / 2) {
        errno = EOVERFLOW;
        return -1;
    }
    char *encoded = malloc(length * 2 + 1);
    if (encoded == NULL) return -1;
    size_t output = 0;
    for (size_t i = 0; i < length; i++) {
        unsigned char character = (unsigned char)text[i];
        /* Небезопасный ASCII защищается обратной косой чертой; UTF-8-кодовые байты не меняются. */
        if (character < 0x80U && !isalnum(character)
            && strchr("_./:-+=", character) == NULL)
            encoded[output++] = '\\';
        encoded[output++] = (char)character;
    }
    encoded[output] = '\0';
    *result = encoded;
    *result_length = output;
    return 0;
}

/* Выводит все варианты колонками и затем восстанавливает редактируемую строку. */
static int display_matches(const CompletionMatches *matches,
                           char *buffer, size_t length, size_t cursor,
                           const char *prompt)
{
    /* Если терминал не сообщил ширину, используем безопасное значение по умолчанию. */
    size_t terminal_width = 80;
    struct winsize terminal_size;
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &terminal_size) == 0
        && terminal_size.ws_col != 0)
        terminal_width = terminal_size.ws_col;

    size_t longest = 0;
    for (size_t i = 0; i < matches->count; i++) {
        size_t name_width = character_count(matches->items[i].name,
                                             strlen(matches->items[i].name));
        if (matches->items[i].directory) name_width++;
        if (name_width > longest) longest = name_width;
    }
    /* Для каждого имени резервируем одинаковую ширину ячейки с промежутком. */
    size_t cell_width = longest + 2;
    size_t columns = terminal_width / cell_width;
    if (columns == 0) columns = 1;
    if (columns > matches->count) columns = matches->count;
    /* Выбираем вертикальное заполнение колонок и вычисляем число строк таблицы. */
    size_t rows = (matches->count + columns - 1) / columns;

    if (write_all("\r\n", 2) < 0) return -1;
    for (size_t row = 0; row < rows; row++) {
        for (size_t column = 0; column < columns; column++) {
            size_t index = column * rows + row;
            if (index >= matches->count) continue;
            const CompletionMatch *match = &matches->items[index];
            size_t name_length = strlen(match->name);
            size_t display_width = character_count(match->name, name_length);
            if (write_all(match->name, name_length) < 0) return -1;
            if (match->directory) {
                if (write_all("/", 1) < 0) return -1;
                display_width++;
            }
            if (column + 1 < columns && (column + 1) * rows + row < matches->count
                && write_spaces(cell_width - display_width) < 0)
                return -1;
        }
        if (write_all("\r\n", 2) < 0) return -1;
    }
    return write_all(prompt, strlen(prompt)) < 0
        || write_all(buffer, length) < 0
        || move_cursor('D', character_count(buffer + cursor, length - cursor)) < 0
        ? -1 : 0;
}

/* Дополняет слово под курсором и при неоднозначности показывает отсортированные варианты. */
static int complete_current_word(char *buffer, size_t size, size_t *length,
                                 size_t *cursor, const char *prompt)
{
    size_t start = *cursor;
    size_t end = *cursor;
    while (start != 0 && !completion_boundary(buffer[start - 1])) start--;
    while (end < *length && !completion_boundary(buffer[end])) end++;
    /* Сложный контекст кавычек не переписывается автоматическим дополнением. */
    if (has_quote_or_escape(buffer, start, end)) return 0;

    size_t prefix_length = *cursor - start;
    size_t suffix_length = end - *cursor;
    const char *prefix = buffer + start;
    const char *suffix = buffer + *cursor;
    CompletionMatches matches = {0};
    int result;
    const char *slash = NULL;
    /* Последний '/' задаёт каталог, в котором нужно искать имя файла. */
    for (size_t i = 0; i < prefix_length; i++)
        if (prefix[i] == '/') slash = prefix + i;
    for (size_t i = *cursor; i < end; i++)
        if (buffer[i] == '/') {
            completion_matches_free(&matches);
            return 0;
        }

    /* В начале команды предлагаем встроенные команды и исполняемые файлы; иначе — пути. */
    if (slash == NULL && command_position(buffer, start)) {
        result = add_command_matches(&matches, prefix, prefix_length,
                                     suffix, suffix_length);
    } else {
        size_t display_directory_length = slash == NULL
            ? 0 : (size_t)(slash - prefix) + 1;
        char *display_directory = strndup(prefix, display_directory_length);
        char *directory;
        if (slash == NULL) directory = strdup(".");
        else if (display_directory_length == 1) directory = strdup("/");
        else directory = strndup(prefix, display_directory_length - 1);
        if (display_directory == NULL || directory == NULL) {
            free(display_directory);
            free(directory);
            completion_matches_free(&matches);
            return -1;
        }
        result = add_directory_matches(&matches, directory,
                                       display_directory, prefix,
                                       prefix_length, suffix, suffix_length);
        free(display_directory);
        free(directory);
    }
    if (result < 0 || matches.count == 0) {
        completion_matches_free(&matches);
        return result;
    }

    /* Сортировка нужна для стабильного выбора первого варианта и общего префикса. */
    qsort(matches.items, matches.count, sizeof(*matches.items),
          completion_match_compare);
    size_t common_length = common_prefix_length(&matches);
    size_t longest_missing = strlen(matches.items[0].name)
        - prefix_length - suffix_length;
    for (size_t i = 1; i < matches.count; i++) {
        size_t missing = strlen(matches.items[i].name)
            - prefix_length - suffix_length;
        if (missing < longest_missing) longest_missing = missing;
    }
    size_t missing_length = common_length > prefix_length
        ? common_length - prefix_length : 0;
    if (missing_length > longest_missing) missing_length = longest_missing;
    char *middle = NULL;
    size_t middle_length = 0;
    if (escaped_middle(matches.items[0].name + prefix_length, missing_length,
                       &middle, &middle_length) < 0) {
        completion_matches_free(&matches);
        return -1;
    }

    /* Единственный результат завершается '/' для каталога или пробелом для команды/файла. */
    char added_character = '\0';
    if (matches.count == 1) {
        if (matches.items[0].directory) {
            if (end == *length || buffer[end] != '/') added_character = '/';
        } else if (end == *length || !completion_boundary(buffer[end])) {
            added_character = ' ';
        }
    }

    /* Оцениваем размер до сборки новой строки, чтобы не перезаписать исходный буфер. */
    size_t old_length = *length;
    size_t added_length = middle_length
        + (added_character == '\0' ? 0U : 1U);
    if (added_length > size - 1 - old_length) {
        free(middle);
        completion_matches_free(&matches);
        errno = EOVERFLOW;
        return -1;
    }
    size_t new_length = old_length + added_length;
    char *replacement = malloc(new_length + 1);
    if (replacement == NULL) {
        free(middle);
        completion_matches_free(&matches);
        return -1;
    }
    /* Собираем строку из левой части, дополнения и исходного суффикса. */
    size_t output = 0;
    memcpy(replacement + output, buffer, *cursor);
    output += *cursor;
    memcpy(replacement + output, middle, middle_length);
    output += middle_length;
    memcpy(replacement + output, buffer + *cursor, end - *cursor);
    output += end - *cursor;
    if (added_character != '\0') replacement[output++] = added_character;
    memcpy(replacement + output, buffer + end, old_length - end);
    output += old_length - end;
    replacement[output] = '\0';
    size_t new_cursor = *cursor + middle_length;
    if (matches.count == 1)
        new_cursor += suffix_length + (added_character == '\0' ? 0U : 1U);
    /* Перерисовываем строку только после полного формирования нового содержимого. */
    if (replace_line_at_cursor(buffer, size, length, cursor, replacement,
                               new_cursor) < 0) {
        free(replacement);
        free(middle);
        completion_matches_free(&matches);
        return -1;
    }
    free(replacement);
    free(middle);
    if (matches.count > 1)
        result = display_matches(&matches, buffer, *length, *cursor, prompt);
    completion_matches_free(&matches);
    return result;
}

/* Включает посимвольный режим терминала и читает одну редактируемую строку. */
int line_editor_read_line(char **buffer, size_t *capacity,
                          const char *prompt,
                          LineEditorHistory *history,
                          int history_enabled,
                          LineEditorEventCheck check_events,
                          LineEditorNotification notify,
                          void *context)
{
    /* Проверяем интерфейс до доступа к буферам и терминалу. */
    if (buffer == NULL || capacity == NULL || prompt == NULL || history == NULL) {
        errno = EINVAL;
        return LINE_EDITOR_ERROR;
    }
    if (reserve_line_buffer(buffer, capacity, 1) < 0) return LINE_EDITOR_ERROR;
    if (history_enabled
        && reserve_line_buffer(buffer, capacity,
                              history_buffer_requirement(history)) < 0)
        return LINE_EDITOR_ERROR;
    char *line = *buffer;
    size_t size = *capacity;

    /* Сохраняем исходные настройки и отключаем канонический ввод с эхо-выводом. */
    struct termios original;
    if (tcgetattr(STDIN_FILENO, &original) < 0) return LINE_EDITOR_ERROR;
    struct termios edited = original;
    edited.c_lflag &= (tcflag_t)~(ICANON | ECHO | IEXTEN);
    edited.c_iflag &= (tcflag_t)~(IXON | IXOFF);
    edited.c_cc[VMIN] = 1;
    edited.c_cc[VTIME] = 0;
    int changed;
    do {
        changed = tcsetattr(STDIN_FILENO, TCSANOW, &edited);
    } while (changed < 0 && errno == EINTR);
    if (changed < 0) return LINE_EDITOR_ERROR;

    /* length и cursor измеряются байтами, экранные перемещения — символами UTF-8. */
    size_t length = 0;
    size_t cursor = 0;
    size_t history_position = history->count;
    char *draft = NULL;
    line[0] = '\0';
    int result = LINE_EDITOR_ERROR;

    /* Цикл обрабатывает сигналы, клавиши редактирования и ввод обычных байтов. */
    for (;;) {
        int event_result = check_for_events(line, length, cursor, prompt,
                                            check_events, notify, context);
        if (event_result == LINE_EDITOR_INTERRUPTED) {
            result = event_result;
            break;
        }
        if (event_result < 0) break;

        unsigned char character;
        int read_result = read_byte(&character);
        if (read_result < 0 && errno == EINTR) continue;
        if (read_result < 0) break;
        if (read_result == 0) {
            if (length == 0) {
                result = LINE_EDITOR_EOF;
                break;
            }
            character = '\n';
        }

        /* Enter завершает логическую строку и добавляет ожидаемый парсером перевод строки. */
        if (character == '\n' || character == '\r') {
            if (length > SIZE_MAX - 2
                || reserve_line_buffer(&line, &size, length + 2) < 0) {
                *buffer = line;
                *capacity = size;
                break;
            }
            line[length++] = '\n';
            line[length] = '\0';
            if (write_all("\n", 1) < 0) break;
            result = LINE_EDITOR_LINE;
            break;
        }
        /* Ctrl-D означает EOF на пустой строке либо завершает уже введённую строку. */
        if (character == 0x04U) {
            if (length == 0) {
                result = LINE_EDITOR_EOF;
                break;
            }
            character = '\n';
            if (length > SIZE_MAX - 2
                || reserve_line_buffer(&line, &size, length + 2) < 0) {
                *buffer = line;
                *capacity = size;
                break;
            }
            line[length++] = '\n';
            line[length] = '\0';
            if (write_all("\n", 1) < 0) break;
            result = LINE_EDITOR_LINE;
            break;
        }
        if (character == 0x01U) {
            size_t left = character_count(line, cursor);
            if (move_cursor('D', left) < 0) break;
            cursor = 0;
            continue;
        }
        if (character == 0x05U) {
            if (move_to_end(line, length, cursor) < 0) break;
            cursor = length;
            continue;
        }
        if (character == 0x15U) {
            if (replace_line(line, size, &length, &cursor, "") < 0) break;
            continue;
        }
        /* Esc начинает последовательность стрелки, Home/End или Delete. */
        if (character == 0x1bU) {
            EditorKey key = KEY_NONE;
            int escape_result = parse_escape_sequence(&key);
            if (escape_result < 0 && errno == EINTR) continue;
            if (escape_result < 0) break;
            if (key == KEY_LEFT && cursor != 0) {
                size_t previous = previous_character(line, cursor);
                if (move_cursor('D', 1) < 0) break;
                cursor = previous;
            } else if (key == KEY_RIGHT && cursor != length) {
                size_t next = next_character(line, length, cursor);
                if (move_cursor('C', 1) < 0) break;
                cursor = next;
            } else if (key == KEY_HOME) {
                if (move_cursor('D', character_count(line, cursor)) < 0) break;
                cursor = 0;
            } else if (key == KEY_END) {
                if (move_to_end(line, length, cursor) < 0) break;
                cursor = length;
            } else if (key == KEY_DELETE) {
                if (delete_character(line, &length, &cursor, 0) < 0) break;
            } else if (history_enabled && key == KEY_UP) {
                if (history_move(line, size, &length, &cursor,
                                 &history_position, &draft, history, -1) < 0)
                    break;
            } else if (history_enabled && key == KEY_DOWN) {
                if (history_move(line, size, &length, &cursor,
                                 &history_position, &draft, history, 1) < 0)
                    break;
            }
            continue;
        }
        /* Backspace и Ctrl-H удаляют символ слева от курсора. */
        if (character == 0x7fU || character == 0x08U) {
            if (delete_character(line, &length, &cursor, 1) < 0) break;
            continue;
        }
        if (character == '\t') {
            /* Дополняем только слово без кавычек и повторяем попытку при росте буфера. */
            int completed;
            do {
                completed = complete_current_word(
                    line, size, &length, &cursor, prompt);
                if (completed >= 0 || errno != EOVERFLOW) break;
                if (size > SIZE_MAX / 2
                    || reserve_line_buffer(&line, &size, size * 2) < 0)
                    break;
                *buffer = line;
                *capacity = size;
            } while (1);
            if (completed < 0) break;
            continue;
        }
        /* Остальные управляющие байты игнорируются, чтобы не внедрять их в команду. */
        if (character < 0x20U) continue;
        if (length > SIZE_MAX - 2
            || reserve_line_buffer(&line, &size, length + 2) < 0) {
            *buffer = line;
            *capacity = size;
            break;
        }

        /* Вставка сдвигает хвост и NUL-байт вправо, не уничтожая символы после курсора. */
        memmove(line + cursor + 1, line + cursor, length - cursor + 1);
        line[cursor] = (char)character;
        length++;
        cursor++;
        size_t tail_columns = character_count(line + cursor, length - cursor);
        if (write_all(line + cursor - 1, 1) < 0
            || write_all(line + cursor, length - cursor) < 0
            || move_cursor('D', tail_columns) < 0)
            break;
    }

    /* Возвращаем возможный новый адрес буфера вызывающему коду даже при ошибке. */
    *buffer = line;
    *capacity = size;
    free(draft);
    if (result == LINE_EDITOR_TOO_LONG
        && (clear_input(line, length, cursor) < 0 || write_all("\n", 1) < 0))
        result = LINE_EDITOR_ERROR;
    /* Восстанавливаем исходный режим терминала на всех путях выхода из цикла. */
    int saved_errno = errno;
    do {
        changed = tcsetattr(STDIN_FILENO, TCSANOW, &original);
    } while (changed < 0 && errno == EINTR);
    if (changed < 0 && result >= 0) {
        result = LINE_EDITOR_ERROR;
        saved_errno = errno;
    }
    errno = saved_errno;
    return result;
}

#ifndef LINE_EDITOR_H
#define LINE_EDITOR_H

/* Объявляет интерфейс интерактивного редактора строки и истории команд. */

#include <stddef.h>

#define LINE_EDITOR_HISTORY_LIMIT 100U

typedef struct {
    char *entries[LINE_EDITOR_HISTORY_LIMIT]; /* Копии последних команд сеанса. */
    size_t count;                             /* Число занятых записей истории. */
} LineEditorHistory;

typedef enum {
    /* Во время чтения не возникло события, требующего обработки. */
    LINE_EDITOR_EVENT_NONE,
    /* Изменилось состояние дочернего процесса. */
    LINE_EDITOR_EVENT_CHILD,
    /* Пользователь прервал ввод на приглашении. */
    LINE_EDITOR_EVENT_INTERRUPT
} LineEditorEvent;

/* Проверяет асинхронные события без чтения следующего символа. */
typedef LineEditorEvent (*LineEditorEventCheck)(void *context);
/* Выводит уведомления после обработки события редактором. */
typedef void (*LineEditorNotification)(void *context);

enum {
    LINE_EDITOR_ERROR = -1,
    LINE_EDITOR_INTERRUPTED = -2,
    LINE_EDITOR_TOO_LONG = -3,
    LINE_EDITOR_EOF = 0,
    LINE_EDITOR_LINE = 1
};

/*
 * Читает одну команду в интерактивном режиме и обновляет динамический буфер.
 * history_enabled управляет стрелками вверх/вниз; callbacks позволяют во время
 * ожидания клавиш обработать SIGCHLD и прерывание ввода на приглашении.
 */
int line_editor_read_line(char **buffer, size_t *capacity, const char *prompt,
                          LineEditorHistory *history,
                          int history_enabled,
                          LineEditorEventCheck check_events,
                          LineEditorNotification notify,
                          void *context);
/* Добавляет команду в ограниченную историю текущего сеанса. */
int line_editor_history_add(LineEditorHistory *history, const char *line);
/* Освобождает все строки истории. */
void line_editor_history_free(LineEditorHistory *history);

#endif

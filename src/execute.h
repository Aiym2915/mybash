#ifndef EXECUTE_H
#define EXECUTE_H

/* Объявляет состояние оболочки и интерфейс исполнительного модуля. */

#include "ast.h"

#include <sys/types.h>

typedef struct {
    int interactive;       /* Запущена ли оболочка на управляющем терминале. */
    int should_exit;       /* Запросила ли встроенная команда exit завершение главного цикла. */
    int exit_status;       /* Код, с которым оболочка должна завершиться. */
    int last_status;       /* Код последней выполненной команды для раскрытия $?. */
    int exit_warned;       /* Уже предупреждали ли об остановленных заданиях. */
    pid_t shell_pgid;      /* Группа процессов самой оболочки. */
    int tty_fd;            /* Отдельный дескриптор управляющего терминала. */
    int last_wait_stopped; /* Завершилось ли последнее ожидание остановкой задания. */
} Shell;

/* Выполняет дерево AST и обновляет последний код возврата оболочки. */
int execute_tree(Shell *shell, ASTNode *tree);
/* Настраивает группы процессов и сохраняет управляющий терминал. */
int execute_init(Shell *shell);
/* Освобождает ресурсы, выделенные исполнительным модулем. */
void execute_cleanup(Shell *shell);
/* Печатает уведомления о завершённых фоновых заданиях. */
void execute_notify(Shell *shell);
/* Сообщает, установлен ли флаг ожидающего SIGCHLD. */
int execute_chld_pending(void);
/* Собирает статусы детей и сообщает редактору, требуется ли перерисовка. */
int execute_child_event_needs_redraw(Shell *shell);

#endif

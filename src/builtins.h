#ifndef BUILTINS_H
#define BUILTINS_H

/* Объявляет контекст и интерфейс встроенных команд оболочки. */

#include "execute.h"

#include <sys/types.h>

typedef struct {
    Shell *shell; /* Состояние оболочки, доступное встроенной команде. */
    /* Ожидает группу процессов и при необходимости передаёт ей терминал. */
    int (*wait_group)(Shell *shell, pid_t pgid, int foreground);
    /* Собирает статусы детей после отложенного SIGCHLD. */
    void (*reap_pending)(void);
} BuiltinContext;

/* Выполняет встроенную команду; возвращает -1, если команда внешняя. */
int builtin_run(BuiltinContext *context, char **argv);

#endif

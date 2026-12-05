#ifndef REDIR_H
#define REDIR_H

/* Объявляет функцию последовательного применения перенаправлений AST. */

#include "ast.h"

/* Применяет список перенаправлений слева направо с заданным кодом $?. */
int redir_apply(const Redirection *redirections, int last_status);

#endif

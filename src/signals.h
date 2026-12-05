#ifndef SIGNALS_H
#define SIGNALS_H

/* Объявляет настройку сигналов оболочки и запросы ожидающих событий. */

/* Устанавливает обработчики оболочки, учитывая интерактивный режим. */
int mysh_signals_install(int interactive);
/* Восстанавливает стандартные действия сигналов в дочернем процессе. */
int mysh_signals_default_child(void);
/* Проверяет наличие необработанного SIGCHLD. */
int mysh_sigchld_pending(void);
/* Сбрасывает флаг ожидающего SIGCHLD после сбора статусов. */
void mysh_sigchld_clear(void);
/* Читает и сбрасывает флаг прерывания интерактивного ввода. */
int mysh_prompt_interrupt_take(void);

#endif

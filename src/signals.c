/* Устанавливает обработчики сигналов оболочки и дочерних процессов. */
#include "signals.h"
#include "state.h"

#include <errno.h>
#include <signal.h>
#include <stddef.h>

/* Повторяет sigaction при EINTR, чтобы не терять установку обработчика. */
static int set_action(int signal_number, const struct sigaction *action)
{
    int result;
    /* Некоторые системные вызовы могут прерваться; повторяем только при EINTR. */
    do {
        result = sigaction(signal_number, action, NULL);
    } while (result < 0 && errno == EINTR);
    return result;
}

/* Настраивает SIGCHLD, реакции интерактивного ввода и защиту оболочки от фоновых сигналов терминала. */
int mysh_signals_install(int interactive)
{
    struct sigaction action = {0};
    /* Сначала настраиваем сбор событий о детях во всех режимах оболочки. */
    action.sa_handler = mysh_child_changed_handler;
    if (sigemptyset(&action.sa_mask) < 0) return -1;
    /* Без SIGCHLD оболочка не узнает о завершении фоновых процессов. */
    if (set_action(SIGCHLD, &action) < 0) return -1;
    /* Неинтерактивному режиму не нужны обработчики клавиш терминала. */
    if (!interactive) return 0;

    /* На приглашении сигналы только ставят флаг; редактор безопасно обновит строку позже. */
    action.sa_handler = mysh_prompt_interrupt_handler;
    /* На приглашении Ctrl-C и Ctrl-Z обновляют состояние редактора, а не завершают оболочку. */
    if (set_action(SIGINT, &action) < 0) return -1;
    if (set_action(SIGTSTP, &action) < 0) return -1;

    const int ignored_signals[] = {SIGQUIT, SIGTTIN, SIGTTOU};
    /* Оболочка не должна сама завершаться или останавливаться из-за управления терминалом. */
    action.sa_handler = SIG_IGN;
    for (size_t i = 0; i < sizeof(ignored_signals) / sizeof(ignored_signals[0]); i++) {
        if (set_action(ignored_signals[i], &action) < 0) return -1;
    }
    return 0;
}
/* Возвращает дочернему процессу стандартные реакции на сигналы. */
int mysh_signals_default_child(void)
{
    /* Команды должны получать обычные реакции на сигналы вместо обработчиков оболочки. */
    const int child_signals[] = {
        SIGCHLD, SIGINT, SIGQUIT, SIGTSTP, SIGTTIN, SIGTTOU
    };
    struct sigaction action = {0};
    action.sa_handler = SIG_DFL;
    if (sigemptyset(&action.sa_mask) < 0) return -1;
    /* До exec дочерний процесс должен забыть обработчики, установленные оболочкой. */
    for (size_t i = 0; i < sizeof(child_signals) / sizeof(child_signals[0]); i++) {
        if (set_action(child_signals[i], &action) < 0) return -1;
    }
    return 0;
}

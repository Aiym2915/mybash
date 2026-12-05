/* Хранит единственное изменяемое глобальное состояние и флаги обработчиков сигналов. */
#include "state.h"

#include <errno.h>

static MyshGlobalState global_state;

/* Возвращает адрес единственного экземпляра состояния оболочки. */
MyshGlobalState *mysh_global_state(void)
{
    return &global_state;
}

/* Ставит флаг SIGCHLD; обработчик не вызывает небезопасные функции. */
void mysh_child_changed_handler(int signal_number)
{
    /* Обработчик сохраняет errno, чтобы не менять состояние прерванного системного вызова. */
    int saved_errno = errno;
    (void)signal_number;
    /* Обработчик только выставляет атомарный флаг; waitpid вызывается позже в обычном потоке. */
    global_state.child_changed = 1;
    /* Возвращаем errno, которое могло измениться при обработке сигнала. */
    errno = saved_errno;
}

/* Ставит флаг прерывания ввода, который позже обработает редактор строки. */
void mysh_prompt_interrupt_handler(int signal_number)
{
    /* Аналогично SIGCHLD, обработчик не выполняет ввод-вывод или выделение памяти. */
    int saved_errno = errno;
    (void)signal_number;
    /* Редактор увидит флаг при следующей проверке событий и обновит строку. */
    global_state.prompt_interrupted = 1;
    errno = saved_errno;
}

/* Проверяет флаг изменения состояния дочерних процессов. */
int mysh_sigchld_pending(void)
{
    /* sig_atomic_t позволяет безопасно читать флаг, который меняет обработчик. */
    return global_state.child_changed != 0;
}

/* Сбрасывает флаг перед опросом; новое SIGCHLD сможет установить его снова. */
void mysh_sigchld_clear(void)
{
    global_state.child_changed = 0;
}

/* Атомарно получает и сбрасывает флаг прерывания приглашения. */
int mysh_prompt_interrupt_take(void)
{
    /* Событие забирается однократно: после чтения сбрасываем общий флаг. */
    int pending = global_state.prompt_interrupted != 0;
    global_state.prompt_interrupted = 0;
    return pending;
}

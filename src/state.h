#ifndef STATE_H
#define STATE_H

/* Хранит общие данные оболочки и флаги, безопасные для обработчиков сигналов. */

#include "jobs.h"

#include <signal.h>

typedef struct {
    pid_t pid;  /* PID завершённого процесса, статус которого ещё можно запросить. */
    int status; /* Сохранённый код завершения процесса. */
} CompletedProcess;

typedef struct {
    Job *job_table;                      /* Динамическая таблица фоновых заданий. */
    size_t job_capacity;                 /* Число выделенных записей таблицы. */
    unsigned long next_job_order;        /* Счётчик для выбора маркеров %+ и %-. */
    CompletedProcess *completed_processes; /* Коды завершения удалённых процессов. */
    size_t completed_count;              /* Число сохранённых кодов завершения. */
    size_t completed_capacity;           /* Вместимость массива завершённых процессов. */
    volatile sig_atomic_t child_changed; /* Флаг, устанавливаемый обработчиком SIGCHLD. */
    volatile sig_atomic_t prompt_interrupted; /* Флаг Ctrl-C или Ctrl-Z на приглашении. */
} MyshGlobalState;

/* Возвращает единственный экземпляр общего состояния оболочки. */
MyshGlobalState *mysh_global_state(void);
/* Асинхронно помечает изменение состояния дочернего процесса. */
void mysh_child_changed_handler(int signal_number);
/* Асинхронно помечает прерывание ввода на приглашении. */
void mysh_prompt_interrupt_handler(int signal_number);

#endif

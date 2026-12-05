#ifndef JOBS_H
#define JOBS_H

/* Описывает таблицу заданий и состояния каждого процесса оболочки. */

#include <stddef.h>
#include <sys/types.h>

#define JOB_TEXT_CAPACITY 256 /* Максимальный буфер отображаемой команды задания. */
#define SHELL_SIGNAL_STATUS_BASE 128 /* База соглашения 128 + номер сигнала. */

typedef enum {
    /* Хотя бы один процесс задания ещё выполняется. */
    JOB_RUNNING,
    /* Все незавершённые процессы задания приостановлены. */
    JOB_STOPPED,
    /* Все процессы задания завершились. */
    JOB_DONE
} JobState;

typedef struct {
    pid_t pid;       /* Идентификатор одного процесса задания. */
    JobState state;  /* Последнее известное состояние этого процесса. */
    int status;      /* Код завершения либо 128 плюс номер сигнала. */
} JobProcess;

typedef struct {
    pid_t pgid;                    /* Идентификатор группы процессов задания. */
    int number;                    /* Номер задания в оболочке. */
    unsigned long order;           /* Порядок для маркеров текущего и предыдущего. */
    JobState state;                /* Состояние группы по состояниям её процессов. */
    int status;                    /* Итоговый код последнего процесса задания. */
    char text[JOB_TEXT_CAPACITY];  /* Команда для вывода в jobs и уведомлениях. */
    JobProcess *processes;         /* Состояния всех процессов группы. */
    size_t process_count;          /* Число элементов массива processes. */
} Job;

/* Добавляет задание без списка PID или с заданным общим состоянием. */
int jobs_add(pid_t pgid, const char *text, JobState state);
/* Регистрирует задание и копирует состояния всех его процессов. */
int jobs_add_processes(pid_t pgid, const JobProcess *processes, size_t count,
                       const char *text);
/* Ищет задание по %n, %+ или %- и возвращает NULL при отсутствии. */
Job *jobs_find_spec(const char *spec);
/* Ищет задание по идентификатору группы процессов. */
Job *jobs_find_pgid(pid_t pgid);
/* Ищет PID среди заданий и при успехе сообщает его владельца. */
JobProcess *jobs_find_process(pid_t pid, Job **owner);
/* Извлекает сохранённый код уже удалённого процесса по его PID. */
int jobs_take_completed_status(pid_t pid, int *status);
/* Возвращает запись задания по индексу внутреннего массива. */
Job *jobs_at(size_t index);
/* Возвращает вместимость таблицы, включая свободные записи. */
size_t jobs_count(void);
/* Возвращает маркер текущего или предыдущего активного задания. */
char jobs_marker(const Job *job);
/* Собирает ожидающие статусы завершения, остановки и продолжения процессов. */
void jobs_reap(void);
/* Применяет результат waitpid к соответствующему процессу и заданию. */
void jobs_record_status(pid_t pid, int status);
/* Помечает незавершённые процессы задания выполняющимися. */
void jobs_mark_running(Job *job);
/* Помечает задание фоновым и обновляет его порядок. */
void jobs_mark_background(Job *job);
/* Помечает незавершённые процессы задания остановленными. */
void jobs_mark_stopped(Job *job);
/* Выводит уведомления и удаляет завершённые задания в интерактивном режиме. */
void jobs_notify(int interactive);
/* Подсчитывает задания, которые сейчас остановлены. */
size_t jobs_stopped_count(void);
/* Удаляет задание, сохраняя коды завершения отдельных процессов. */
void jobs_remove(Job *job);
/* Освобождает таблицу заданий и сохранённые коды завершения. */
void jobs_free(void);

#endif

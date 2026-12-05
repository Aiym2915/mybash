/* Хранит задания оболочки и собирает изменения состояний процессов в основном потоке. */
#include "jobs.h"
#include "state.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>

#define INITIAL_JOB_CAPACITY 16 /* Начальная вместимость динамических таблиц заданий и статусов. */

/* Пересчитывает состояние задания после изменения статуса одной стадии. */
static void job_update_state(Job *job);
/* Находит самое новое и предыдущее активные задания для маркеров %+ и %-. */
static void jobs_current_pair(MyshGlobalState *state, Job **current_out,
                              Job **previous_out);

/* Находит свободную запись или расширяет динамическую таблицу заданий. */
static int allocate_slot(MyshGlobalState *state, size_t *slot)
{
    for (size_t i = 0; i < state->job_capacity; i++) {
        if (state->job_table[i].pgid == 0) {
            *slot = i;
            return 0;
        }
    }

    /* Если свободных записей нет, увеличиваем таблицу вдвое. */
    size_t new_capacity = state->job_capacity == 0 ? INITIAL_JOB_CAPACITY
        : state->job_capacity * 2;
    Job *new_table = realloc(state->job_table, new_capacity * sizeof(*new_table));
    if (new_table == NULL) return -1;
    /* Новая область должна выглядеть как пустые задания с pgid == 0. */
    memset(new_table + state->job_capacity, 0,
           (new_capacity - state->job_capacity) * sizeof(*new_table));
    *slot = state->job_capacity;
    state->job_table = new_table;
    state->job_capacity = new_capacity;
    return 0;
}

/* Удаляет сохранённый результат процесса, если его PID запускается повторно. */
static void completed_remove_pid(MyshGlobalState *state, pid_t pid)
{
    /* Перебираем компактный массив ранее завершённых процессов. */
    for (size_t i = 0; i < state->completed_count; i++) {
        if (state->completed_processes[i].pid != pid) continue;
        /* Переставляем последний элемент: массив остаётся плотным без сдвига хвоста. */
        state->completed_processes[i] =
            state->completed_processes[--state->completed_count];
        return;
    }
}

/* Гарантирует место для сохранённых кодов завершения отдельных PID. */
static int completed_reserve(MyshGlobalState *state, size_t needed)
{
    if (needed <= state->completed_capacity) return 0;
    size_t new_capacity = state->completed_capacity == 0 ? INITIAL_JOB_CAPACITY
        : state->completed_capacity;
    while (new_capacity < needed) new_capacity *= 2;
    CompletedProcess *new_processes = realloc(
        state->completed_processes, new_capacity * sizeof(*new_processes));
    if (new_processes == NULL) return -1;
    /* Обновляем указатель только после успешного realloc. */
    state->completed_processes = new_processes;
    state->completed_capacity = new_capacity;
    return 0;
}

/* Регистрирует задание и копирует в него список процессов-конвейера. */
int jobs_add_processes(pid_t pgid, const JobProcess *processes, size_t count,
                       const char *text)
{
    /* Без корректной группы и списка PID невозможно отслеживать состояние задания. */
    if (pgid <= 0 || processes == NULL || count == 0) return -1;
    MyshGlobalState *state = mysh_global_state();
    size_t slot;
    if (allocate_slot(state, &slot) < 0) return -1;
    /* Таблица хранит свою копию массива, не зависящую от состояния вызывающего кода. */
    JobProcess *process_copy = malloc(count * sizeof(*process_copy));
    if (process_copy == NULL) return -1;
    memcpy(process_copy, processes, count * sizeof(*process_copy));
    /* PID мог раньше встречаться в сохранённом списке — новое задание отменяет эту запись. */
    for (size_t i = 0; i < count; i++)
        completed_remove_pid(state, process_copy[i].pid);

    /* Повторно используем минимальный свободный номер, начиная с единицы. */
    int number = 1;
    int used;
    do {
        used = 0;
        for (size_t i = 0; i < state->job_capacity; i++) {
            if (state->job_table[i].pgid != 0
                && state->job_table[i].number == number) {
                number++;
                used = 1;
                break;
            }
        }
    } while (used);

    /* Порядок запуска используется ниже для вычисления маркеров %+ и %-. */
    Job *job = &state->job_table[slot];
    job->pgid = pgid;
    job->number = number;
    job->order = ++state->next_job_order;
    job->state = JOB_RUNNING;
    job->status = 0;
    snprintf(job->text, sizeof(job->text), "%s", text == NULL ? "job" : text);
    job->processes = process_copy;
    job->process_count = count;
    job_update_state(job);
    return number;
}

/* Упрощённый интерфейс добавляет задание, состоящее из одного процесса. */
int jobs_add(pid_t pgid, const char *text, JobState state)
{
    JobProcess process = {pgid, state, 0};
    return jobs_add_processes(pgid, &process, 1, text);
}

/* Разбирает спецификаторы текущего, предыдущего или именованного задания. */
Job *jobs_find_spec(const char *spec)
{
    MyshGlobalState *state = mysh_global_state();
    if (spec == NULL || strcmp(spec, "%") == 0 || strcmp(spec, "%+") == 0) {
        /* Пустой спецификатор и %+ обозначают самое новое активное задание. */
        Job *current;
        Job *previous;
        jobs_current_pair(state, &current, &previous);
        return current;
    }

    if (strcmp(spec, "%-") == 0) {
        /* %- выбирает активное задание непосредственно перед текущим. */
        Job *current;
        Job *previous;
        jobs_current_pair(state, &current, &previous);
        return previous;
    }

    /* Для числового спецификатора допускаем запись как с %, так и без него. */
    if (spec[0] == '%') spec++;
    char *end;
    long number = strtol(spec, &end, 10);
    if (*spec == '\0' || *end != '\0') return NULL;
    for (size_t i = 0; i < state->job_capacity; i++) {
        Job *job = &state->job_table[i];
        if (job->pgid != 0 && job->number == number) return job;
    }
    return NULL;
}

/* Ищет запись задания по идентификатору группы процессов. */
Job *jobs_find_pgid(pid_t pgid)
{
    MyshGlobalState *state = mysh_global_state();
    for (size_t i = 0; i < state->job_capacity; i++)
        if (state->job_table[i].pgid == pgid && pgid != 0)
            return &state->job_table[i];
    return NULL;
}

/* Ищет PID внутри всех заданий и при необходимости возвращает владельца. */
JobProcess *jobs_find_process(pid_t pid, Job **owner)
{
    MyshGlobalState *state = mysh_global_state();
    for (size_t i = 0; i < state->job_capacity; i++) {
        Job *job = &state->job_table[i];
        /* Пустые слоты не содержат действительных массивов процессов. */
        if (job->pgid == 0) continue;
        for (size_t process_index = 0; process_index < job->process_count;
             process_index++) {
            if (job->processes[process_index].pid != pid) continue;
            if (owner != NULL) *owner = job;
            return &job->processes[process_index];
        }
    }
    if (owner != NULL) *owner = NULL;
    return NULL;
}

/* Возвращает сохранённый код процесса, чьё задание уже было удалено. */
int jobs_take_completed_status(pid_t pid, int *status)
{
    if (status == NULL) return 0;
    MyshGlobalState *state = mysh_global_state();
    for (size_t i = 0; i < state->completed_count; i++) {
        if (state->completed_processes[i].pid != pid) continue;
        /* Статус потребляется один раз, как при wait для уже собранного PID. */
        *status = state->completed_processes[i].status;
        state->completed_processes[i] =
            state->completed_processes[--state->completed_count];
        return 1;
    }
    return 0;
}

/* Возвращает слот по индексу или NULL за пределами выделенной таблицы. */
Job *jobs_at(size_t index)
{
    MyshGlobalState *state = mysh_global_state();
    return index < state->job_capacity ? &state->job_table[index] : NULL;
}

/* Возвращает число слотов таблицы, включая свободные записи. */
size_t jobs_count(void)
{
    return mysh_global_state()->job_capacity;
}

/* Выбирает маркер текущего задания, предыдущего либо обычного задания. */
char jobs_marker(const Job *job)
{
    Job *current;
    Job *previous;
    jobs_current_pair(mysh_global_state(), &current, &previous);
    return job == current ? '+' : job == previous ? '-' : ' ';
}

/* Находит два самых новых незавершённых задания для маркеров %+ и %-. */
static void jobs_current_pair(MyshGlobalState *state, Job **current_out,
                              Job **previous_out)
{
    Job *current = NULL;
    Job *previous = NULL;
    /* Порядок запуска, а не индекс таблицы, определяет приоритет задания. */
    for (size_t i = 0; i < state->job_capacity; i++) {
        Job *candidate = &state->job_table[i];
        if (candidate->pgid == 0 || candidate->state == JOB_DONE) continue;
        /* Новое задание становится текущим, а прежнее текущее — предыдущим. */
        if (current == NULL || candidate->order > current->order) {
            previous = current;
            current = candidate;
        } else if (previous == NULL || candidate->order > previous->order) {
            previous = candidate;
        }
    }
    *current_out = current;
    *previous_out = previous;
}

/* Собирает все доступные статусы детей, не блокируя работу оболочки. */
void jobs_reap(void)
{
    for (;;) {
        int status;
        pid_t pid = waitpid(-1, &status, WNOHANG | WUNTRACED | WCONTINUED);
        /* После EINTR продолжаем опрос, не теряя ожидающие события. */
        if (pid < 0 && errno == EINTR) continue;
        if (pid < 0 && errno != ECHILD) {
            fprintf(stderr, "mysh: waitpid: %s\n", strerror(errno));
            break;
        }
        if (pid <= 0) break;

        jobs_record_status(pid, status);
    }
}

/* Выводит общее состояние задания из состояний всех его процессов. */
static void job_update_state(Job *job)
{
    int running = 0;
    int stopped = 0;
    int all_done = 1;
    /* Смешанный конвейер остаётся выполняющимся, пока работает хотя бы одна стадия. */
    for (size_t i = 0; i < job->process_count; i++) {
        if (job->processes[i].state == JOB_RUNNING) running = 1;
        if (job->processes[i].state == JOB_STOPPED) stopped = 1;
        if (job->processes[i].state != JOB_DONE) all_done = 0;
    }

    /* Итоговый код задания берётся у последнего процесса конвейера. */
    if (all_done) {
        job->state = JOB_DONE;
        job->status = job->processes[job->process_count - 1].status;
    } else if (running) {
        job->state = JOB_RUNNING;
    } else if (stopped) {
        job->state = JOB_STOPPED;
        job->status = job->processes[job->process_count - 1].status;
    }
}

/* Применяет результат waitpid к PID и пересчитывает состояние его задания. */
void jobs_record_status(pid_t pid, int status)
{
    MyshGlobalState *state = mysh_global_state();
    for (size_t i = 0; i < state->job_capacity; i++) {
        Job *job = &state->job_table[i];
        if (job->pgid == 0) continue;
        for (size_t process_index = 0; process_index < job->process_count;
             process_index++) {
            JobProcess *process = &job->processes[process_index];
            if (process->pid != pid) continue;
            JobState previous_state = job->state;
            /* Остановка и завершение сигналом кодируются как 128 плюс номер сигнала. */
            if (WIFSTOPPED(status)) {
                process->state = JOB_STOPPED;
                process->status = SHELL_SIGNAL_STATUS_BASE + WSTOPSIG(status);
            }
            else if (WIFCONTINUED(status)) process->state = JOB_RUNNING;
            else if (WIFEXITED(status)) {
                process->state = JOB_DONE;
                process->status = WEXITSTATUS(status);
            } else if (WIFSIGNALED(status)) {
                process->state = JOB_DONE;
                process->status = SHELL_SIGNAL_STATUS_BASE + WTERMSIG(status);
            }
            job_update_state(job);
            /* Недавно остановленное задание становится текущим для %+ и %-. */
            if (job->state == JOB_STOPPED && previous_state != JOB_STOPPED)
                job->order = ++state->next_job_order;
            return;
        }
    }
}

/* Помечает все ещё живые процессы задания как выполняющиеся после SIGCONT. */
void jobs_mark_running(Job *job)
{
    if (job == NULL) return;
    for (size_t i = 0; i < job->process_count; i++)
        if (job->processes[i].state != JOB_DONE)
            job->processes[i].state = JOB_RUNNING;
    job->state = JOB_RUNNING;
}

/* Продолжает задание в фоне и делает его самым новым для выбора по %+ и %-. */
void jobs_mark_background(Job *job)
{
    if (job == NULL) return;
    jobs_mark_running(job);
    job->order = ++mysh_global_state()->next_job_order;
}

/* Отмечает все ещё живые стадии остановленного задания и обновляет его приоритет. */
void jobs_mark_stopped(Job *job)
{
    if (job == NULL) return;
    for (size_t i = 0; i < job->process_count; i++)
        if (job->processes[i].state != JOB_DONE)
            job->processes[i].state = JOB_STOPPED;
    job->state = JOB_STOPPED;
    job->order = ++mysh_global_state()->next_job_order;
}

/* Печатает сообщения о завершениях и удаляет записи только в интерактивном режиме. */
void jobs_notify(int interactive)
{
    MyshGlobalState *state = mysh_global_state();
    for (size_t i = 0; i < state->job_capacity; i++) {
        Job *job = &state->job_table[i];
        if (job->pgid == 0 || job->state != JOB_DONE) continue;
        /* В скрипте сохраняем код для wait; в интерактивном режиме печатаем Done и удаляем запись. */
        if (interactive)
            printf("[%d]  Done                    %s\n", job->number, job->text);
        if (interactive) jobs_remove(job);
    }
}

/* Подсчитывает остановленные задания для предупреждения при выходе. */
size_t jobs_stopped_count(void)
{
    size_t count = 0;
    MyshGlobalState *state = mysh_global_state();
    for (size_t i = 0; i < state->job_capacity; i++)
        if (state->job_table[i].pgid != 0
            && state->job_table[i].state == JOB_STOPPED)
            count++;
    return count;
}

/* Удаляет запись задания, сохраняя результаты завершившихся PID для wait. */
void jobs_remove(Job *job)
{
    if (job == NULL) return;
    MyshGlobalState *state = mysh_global_state();
    size_t needed = state->completed_count;
    /* Сначала резервируем всю память, чтобы при ошибке не потерять статусы. */
    for (size_t i = 0; i < job->process_count; i++)
        if (job->processes[i].state == JOB_DONE) needed++;
    if (completed_reserve(state, needed) < 0) {
        fprintf(stderr, "mysh: unable to preserve completed process status\n");
        return;
    }
    for (size_t i = 0; i < job->process_count; i++) {
        if (job->processes[i].state != JOB_DONE) continue;
        /* Сохранённый PID позволит выполнить wait после удаления записи задания. */
        state->completed_processes[state->completed_count++] = (CompletedProcess){
            job->processes[i].pid, job->processes[i].status
        };
    }
    free(job->processes);
    /* Обнуляем слот, чтобы его можно было переиспользовать при следующем запуске. */
    memset(job, 0, sizeof(*job));
}

/* Освобождает таблицу заданий и резервный список завершённых статусов. */
void jobs_free(void)
{
    MyshGlobalState *state = mysh_global_state();
    /* У каждого активного слота может быть собственный массив процессов. */
    for (size_t i = 0; i < state->job_capacity; i++)
        free(state->job_table[i].processes);
    free(state->job_table);
    free(state->completed_processes);
    /* Сбрасываем указатели и счётчики, чтобы повторная очистка была безопасной. */
    state->job_table = NULL;
    state->job_capacity = 0;
    state->next_job_order = 0;
    state->completed_processes = NULL;
    state->completed_count = 0;
    state->completed_capacity = 0;
}

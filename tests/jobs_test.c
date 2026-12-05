#define _POSIX_C_SOURCE 200809L
/* Модульные проверки моделируют отдельные состояния процессов внутри одного задания. */
#include "jobs.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* Создаёт ребёнка, который останавливается, а после канала завершается кодом 4. */
static pid_t start_stopped_process(int release_read, int release_write)
{
    pid_t pid = fork();
    /* Родитель возвращает PID; дочерняя ветвь выполняет сценарий остановки. */
    if (pid != 0) return pid;
    (void)close(release_write);
    (void)raise(SIGSTOP);
    char release;
    ssize_t result;
    do {
        result = read(release_read, &release, 1);
    } while (result < 0 && errno == EINTR);
    (void)close(release_read);
    if (result != 1) _exit(5);
    _exit(4);
}

/* Создаёт второй процесс, который завершается независимо от остановленной стадии. */
static pid_t start_delayed_process(void)
{
    pid_t pid = fork();
    if (pid != 0) return pid;
    const struct timespec delay = {0, 200000000};
    (void)nanosleep(&delay, NULL);
    _exit(9);
}

/* Обёртка повторяет waitpid после EINTR и проверяет, что собран ожидаемый PID. */
static int wait_for(pid_t pid, int options, int *status)
{
    pid_t result;
    do {
        result = waitpid(pid, status, options);
    } while (result < 0 && errno == EINTR);
    return result == pid ? 0 : -1;
}

/* При провале останавливает оставшихся детей и освобождает таблицу перед выходом теста. */
static void fail(const char *message, pid_t first, pid_t second)
{
    fprintf(stderr, "jobs test: %s\n", message);
    if (first > 0) (void)kill(first, SIGKILL);
    if (second > 0) (void)kill(second, SIGKILL);
    if (first > 0) (void)waitpid(first, NULL, 0);
    if (second > 0) (void)waitpid(second, NULL, 0);
    jobs_free();
    exit(1);
}

/* Проверяет смешанные состояния конвейера и сохранение статусов после удаления задания. */
int main(void)
{
    /* Канал управляет моментом завершения процесса, который сначала будет остановлен. */
    int release_pipe[2];
    if (pipe(release_pipe) < 0) return 1;
    pid_t stopped_pid = start_stopped_process(release_pipe[0], release_pipe[1]);
    if (stopped_pid < 0) return 1;
    (void)close(release_pipe[0]);
    pid_t running_pid = start_delayed_process();
    if (running_pid < 0) {
        (void)kill(stopped_pid, SIGKILL);
        (void)waitpid(stopped_pid, NULL, 0);
        return 1;
    }

    /* Тестовая группа состоит из одной остановленной и одной выполняющейся стадии. */
    JobProcess processes[] = {
        {stopped_pid, JOB_RUNNING, 0},
        {running_pid, JOB_RUNNING, 0}
    };
    if (jobs_add_processes(stopped_pid, processes, 2, "stopped | running") != 1)
        fail("could not add process group", stopped_pid, running_pid);

    int status;
    /* Остановка одной стадии не должна пометить весь конвейер остановленным. */
    if (wait_for(stopped_pid, WUNTRACED, &status) < 0 || !WIFSTOPPED(status))
        fail("first pipeline member did not stop", stopped_pid, running_pid);
    jobs_record_status(stopped_pid, status);
    Job *job = jobs_find_pgid(stopped_pid);
    if (job == NULL || job->state != JOB_RUNNING)
        fail("a stopped member hid another running member", stopped_pid, running_pid);

    /* После завершения второй стадии оставшаяся остановленная делает группу Stopped. */
    if (wait_for(running_pid, 0, &status) < 0 || !WIFEXITED(status))
        fail("second pipeline member did not finish", stopped_pid, running_pid);
    jobs_record_status(running_pid, status);
    if (job->state != JOB_STOPPED)
        fail("group was not stopped after its remaining member finished",
             stopped_pid, running_pid);

    /* Продолжение одного PID переводит общее задание обратно в Running. */
    if (kill(stopped_pid, SIGCONT) < 0)
        fail("could not continue stopped member", stopped_pid, running_pid);
    if (wait_for(stopped_pid, WCONTINUED, &status) < 0
        || !WIFCONTINUED(status))
        fail("continued member status was not observed", stopped_pid, running_pid);
    jobs_record_status(stopped_pid, status);
    if (job->state != JOB_RUNNING)
        fail("continued member did not make the group running",
             stopped_pid, running_pid);

    /* Освобождаем продолженный процесс, чтобы проверить итоговый код конвейера. */
    const char release = 'x';
    if (write(release_pipe[1], &release, 1) != 1)
        fail("could not release continued member", stopped_pid, running_pid);
    (void)close(release_pipe[1]);

    if (wait_for(stopped_pid, 0, &status) < 0 || !WIFEXITED(status))
        fail("continued member did not finish", stopped_pid, running_pid);
    jobs_record_status(stopped_pid, status);
    if (job->state != JOB_DONE || job->status != 9)
        fail("done state or last pipeline status is wrong", stopped_pid, running_pid);

    /* После удаления задания оба PID должны сохранить отдельный код для wait. */
    jobs_remove(job);
    int first_status;
    int second_status;
    if (!jobs_take_completed_status(stopped_pid, &first_status)
        || !jobs_take_completed_status(running_pid, &second_status)
        || first_status != 4 || second_status != 9)
        fail("completed PID statuses were not retained", 0, 0);

    jobs_free();
    puts("jobs: mixed process states and retained PID statuses passed");
    return 0;
}

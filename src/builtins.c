/* Реализует встроенные команды, которым нужен доступ к оболочке или таблице заданий. */
#include "builtins.h"

#include "jobs.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/wait.h>
#include <unistd.h>

#define MAX_SUPPORTED_SIGNAL_NUMBER 64 /* Верхняя граница сигнала, принимаемая kill -N. */
#define CURRENT_DIRECTORY_BUFFER_SIZE 4096 /* Буфер абсолютного пути для pwd/cd. */
#define JOB_STATE_COLUMN_WIDTH 23 /* Ширина колонки состояния в выводе jobs. */

typedef struct {
    const char *name; /* Короткое имя POSIX-сигнала без префикса SIG. */
    int number; /* Номер сигнала, определённый текущей системой. */
} SignalName;

/* Сопоставляет переносимые короткие имена поддерживаемых сигналов с их номерами. */
static const SignalName signal_names[] = {
    {"HUP", SIGHUP}, {"INT", SIGINT}, {"QUIT", SIGQUIT},
    {"ILL", SIGILL}, {"ABRT", SIGABRT}, {"FPE", SIGFPE},
    {"KILL", SIGKILL}, {"SEGV", SIGSEGV}, {"PIPE", SIGPIPE},
    {"ALRM", SIGALRM}, {"TERM", SIGTERM}, {"USR1", SIGUSR1},
    {"USR2", SIGUSR2}, {"CHLD", SIGCHLD}, {"CONT", SIGCONT},
    {"STOP", SIGSTOP}, {"TSTP", SIGTSTP}, {"TTIN", SIGTTIN},
    {"TTOU", SIGTTOU},
#ifdef SIGBUS
    {"BUS", SIGBUS},
#endif
#ifdef SIGTRAP
    {"TRAP", SIGTRAP},
#endif
#ifdef SIGURG
    {"URG", SIGURG},
#endif
#ifdef SIGXCPU
    {"XCPU", SIGXCPU},
#endif
#ifdef SIGXFSZ
    {"XFSZ", SIGXFSZ},
#endif
#ifdef SIGVTALRM
    {"VTALRM", SIGVTALRM},
#endif
#ifdef SIGPROF
    {"PROF", SIGPROF},
#endif
#ifdef SIGWINCH
    {"WINCH", SIGWINCH},
#endif
#ifdef SIGIO
    {"IO", SIGIO},
#endif
#ifdef SIGPOLL
    {"POLL", SIGPOLL},
#endif
#ifdef SIGSYS
    {"SYS", SIGSYS},
#endif
#ifdef SIGPWR
    {"PWR", SIGPWR},
#endif
#ifdef SIGSTKFLT
    {"STKFLT", SIGSTKFLT},
#endif
#ifdef SIGIOT
    {"IOT", SIGIOT},
#endif
#ifdef SIGCLD
    {"CLD", SIGCLD},
#endif
};

/* Отправляет сигнал процессу или группе и повторяет вызов после EINTR. */
static int send_signal(pid_t pid, int signal_number)
{
    int result;
    do {
        result = kill(pid, signal_number);
    } while (result < 0 && errno == EINTR);
    return result;
}

/* Передаёт управляющий терминал указанной группе процессов. */
static int give_terminal_to(int tty_fd, pid_t pgid)
{
    int result;
    do {
        result = tcsetpgrp(tty_fd, pgid);
    } while (result < 0 && errno == EINTR);
    if (result < 0) fprintf(stderr, "mysh: tcsetpgrp: %s\n", strerror(errno));
    return result;
}

/* Разбирает номер сигнала или имя с необязательным префиксом SIG. */
static int parse_signal(const char *name)
{
    char *end;
    errno = 0;
    /* Сначала проверяем числовую форму и целиком потреблённую строку. */
    long number = strtol(name, &end, 10);
    if (errno == 0 && end != name && *end == '\0' && number >= 0
        && number <= MAX_SUPPORTED_SIGNAL_NUMBER)
        return (int)number;

    /* Принимаем имена без учёта регистра и с необязательным префиксом SIG. */
    if (strncasecmp(name, "SIG", 3) == 0) name += 3;
    for (size_t i = 0; i < sizeof(signal_names) / sizeof(signal_names[0]); i++)
        if (strcasecmp(name, signal_names[i].name) == 0)
            return signal_names[i].number;
    return -1;
}

/* Ожидает завершение фонового задания или дочернего PID и возвращает его код. */
static int wait_builtin(BuiltinContext *context, char **argv)
{
    /* Синхронизируем таблицу с уже полученными SIGCHLD до поиска задания или PID. */
    context->reap_pending();
    if (argv[1] == NULL) {
        /* Без аргумента ждём выполняющиеся задания, но не блокируемся на остановленных. */
        for (size_t i = 0; i < jobs_count(); i++) {
            Job *job = jobs_at(i);
            if (job->pgid == 0) continue;
            /* Остановленное задание продолжится только после явного SIGCONT от пользователя. */
            if (job->state == JOB_RUNNING)
                context->wait_group(context->shell, job->pgid, 0);
            if (job->state == JOB_DONE) jobs_remove(job);
        }
        return 0;
    }
    /* В этой реализации wait принимает не более одного идентификатора. */
    if (argv[2] != NULL) {
        fprintf(stderr, "mysh: wait: too many arguments\n");
        return 2;
    }
    /* Спецификатор задания возвращает статус всей группы, а не одной стадии. */
    if (argv[1][0] == '%') {
        Job *job = jobs_find_spec(argv[1]);
        if (job == NULL) {
            fprintf(stderr, "mysh: wait: no such job\n");
            return 127;
        }
        /* Остановленное задание не может завершиться, пока его не продолжат. */
        if (job->state == JOB_STOPPED) return job->status;
        int result = job->state == JOB_DONE
            ? job->status : context->wait_group(context->shell, job->pgid, 0);
        if (job->state == JOB_DONE) jobs_remove(job);
        return result;
    }

    char *end;
    /* Иначе разбираем положительный числовой PID дочернего процесса. */
    long pid = strtol(argv[1], &end, 10);
    if (*end != '\0' || pid <= 0) {
        fprintf(stderr, "mysh: wait: %s: not a child\n", argv[1]);
        return 1;
    }
    Job *owner = NULL;
    /* Статус PID может пережить удаление записи задания, например после jobs. */
    JobProcess *process = jobs_find_process((pid_t)pid, &owner);
    if (process != NULL && process->state == JOB_DONE) {
        int result = process->status;
        if (owner->state == JOB_DONE) jobs_remove(owner);
        return result;
    }
    if (process != NULL && process->state == JOB_STOPPED) return process->status;
    /* Ищем PID, который уже убран из таблицы задания, но ещё не был обработан wait. */
    int completed_status;
    if (jobs_take_completed_status((pid_t)pid, &completed_status))
        return completed_status;

    int status;
    pid_t waited;
    /* Если PID ещё не собран, ждём его напрямую и повторяем системный вызов после EINTR. */
    do {
        waited = waitpid((pid_t)pid, &status, 0);
    } while (waited < 0 && errno == EINTR);
    if (waited < 0) {
        fprintf(stderr, "mysh: wait: %s: %s\n", argv[1], strerror(errno));
        return 127;
    }
    jobs_record_status(waited, status);
    process = jobs_find_process((pid_t)pid, &owner);
    if (owner != NULL && owner->state == JOB_DONE) jobs_remove(owner);
    return WIFEXITED(status) ? WEXITSTATUS(status)
        : WIFSIGNALED(status)
            ? SHELL_SIGNAL_STATUS_BASE + WTERMSIG(status) : 1;
}

/* Реализует kill с именами сигналов, PID и спецификаторами групповых заданий. */
static int kill_builtin(char **argv)
{
    /* Ветка -l выводит имена либо преобразует один номер/символический код. */
    if (argv[1] != NULL && strcmp(argv[1], "-l") == 0) {
        if (argv[2] == NULL) {
            for (size_t i = 0; i < sizeof(signal_names) / sizeof(signal_names[0]); i++)
                if (printf("%s%s", i == 0 ? "" : " ", signal_names[i].name) < 0)
                    return 1;
            return putchar('\n') == EOF ? 1 : 0;
        }
        if (argv[3] != NULL) {
            fprintf(stderr, "mysh: kill: usage: kill -l [signal]\n");
            return 2;
        }
        char *end;
        errno = 0;
        long numeric = strtol(argv[2], &end, 10);
        /* Для кодов 128+N отделяем номер сигнала от оболочечного статуса. */
        if (errno == 0 && end != argv[2] && *end == '\0') {
            if (numeric >= 128) numeric -= 128;
            for (size_t i = 0; i < sizeof(signal_names) / sizeof(signal_names[0]); i++) {
                if (signal_names[i].number == numeric) {
                    puts(signal_names[i].name);
                    return 0;
                }
            }
            if (numeric == 0) return puts("EXIT") == EOF ? 1 : 0;
            fprintf(stderr, "mysh: kill: %s: unknown signal\n", argv[2]);
            return 1;
        }
        int number = parse_signal(argv[2]);
        if (number < 0) {
            fprintf(stderr, "mysh: kill: %s: unknown signal\n", argv[2]);
            return 1;
        }
        return printf("%d\n", number) < 0 ? 1 : 0;
    }
    /* По умолчанию kill отправляет SIGTERM; далее разбираем необязательный ключ сигнала. */
    int signal_number = SIGTERM;
    int index = 1;
    if (argv[index] == NULL) {
        fprintf(stderr, "mysh: kill: usage: kill [-s SIGNAL|-SIGNAL] target...\n");
        return 2;
    }
    /* Поддерживаются формы -s NAME и -NAME перед списком целей. */
    if (strcmp(argv[index], "-s") == 0) {
        if (argv[index + 1] == NULL) return 2;
        signal_number = parse_signal(argv[index + 1]);
        index += 2;
    } else if (argv[index][0] == '-' && argv[index][1] != '\0') {
        signal_number = parse_signal(argv[index] + 1);
        index++;
    }
    if (signal_number < 0) {
        fprintf(stderr, "mysh: kill: invalid signal\n");
        return 2;
    }
    if (argv[index] == NULL) {
        fprintf(stderr, "mysh: kill: missing target\n");
        return 2;
    }

    /* Обрабатываем каждую цель независимо и возвращаем ошибку, если не удалась любая. */
    int result = 0;
    for (; argv[index] != NULL; index++) {
        int status;
        errno = 0;
        /* Отрицательный PGID посылает сигнал всей группе задания. */
        if (argv[index][0] == '%') {
            Job *job = jobs_find_spec(argv[index]);
            status = job == NULL ? -1 : send_signal(-job->pgid, signal_number);
        } else {
            char *end;
            long pid = strtol(argv[index], &end, 10);
            status = *end != '\0' || pid <= 0
                ? -1 : send_signal((pid_t)pid, signal_number);
        }
        if (status < 0) {
            int error_number = errno == 0 ? ESRCH : errno;
            fprintf(stderr, "mysh: kill: %s: %s\n", argv[index],
                    strerror(error_number));
            result = 1;
        }
    }
    return result;
}

/* Выполняет встроенную команду в оболочке; для внешних имён возвращает -1. */
int builtin_run(BuiltinContext *context, char **argv)
{
    if (argv[0] == NULL) return -1;
    context->reap_pending();

    /* cd меняет каталог текущей оболочки, поэтому не запускается через fork. */
    if (strcmp(argv[0], "cd") == 0) {
        /* Проверяем число аргументов и выбираем HOME, если путь не указан. */
        if (argv[1] != NULL && argv[2] != NULL) {
            fprintf(stderr, "mysh: cd: too many arguments\n");
            return 1;
        }
        const char *path = argv[1] != NULL ? argv[1] : getenv("HOME");
        if (path == NULL) {
            fprintf(stderr, "mysh: cd: HOME not set\n");
            return 1;
        }
        /* Сохраняем предыдущий путь до chdir для обновления OLDPWD. */
        char old_directory[CURRENT_DIRECTORY_BUFFER_SIZE];
        if (getcwd(old_directory, sizeof(old_directory)) == NULL) {
            const char *old_pwd = getenv("PWD");
            if (old_pwd == NULL || strlen(old_pwd) >= sizeof(old_directory)) {
                fprintf(stderr, "mysh: cd: cannot determine current directory\n");
                return 1;
            }
            memcpy(old_directory, old_pwd, strlen(old_pwd) + 1);
        }
        /* Только успешный chdir разрешает обновлять PWD и OLDPWD. */
        if (chdir(path) < 0) {
            fprintf(stderr, "mysh: cd: %s: %s\n", path, strerror(errno));
            return 1;
        }
        char new_directory[CURRENT_DIRECTORY_BUFFER_SIZE];
        if (getcwd(new_directory, sizeof(new_directory)) == NULL) {
            fprintf(stderr, "mysh: cd: %s: %s\n", path, strerror(errno));
            return 1;
        }
        if (setenv("OLDPWD", old_directory, 1) < 0
            || setenv("PWD", new_directory, 1) < 0) {
            fprintf(stderr, "mysh: cd: update directory environment: %s\n",
                    strerror(errno));
            return 1;
        }
        return 0;
    }
    /* getcwd отражает реальный каталог процесса, даже если PWD устарел. */
    if (strcmp(argv[0], "pwd") == 0) {
        if (argv[1] != NULL) {
            fprintf(stderr, "mysh: pwd: too many arguments\n");
            return 2;
        }
        char path[CURRENT_DIRECTORY_BUFFER_SIZE];
        if (getcwd(path, sizeof(path)) == NULL) {
            fprintf(stderr, "mysh: pwd: %s\n", strerror(errno));
            return 1;
        }
        puts(path);
        return 0;
    }
    /* echo поддерживает ведущий -n и разделяет аргументы пробелами. */
    if (strcmp(argv[0], "echo") == 0) {
        int index = 1;
        int no_newline = argv[index] != NULL && strcmp(argv[index], "-n") == 0;
        if (no_newline) index++;
        for (; argv[index] != NULL; index++)
            printf("%s%s", index > (no_newline ? 2 : 1) ? " " : "", argv[index]);
        if (!no_newline) putchar('\n');
        return 0;
    }
    if (strcmp(argv[0], "help") == 0) {
        puts("cd [dir]       change the current directory");
        puts("pwd            print the current directory");
        puts("echo [-n] ...  print arguments");
        puts("help           show this help");
        puts("exit [status]  exit the shell");
        puts("jobs           list jobs");
        puts("fg [%n]        bring a job to the foreground");
        puts("bg [%n]        continue a job in the background");
        puts("kill ...       send a signal to a process or job");
        puts("wait [pid|%n] wait for a process or job");
        return 0;
    }
    /* exit передаёт главному циклу запрос на завершение и нужный код. */
    if (strcmp(argv[0], "exit") == 0) {
        if (argv[1] != NULL && argv[2] != NULL) {
            fprintf(stderr, "mysh: exit: too many arguments\n");
            return 1;
        }
        /* Первый выход с остановленными заданиями предупреждает, не завершая оболочку. */
        if (jobs_stopped_count() != 0 && !context->shell->exit_warned) {
            fprintf(stderr, "mysh: there are stopped jobs\n");
            context->shell->exit_warned = 1;
            return 1;
        }
        /* Без аргумента наследуем последний код команды. */
        int status = context->shell->last_status;
        if (argv[1] != NULL) {
            char *end;
            errno = 0;
            long value = strtol(argv[1], &end, 10);
            if (errno != 0 || *end != '\0' || end == argv[1]) {
                fprintf(stderr, "mysh: exit: %s: numeric argument required\n", argv[1]);
                context->shell->exit_status = 2;
                context->shell->should_exit = 1;
                return 2;
            }
            /* Приведение к беззнаковому байту задаёт диапазон кода выхода 0–255. */
            status = (unsigned char)value;
        }
        context->shell->should_exit = 1;
        context->shell->exit_status = (unsigned char)status;
        return status;
    }
    /* jobs печатает все активные записи с маркером текущего и предыдущего задания. */
    if (strcmp(argv[0], "jobs") == 0) {
        /* Состояние относится ко всей группе; '&' добавляется только к выполняющимся. */
        for (size_t i = 0; i < jobs_count(); i++) {
            Job *job = jobs_at(i);
            if (job->pgid == 0) continue;
            const char *state = job->state == JOB_STOPPED ? "Stopped"
                : job->state == JOB_DONE ? "Done" : "Running";
            printf("[%d]%c  %-*s %s%s\n", job->number, jobs_marker(job),
                   JOB_STATE_COLUMN_WIDTH, state, job->text,
                   job->state == JOB_RUNNING ? " &" : "");
        }
        return 0;
    }
    /* fg и bg требуют управляющего терминала и активной таблицы заданий. */
    if (strcmp(argv[0], "fg") == 0 || strcmp(argv[0], "bg") == 0) {
        if (!context->shell->interactive) {
            fprintf(stderr, "mysh: %s: job control is not available\n", argv[0]);
            return 1;
        }
        if (argv[1] != NULL && argv[2] != NULL) {
            fprintf(stderr, "mysh: %s: too many arguments\n", argv[0]);
            return 2;
        }
        Job *job = jobs_find_spec(argv[1]);
        if (job == NULL) {
            fprintf(stderr, "mysh: %s: no such job\n", argv[0]);
            return 1;
        }
        /* fg возвращает терминал заданию, продолжает группу и ждёт её состояние. */
        if (strcmp(argv[0], "fg") == 0) {
            if (printf("%s\n", job->text) < 0) return 1;
            if (job->state == JOB_DONE) {
                int status = job->status;
                jobs_remove(job);
                return status;
            }
            /* Перед SIGCONT отдаём терминал всей группе, а после wait возвращаем оболочке. */
            if (give_terminal_to(context->shell->tty_fd, job->pgid) < 0)
                return 1;
            if (send_signal(-job->pgid, SIGCONT) < 0) {
                int saved_errno = errno;
                (void)give_terminal_to(context->shell->tty_fd,
                                       context->shell->shell_pgid);
                if (saved_errno == ESRCH) jobs_remove(job);
                else fprintf(stderr, "mysh: fg: %s\n", strerror(saved_errno));
                return 1;
            }
            jobs_mark_running(job);
            int status = context->wait_group(context->shell, job->pgid, 1);
            if (give_terminal_to(context->shell->tty_fd,
                                 context->shell->shell_pgid) < 0) {
                status = 1;
            }
            if (context->shell->last_wait_stopped) jobs_mark_stopped(job);
            else jobs_remove(job);
            return status;
        }
        /* bg продолжает группу и печатает её строку; приглашением управляет главный цикл. */
        if (send_signal(-job->pgid, SIGCONT) < 0) {
            fprintf(stderr, "mysh: bg: %s\n", strerror(errno));
            return 1;
        }
        jobs_mark_background(job);
        if (printf("[%d]%c  %s &\n", job->number, jobs_marker(job),
                   job->text) < 0)
            return 1;
        return 0;
    }
    if (strcmp(argv[0], "wait") == 0) return wait_builtin(context, argv);
    if (strcmp(argv[0], "kill") == 0) return kill_builtin(argv);
    return -1;
}

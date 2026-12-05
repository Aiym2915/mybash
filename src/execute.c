/* Выполняет узлы AST и координирует интерактивное управление заданиями. */
#include "execute.h"
#include "builtins.h"
#include "jobs.h"
#include "redir.h"
#include "signals.h"
#include "word.h"
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <signal.h>
#include <termios.h>
#include <unistd.h>

#define EXECUTABLE_HEADER_SIZE 80 /* Число байтов для распознавания формата ELF при ошибке execve. */

/* Окружение оболочки передаётся внешним программам через execve. */
extern char **environ;

/* Закрывает дескриптор и оставляет диагностическое сообщение при ошибке. */
static int close_checked(int fd)
{
    if (close(fd) == 0) return 0;
    fprintf(stderr, "mysh: close: %s\n", strerror(errno));
    return -1;
}

/* Создаёт копию дескриптора, повторяя dup после прерывания сигналом. */
static int duplicate_fd(int fd)
{
    int copy;
    do {
        copy = dup(fd);
    } while (copy < 0 && errno == EINTR);
    return copy;
}

/* Переназначает целевой дескриптор и повторяет dup2 после EINTR. */
static int duplicate_to(int fd, int target)
{
    int result;
    do {
        result = dup2(fd, target);
    } while (result < 0 && errno == EINTR);
    return result;
}

/* Создаёт канал между стадиями конвейера и повторяет вызов после EINTR. */
static int create_pipe(int fds[2])
{
    int result;
    do {
        result = pipe(fds);
    } while (result < 0 && errno == EINTR);
    return result;
}

/* Запускает процесс, повторяя fork только при временном прерывании системного вызова. */
static pid_t fork_process(void)
{
    pid_t pid;
    do {
        pid = fork();
    } while (pid < 0 && errno == EINTR);
    return pid;
}

/* Отправляет сигнал PID или отрицательному PGID и учитывает EINTR. */
static int send_signal(pid_t pid, int signal_number)
{
    int result;
    do {
        result = kill(pid, signal_number);
    } while (result < 0 && errno == EINTR);
    return result;
}

/* Пытается заменить текущий процесс внешней программой. */
static void execve_retry(const char *path, char *const argv[])
{
    do {
        execve(path, argv, environ);
    } while (errno == EINTR);
}

/* Родитель и ребёнок оба задают PGID; только ожидаемые гонки запуска можно игнорировать. */
static int set_process_group(pid_t pid, pid_t pgid, int allow_race)
{
    int result;
    do {
        result = setpgid(pid, pgid);
    } while (result < 0 && errno == EINTR);
    if (result == 0) return 0;
    if (allow_race && (errno == EACCES || errno == ESRCH)) return 0;
    fprintf(stderr, "mysh: setpgid: %s\n", strerror(errno));
    return -1;
}

/* Использует отдельный fd терминала, не затронутый пользовательскими перенаправлениями. */
static int set_terminal_group(int tty_fd, pid_t pgid)
{
    int result;
    do {
        result = tcsetpgrp(tty_fd, pgid);
    } while (result < 0 && errno == EINTR);
    if (result == 0) return 0;
    fprintf(stderr, "mysh: tcsetpgrp: %s\n", strerror(errno));
    return -1;
}

/* Сбрасывает все stdio-потоки перед fork, чтобы не дублировать буферы в ребёнке. */
static int flush_streams(void)
{
    if (fflush(NULL) == 0) return 0;
    fprintf(stderr, "mysh: fflush: %s\n", strerror(errno));
    return -1;
}

/* Восстанавливает стандартные дескрипторы после встроенной команды или дочернего процесса. */
static int restore_standard_fds(int saved_stdin, int saved_stdout,
                               int saved_stderr)
{
    /* Сначала сбрасываем вывод в перенаправленные файлы, затем восстанавливаем fd. */
    int result = 0;
    if (fflush(stdout) == EOF || fflush(stderr) == EOF) {
        fprintf(stderr, "mysh: fflush: %s\n", strerror(errno));
        result = -1;
    }
    if (saved_stdin >= 0 && duplicate_to(saved_stdin, STDIN_FILENO) < 0) {
        fprintf(stderr, "mysh: dup2 stdin: %s\n", strerror(errno));
        result = -1;
    }
    if (saved_stdout >= 0 && duplicate_to(saved_stdout, STDOUT_FILENO) < 0) {
        fprintf(stderr, "mysh: dup2 stdout: %s\n", strerror(errno));
        result = -1;
    }
    if (saved_stderr >= 0 && duplicate_to(saved_stderr, STDERR_FILENO) < 0) {
        fprintf(stderr, "mysh: dup2 stderr: %s\n", strerror(errno));
        result = -1;
    }
    if (saved_stdin >= 0 && close_checked(saved_stdin) < 0) result = -1;
    if (saved_stdout >= 0 && close_checked(saved_stdout) < 0) result = -1;
    if (saved_stderr >= 0 && close_checked(saved_stderr) < 0) result = -1;
    return result;
}

/* Принудительно завершает отдельный дочерний процесс и собирает его статус. */
static void terminate_process(pid_t pid)
{
    /* ESRCH означает, что процесс уже завершился и сигнал ему не требуется. */
    if (send_signal(pid, SIGKILL) < 0 && errno != ESRCH)
        fprintf(stderr, "mysh: kill: %s\n", strerror(errno));
    int status;
    pid_t waited;
    do {
        waited = waitpid(pid, &status, 0);
    } while (waited < 0 && errno == EINTR);
    if (waited < 0 && errno != ECHILD)
        fprintf(stderr, "mysh: waitpid: %s\n", strerror(errno));
}

/* Обслуживает отложенный SIGCHLD вне асинхронного обработчика сигналов. */
static void reap_pending(void)
{
    if (!mysh_sigchld_pending()) return;
    /* Обработчик лишь поставил флаг; waitpid вызывается здесь, в обычном потоке. */
    mysh_sigchld_clear();
    jobs_reap();
}
/* Добавляет текст в ограниченный буфер представления команды для jobs/fg. */
static void text_append(char *buffer, size_t size, const char *text)
{
    size_t used = strlen(buffer);
    if (used < size) (void)snprintf(buffer + used, size - used, "%s", text);
}

/* Формирует безопасное представление слова, заключая сложные аргументы в кавычки. */
static void text_append_word(char *buffer, size_t size, const char *word)
{
    /* Простое слово можно вывести без кавычек, если все символы безопасны. */
    int simple = 1;
    for (const unsigned char *p = (const unsigned char *)word; *p != '\0'; p++) {
        if (!isalnum(*p) && strchr("_./:-+=", *p) == NULL) {
            simple = 0;
            break;
        }
    }
    if (simple && word[0] != '\0') {
        text_append(buffer, size, word);
        return;
    }

    /* Для остальных аргументов используем одинарные кавычки и экранируем их содержимое. */
    text_append(buffer, size, "'");
    for (const char *p = word; *p != '\0'; p++) {
        if (*p == '\'') {
            text_append(buffer, size, "'");
            text_append(buffer, size, "\\");
            text_append(buffer, size, "'");
            text_append(buffer, size, "'");
        } else {
            char character[2] = {*p, '\0'};
            text_append(buffer, size, character);
        }
    }
    text_append(buffer, size, "'");
}

/* Добавляет операторы и аргументы перенаправлений к тексту команды. */
static void text_append_redirections(char *buffer, size_t size,
                                     const Redirection *redirection)
{
    /* Список обходится в исходном порядке, чтобы текст соответствовал команде пользователя. */
    for (; redirection != NULL; redirection = redirection->next) {
        const char *operator = redirection->type == TOKEN_INPUT ? "<"
            : redirection->type == TOKEN_APPEND ? ">>"
            : redirection->type == TOKEN_ERR_OUTPUT ? "2>"
            : redirection->type == TOKEN_ERR_APPEND ? "2>>"
            : redirection->type == TOKEN_ERR_TO_OUT ? "2>&1"
            : redirection->type == TOKEN_BOTH_OUTPUT ? "&>"
            : redirection->type == TOKEN_HERE_STRING ? "<<<"
            : redirection->type == TOKEN_HERE_DOCUMENT ? "<<" : ">";
        text_append(buffer, size, " ");
        if (redirection->explicit_fd
            && redirection->type != TOKEN_ERR_OUTPUT
            && redirection->type != TOKEN_ERR_APPEND
            && redirection->type != TOKEN_ERR_TO_OUT) {
            char descriptor[16];
            (void)snprintf(descriptor, sizeof(descriptor), "%d", redirection->target_fd);
            text_append(buffer, size, descriptor);
        }
        text_append(buffer, size, operator);
        if (redirection->filename != NULL) {
            text_append(buffer, size, " ");
            text_append_word(buffer, size, redirection->filename);
        }
    }
}

/* Рекурсивно восстанавливает текст команды для jobs, fg и уведомлений. */
static void command_text(const ASTNode *node, char *buffer, size_t size)
{
    /* Нулевой размер не позволяет записать даже завершающий байт. */
    if (size == 0) return;
    buffer[0] = '\0';
    if (node == NULL) return;

    /* Формат представления зависит от типа узла и формы его потомков. */
    switch (node->type) {
        case AST_COMMAND:
            for (int i = 0; i < node->data.command.argc; i++) {
                if (i != 0) text_append(buffer, size, " ");
                text_append_word(buffer, size, node->data.command.argv[i]);
            }
            text_append_redirections(buffer, size, node->data.command.redirections);
            break;
        case AST_SUBSHELL:
            text_append(buffer, size, "( ");
            {
                size_t used = strlen(buffer);
                if (used < size)
                    command_text(node->data.unary.child, buffer + used, size - used);
            }
            text_append(buffer, size, " )");
            text_append_redirections(buffer, size, node->data.unary.redirections);
            break;
        case AST_BACKGROUND:
            command_text(node->data.unary.child, buffer, size);
            break;
        case AST_PIPELINE:
        case AST_AND:
        case AST_OR:
        case AST_LIST: {
            command_text(node->data.binary.left, buffer, size);
            const char *operator = node->type == AST_PIPELINE ? " | "
                : node->type == AST_AND ? " && "
                : node->type == AST_OR ? " || " : " ; ";
            text_append(buffer, size, operator);
            size_t used = strlen(buffer);
            if (used < size)
                command_text(node->data.binary.right, buffer + used, size - used);
            break;
        }
    }
}

/* Ожидает процессы группы до завершения либо остановки задания переднего плана. */
static int wait_group(Shell *shell, pid_t pgid, int foreground)
{
    int status = 0;
    int last_status = 0;
    shell->last_wait_stopped = 0;
    /* waitpid(-pgid) собирает всех участников группы, а не только её лидера. */
    for (;;) {
        pid_t waited;
        do {
            waited = waitpid(-pgid, &status, foreground ? WUNTRACED : 0);
        } while (waited < 0 && errno == EINTR);
        if (waited < 0) {
            if (errno == ECHILD) {
                Job *job = jobs_find_pgid(pgid);
                return job != NULL && job->state == JOB_DONE
                    ? job->status : last_status;
            }
            fprintf(stderr, "mysh: waitpid: %s\n", strerror(errno));
            return 1;
        }
        /* Обновляем таблицу заданий для каждого дочернего PID отдельно. */
        jobs_record_status(waited, status);
        if (WIFSTOPPED(status)) {
            shell->last_wait_stopped = 1;
            return SHELL_SIGNAL_STATUS_BASE + WSTOPSIG(status);
        }
        if (WIFEXITED(status)) last_status = WEXITSTATUS(status);
        else if (WIFSIGNALED(status))
            last_status = SHELL_SIGNAL_STATUS_BASE + WTERMSIG(status);
    }
}

/* Блокирующе ждёт один процесс и преобразует его статус в код возврата оболочки. */
static int wait_process(Shell *shell, pid_t pid)
{
    int status;
    pid_t waited;
    shell->last_wait_stopped = 0;
    /* Повтор после EINTR не превращает временное прерывание ожидания в ошибку. */
    do {
        waited = waitpid(pid, &status, 0);
    } while (waited < 0 && errno == EINTR);
    if (waited < 0) {
        fprintf(stderr, "mysh: waitpid: %s\n", strerror(errno));
        return 1;
    }
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    if (WIFSIGNALED(status)) return SHELL_SIGNAL_STATUS_BASE + WTERMSIG(status);
    return 1;
}
/* Запускает текстовый файл без shebang через /bin/sh после проверки заголовка. */
static int run_script_without_shebang(const char *path, char **argv)
{
    /* Открываем файл отдельно, чтобы отличить текстовый скрипт от исполняемого формата. */
    int fd;
    do {
        fd = open(path, O_RDONLY);
    } while (fd < 0 && errno == EINTR);
    if (fd < 0) return 126;
    unsigned char header[EXECUTABLE_HEADER_SIZE];
    ssize_t total = 0;
    int read_error = 0;
    /* Считываем ограниченный заголовок, пока не заполнен буфер или не встретился EOF. */
    while ((size_t)total < sizeof header) {
        ssize_t n = read(fd, header + total, sizeof header - (size_t)total);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) {
            read_error = errno;
            break;
        }
        if (n == 0) break;
        total += n;
    }
    if (close_checked(fd) < 0 && read_error == 0) read_error = errno;
    if (read_error != 0) {
        errno = read_error;
        return 126;
    }
    /* Нулевой байт указывает на бинарный формат, который нельзя передать оболочке как текст. */
    if (memchr(header, '\0', (size_t)total) != NULL) {
        errno = ENOEXEC;
        return 126;
    }

    /* Для /bin/sh формируем argv: sh, путь скрипта, затем исходные аргументы. */
    size_t argc = 0;
    while (argv[argc] != NULL) argc++;
    char **shell_argv = calloc(argc + 2, sizeof(*shell_argv));
    if (shell_argv == NULL) {
        errno = ENOMEM;
        return 126;
    }
    shell_argv[0] = (char *)"/bin/sh";
    shell_argv[1] = (char *)path;
    for (size_t i = 1; i < argc; i++) shell_argv[i + 1] = argv[i];
    execve_retry("/bin/sh", shell_argv);
    int saved_errno = errno;
    free(shell_argv);
    errno = saved_errno;
    return 126;
}

/* Пытается выполнить один путь и при ENOEXEC проверяет его как текстовый скрипт. */
static int exec_candidate(const char *path, char **argv)
{
    execve_retry(path, argv);
    if (errno == ENOEXEC) return run_script_without_shebang(path, argv);
    return errno == ENOENT || errno == ENOTDIR ? 127 : 126;
}

/* Ищет внешнюю команду по PATH и возвращает нормативный код ошибки запуска. */
static int execute_external(char **argv)
{
    /* Наличие '/' означает, что аргумент уже является прямым путём к файлу. */
    const char *name = argv[0];
    if (strchr(name, '/') != NULL) {
        int status = exec_candidate(name, argv);
        fprintf(stderr, "mysh: %s: %s\n", name, strerror(errno));
        return status;
    }

    /* При отсутствующем PATH используем системные каталоги по умолчанию. */
    const char *path_value = getenv("PATH");
    if (path_value == NULL) path_value = "/bin:/usr/bin";
    int denied = 0;
    const char *part = path_value;
    /* Поочерёдно проверяем каждый компонент PATH, включая пустой компонент как '.'. */
    for (;;) {
        const char *colon = strchr(part, ':');
        size_t directory_length = colon == NULL ? strlen(part) : (size_t)(colon - part);
        size_t name_length = strlen(name);
        size_t prefix_length = directory_length == 0 ? 2 : 1;
        size_t candidate_length = directory_length + prefix_length + name_length + 1;
        char *candidate = malloc(candidate_length);
        if (candidate == NULL) {
            errno = ENOMEM;
            fprintf(stderr, "mysh: %s: %s\n", name, strerror(errno));
            return 126;
        }
        if (directory_length == 0)
            snprintf(candidate, candidate_length, "./%s", name);
        else
            snprintf(candidate, candidate_length, "%.*s/%s",
                     (int)directory_length, part, name);

        int status = exec_candidate(candidate, argv);
        int error = errno;
        free(candidate);
        /* ENOENT/ENOTDIR означают, что можно пробовать следующий каталог. */
        if (status == 127 && (error == ENOENT || error == ENOTDIR)) {
            if (colon == NULL) break;
            part = colon + 1;
            continue;
        }
        /* Запоминаем отказ в доступе, но ищем возможный исполняемый файл дальше. */
        if (status == 126 && error == EACCES) {
            denied = EACCES;
            if (colon == NULL) break;
            part = colon + 1;
            continue;
        }
        fprintf(stderr, "mysh: %s: %s\n", name, strerror(error));
        return status;
    }
    errno = denied != 0 ? denied : ENOENT;
    fprintf(stderr, "mysh: %s: %s\n", name, strerror(errno));
    return denied != 0 ? 126 : 127;
}

/* Создаёт argv с раскрытием отмеченных $? без изменения строк исходного AST. */
static char **expand_arguments(char **arguments, WordMetadata *metadata,
                              int last_status)
{
    /* Сначала считаем аргументы, чтобы выделить массив с завершающим NULL. */
    size_t count = 0;
    while (arguments[count] != NULL) count++;
    char **expanded = calloc(count + 1, sizeof(*expanded));
    if (expanded == NULL) return NULL;
    /* При ошибке освобождаем только уже созданные элементы нового массива. */
    for (size_t i = 0; i < count; i++) {
        expanded[i] = word_expand_status(arguments[i], &metadata[i], last_status);
        if (expanded[i] == NULL) {
            for (size_t j = 0; j < i; j++) free(expanded[j]);
            free(expanded);
            return NULL;
        }
    }
    return expanded;
}

/* Освобождает все строки расширенного argv и сам массив указателей. */
static void free_arguments(char **arguments)
{
    /* NULL соответствует неудачному выделению массива. */
    if (arguments == NULL) return;
    for (size_t i = 0; arguments[i] != NULL; i++) free(arguments[i]);
    free(arguments);
}

/* Объявление позволяет конвейеру и подоболочке рекурсивно выполнять AST. */
static int run(ASTNode *node, Shell *shell, int child_context, int last_action);
/* Выполняет простую команду с перенаправлениями как встроенную или внешнюю программу. */
static int run_simple(ASTNode *node, Shell *shell, int child_context,
                      int last_action)
{
    /* Раскрытие аргументов происходит при исполнении, когда известен текущий $?. */
    char **argv = expand_arguments(node->data.command.argv,
                                   node->data.command.argv_metadata,
                                   shell->last_status);
    if (argv == NULL) {
        fprintf(stderr, "mysh: word expansion: %s\n", strerror(errno));
        return 1;
    }
    int saved_stdin = -1;
    int saved_stdout = -1;
    int saved_stderr = -1;

    if (node->data.command.redirections != NULL) {
        /* Сохраняем fd оболочки, чтобы перенаправление встроенной команды не захватило будущие приглашения. */
        saved_stdin = duplicate_fd(STDIN_FILENO);
        saved_stdout = duplicate_fd(STDOUT_FILENO);
        saved_stderr = duplicate_fd(STDERR_FILENO);
        if (saved_stdin < 0 || saved_stdout < 0 || saved_stderr < 0) {
            fprintf(stderr, "mysh: dup: %s\n", strerror(errno));
            if (saved_stdin >= 0) (void)close_checked(saved_stdin);
            if (saved_stdout >= 0) (void)close_checked(saved_stdout);
            if (saved_stderr >= 0) (void)close_checked(saved_stderr);
            free_arguments(argv);
            return 1;
        }
    }

    /* Применяем перенаправления до запуска встроенной или внешней команды. */
    if (redir_apply(node->data.command.redirections, shell->last_status) < 0) {
        (void)restore_standard_fds(saved_stdin, saved_stdout, saved_stderr);
        free_arguments(argv);
        return 1;
    }

    /* Передаём встроенной команде нужные операции исполнения вместо скрытой зависимости от run(). */
    BuiltinContext context = {
        .shell = shell,
        .wait_group = wait_group,
        .reap_pending = reap_pending
    };
    /* Встроенные команды остаются в оболочке, чтобы cd и exit могли менять её состояние. */
    int result = builtin_run(&context, argv);
    if (result >= 0) {
        if (fflush(stdout) == EOF || fflush(stderr) == EOF
            || ferror(stdout) || ferror(stderr))
            result = 1;
    } else {
        if (child_context && last_action) {
            /* Последний внешний этап уже изолирован; заменяем его процесс напрямую через execve. */
            if (mysh_signals_default_child() < 0) {
                fprintf(stderr, "mysh: reset child signals: %s\n", strerror(errno));
                _exit(1);
            }
            int status = execute_external(argv);
            _exit(status);
        } else {
            /* Перед fork сбрасываем буферы, чтобы родитель и ребёнок не повторили один вывод. */
            int flush_result = flush_streams();
            pid_t pid = flush_result < 0 ? -1 : fork_process();
            if (pid < 0) {
                if (flush_result == 0)
                    fprintf(stderr, "mysh: fork: %s\n", strerror(errno));
                result = 1;
            } else if (pid == 0) {
                /* Только прямые дети оболочки создают группу; все дети сбрасывают обработчики сигналов. */
                if (!child_context && set_process_group(0, 0, 0) < 0) _exit(1);
                if (mysh_signals_default_child() < 0) {
                    fprintf(stderr, "mysh: reset child signals: %s\n", strerror(errno));
                    _exit(1);
                }
                int status = execute_external(argv);
                _exit(status);
            } else {
                /* Родитель подтверждает PGID и при интерактивном запуске передаёт терминал. */
                int group_ready = 1;
                if (!child_context) {
                    if (set_process_group(pid, pid, 1) < 0) {
                        terminate_process(pid);
                        result = 1;
                        group_ready = 0;
                    }
                    if (group_ready && shell->interactive
                        && set_terminal_group(shell->tty_fd, pid) < 0) {
                        terminate_process(pid);
                        result = 1;
                        group_ready = 0;
                    }
                }
                /* В подоболочке ждём этот PID, а в родителе — всю группу переднего плана. */
                if (group_ready) {
                    result = child_context ? wait_process(shell, pid)
                        : wait_group(shell, pid, 1);
                }
                if (!child_context) {
                    if (shell->interactive
                        && set_terminal_group(shell->tty_fd, shell->shell_pgid) < 0)
                        result = 1;
                    /* Остановленная команда сохраняется как задание для последующего fg/bg. */
                    if (group_ready && shell->last_wait_stopped) {
                        char text[JOB_TEXT_CAPACITY];
                        command_text(node, text, sizeof text);
                        JobProcess process = {pid, JOB_STOPPED, result};
                        if (jobs_add_processes(pid, &process, 1, text) < 0) {
                            fprintf(stderr, "mysh: unable to save stopped job\n");
                            terminate_process(pid);
                            result = 1;
                        }
                    }
                }
            }
        }
    }

    /* Восстанавливаем дескрипторы после встроенной команды или ожидания процесса. */
    if (saved_stdin >= 0
        && restore_standard_fds(saved_stdin, saved_stdout, saved_stderr) < 0)
        result = 1;
    free_arguments(argv);
    return result;
}
/* Подсчитывает число командных узлов в левоассоциативном AST конвейера. */
static size_t pipeline_count(const ASTNode *node)
{
    /* Один узел без оператора '|': это одна стадия конвейера. */
    size_t count = 1;
    while (node->type == AST_PIPELINE) {
        count++;
        node = node->data.binary.left;
    }
    return count;
}

/* Собирает стадии AST в массив в порядке исполнения слева направо. */
static void pipeline_collect(const ASTNode *node, ASTNode **items, size_t *count)
{
    size_t start = *count;
    while (node->type == AST_PIPELINE) {
        items[(*count)++] = node->data.binary.right;
        node = node->data.binary.left;
    }
    items[(*count)++] = (ASTNode *)node;
    /* Разворачиваем собранный диапазон: AST связан справа налево, а запуск идёт слева направо. */
    for (size_t left = start, right = *count - 1; left < right; left++, right--) {
        ASTNode *swap = items[left];
        items[left] = items[right];
        items[right] = swap;
    }
}

/* Завершает и собирает каждую уже запущенную стадию конвейера после ошибки запуска. */
static void pipeline_terminate(pid_t pgid, const JobProcess *processes, size_t count)
{
    /* Сигнал группе — основной способ завершить связанные стадии одновременно. */
    if (pgid > 0 && send_signal(-pgid, SIGKILL) < 0 && errno != ESRCH)
        fprintf(stderr, "mysh: kill process group: %s\n", strerror(errno));
    /* Дополнительно сигнализируем отдельным PID, если член группы успел выйти из неё. */
    for (size_t i = 0; i < count; i++) {
        if (send_signal(processes[i].pid, SIGKILL) < 0 && errno != ESRCH)
            fprintf(stderr, "mysh: kill: %s\n", strerror(errno));
    }
    /* Каждый созданный процесс обязательно собирается, чтобы не оставить зомби. */
    for (size_t i = 0; i < count; i++) {
        int status;
        pid_t waited;
        do {
            waited = waitpid(processes[i].pid, &status, 0);
        } while (waited < 0 && errno == EINTR);
        if (waited < 0 && errno != ECHILD)
            fprintf(stderr, "mysh: waitpid: %s\n", strerror(errno));
    }
}

/* Один PGID объединяет конвейер, а массив PID хранит состояние каждой его стадии. */
typedef struct {
    ASTNode **items;       /* Команды конвейера в порядке исполнения. */
    JobProcess *processes; /* PID и статус каждой запущенной стадии. */
    size_t count;          /* Число стадий, найденных в AST. */
    size_t spawned;        /* Сколько процессов уже созданы и требуют очистки. */
    pid_t pgid;            /* Идентификатор общей группы процессов конвейера. */
    int previous_read;     /* Читающий конец канала от предыдущей стадии. */
    int pending_read;      /* Читающий конец канала для следующей стадии. */
    int pending_write;     /* Пишущий конец канала текущей стадии. */
    int foreground;        /* Нужно ли временно передать терминал этой группе. */
    int owns_group;        /* Управляет ли текущий процесс жизненным циклом всей группы. */
} PipelineState;

/* Закрывает канал, обнуляя поле, чтобы аварийная очистка не закрыла fd повторно. */
static int pipeline_close(int *descriptor)
{
    if (*descriptor < 0) return 0;
    int fd = *descriptor;
    *descriptor = -1;
    return close_checked(fd);
}

/* Создаёт канал и запускает стадию с нужными stdin/stdout и группой процессов. */
static int pipeline_launch_stage(PipelineState *state, Shell *shell,
                                 size_t index)
{
    if (index + 1 < state->count) {
        int fds[2] = {-1, -1};
        if (create_pipe(fds) < 0) {
            perror("mysh: pipe");
            return -1;
        }
        state->pending_read = fds[0];
        state->pending_write = fds[1];
    }

    /* Буферизованный вывод должен попасть в родителя до копирования адресного пространства. */
    if (flush_streams() < 0) return -1;
    pid_t pid = fork_process();
    if (pid == 0) {
        /* Первый ребёнок становится лидером PGID, остальные присоединяются к его группе. */
        pid_t child_pgid = state->pgid == 0 ? getpid() : state->pgid;
        /* Первую стадию ставим на передний план до возможного чтения из терминала. */
        if (set_process_group(0, child_pgid, 0) < 0) _exit(1);
        if (state->foreground && index == 0
            && set_terminal_group(shell->tty_fd, child_pgid) < 0)
            _exit(1);
        if (mysh_signals_default_child() < 0) {
            fprintf(stderr, "mysh: reset child signals: %s\n", strerror(errno));
            _exit(1);
        }
        /* Стадия дублирует нужные концы, после чего закрывает лишние для корректного EOF. */
        if (state->previous_read >= 0
            && duplicate_to(state->previous_read, STDIN_FILENO) < 0) {
            perror("mysh: dup2");
            _exit(1);
        }
        if (state->pending_write >= 0
            && duplicate_to(state->pending_write, STDOUT_FILENO) < 0) {
            perror("mysh: dup2");
            _exit(1);
        }
        if (state->previous_read >= 0
            && close_checked(state->previous_read) < 0) _exit(1);
        if (state->pending_read >= 0
            && close_checked(state->pending_read) < 0) _exit(1);
        if (state->pending_write >= 0
            && close_checked(state->pending_write) < 0) _exit(1);

        /* Выполняем AST-узел в потомке, подключённом к нужным концам канала. */
        int status = run(state->items[index], shell, 1, 1);
        if (flush_streams() < 0) status = 1;
        _exit((unsigned char)status);
    }
    if (pid < 0) {
        perror("mysh: fork");
        return -1;
    }

    /* Родитель тоже назначает PGID: это закрывает гонку между fork и настройкой группы. */
    if (state->pgid == 0) state->pgid = pid;
    state->processes[state->spawned].pid = pid;
    state->processes[state->spawned].state = JOB_RUNNING;
    state->spawned++;
    if (set_process_group(pid, state->pgid, 1) < 0) return -1;

    /* Закрываем ненужные концы, иначе читатель может не получить EOF после выхода писателей. */
    if (pipeline_close(&state->previous_read) < 0
        || pipeline_close(&state->pending_write) < 0)
        return -1;
    state->previous_read = state->pending_read;
    state->pending_read = -1;
    return 0;
}

/* Запускает все стадии и передаёт терминал сформированной группе переднего плана. */
static int pipeline_launch(PipelineState *state, Shell *shell)
{
    /* При частичной ошибке вызывающая функция завершит детей и закроет оставшиеся каналы. */
    for (size_t i = 0; i < state->count; i++)
        if (pipeline_launch_stage(state, shell, i) < 0) return -1;
    if (pipeline_close(&state->previous_read) < 0) return -1;
    /* Родитель повторяет передачу терминала после присоединения всех процессов к PGID. */
    if (state->foreground
        && set_terminal_group(shell->tty_fd, state->pgid) < 0)
        return -1;
    return 0;
}

/* Собирает статусы стадий, вычисляет код конвейера и сохраняет остановленное задание. */
static int pipeline_wait(PipelineState *state, ASTNode *node, Shell *shell,
                         int child_context)
{
    int result = 0;
    int stopped = 0;
    int stopped_status = 0;
    /* Ожидаем каждый PID отдельно; код успешного или аварийного выхода берём у последней стадии. */
    for (size_t i = 0; i < state->count; i++) {
        int status;
        pid_t waited;
        do {
            waited = waitpid(state->processes[i].pid, &status, WUNTRACED);
        } while (waited < 0 && errno == EINTR);
        if (waited < 0) {
            if (errno != ECHILD) {
                fprintf(stderr, "mysh: waitpid: %s\n", strerror(errno));
                result = 1;
            }
            state->processes[i].state = JOB_DONE;
            state->processes[i].status = 1;
            continue;
        }
        /* Остановка любого участника требует сохранить состояние всего переднего конвейера. */
        if (WIFSTOPPED(status)) {
            stopped = 1;
            stopped_status = SHELL_SIGNAL_STATUS_BASE + WSTOPSIG(status);
            state->processes[i].state = JOB_STOPPED;
            state->processes[i].status = stopped_status;
        } else if (i + 1 == state->count) {
            if (WIFEXITED(status)) result = WEXITSTATUS(status);
            else if (WIFSIGNALED(status))
                result = SHELL_SIGNAL_STATUS_BASE + WTERMSIG(status);
            else result = 1;
        }
        if (WIFEXITED(status)) {
            state->processes[i].state = JOB_DONE;
            state->processes[i].status = WEXITSTATUS(status);
        } else if (WIFSIGNALED(status)) {
            state->processes[i].state = JOB_DONE;
            state->processes[i].status =
                SHELL_SIGNAL_STATUS_BASE + WTERMSIG(status);
        }
    }
    if (stopped) result = stopped_status;

    if (state->foreground
        && set_terminal_group(shell->tty_fd, shell->shell_pgid) < 0)
        result = 1;
    /* Записываем группу в таблицу только если оболочка-родитель будет управлять ею. */
    if (stopped && !child_context) {
        char text[JOB_TEXT_CAPACITY];
        command_text(node, text, sizeof(text));
        if (jobs_add_processes(state->pgid, state->processes,
                               state->count, text) < 0) {
            fprintf(stderr, "mysh: unable to save stopped pipeline\n");
            pipeline_terminate(state->pgid, state->processes, state->count);
            result = 1;
        }
    }
    return result;
}

/* Закрывает каналы и уничтожает всех дочерних процессов при частичном запуске конвейера. */
static void pipeline_abort(PipelineState *state, Shell *shell)
{
    /* Сначала закрываем каналы, затем завершаем процессы и возвращаем терминал оболочке. */
    (void)pipeline_close(&state->previous_read);
    (void)pipeline_close(&state->pending_read);
    (void)pipeline_close(&state->pending_write);
    if (state->owns_group) {
        pipeline_terminate(state->pgid, state->processes, state->spawned);
    } else {
        for (size_t i = 0; i < state->spawned; i++)
            terminate_process(state->processes[i].pid);
    }
    if (state->foreground)
        (void)set_terminal_group(shell->tty_fd, shell->shell_pgid);
}

/* Подготавливает стадии, запускает конвейер, ждёт его и освобождает временную память. */
static int pipeline(ASTNode *node, Shell *shell, int child_context)
{
    /* Все поля состояния начинаются с нуля; неиспользуемые fd задаются явно как -1. */
    PipelineState state = {0};
    state.count = pipeline_count(node);
    state.items = calloc(state.count, sizeof(*state.items));
    state.processes = calloc(state.count, sizeof(*state.processes));
    state.previous_read = -1;
    state.pending_read = -1;
    state.pending_write = -1;
    /* Конвейер внутри потомка наследует его PGID; запущенный оболочкой получает новую группу. */
    state.pgid = child_context ? getpgrp() : 0;
    state.foreground = shell->interactive && !child_context;
    state.owns_group = !child_context;
    if (state.items == NULL || state.processes == NULL) {
        fprintf(stderr, "mysh: out of memory\n");
        free(state.items);
        free(state.processes);
        return 1;
    }

    /* Стадии собираются в прямом порядке перед последовательным запуском. */
    size_t item_count = 0;
    pipeline_collect(node, state.items, &item_count);
    if (pipeline_launch(&state, shell) < 0) {
        pipeline_abort(&state, shell);
        free(state.items);
        free(state.processes);
        return 1;
    }

    int result = pipeline_wait(&state, node, shell, child_context);
    free(state.items);
    free(state.processes);
    return result;
}
/* Исполняет узел AST с учётом контекста процесса и возможности прямого exec. */
static int run(ASTNode *node, Shell *shell, int child_context, int last_action)
{
    /* Пустое дерево соответствует пустому вводу и успешно завершается. */
    if (node == NULL) return 0;

    /* Каждый тип AST использует собственную стратегию исполнения и ожидания. */
    switch (node->type) {
        case AST_COMMAND:
            return run_simple(node, shell, child_context, last_action);
        case AST_PIPELINE:
            return pipeline(node, shell, child_context);
        case AST_AND: {
            /* Правая часть && исполняется только после успешной левой команды. */
            int status = run(node->data.binary.left, shell, child_context, 0);
            shell->last_status = status;
            if (shell->should_exit || status != 0) return status;
            return run(node->data.binary.right, shell, child_context, last_action);
        }
        case AST_OR: {
            /* Правая часть || исполняется только после ошибки левой команды. */
            int status = run(node->data.binary.left, shell, child_context, 0);
            shell->last_status = status;
            if (shell->should_exit || status == 0) return status;
            return run(node->data.binary.right, shell, child_context, last_action);
        }
        case AST_LIST: {
            /* Список всегда выполняет правую часть, сохраняя её статус оболочке. */
            int status = run(node->data.binary.left, shell, child_context, 0);
            shell->last_status = status;
            if (shell->should_exit) return status;
            return run(node->data.binary.right, shell, child_context, last_action);
        }
        case AST_BACKGROUND: {
            /* Фоновый узел запускает дочерний процесс и возвращает управление оболочке. */
            char text[JOB_TEXT_CAPACITY];
            command_text(node, text, sizeof text);
            if (flush_streams() < 0) return 1;
            /* Отдельный PGID направляет сигналы терминала только группе переднего плана. */
            pid_t pid = fork_process();
            if (pid == 0) {
                /* До команды создаём группу задания и возвращаем детям стандартные реакции сигналов. */
                if (set_process_group(0, 0, 0) < 0) _exit(1);
                if (mysh_signals_default_child() < 0) {
                    fprintf(stderr, "mysh: reset child signals: %s\n", strerror(errno));
                    _exit(1);
                }
                int status = run(node->data.unary.child, shell, 1, 1);
                if (flush_streams() < 0) status = 1;
                _exit((unsigned char)status);
            }
            if (pid < 0) {
                fprintf(stderr, "mysh: fork: %s\n", strerror(errno));
                return 1;
            }
            if (set_process_group(pid, pid, 1) < 0) {
                terminate_process(pid);
                return 1;
            }
            /* Регистрируем PID в таблице, чтобы команды jobs/wait/kill могли найти его. */
            int job_number = jobs_add(pid, text, JOB_RUNNING);
            if (job_number < 0) {
                fprintf(stderr, "mysh: unable to save background job\n");
                terminate_process(pid);
                return 1;
            }
            if (printf("[%d] %ld\n", job_number, (long)pid) < 0
                || fflush(stdout) == EOF) {
                fprintf(stderr, "mysh: background job notification: %s\n",
                        strerror(errno));
                return 1;
            }
            return 0;
        }
        case AST_SUBSHELL: {
            /* Подоболочка изолирует изменения состояния и файловых дескрипторов от родителя. */
            char text[JOB_TEXT_CAPACITY];
            command_text(node, text, sizeof text);
            if (child_context && last_action) {
                /* Последняя команда уже изолирована родителем, поэтому дополнительный fork не нужен. */
                if (redir_apply(node->data.unary.redirections,
                                shell->last_status) < 0)
                    return 1;
                return run(node->data.unary.child, shell, 1, 1);
            }
            if (flush_streams() < 0) return 1;
            pid_t pid = fork_process();
            if (pid == 0) {
                if (!child_context && set_process_group(0, 0, 0) < 0) _exit(1);
                if (mysh_signals_default_child() < 0) {
                    fprintf(stderr, "mysh: reset child signals: %s\n", strerror(errno));
                    _exit(1);
                }
                if (redir_apply(node->data.unary.redirections,
                                shell->last_status) < 0)
                    _exit(1);
                int status = run(node->data.unary.child, shell, 1, 1);
                if (flush_streams() < 0) status = 1;
                _exit((unsigned char)status);
            }
            if (pid < 0) {
                fprintf(stderr, "mysh: fork: %s\n", strerror(errno));
                return 1;
            }
            pid_t pgid = child_context ? getpgrp() : pid;
            if (set_process_group(pid, pgid, 1) < 0) {
                terminate_process(pid);
                return 1;
            }
            if (shell->interactive && !child_context
                && set_terminal_group(shell->tty_fd, pgid) < 0) {
                terminate_process(pid);
                (void)set_terminal_group(shell->tty_fd, shell->shell_pgid);
                return 1;
            }
            int status = child_context ? wait_process(shell, pid)
                : wait_group(shell, pgid, 1);
            if (shell->interactive && !child_context)
                if (set_terminal_group(shell->tty_fd, shell->shell_pgid) < 0)
                    status = 1;
            if (shell->last_wait_stopped && !child_context) {
                JobProcess process = {pid, JOB_STOPPED, status};
                if (jobs_add_processes(pgid, &process, 1, text) < 0) {
                    fprintf(stderr, "mysh: unable to save stopped job\n");
                    if (send_signal(-pgid, SIGKILL) < 0 && errno != ESRCH)
                        fprintf(stderr, "mysh: kill process group: %s\n",
                                strerror(errno));
                    terminate_process(pid);
                    status = 1;
                }
            }
            return status;
        }
    }
    return 1;
}
/* Инициализирует обработчики сигналов, группу оболочки и отдельный дескриптор терминала. */
int execute_init(Shell *shell)
{
    /* Отрицательный fd отмечает, что управляющий терминал ещё не открыт. */
    shell->tty_fd = -1;
    /* Регистрируем освобождение таблицы при обычном завершении процесса. */
    if (atexit(jobs_free) != 0) {
        fprintf(stderr, "mysh: atexit: could not register job cleanup\n");
        return -1;
    }
    /* Обработчик SIGCHLD должен быть установлен до появления дочерних процессов. */
    if (mysh_signals_install(shell->interactive) < 0) {
        fprintf(stderr, "mysh: signal setup: %s\n", strerror(errno));
        return -1;
    }

    /* Неинтерактивному режиму достаточно текущего PGID и не нужен открытый tty. */
    shell->shell_pgid = getpgrp();
    if (!shell->interactive) return 0;

    /* Открываем управляющий терминал отдельно, чтобы перенаправление stdin его не подменило. */
    int terminal_fd;
    do {
        terminal_fd = open("/dev/tty", O_RDWR | O_CLOEXEC);
    } while (terminal_fd < 0 && errno == EINTR);
    /* Если /dev/tty недоступен, дублируем терминальный stdin в новый дескриптор. */
    if (terminal_fd < 0 && isatty(STDIN_FILENO)) {
        do {
            terminal_fd = fcntl(STDIN_FILENO, F_DUPFD_CLOEXEC, STDERR_FILENO + 1);
        } while (terminal_fd < 0 && errno == EINTR);
    }
    if (terminal_fd < 0) {
        fprintf(stderr, "mysh: interactive terminal: %s\n", strerror(errno));
        return -1;
    }
    /* Не продолжаем управление заданиями, если дескриптор не связан с терминалом. */
    if (!isatty(terminal_fd)) {
        (void)close(terminal_fd);
        fprintf(stderr, "mysh: interactive terminal is not a tty\n");
        return -1;
    }
    shell->tty_fd = terminal_fd;

    /* Интерактивная оболочка становится лидером собственной группы процессов. */
    shell->shell_pgid = getpid();
    if (getpgrp() != shell->shell_pgid
        && set_process_group(shell->shell_pgid, shell->shell_pgid, 0) < 0) {
        return -1;
    }
    /* Перед первым приглашением передаём терминал группе самой оболочки. */
    if (set_terminal_group(shell->tty_fd, shell->shell_pgid) < 0) {
        return -1;
    }
    return 0;
}

/* Закрывает отдельный дескриптор управляющего терминала ровно один раз. */
void execute_cleanup(Shell *shell)
{
    /* Повторная очистка и частичная инициализация безопасны. */
    if (shell == NULL || shell->tty_fd < 0) return;
    int terminal_fd = shell->tty_fd;
    shell->tty_fd = -1;
    if (close(terminal_fd) < 0)
        fprintf(stderr, "mysh: close terminal: %s\n", strerror(errno));
}

/* Возвращает флаг о возможном изменении состояния дочерних процессов. */
int execute_chld_pending(void)
{
    return mysh_sigchld_pending();
}

/* Собирает статусы SIGCHLD и запрашивает перерисовку при уведомлении о завершении. */
int execute_child_event_needs_redraw(Shell *shell)
{
    /* Без флага не вызываем waitpid и не создаём лишнюю перерисовку приглашения. */
    if (!mysh_sigchld_pending()) return 0;
    /* Снимаем флаг и обновляем таблицу заданий в основном потоке. */
    reap_pending();
    if (shell == NULL || !shell->interactive) return 0;
    /* Перерисовка нужна, если уведомление о завершении будет видно пользователю. */
    for (size_t i = 0; i < jobs_count(); i++) {
        Job *job = jobs_at(i);
        if (job != NULL && job->pgid != 0 && job->state == JOB_DONE)
            return 1;
    }
    return 0;
}

/* Собирает сигнальные события и печатает обычные уведомления таблицы заданий. */
void execute_notify(Shell *shell)
{
    reap_pending();
    jobs_notify(shell->interactive);
}
/* Выполняет дерево в родительском контексте и сохраняет его итоговый статус. */
int execute_tree(Shell *shell, ASTNode *tree)
{
    /* Сначала обслуживаем ранее завершившихся детей перед новым запуском дерева. */
    reap_pending();
    int status = run(tree, shell, 0, 1);
    shell->last_status = status;
    return status;
}

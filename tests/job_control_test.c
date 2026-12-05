#define _XOPEN_SOURCE 700

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#define PTY_BUFFER_CAPACITY 131072 /* Максимальный объём вывода, ожидающего разбора из PTY. */
#define TEST_OUTPUT_CAPACITY 131072 /* Размер буферов, в которые тесты копируют вывод. */
#define MAX_TRACKED_GROUPS 32 /* Число PGID, которые тест запоминает для аварийной очистки. */
#define CHILD_LIST_CAPACITY 256 /* Вместимость списка дочерних процессов оболочки. */
#define COMMAND_CAPACITY 8192 /* Максимальная длина одной команды тестового сценария. */
#define DEFAULT_TIMEOUT_MS 5000 /* Обычный срок ожидания ответа оболочки или процесса. */
#define BACKGROUND_JOB_STRESS_COUNT 100 /* Число фоновых заданий в проверке повторного использования слотов. */

/* Содержит PTY оболочки и состояние, нужное для синхронизации сценариев. */
typedef struct {
    pid_t shell_pid; /* PID запущенной оболочки, одновременно её PGID в PTY-сценариях. */
    int master_fd; /* Главный дескриптор PTY, через который тест вводит команды и читает вывод. */
    int editor_fd; /* Открытый slave-терминал для проверки termios и управления группой. */
    char prompt[PATH_MAX + 32]; /* Ожидаемое приглашение с абсолютным путём рабочей папки. */
    unsigned char pending[PTY_BUFFER_CAPACITY]; /* Прочитанные, но ещё не разобранные байты терминала. */
    size_t pending_length; /* Число действительных байтов в pending. */
    pid_t groups[MAX_TRACKED_GROUPS]; /* Группы команд, которые нужно завершить при ошибке теста. */
    size_t group_count; /* Число заполненных элементов groups. */
} PtyShell;

/* Последнее описание ошибки, возвращаемое тестовой функцией вызывающему уровню. */
static char failure_message[2048];

/* Считывает число открытых дескрипторов процесса через доступную системную информацию. */
static int process_fd_count(pid_t pid, size_t *count_out);
/* Читает состояние процесса и его группу для проверок остановки/объединения заданий. */
static int process_details(pid_t pid, char *state_out, pid_t *group_out);

/* Формирует диагностическую ошибку в общем буфере и возвращает код провала. */
static int failf(const char *format, ...)
{
    va_list arguments;
    va_start(arguments, format);
    vsnprintf(failure_message, sizeof(failure_message), format, arguments);
    va_end(arguments);
    return -1;
}

/* Получает монотонное время в миллисекундах для тайм-аутов без влияния часов системы. */
static long long monotonic_milliseconds(void)
{
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) < 0) return -1;
    return (long long)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

/* Делает короткую паузу и продолжает её после безвредного прерывания сигналом. */
static void sleep_milliseconds(unsigned int milliseconds)
{
    struct timespec delay = {
        .tv_sec = (time_t)(milliseconds / 1000),
        .tv_nsec = (long)(milliseconds % 1000) * 1000000L
    };
    while (nanosleep(&delay, &delay) < 0 && errno == EINTR) {}
}

/* Записывает буфер целиком, обрабатывая частичную запись и EINTR. */
static int write_all(int fd, const void *buffer, size_t length)
{
    const unsigned char *bytes = buffer;
    size_t written = 0;
    while (written < length) {
        ssize_t result = write(fd, bytes + written, length - written);
        if (result < 0 && errno == EINTR) continue;
        if (result <= 0) return -1;
        written += (size_t)result;
    }
    return 0;
}

/* Передаёт заданные байты оболочке через главный конец PTY. */
static int write_input(PtyShell *shell, const void *bytes, size_t length)
{
    if (write_all(shell->master_fd, bytes, length) == 0) return 0;
    return failf("PTY write failed: %s", strerror(errno));
}

/* Форматирует команду, добавляет Enter и отправляет строку через PTY. */
static int send_line(PtyShell *shell, const char *format, ...)
{
    char line[COMMAND_CAPACITY];
    va_list arguments;
    va_start(arguments, format);
    int length = vsnprintf(line, sizeof(line) - 2, format, arguments);
    va_end(arguments);
    if (length < 0 || (size_t)length >= sizeof(line) - 2)
        return failf("test command is too long");
    line[length++] = '\n';
    return write_input(shell, line, (size_t)length);
}

/* Ищет последовательность байтов и возвращает SIZE_MAX, если совпадения нет. */
static size_t find_bytes(const unsigned char *haystack, size_t haystack_length,
                         const char *needle, size_t needle_length)
{
    if (needle_length == 0) return 0;
    if (haystack_length < needle_length) return SIZE_MAX;
    for (size_t i = 0; i <= haystack_length - needle_length; i++)
        if (memcmp(haystack + i, needle, needle_length) == 0) return i;
    return SIZE_MAX;
}

/* Читает PTY до заданного текста, сохраняя остаток для следующих проверок. */
static int read_until(PtyShell *shell, const char *needle, int timeout_ms,
                      char *output, size_t output_capacity)
{
    size_t needle_length = strlen(needle);
    long long deadline = monotonic_milliseconds() + timeout_ms;

    for (;;) {
        size_t match = find_bytes(shell->pending, shell->pending_length,
                                  needle, needle_length);
        if (match != SIZE_MAX) {
            size_t result_length = match + needle_length;
            if (result_length + 1 > output_capacity)
                return failf("capture buffer too small waiting for <%s>", needle);
            memcpy(output, shell->pending, result_length);
            output[result_length] = '\0';
            memmove(shell->pending, shell->pending + result_length,
                    shell->pending_length - result_length);
            shell->pending_length -= result_length;
            return 0;
        }

        long long now = monotonic_milliseconds();
        if (now < 0) return failf("clock_gettime: %s", strerror(errno));
        int remaining = (int)(deadline - now);
        if (remaining <= 0)
            return failf("timed out waiting for <%s>; PTY output: %.*s",
                         needle, (int)shell->pending_length, shell->pending);

        struct pollfd descriptor = {shell->master_fd, POLLIN, 0};
        int polled = poll(&descriptor, 1, remaining);
        if (polled < 0 && errno == EINTR) continue;
        if (polled < 0) return failf("poll on PTY: %s", strerror(errno));
        if (polled == 0) continue;

        unsigned char chunk[4096];
        ssize_t count = read(shell->master_fd, chunk, sizeof(chunk));
        if (count < 0 && errno == EINTR) continue;
        if (count < 0 && errno == EIO)
            return failf("shell closed its PTY; output: %.*s",
                         (int)shell->pending_length, shell->pending);
        if (count < 0) return failf("read from PTY: %s", strerror(errno));
        if (count == 0)
            return failf("shell closed its PTY; output: %.*s",
                         (int)shell->pending_length, shell->pending);
        if ((size_t)count > sizeof(shell->pending) - shell->pending_length)
            return failf("PTY output buffer overflow");
        memcpy(shell->pending + shell->pending_length, chunk, (size_t)count);
        shell->pending_length += (size_t)count;
    }
}

/* Дожидается, пока редактор включит неканонический режим терминала без ECHO. */
static int wait_editor_ready(PtyShell *shell)
{
    long long deadline = monotonic_milliseconds() + DEFAULT_TIMEOUT_MS;
    for (;;) {
        struct termios settings;
        if (tcgetattr(shell->editor_fd, &settings) < 0)
            return failf("tcgetattr PTY: %s", strerror(errno));
        if ((settings.c_lflag & (ICANON | ECHO)) == 0) return 0;
        if (monotonic_milliseconds() >= deadline)
            return failf("line editor did not enter raw mode after prompt");
        sleep_milliseconds(1);
    }
}

/* Считывает полное приглашение после команды и проверяет готовность редактора. */
static int read_prompt(PtyShell *shell, char *output, size_t output_capacity)
{
    if (read_until(shell, shell->prompt, DEFAULT_TIMEOUT_MS,
                   output, output_capacity) < 0)
        return -1;
    return wait_editor_ready(shell);
}

/* Возвращает PGID, которому PTY сейчас доставляет сигналы клавиатуры. */
static pid_t terminal_foreground_group(PtyShell *shell)
{
    pid_t group;
    if (ioctl(shell->master_fd, TIOCGPGRP, &group) < 0) return -1;
    return group;
}

/* Ожидает передачу управляющего терминала нужной группе процессов. */
static int wait_terminal_group(PtyShell *shell, pid_t expected_group,
                               int must_differ_from_shell, int timeout_ms)
{
    long long deadline = monotonic_milliseconds() + timeout_ms;
    while (monotonic_milliseconds() < deadline) {
        pid_t group = terminal_foreground_group(shell);
        if (group > 0
            && (must_differ_from_shell ? group != shell->shell_pid
                                       : group == expected_group))
            return 0;
        sleep_milliseconds(1);
    }
    if (must_differ_from_shell)
        return failf("terminal foreground group did not leave shell group %ld",
                     (long)shell->shell_pid);
    return failf("terminal foreground group did not become %ld",
                 (long)expected_group);
}

/* Проверяет наличие подстроки в накопленном терминальном выводе. */
static int contains_text(const char *text, const char *needle)
{
    return strstr(text, needle) != NULL;
}

/* Считает неперекрывающиеся появления текста в выводе. */
static size_t count_text(const char *text, const char *needle)
{
    size_t count = 0;
    size_t length = strlen(needle);
    if (length == 0) return 0;
    while ((text = strstr(text, needle)) != NULL) {
        count++;
        text += length;
    }
    return count;
}

/* Проверяет, что после одного завершения команды выведено ровно одно приглашение. */
static int verify_single_prompt(PtyShell *shell, const char *output,
                                const char *operation)
{
    size_t prompt_length = strlen(shell->prompt);
    if (count_text(output, shell->prompt) != 1)
        return failf("%s did not produce exactly one prompt: %s",
                     operation, output);
    if (find_bytes(shell->pending, shell->pending_length,
                   shell->prompt, prompt_length) != SIZE_MAX)
        return failf("%s left an extra prompt in PTY output", operation);
    return 0;
}

/* Запускает mysh под PTY в отдельной сессии для проверки управления заданиями. */
static int spawn_shell(PtyShell *shell, const char *binary)
{
    memset(shell, 0, sizeof(*shell));
    shell->shell_pid = -1;
    shell->master_fd = -1;
    shell->editor_fd = -1;

    char working_directory[PATH_MAX];
    if (getcwd(working_directory, sizeof(working_directory)) == NULL)
        return failf("getcwd: %s", strerror(errno));
    if (snprintf(shell->prompt, sizeof(shell->prompt), "mysh:%s$ ",
                 working_directory) >= (int)sizeof(shell->prompt))
        return failf("working directory does not fit the prompt buffer");

    int master_fd = posix_openpt(O_RDWR | O_NOCTTY);
    if (master_fd < 0) return failf("posix_openpt: %s", strerror(errno));
    shell->master_fd = master_fd;
    if (grantpt(master_fd) < 0 || unlockpt(master_fd) < 0)
        return failf("prepare PTY: %s", strerror(errno));

    char *slave_name = ptsname(master_fd);
    if (slave_name == NULL) return failf("ptsname: %s", strerror(errno));
    char slave_path[PATH_MAX];
    if (snprintf(slave_path, sizeof(slave_path), "%s", slave_name)
        >= (int)sizeof(slave_path))
        return failf("PTY slave path is too long");

    shell->editor_fd = open(slave_path, O_RDWR | O_NOCTTY);
    if (shell->editor_fd < 0)
        return failf("open PTY editor observer: %s", strerror(errno));

    pid_t child = fork();
    if (child < 0) return failf("fork for shell: %s", strerror(errno));
    if (child == 0) {
        if (setsid() < 0) _exit(126);
        int slave_fd = open(slave_path, O_RDWR);
        if (slave_fd < 0) _exit(126);
        if (dup2(slave_fd, STDIN_FILENO) < 0
            || dup2(slave_fd, STDOUT_FILENO) < 0
            || dup2(slave_fd, STDERR_FILENO) < 0)
            _exit(126);
        if (slave_fd > STDERR_FILENO) close(slave_fd);
        close(master_fd);
        close(shell->editor_fd);
        execl(binary, binary, (char *)NULL);
        dprintf(STDERR_FILENO, "exec %s: %s\n", binary, strerror(errno));
        _exit(127);
    }

    shell->shell_pid = child;
    return 0;
}

/* Разбирает строку уведомления о старте задания вида [номер] PID. */
static int parse_job_notice(const char *output, int *number_out, pid_t *pid_out)
{
    for (const char *cursor = output; *cursor != '\0'; cursor++) {
        if (*cursor != '[' || !isdigit((unsigned char)cursor[1])) continue;
        char *number_end;
        long number = strtol(cursor + 1, &number_end, 10);
        if (*number_end != ']' || number_end[1] != ' ') continue;
        char *pid_end;
        long pid = strtol(number_end + 2, &pid_end, 10);
        if (pid_end == number_end + 2 || pid <= 0) continue;
        *number_out = (int)number;
        *pid_out = (pid_t)pid;
        return 1;
    }
    return 0;
}

/* Запоминает группу процесса, чтобы гарантированно завершить её при уборке теста. */
static int track_group(PtyShell *shell, pid_t pgid)
{
    for (size_t i = 0; i < shell->group_count; i++)
        if (shell->groups[i] == pgid) return 0;
    if (shell->group_count == MAX_TRACKED_GROUPS)
        return failf("too many tracked process groups");
    shell->groups[shell->group_count++] = pgid;
    return 0;
}

/* Удаляет PGID из списка очистки после штатного завершения тестового сценария. */
static void forget_group(PtyShell *shell, pid_t pgid)
{
    for (size_t i = 0; i < shell->group_count; i++) {
        if (shell->groups[i] != pgid) continue;
        shell->groups[i] = shell->groups[--shell->group_count];
        return;
    }
}

/* Запускает команду в фоне и проверяет созданное уведомление и группу процессов. */
static int start_background(PtyShell *shell, const char *command,
                            int expected_number, pid_t *pid_out,
                            char *output, size_t output_capacity)
{
    if (send_line(shell, "%s", command) < 0) return -1;
    if (read_prompt(shell, output, output_capacity) < 0) return -1;
    int number = 0;
    pid_t pid = -1;
    if (!parse_job_notice(output, &number, &pid))
        return failf("background launch notice missing: %s", output);
    if (expected_number >= 0 && number != expected_number)
        return failf("expected job [%d], got [%d]: %s",
                     expected_number, number, output);
    if (track_group(shell, pid) < 0) return -1;
    char state;
    pid_t process_group;
    int present = process_details(pid, &state, &process_group);
    if (present < 0) return -1;
    if (present && process_group != pid)
        return failf("background job leader %ld is not its process-group leader",
                     (long)pid);
    *pid_out = pid;
    return 0;
}

/* Создаёт обычный файл с точным тестовым содержимым. */
static int write_text_file(const char *path, const char *text)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return failf("open %s: %s", path, strerror(errno));
    size_t length = strlen(text);
    int result = write_all(fd, text, length);
    int saved_errno = errno;
    if (close(fd) < 0 && result == 0) {
        result = -1;
        saved_errno = errno;
    }
    if (result < 0) return failf("write %s: %s", path, strerror(saved_errno));
    return 0;
}

/* Проверяет, что перед найденным именем дополнения редактор показал номер. */
static int has_number_before(const char *text, const char *needle)
{
    size_t needle_length = strlen(needle);
    const char *position = text;
    while ((position = strstr(position, needle)) != NULL) {
        const char *digits = position;
        while (digits > text && isspace((unsigned char)digits[-1])) digits--;
        const char *number_start = digits;
        while (number_start > text
               && isdigit((unsigned char)number_start[-1]))
            number_start--;
        if (number_start != digits) return 1;
        position += needle_length;
    }
    return 0;
}

/* Проверяет ввод, редактирование строки, Tab-дополнение и изменение приглашения в PTY. */
static int test_line_editor(PtyShell *shell, const char *working_directory,
                            const char *temporary_directory)
{
    /* До проверки клавиш проверяем интерактивный ввод и перенаправления в той же PTY-сессии. */
    char output[TEST_OUTPUT_CAPACITY];
    size_t fd_count_before;
    size_t fd_count_after;
    if (read_prompt(shell, output, sizeof(output)) < 0) return -1;

    if (send_line(shell, "cat <<PTY_END") < 0) return -1;
    if (read_until(shell, "> ", DEFAULT_TIMEOUT_MS, output, sizeof(output)) < 0)
        return -1;
    if (wait_editor_ready(shell) < 0) return -1;
    if (!contains_text(output, "PTY_END"))
        return failf("interactive here-document did not start: %s", output);
    static const char heredoc[] = "interactive-body\nPTY_END\n";
    if (write_input(shell, heredoc, sizeof(heredoc) - 1) < 0) return -1;
    if (read_prompt(shell, output, sizeof(output)) < 0) return -1;
    if (!contains_text(output, "interactive-body\r\n"))
        return failf("interactive here-document failed: %s", output);

    if (send_line(shell, "cat < %s/interactive-input", temporary_directory) < 0)
        return -1;
    if (read_prompt(shell, output, sizeof(output)) < 0) return -1;
    if (!contains_text(output, "input-one\r\ninput-two\r\n"))
        return failf("interactive file input redirection failed: %s", output);

    if (process_fd_count(shell->shell_pid, &fd_count_before) < 0) return -1;
    if (send_line(shell, "echo redirected-output > %s/interactive-output",
                  temporary_directory) < 0)
        return -1;
    if (read_prompt(shell, output, sizeof(output)) < 0) return -1;
    if (count_text(output, "redirected-output") != 1)
        return failf("interactive stdout redirection leaked to the terminal: %s",
                     output);
    if (send_line(shell, "cat %s/interactive-output", temporary_directory) < 0)
        return -1;
    if (read_prompt(shell, output, sizeof(output)) < 0) return -1;
    if (!contains_text(output, "redirected-output\r\n"))
        return failf("interactive stdout redirection was not restored: %s", output);
    if (process_fd_count(shell->shell_pid, &fd_count_after) < 0) return -1;
    if (fd_count_after != fd_count_before)
        return failf("interactive redirection leaked file descriptors (%zu -> %zu)",
                     fd_count_before, fd_count_after);

    if (send_line(shell, "wc -l < %s/interactive-input", temporary_directory) < 0)
        return -1;
    if (read_prompt(shell, output, sizeof(output)) < 0) return -1;
    if (!contains_text(output, "2\r\n"))
        return failf("interactive wc input redirection failed: %s", output);

    if (send_line(shell, "cat <<< hi") < 0) return -1;
    if (read_prompt(shell, output, sizeof(output)) < 0) return -1;
    if (!contains_text(output, "hi\r\n"))
        return failf("interactive here-string failed: %s", output);

    /* Управляющие последовательности ANSI проверяют вставку символа слева и справа от курсора. */
    static const char left_arrow[] = "echo abc\033[DX\n";
    if (write_input(shell, left_arrow, sizeof(left_arrow) - 1) < 0) return -1;
    if (read_prompt(shell, output, sizeof(output)) < 0) return -1;
    if (!contains_text(output, "abXc"))
        return failf("left-arrow insertion failed: %s", output);

    static const char right_arrow[] = "echo abcd\033[D\033[D\033[CX\n";
    if (write_input(shell, right_arrow, sizeof(right_arrow) - 1) < 0) return -1;
    if (read_prompt(shell, output, sizeof(output)) < 0) return -1;
    if (!contains_text(output, "abcXd"))
        return failf("right-arrow insertion failed: %s", output);

    /* Tab должен дополнять имя файла, показывать отсортированные варианты и беречь UTF-8 байты. */
    static const char file_completion[] =
        "wc -c tests/job_control_test.\t\n";
    if (write_input(shell, file_completion, sizeof(file_completion) - 1) < 0)
        return -1;
    if (read_prompt(shell, output, sizeof(output)) < 0) return -1;
    if (!has_number_before(output, "tests/job_control_test.c"))
        return failf("file completion failed: %s", output);

    char command[COMMAND_CAPACITY];
    char completion_listing[TEST_OUTPUT_CAPACITY];
    int length = snprintf(command, sizeof(command), "cat %s/a\t\025\n"
                          "echo completion-sync\n", temporary_directory);
    if (length < 0 || (size_t)length >= sizeof(command))
        return failf("completion test command overflow");
    if (write_input(shell, command, (size_t)length) < 0) return -1;
    if (read_until(shell, "completion-sync", DEFAULT_TIMEOUT_MS,
                   completion_listing, sizeof(completion_listing)) < 0)
        return -1;
    if (read_prompt(shell, output, sizeof(output)) < 0) return -1;
    const char *alpha = strstr(completion_listing, "alpha.txt");
    const char *alpine = strstr(completion_listing, "alpine.txt");
    if (alpha == NULL || alpine == NULL || alpha > alpine)
        return failf("completion choices missing or unsorted: %s",
                     completion_listing);

    length = snprintf(command, sizeof(command), "cat %s/при\t\n",
                      temporary_directory);
    if (length < 0 || (size_t)length >= sizeof(command))
        return failf("UTF-8 completion test command overflow");
    if (write_input(shell, command, (size_t)length) < 0) return -1;
    if (read_prompt(shell, output, sizeof(output)) < 0) return -1;
    if (!contains_text(output, "utf8-completion-ok"))
        return failf("UTF-8 file completion did not run: %s", output);
    if (strstr(output, "\\\xd0") != NULL)
        return failf("UTF-8 completion inserted a backslash: %s", output);

    /* Дополнение каталога меняет cwd и динамическое приглашение, после чего cwd возвращается назад. */
    static const char directory_completion[] = "cd\ttes\t\n";
    if (write_input(shell, directory_completion,
                    sizeof(directory_completion) - 1) < 0)
        return -1;
    char tests_directory[PATH_MAX];
    if (snprintf(tests_directory, sizeof(tests_directory), "%s/tests",
                 working_directory) >= (int)sizeof(tests_directory))
        return failf("tests directory path is too long");
    char tests_prompt[PATH_MAX + 32];
    if (snprintf(tests_prompt, sizeof(tests_prompt), "mysh:%s$ ",
                 tests_directory) >= (int)sizeof(tests_prompt))
        return failf("tests prompt is too long");
    if (read_until(shell, tests_prompt, DEFAULT_TIMEOUT_MS,
                   output, sizeof(output)) < 0)
        return -1;
    if (wait_editor_ready(shell) < 0) return -1;
    if (!contains_text(output, "cd tests/"))
        return failf("command or directory completion failed: %s", output);
    if (send_line(shell, "pwd") < 0) return -1;
    if (read_until(shell, tests_prompt, DEFAULT_TIMEOUT_MS,
                   output, sizeof(output)) < 0)
        return -1;
    if (wait_editor_ready(shell) < 0) return -1;
    if (!contains_text(output, tests_directory))
        return failf("pwd and prompt disagree after cd: %s", output);
    if (send_line(shell, "cd ..") < 0) return -1;
    if (read_prompt(shell, output, sizeof(output)) < 0) return -1;

    const unsigned char ctrl_c = 0x03;
    const unsigned char ctrl_z = 0x1a;
    if (write_input(shell, &ctrl_c, 1) < 0) return -1;
    if (read_prompt(shell, output, sizeof(output)) < 0) return -1;
    if (write_input(shell, &ctrl_z, 1) < 0) return -1;
    if (read_prompt(shell, output, sizeof(output)) < 0) return -1;
    return 0;
}

/* Получает список непосредственных дочерних PID оболочки из Linux procfs. */
static int process_children(pid_t parent, pid_t *children, size_t capacity,
                            size_t *count_out)
{
    char path[128];
    if (snprintf(path, sizeof(path), "/proc/%ld/task/%ld/children",
                 (long)parent, (long)parent) >= (int)sizeof(path))
        return failf("process children path overflow");
    FILE *file = fopen(path, "r");
    if (file == NULL) {
        if (errno == ENOENT) {
            *count_out = 0;
            return 0;
        }
        return failf("open %s: %s", path, strerror(errno));
    }
    size_t count = 0;
    long pid;
    while (fscanf(file, "%ld", &pid) == 1) {
        if (count == capacity) {
            fclose(file);
            return failf("child list exceeds test capacity");
        }
        children[count++] = (pid_t)pid;
    }
    int read_error = ferror(file);
    fclose(file);
    if (read_error) return failf("read %s failed", path);
    *count_out = count;
    return 0;
}

/* Читает PGID из Linux procfs: getpgid может отказать для чужой сессии PTY. */
/* Там же читаем состояние процесса, чтобы различать остановку и завершение. */
static int process_details(pid_t pid, char *state_out, pid_t *group_out)
{
    char path[64];
    if (snprintf(path, sizeof(path), "/proc/%ld/stat", (long)pid)
        >= (int)sizeof(path))
        return failf("process stat path overflow");
    FILE *file = fopen(path, "r");
    if (file == NULL) {
        if (errno == ENOENT) return 0;
        return failf("open %s: %s", path, strerror(errno));
    }
    char stat_line[8192];
    if (fgets(stat_line, sizeof(stat_line), file) == NULL) {
        int vanished = feof(file) || errno == ENOENT || errno == ESRCH;
        fclose(file);
        if (vanished) return 0;
        return failf("read %s failed", path);
    }
    fclose(file);
    char *closing_parenthesis = strrchr(stat_line, ')');
    if (closing_parenthesis == NULL || closing_parenthesis[1] != ' ')
        return failf("unexpected format in %s", path);
    char state;
    long parent_pid;
    long group_id;
    if (sscanf(closing_parenthesis + 2, "%c %ld %ld",
               &state, &parent_pid, &group_id) != 3)
        return failf("incomplete process details in %s", path);
    if (state_out != NULL) *state_out = state;
    if (group_out != NULL) *group_out = (pid_t)group_id;
    return 1;
}

/* Возвращает только состояние процесса, если его группа для проверки не нужна. */
static int process_state(pid_t pid, char *state_out)
{
    return process_details(pid, state_out, NULL);
}

/* Сверяет имя процесса по системной таблице для подсчёта стадий конвейера. */
static int process_has_name(pid_t pid, const char *expected_name)
{
    char path[64];
    if (snprintf(path, sizeof(path), "/proc/%ld/comm", (long)pid)
        >= (int)sizeof(path))
        return failf("process command path overflow");
    FILE *file = fopen(path, "r");
    if (file == NULL) {
        if (errno == ENOENT) return 0;
        return failf("open %s: %s", path, strerror(errno));
    }
    char name[256];
    if (fgets(name, sizeof(name), file) == NULL) {
        int vanished = feof(file) || errno == ENOENT || errno == ESRCH;
        fclose(file);
        if (vanished) return 0;
        return failf("read %s failed", path);
    }
    fclose(file);
    name[strcspn(name, "\r\n")] = '\0';
    return strcmp(name, expected_name) == 0;
}

/* Считает живые процессы заданного имени внутри конкретной группы. */
static int group_command_counts(PtyShell *shell, pid_t pgid,
                                const char *expected_name,
                                size_t *live_count_out)
{
    pid_t children[CHILD_LIST_CAPACITY];
    size_t child_count = 0;
    size_t live_count = 0;
    if (process_children(shell->shell_pid, children,
                         CHILD_LIST_CAPACITY, &child_count) < 0)
        return -1;

    for (size_t i = 0; i < child_count; i++) {
        char state;
        pid_t process_group;
        int present = process_details(children[i], &state, &process_group);
        if (present < 0) return -1;
        if (!present || state == 'Z' || state == 'X' || process_group != pgid)
            continue;
        int named = process_has_name(children[i], expected_name);
        if (named < 0) return -1;
        live_count += (size_t)named;
    }

    size_t group_children = 0;
    if (process_children(pgid, children, CHILD_LIST_CAPACITY,
                         &group_children) < 0)
        return -1;
    for (size_t i = 0; i < group_children; i++) {
        char state;
        pid_t process_group;
        int present = process_details(children[i], &state, &process_group);
        if (present < 0) return -1;
        if (!present || state == 'Z' || state == 'X' || process_group != pgid)
            continue;
        int named = process_has_name(children[i], expected_name);
        if (named < 0) return -1;
        live_count += (size_t)named;
    }
    *live_count_out = live_count;
    return 0;
}

/* Ожидает нужное число процессов команды в PGID, опрашивая состояние системы. */
static int wait_for_group_command_count(PtyShell *shell, pid_t pgid,
                                       const char *expected_name,
                                       size_t expected_count, int timeout_ms)
{
    long long deadline = monotonic_milliseconds() + timeout_ms;
    while (monotonic_milliseconds() < deadline) {
        size_t live_count = 0;
        if (group_command_counts(shell, pgid, expected_name,
                                 &live_count) < 0)
            return -1;
        if (live_count == expected_count) return 0;
        sleep_milliseconds(1);
    }
    size_t live_count = 0;
    if (group_command_counts(shell, pgid, expected_name, &live_count) < 0)
        return -1;
    return failf("process group %ld has %zu live %s process(es), expected %zu",
                 (long)pgid, live_count, expected_name, expected_count);
}

/* Ожидает, пока в группе не останется процессов в остановленном состоянии. */
static int wait_for_group_command_not_stopped(PtyShell *shell, pid_t pgid,
                                              const char *expected_name,
                                              int timeout_ms)
{
    long long deadline = monotonic_milliseconds() + timeout_ms;
    pid_t children[CHILD_LIST_CAPACITY];
    while (monotonic_milliseconds() < deadline) {
        size_t child_count = 0;
        if (process_children(shell->shell_pid, children,
                             CHILD_LIST_CAPACITY, &child_count) < 0)
            return -1;
        for (size_t i = 0; i < child_count; i++) {
            char state;
            pid_t process_group;
            int present = process_details(children[i], &state, &process_group);
            if (present < 0) return -1;
            if (!present || state == 'Z' || state == 'X' || state == 'T'
                || process_group != pgid)
                continue;
            int named = process_has_name(children[i], expected_name);
            if (named < 0) return -1;
            if (named) return 0;
        }
        sleep_milliseconds(1);
    }
    return failf("process group %ld did not continue %s",
                 (long)pgid, expected_name);
}

/* Подсчитывает открытые дескрипторы процесса через каталог /proc/PID/fd. */
static int process_fd_count(pid_t pid, size_t *count_out)
{
    char path[64];
    if (snprintf(path, sizeof(path), "/proc/%ld/fd", (long)pid)
        >= (int)sizeof(path))
        return failf("process fd path overflow");
    DIR *directory = opendir(path);
    if (directory == NULL) {
        if (errno == ENOENT)
            return failf("process %ld exited during fd check", (long)pid);
        return failf("open %s: %s", path, strerror(errno));
    }
    size_t count = 0;
    struct dirent *entry;
    while ((entry = readdir(directory)) != NULL) {
        if (strcmp(entry->d_name, ".") != 0
            && strcmp(entry->d_name, "..") != 0)
            count++;
    }
    if (closedir(directory) < 0)
        return failf("close %s: %s", path, strerror(errno));
    *count_out = count;
    return 0;
}

/* Дожидается появления заданного количества процессов с указанным именем в группе. */
static int wait_for_group_command(PtyShell *shell, pid_t pgid,
                                  const char *expected_name,
                                  size_t minimum_count, int timeout_ms)
{
    long long deadline = monotonic_milliseconds() + timeout_ms;
    while (monotonic_milliseconds() < deadline) {
        size_t matches = 0;
        if (group_command_counts(shell, pgid, expected_name, &matches) < 0)
            return -1;
        if (matches >= minimum_count) return 0;
        sleep_milliseconds(1);
    }
    return failf("process group %ld did not start %zu live %s process(es)",
                 (long)pgid, minimum_count, expected_name);
}

/* Ожидает конкретное состояние PID, например остановку по SIGTSTP. */
static int wait_for_process_state(pid_t pid, char expected,
                                  int timeout_ms)
{
    long long deadline = monotonic_milliseconds() + timeout_ms;
    while (monotonic_milliseconds() < deadline) {
        char state = '\0';
        int present = process_state(pid, &state);
        if (present < 0) return -1;
        if (present && state == expected) return 0;
        sleep_milliseconds(20);
    }
    return failf("process %ld did not enter state %c", (long)pid, expected);
}

/* Ждёт, пока PID исчезнет из таблицы процессов или перейдёт в завершённое состояние. */
static int wait_for_process_termination(pid_t pid, int timeout_ms)
{
    long long deadline = monotonic_milliseconds() + timeout_ms;
    while (monotonic_milliseconds() < deadline) {
        char state = '\0';
        int present = process_state(pid, &state);
        if (present < 0) return -1;
        if (!present || state == 'Z' || state == 'X') return 0;
        sleep_milliseconds(1);
    }
    return failf("process %ld did not terminate within %d ms",
                 (long)pid, timeout_ms);
}

/* Открывает FIFO на запись без блокировки и ждёт, пока команда начнёт его читать. */
static int wait_for_fifo_writer(const char *path, int timeout_ms)
{
    long long deadline = monotonic_milliseconds() + timeout_ms;
    while (monotonic_milliseconds() < deadline) {
        int fd = open(path, O_WRONLY | O_NONBLOCK);
        if (fd >= 0) return fd;
        if (errno != ENXIO && errno != EINTR)
            return failf("open FIFO writer %s: %s", path, strerror(errno));
        sleep_milliseconds(1);
    }
    return failf("FIFO %s did not acquire a reader", path);
}

/* Ожидает появления или удаления маркерного файла для межпроцессной синхронизации. */
static int wait_for_path(const char *path, int should_exist, int timeout_ms)
{
    long long deadline = monotonic_milliseconds() + timeout_ms;
    while (monotonic_milliseconds() < deadline) {
        int exists = access(path, F_OK) == 0;
        if (exists == should_exist) return 0;
        if (!exists && errno != ENOENT)
            return failf("access %s: %s", path, strerror(errno));
        sleep_milliseconds(1);
    }
    return failf("path %s did not %s within %d ms", path,
                 should_exist ? "appear" : "disappear", timeout_ms);
}

/* Проверяет через procfs, что оболочка действительно вошла в системное ожидание. */
static int wait_for_shell_wait_syscall(pid_t shell_pid, int timeout_ms)
{
    char path[64];
    if (snprintf(path, sizeof(path), "/proc/%ld/wchan", (long)shell_pid)
        >= (int)sizeof(path))
        return failf("wait-channel path overflow");
    long long deadline = monotonic_milliseconds() + timeout_ms;
    while (monotonic_milliseconds() < deadline) {
        FILE *file = fopen(path, "r");
        if (file == NULL) {
            if (errno == ENOENT) return failf("shell exited before wait blocked");
            return failf("open %s: %s", path, strerror(errno));
        }
        char channel[128];
        int read_ok = fgets(channel, sizeof(channel), file) != NULL;
        fclose(file);
        if (read_ok && strstr(channel, "wait") != NULL) return 0;
        sleep_milliseconds(1);
    }
    return failf("shell did not block in waitpid within %d ms", timeout_ms);
}

/* Проверяет Ctrl+Z, запись задания в jobs, fg, затем доставку Ctrl+C всей группе. */
static int test_foreground_stop(PtyShell *shell, const char *command,
                               const char *expected_text,
                               const char *ready_command,
                               size_t ready_count,
                               int wait_stopped_job)
{
    /* Сценарий проверяет передачу PTY заданию, остановку, jobs, fg и завершение Ctrl+C. */
    char output[TEST_OUTPUT_CAPACITY];
    if (send_line(shell, "%s", command) < 0) return -1;
    if (wait_terminal_group(shell, shell->shell_pid, 1,
                            DEFAULT_TIMEOUT_MS) < 0)
        return -1;
    pid_t foreground_group = terminal_foreground_group(shell);
    if (foreground_group < 0)
        return failf("TIOCGPGRP during foreground command: %s", strerror(errno));
    if (foreground_group == shell->shell_pid)
        return failf("foreground command did not receive the terminal");
    if (track_group(shell, foreground_group) < 0) return -1;
    if (wait_for_group_command(shell, foreground_group, ready_command,
                               ready_count, DEFAULT_TIMEOUT_MS) < 0)
        return -1;

    const unsigned char ctrl_z = 0x1a;
    if (write_input(shell, &ctrl_z, 1) < 0) return -1;
    if (read_prompt(shell, output, sizeof(output)) < 0) return -1;
    if (terminal_foreground_group(shell) != shell->shell_pid)
        return failf("shell did not reclaim terminal after Ctrl+Z");

    if (send_line(shell, "jobs") < 0) return -1;
    if (read_prompt(shell, output, sizeof(output)) < 0) return -1;
    if (!contains_text(output, "Stopped") || !contains_text(output, expected_text))
        return failf("stopped job missing from jobs: %s", output);

    if (wait_stopped_job) {
        if (send_line(shell, "wait %%1; echo wait-stopped-returned") < 0)
            return -1;
        if (read_prompt(shell, output, sizeof(output)) < 0) return -1;
        if (!contains_text(output, "wait-stopped-returned"))
            return failf("wait blocked on a stopped job: %s", output);
    }

    if (send_line(shell, "fg") < 0) return -1;
    if (wait_terminal_group(shell, foreground_group, 0,
                            DEFAULT_TIMEOUT_MS) < 0)
        return -1;
    const unsigned char ctrl_c = 0x03;
    if (write_input(shell, &ctrl_c, 1) < 0) return -1;
    if (read_prompt(shell, output, sizeof(output)) < 0) return -1;
    if (terminal_foreground_group(shell) != shell->shell_pid)
        return failf("shell did not reclaim terminal after Ctrl+C");
    forget_group(shell, foreground_group);
    return 0;
}

/* Создаёт отдельный временный каталог для файлов и FIFO сценария. */
static int make_temp_directory(char *directory, size_t capacity)
{
    static const char template[] = "/tmp/mysh-job-control-XXXXXX";
    if (sizeof(template) > capacity) return failf("temporary path buffer too small");
    memcpy(directory, template, sizeof(template));
    if (mkdtemp(directory) == NULL)
        return failf("mkdtemp: %s", strerror(errno));
    return 0;
}

/* Доказывает, что wait ждёт завершения каждой стадии фонового конвейера. */
static int test_wait_pipeline(PtyShell *shell, const char *temporary_directory)
{
    /* Два FIFO независимо удерживают стадии конвейера, пока оболочка ждёт их через wait. */
    char output[TEST_OUTPUT_CAPACITY];
    char fifo_one[PATH_MAX];
    char fifo_two[PATH_MAX];
    char marker_one[PATH_MAX];
    char marker_two[PATH_MAX];
    char entered_marker[PATH_MAX];
    char returned_marker[PATH_MAX];
    if (snprintf(fifo_one, sizeof(fifo_one), "%s/pipeline-one.fifo",
                 temporary_directory) >= (int)sizeof(fifo_one)
        || snprintf(fifo_two, sizeof(fifo_two), "%s/pipeline-two.fifo",
                    temporary_directory) >= (int)sizeof(fifo_two)
        || snprintf(marker_one, sizeof(marker_one), "%s/pipeline-one.out",
                    temporary_directory) >= (int)sizeof(marker_one)
        || snprintf(marker_two, sizeof(marker_two), "%s/pipeline-two.out",
                    temporary_directory) >= (int)sizeof(marker_two)
        || snprintf(entered_marker, sizeof(entered_marker), "%s/wait-entered",
                    temporary_directory) >= (int)sizeof(entered_marker)
        || snprintf(returned_marker, sizeof(returned_marker), "%s/wait-returned",
                    temporary_directory) >= (int)sizeof(returned_marker))
        return failf("pipeline synchronization path too long");
    if (mkfifo(fifo_one, 0600) < 0)
        return failf("create pipeline FIFO: %s", strerror(errno));
    if (mkfifo(fifo_two, 0600) < 0) {
        int saved_errno = errno;
        unlink(fifo_one);
        return failf("create pipeline FIFO: %s", strerror(saved_errno));
    }

    int writer_one = -1;
    int writer_two = -1;
    pid_t pgid = -1;
    int result = -1;
    char command[COMMAND_CAPACITY];
    int length = snprintf(command, sizeof(command),
        "cat < '%s' > '%s' | cat < '%s' > '%s' &",
        fifo_one, marker_one, fifo_two, marker_two);
    if (length < 0 || (size_t)length >= sizeof(command)) {
        failf("pipeline command is too long");
        goto cleanup;
    }
    if (start_background(shell, command, 1, &pgid,
                         output, sizeof(output)) < 0)
        goto cleanup;

    /* Открытие каждого FIFO разблокирует команду с соответствующим перенаправлением. */
    writer_one = wait_for_fifo_writer(fifo_one, DEFAULT_TIMEOUT_MS);
    if (writer_one < 0) goto cleanup;
    writer_two = wait_for_fifo_writer(fifo_two, DEFAULT_TIMEOUT_MS);
    if (writer_two < 0) goto cleanup;
    if (wait_for_group_command(shell, pgid, "cat", 2,
                               DEFAULT_TIMEOUT_MS) < 0)
        goto cleanup;
    if (write_all(writer_one, "first-stage-complete\n", 21) < 0) {
        failf("write first pipeline FIFO: %s", strerror(errno));
        goto cleanup;
    }
    if (close(writer_one) < 0) {
        writer_one = -1;
        failf("close first pipeline FIFO: %s", strerror(errno));
        goto cleanup;
    }
    writer_one = -1;
    if (wait_for_group_command_count(shell, pgid, "cat", 1,
                                     DEFAULT_TIMEOUT_MS) < 0)
        goto cleanup;

    length = snprintf(command, sizeof(command),
        "echo entered > '%s'; wait %%1; touch '%s'; cat '%s'; cat '%s'; "
        "echo wait-all-processes", entered_marker, returned_marker,
        marker_one, marker_two);
    if (length < 0 || (size_t)length >= sizeof(command)) {
        failf("pipeline wait command is too long");
        goto cleanup;
    }
    if (send_line(shell, "%s", command) < 0
        || wait_for_path(entered_marker, 1, DEFAULT_TIMEOUT_MS) < 0
        || wait_for_shell_wait_syscall(shell->shell_pid,
                                       DEFAULT_TIMEOUT_MS) < 0)
        goto cleanup;
    if (wait_for_group_command_count(shell, pgid, "cat", 1,
                                     DEFAULT_TIMEOUT_MS) < 0)
        goto cleanup;
    if (access(returned_marker, F_OK) == 0) {
        failf("wait returned while a pipeline process was still blocked");
        goto cleanup;
    }

    if (write_all(writer_two, "second-stage-complete\n", 22) < 0) {
        failf("write second pipeline FIFO: %s", strerror(errno));
        goto cleanup;
    }
    if (close(writer_two) < 0) {
        writer_two = -1;
        failf("close second pipeline FIFO: %s", strerror(errno));
        goto cleanup;
    }
    writer_two = -1;
    if (read_prompt(shell, output, sizeof(output)) < 0) goto cleanup;
    if (!contains_text(output, "first-stage-complete")
        || !contains_text(output, "second-stage-complete")
        || !contains_text(output, "wait-all-processes")
        || access(returned_marker, F_OK) < 0) {
        failf("wait returned before the whole pipeline completed: %s", output);
        goto cleanup;
    }
    forget_group(shell, pgid);
    result = 0;

cleanup:
    if (writer_one >= 0) close(writer_one);
    if (writer_two >= 0) close(writer_two);
    unlink(fifo_one);
    unlink(fifo_two);
    unlink(marker_one);
    unlink(marker_two);
    unlink(entered_marker);
    unlink(returned_marker);
    return result;
}

/* Проверяет wait %+ и маркер текущего задания на работающем фоне процессе. */
static int test_wait_current_job(PtyShell *shell,
                                 const char *temporary_directory)
{
    char fifo[PATH_MAX];
    if (snprintf(fifo, sizeof(fifo), "%s/wait-current.fifo",
                 temporary_directory) >= (int)sizeof(fifo))
        return failf("wait-current FIFO path too long");
    if (mkfifo(fifo, 0600) < 0)
        return failf("create wait-current FIFO: %s", strerror(errno));

    char output[TEST_OUTPUT_CAPACITY];
    char command[COMMAND_CAPACITY];
    char entered_marker[PATH_MAX];
    if (snprintf(entered_marker, sizeof(entered_marker), "%s/wait-current-entered",
                 temporary_directory) >= (int)sizeof(entered_marker))
        return failf("wait-current marker path too long");
    int length = snprintf(command, sizeof(command), "cat < '%s' &", fifo);
    int writer = -1;
    pid_t pgid = -1;
    int result = -1;
    if (length < 0 || (size_t)length >= sizeof(command)) {
        failf("wait-current command is too long");
        goto cleanup;
    }
    if (start_background(shell, command, 1, &pgid,
                         output, sizeof(output)) < 0)
        goto cleanup;
    writer = wait_for_fifo_writer(fifo, DEFAULT_TIMEOUT_MS);
    if (writer < 0) goto cleanup;
    if (wait_for_group_command(shell, pgid, "cat", 1,
                               DEFAULT_TIMEOUT_MS) < 0)
        goto cleanup;
    if (send_line(shell, "echo entered > '%s'; wait %%+; echo wait-current-job",
                  entered_marker) < 0
        || wait_for_path(entered_marker, 1, DEFAULT_TIMEOUT_MS) < 0
        || wait_for_shell_wait_syscall(shell->shell_pid,
                                       DEFAULT_TIMEOUT_MS) < 0)
        goto cleanup;
    if (wait_for_group_command_count(shell, pgid, "cat", 1,
                                     DEFAULT_TIMEOUT_MS) < 0)
        goto cleanup;
    if (write_all(writer, "current-job-complete\n", 21) < 0) {
        failf("write wait-current FIFO: %s", strerror(errno));
        goto cleanup;
    }
    if (close(writer) < 0) {
        writer = -1;
        failf("close wait-current FIFO: %s", strerror(errno));
        goto cleanup;
    }
    writer = -1;
    if (read_prompt(shell, output, sizeof(output)) < 0) goto cleanup;
    if (!contains_text(output, "current-job-complete")
        || !contains_text(output, "wait-current-job")) {
        failf("wait %%+ did not wait for the current job: %s", output);
        goto cleanup;
    }
    forget_group(shell, pgid);
    result = 0;

cleanup:
    if (writer >= 0) close(writer);
    unlink(fifo);
    unlink(entered_marker);
    return result;
}

/* Проверяет общий PGID трёх стадий, остановку и продолжение всего конвейера. */
static int test_three_process_pipeline(PtyShell *shell)
{
    /* Проверяем, что каждый дочерний PID входит в PGID задания, а bg продолжает остановленную стадию. */
    char output[TEST_OUTPUT_CAPACITY];
    pid_t pgid;
    if (start_background(shell, "sleep 20 | sleep 20 | sleep 20 &", 1,
                         &pgid, output, sizeof(output)) < 0)
        return -1;
    if (terminal_foreground_group(shell) != shell->shell_pid)
        return failf("background pipeline took the terminal");

    pid_t children[CHILD_LIST_CAPACITY];
    size_t child_count = 0;
    long long deadline = monotonic_milliseconds() + 3000;
    while (monotonic_milliseconds() < deadline) {
        if (process_children(pgid, children, CHILD_LIST_CAPACITY,
                             &child_count) < 0)
            return -1;
        if (child_count == 3) break;
        sleep_milliseconds(20);
    }
    if (child_count != 3)
        return failf("three-stage pipeline created %zu children", child_count);
    for (size_t i = 0; i < child_count; i++) {
        char state;
        pid_t child_group;
        int present = process_details(children[i], &state, &child_group);
        if (present < 0) return -1;
        if (!present || child_group != pgid)
            return failf("pipeline member %ld has process group %ld, expected %ld",
                         (long)children[i], (long)child_group, (long)pgid);
    }

    if (kill(children[0], SIGSTOP) < 0)
        return failf("SIGSTOP pipeline member: %s", strerror(errno));
    if (wait_for_process_state(children[0], 'T', 2000) < 0) return -1;
    if (send_line(shell, "jobs") < 0) return -1;
    if (read_prompt(shell, output, sizeof(output)) < 0) return -1;
    if (!contains_text(output, "Running") || contains_text(output, "Stopped"))
        return failf("one stopped member incorrectly stopped the whole job: %s",
                     output);

    if (send_line(shell, "bg %%1") < 0) return -1;
    if (read_prompt(shell, output, sizeof(output)) < 0) return -1;
    if (verify_single_prompt(shell, output, "bg") < 0) return -1;
    if (!contains_text(output, "[1]+  sleep 20 | sleep 20 | sleep 20 &"))
        return failf("bg did not report the complete pipeline: %s", output);
    deadline = monotonic_milliseconds() + 2000;
    while (monotonic_milliseconds() < deadline) {
        char state = '\0';
        int present = process_state(children[0], &state);
        if (present < 0) return -1;
        if (!present || state != 'T') break;
        sleep_milliseconds(20);
    }
    char state = '\0';
    int present = process_state(children[0], &state);
    if (present < 0) return -1;
    if (present && state == 'T')
        return failf("bg did not continue the stopped pipeline member");

    if (send_line(shell, "fg %%1") < 0) return -1;
    if (wait_terminal_group(shell, pgid, 0, DEFAULT_TIMEOUT_MS) < 0)
        return -1;
    const unsigned char ctrl_c = 0x03;
    if (write_input(shell, &ctrl_c, 1) < 0) return -1;
    if (read_prompt(shell, output, sizeof(output)) < 0) return -1;
    if (terminal_foreground_group(shell) != shell->shell_pid)
        return failf("shell did not reclaim terminal after pipeline Ctrl+C");
    forget_group(shell, pgid);
    return 0;
}

/* Определяет, доступен ли procfs для системных проверок процессов и зомби. */
static int procfs_available(void)
{
    return access("/proc/self/stat", R_OK) == 0;
}

/* Собирает сведения о дочерних процессах оболочки в состоянии zombie. */
static int zombie_children(pid_t shell_pid, char *zombies,
                           size_t zombies_capacity)
{
    if (!procfs_available())
        return failf("/proc is required to preserve the zombie-process check");
    pid_t children[CHILD_LIST_CAPACITY];
    size_t count = 0;
    if (process_children(shell_pid, children, CHILD_LIST_CAPACITY, &count) < 0)
        return -1;
    zombies[0] = '\0';
    size_t used = 0;
    for (size_t i = 0; i < count; i++) {
        char state = '\0';
        int present = process_state(children[i], &state);
        if (present < 0) return -1;
        if (present && state == 'Z') {
            int added = snprintf(zombies + used, zombies_capacity - used,
                                 "%s%ld", used == 0 ? "" : ", ",
                                 (long)children[i]);
            if (added > 0 && (size_t)added < zombies_capacity - used)
                used += (size_t)added;
        }
    }
    return used != 0;
}

/* Ждёт уборки завершившихся детей и сообщает оставшиеся зомби по истечении срока. */
static int wait_for_no_zombie_children(pid_t shell_pid, int timeout_ms)
{
    long long deadline = monotonic_milliseconds() + timeout_ms;
    char zombies[1024];
    while (monotonic_milliseconds() < deadline) {
        int found = zombie_children(shell_pid, zombies, sizeof(zombies));
        if (found < 0) return -1;
        if (found == 0) return 0;
        sleep_milliseconds(20);
    }
    return failf("shell kept zombie children after stress run: %s", zombies);
}

/* Ожидает завершения оболочки и возвращает её waitpid-статус вызывающему тесту. */
static int wait_for_shell_exit(PtyShell *shell, int timeout_ms, int *status_out)
{
    long long deadline = monotonic_milliseconds() + timeout_ms;
    while (monotonic_milliseconds() < deadline) {
        int status;
        pid_t result = waitpid(shell->shell_pid, &status, WNOHANG);
        if (result == shell->shell_pid) {
            shell->shell_pid = -1;
            *status_out = status;
            return 0;
        }
        if (result < 0 && errno == EINTR) continue;
        if (result < 0) return failf("waitpid shell: %s", strerror(errno));
        sleep_milliseconds(50);
    }
    return failf("shell did not exit within %d ms", timeout_ms);
}

/* Завершает оставшиеся группы и закрывает обе стороны PTY после сценария. */
static void cleanup_shell(PtyShell *shell)
{
    for (size_t i = 0; i < shell->group_count; i++)
        if (shell->groups[i] > 0) (void)kill(-shell->groups[i], SIGKILL);
    if (shell->shell_pid > 0) {
        (void)kill(shell->shell_pid, SIGKILL);
        int status;
        while (waitpid(shell->shell_pid, &status, 0) < 0 && errno == EINTR) {}
    }
    if (shell->editor_fd >= 0) close(shell->editor_fd);
    if (shell->master_fd >= 0) close(shell->master_fd);
}

/* Проверяет предупреждение exit при остановленном задании и повторный выход. */
static int test_exit_warning(const char *binary)
{
    /* Отдельная оболочка изолирует проверку двухэтапного exit с остановленным фоновым заданием. */
    PtyShell shell;
    if (spawn_shell(&shell, binary) < 0) {
        cleanup_shell(&shell);
        return -1;
    }

    char output[TEST_OUTPUT_CAPACITY];
    pid_t job_pid = -1;
    int result = -1;
    if (read_prompt(&shell, output, sizeof(output)) < 0) goto cleanup;
    if (start_background(&shell, "sleep 20 &", 1, &job_pid,
                         output, sizeof(output)) < 0)
        goto cleanup;
    if (send_line(&shell, "kill -STOP %%1") < 0) goto cleanup;
    if (read_prompt(&shell, output, sizeof(output)) < 0) goto cleanup;

    if (wait_for_process_state(job_pid, 'T', DEFAULT_TIMEOUT_MS) < 0)
        goto cleanup;
    long long deadline = monotonic_milliseconds() + DEFAULT_TIMEOUT_MS;
    int stopped = 0;
    while (monotonic_milliseconds() < deadline) {
        if (send_line(&shell, "jobs") < 0) goto cleanup;
        if (read_prompt(&shell, output, sizeof(output)) < 0) goto cleanup;
        if (contains_text(output, "Stopped")) {
            stopped = 1;
            break;
        }
        sleep_milliseconds(10);
    }
    if (!stopped) {
        failf("kill -STOP did not appear in jobs: %s", output);
        goto cleanup;
    }

    if (send_line(&shell, "exit") < 0) goto cleanup;
    if (read_until(&shell, "stopped jobs", DEFAULT_TIMEOUT_MS,
                   output, sizeof(output)) < 0)
        goto cleanup;
    if (read_prompt(&shell, output, sizeof(output)) < 0) goto cleanup;
    if (send_line(&shell, "exit") < 0) goto cleanup;

    int status;
    if (wait_for_shell_exit(&shell, DEFAULT_TIMEOUT_MS, &status) < 0)
        goto cleanup;
    if (!WIFEXITED(status)) {
        failf("shell exited abnormally after second exit: status %d", status);
        goto cleanup;
    }
    result = 0;

cleanup:
    cleanup_shell(&shell);
    return result;
}

/* Выполняет основные сценарии переднего и фонового запуска, а также управления группами. */
static int test_main_job_control(const char *binary,
                                 const char *working_directory,
                                 const char *temporary_directory)
{
    /* Один сеанс PTY проверяет редактор, группы процессов и встроенное управление заданиями. */
    PtyShell shell;
    if (spawn_shell(&shell, binary) < 0) {
        cleanup_shell(&shell);
        return -1;
    }

    char output[TEST_OUTPUT_CAPACITY];
    int result = -1;
    if (test_line_editor(&shell, working_directory, temporary_directory) < 0)
        goto cleanup;

    /* Ctrl+Z должен остановить целый конвейер; wait остановленного задания должен вернуться без зависания. */
    if (test_foreground_stop(&shell, "cat | cat", "cat | cat",
                             "cat", 2, 1) < 0)
        goto cleanup;
    if (test_foreground_stop(&shell, "(sleep 20; echo x)",
                             "( sleep 20 ; echo x )", "sleep", 1, 0) < 0)
        goto cleanup;

    /* Завершившаяся первая стадия не должна скрыть ещё работающую вторую стадию конвейера. */
    char mixed_marker[PATH_MAX];
    if (snprintf(mixed_marker, sizeof(mixed_marker), "%s/mixed-first-done",
                 temporary_directory) >= (int)sizeof(mixed_marker)) {
        failf("mixed-pipeline marker path too long");
        goto cleanup;
    }
    unlink(mixed_marker);
    char mixed_command[COMMAND_CAPACITY];
    int mixed_length = snprintf(mixed_command, sizeof(mixed_command),
        "sh -c 'touch %s' | sleep 20", mixed_marker);
    if (mixed_length < 0 || (size_t)mixed_length >= sizeof(mixed_command)) {
        failf("mixed-pipeline command is too long");
        goto cleanup;
    }
    if (send_line(&shell, "%s", mixed_command) < 0) goto cleanup;
    if (wait_terminal_group(&shell, shell.shell_pid, 1,
                            DEFAULT_TIMEOUT_MS) < 0)
        goto cleanup;
    pid_t mixed_group = terminal_foreground_group(&shell);
    if (mixed_group <= 0 || mixed_group == shell.shell_pid) {
        failf("mixed foreground pipeline did not receive the terminal");
        goto cleanup;
    }
    if (track_group(&shell, mixed_group) < 0) goto cleanup;
    if (wait_for_path(mixed_marker, 1, DEFAULT_TIMEOUT_MS) < 0
        || wait_for_group_command_count(&shell, mixed_group, "sh", 0,
                                        DEFAULT_TIMEOUT_MS) < 0
        || wait_for_group_command(&shell, mixed_group, "sleep", 1,
                                  DEFAULT_TIMEOUT_MS) < 0)
        goto cleanup;
    const unsigned char ctrl_z = 0x1a;
    if (write_input(&shell, &ctrl_z, 1) < 0) goto cleanup;
    if (read_prompt(&shell, output, sizeof(output)) < 0) goto cleanup;
    if (terminal_foreground_group(&shell) != shell.shell_pid) {
        failf("shell did not reclaim terminal after mixed-pipeline Ctrl+Z");
        goto cleanup;
    }
    if (send_line(&shell, "jobs") < 0) goto cleanup;
    if (read_prompt(&shell, output, sizeof(output)) < 0) goto cleanup;
    if (!contains_text(output, "Stopped")
        || !contains_text(output, "sleep 20")) {
        failf("stopped mixed pipeline missing: %s", output);
        goto cleanup;
    }
    if (send_line(&shell, "bg") < 0) goto cleanup;
    if (read_prompt(&shell, output, sizeof(output)) < 0) goto cleanup;
    if (verify_single_prompt(&shell, output, "bg mixed pipeline") < 0)
        goto cleanup;
    if (terminal_foreground_group(&shell) != shell.shell_pid) {
        failf("background mixed pipeline took the terminal");
        goto cleanup;
    }
    if (wait_for_group_command_not_stopped(&shell, mixed_group, "sleep",
                                           DEFAULT_TIMEOUT_MS) < 0)
        goto cleanup;
    if (send_line(&shell, "fg; echo $?") < 0
        || wait_terminal_group(&shell, mixed_group, 0, DEFAULT_TIMEOUT_MS) < 0)
        goto cleanup;
    const unsigned char mixed_ctrl_c = 0x03;
    if (write_input(&shell, &mixed_ctrl_c, 1) < 0
        || read_until(&shell, "130", DEFAULT_TIMEOUT_MS,
                      output, sizeof(output)) < 0
        || read_prompt(&shell, output, sizeof(output)) < 0)
        goto cleanup;
    forget_group(&shell, mixed_group);
    unlink(mixed_marker);

    /* Отдельные сценарии проверяют ожидание всей группы и состояние трёхстадийного конвейера. */
    if (test_wait_pipeline(&shell, temporary_directory) < 0) goto cleanup;
    if (test_three_process_pipeline(&shell) < 0) goto cleanup;
    if (test_wait_current_job(&shell, temporary_directory) < 0) goto cleanup;

    /* Два фоновых задания проверяют маркеры %+/%-, формат jobs и выбор задания для bg/kill/wait. */
    pid_t first_job;
    pid_t second_job;
    if (start_background(&shell, "sleep 20 &", 1, &first_job,
                         output, sizeof(output)) < 0)
        goto cleanup;
    if (start_background(&shell, "sleep 20 &", 2, &second_job,
                         output, sizeof(output)) < 0)
        goto cleanup;
    if (send_line(&shell, "jobs") < 0) goto cleanup;
    if (read_prompt(&shell, output, sizeof(output)) < 0) goto cleanup;
    if (strstr(output, "[1]-  Running") == NULL
        || strstr(output, "[2]+  Running") == NULL) {
        failf("current/previous job markers are wrong: %s", output);
        goto cleanup;
    }
    if (contains_text(output, "sleep 20 & &")) {
        failf("jobs output repeated the background marker: %s", output);
        goto cleanup;
    }

    if (send_line(&shell, "bg %%1") < 0) goto cleanup;
    if (read_prompt(&shell, output, sizeof(output)) < 0) goto cleanup;
    if (strstr(output, "[1]+  sleep 20 &") == NULL) {
        failf("bg did not print the resumed job: %s", output);
        goto cleanup;
    }
    if (send_line(&shell, "jobs") < 0) goto cleanup;
    if (read_prompt(&shell, output, sizeof(output)) < 0) goto cleanup;
    if (strstr(output, "[1]+  Running") == NULL
        || strstr(output, "[2]-  Running") == NULL) {
        failf("bg did not update current job marker: %s", output);
        goto cleanup;
    }

    if (send_line(&shell, "kill -TERM %%-; wait %%2; kill -TERM %%1; "
                  "wait %%1; echo killed-previous") < 0)
        goto cleanup;
    if (read_prompt(&shell, output, sizeof(output)) < 0) goto cleanup;
    if (!contains_text(output, "killed-previous")) {
        failf("kill by %%- and wait by job failed: %s", output);
        goto cleanup;
    }
    forget_group(&shell, first_job);
    forget_group(&shell, second_job);

    /* Проверяем kill по номеру сигнала, имени сигнала и повторное использование номера задания. */
    pid_t job_pid;
    if (start_background(&shell, "sleep 20 &", 1, &job_pid,
                         output, sizeof(output)) < 0)
        goto cleanup;
    if (send_line(&shell, "kill -9 %%+; wait %%1; echo killed-current-number") < 0)
        goto cleanup;
    if (read_prompt(&shell, output, sizeof(output)) < 0) goto cleanup;
    if (!contains_text(output, "killed-current-number")) {
        failf("numeric kill of current job failed: %s", output);
        goto cleanup;
    }
    forget_group(&shell, job_pid);

    if (start_background(&shell, "sleep 20 &", 1, &job_pid,
                         output, sizeof(output)) < 0)
        goto cleanup;
    if (send_line(&shell, "kill -s SIGTERM %%+; wait %%1; "
                  "echo killed-current-name") < 0)
        goto cleanup;
    if (read_prompt(&shell, output, sizeof(output)) < 0) goto cleanup;
    if (!contains_text(output, "killed-current-name")) {
        failf("named kill of current job failed: %s", output);
        goto cleanup;
    }
    forget_group(&shell, job_pid);

    if (start_background(&shell, "sleep 20 &", 1, &job_pid,
                         output, sizeof(output)) < 0)
        goto cleanup;
    if (send_line(&shell, "kill -TERM %%1; wait %%1; echo reused-job-id") < 0)
        goto cleanup;
    if (read_prompt(&shell, output, sizeof(output)) < 0) goto cleanup;
    if (!contains_text(output, "reused-job-id")) {
        failf("job number was not reusable after completion: %s", output);
        goto cleanup;
    }
    forget_group(&shell, job_pid);

    /* Большая пачка коротких фоновых команд должна быть собрана без оставшихся зомби. */
    char stress[COMMAND_CAPACITY];
    size_t used = 0;
    for (int i = 0; i < BACKGROUND_JOB_STRESS_COUNT; i++) {
        int added = snprintf(stress + used, sizeof(stress) - used,
                             "%strue &", i == 0 ? "" : ";");
        if (added < 0 || (size_t)added >= sizeof(stress) - used) {
            failf("background stress command overflow");
            goto cleanup;
        }
        used += (size_t)added;
    }
    stress[used++] = '\n';
    if (write_input(&shell, stress, used) < 0) goto cleanup;
    if (read_prompt(&shell, output, sizeof(output)) < 0) goto cleanup;
    if (wait_for_no_zombie_children(shell.shell_pid, DEFAULT_TIMEOUT_MS) < 0)
        goto cleanup;

    /* Завершённый PID должен сохранить код для wait даже после уведомления и удаления из jobs. */
    pid_t completed_pid;
    if (start_background(&shell, "sh -c 'exit 7' &", 1, &completed_pid,
                         output, sizeof(output)) < 0)
        goto cleanup;
    if (!contains_text(output, "Done")) {
        if (wait_for_process_termination(completed_pid,
                                         DEFAULT_TIMEOUT_MS) < 0)
            goto cleanup;
        if (send_line(&shell, "echo notification-sync") < 0
            || read_prompt(&shell, output, sizeof(output)) < 0)
            goto cleanup;
        if (!contains_text(output, "Done")) {
            failf("completed job notification was not delivered: %s", output);
            goto cleanup;
        }
    }
    if (send_line(&shell, "wait %ld; exit", (long)completed_pid) < 0)
        goto cleanup;

    int shell_status;
    if (wait_for_shell_exit(&shell, DEFAULT_TIMEOUT_MS, &shell_status) < 0)
        goto cleanup;
    if (!WIFEXITED(shell_status) || WEXITSTATUS(shell_status) != 7) {
        failf("wait for notified PID did not preserve status 7 (wait status %d)",
              shell_status);
        goto cleanup;
    }
    if (test_exit_warning(binary) < 0) goto cleanup;
    result = 0;

cleanup:
    cleanup_shell(&shell);
    return result;
}

/* Удаляет файлы сценариев, оставшиеся в его отдельном временном каталоге. */
static void cleanup_temporary_directory(const char *directory)
{
    static const char *const names[] = {
        "alpha.txt", "alpine.txt", "привет.txt", "pipeline-complete",
        "pipeline-one.fifo", "pipeline-two.fifo", "pipeline-one.out",
        "pipeline-two.out", "wait-entered", "wait-returned",
        "wait-current.fifo", "wait-current-entered", "mixed-first-done",
        "interactive-input", "interactive-output"
    };
    char path[PATH_MAX];
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        if (snprintf(path, sizeof(path), "%s/%s", directory, names[i])
            < (int)sizeof(path))
            (void)unlink(path);
    }
    (void)rmdir(directory);
}

/* Создаёт окружение PTY-тестов, запускает сценарии и сообщает общий итог. */
int main(int argc, char **argv)
{
    /* Готовим три файла для дополнения/перенаправления и запускаем PTY-сценарии на реальной оболочке. */
    char binary[PATH_MAX];
    if (argc > 2) {
        fprintf(stderr, "usage: %s [mysh-binary]\n", argv[0]);
        return 2;
    }
    const char *requested_binary = argc == 2 ? argv[1] : "./mysh";
    if (realpath(requested_binary, binary) == NULL) {
        fprintf(stderr, "job_control_test: resolve %s: %s\n",
                requested_binary, strerror(errno));
        return 1;
    }

    char working_directory[PATH_MAX];
    if (getcwd(working_directory, sizeof(working_directory)) == NULL) {
        fprintf(stderr, "job_control_test: getcwd: %s\n", strerror(errno));
        return 1;
    }
    if (!procfs_available()) {
        fprintf(stderr,
                "job_control_test: /proc is required for process-state and zombie checks\n");
        return 1;
    }

    char temporary_directory[PATH_MAX];
    if (make_temp_directory(temporary_directory, sizeof(temporary_directory)) < 0) {
        fprintf(stderr, "job_control_test: %s\n", failure_message);
        return 1;
    }
    char path[PATH_MAX];
    int failed = 0;
    static const char *const completion_files[] = {"alpha.txt", "alpine.txt"};
    for (size_t i = 0; i < sizeof(completion_files) / sizeof(completion_files[0]); i++) {
        if (snprintf(path, sizeof(path), "%s/%s", temporary_directory,
                     completion_files[i]) >= (int)sizeof(path)
            || write_text_file(path, completion_files[i]) < 0) {
            failed = 1;
            break;
        }
    }
    if (!failed) {
        if (snprintf(path, sizeof(path), "%s/привет.txt", temporary_directory)
            >= (int)sizeof(path)
            || write_text_file(path, "utf8-completion-ok\n") < 0)
            failed = 1;
    }
    if (!failed) {
        if (snprintf(path, sizeof(path), "%s/interactive-input", temporary_directory)
            >= (int)sizeof(path)
            || write_text_file(path, "input-one\ninput-two\n") < 0)
            failed = 1;
    }
    if (!failed && test_main_job_control(binary, working_directory,
                                         temporary_directory) < 0)
        failed = 1;
    if (failed)
        fprintf(stderr, "job_control_test: %s\n", failure_message);
    else
        puts("job control: line editing, command/file/directory completion, dynamic prompt, "
             "prompt signals, stopped-job wait, job markers, PID/job wait, signal kills, "
             "whole-pipeline wait, partial-pipeline stop/continue/foreground, job reuse, "
             "exit warning, process groups, and zombie check passed");

    cleanup_temporary_directory(temporary_directory);
    return failed ? 1 : 0;
}
